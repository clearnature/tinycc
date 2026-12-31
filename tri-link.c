/* tri-link.c —— TriRV 目标产物：TRV1 直写（绕过 ELF/tccelf）。
 *
 * TRV1 格式（trirv 仓库 write_trv/load_trv 同款）：
 *   "TRV1" + u32 version=1 + u32 n_inst + u32 n_seg
 *   + n_inst × u32（20-trit 指令，3^20 < 2^32）
 *   + n_seg × (u32 addr + u32 len + bytes)
 * 段布局（对齐 trirv-unified-memory-abi.md）：rodata@100 起，data 接后，
 * bss/common 只记账不写（VM 内存零初始化）；栈 4096+ 向上，零页 argc@0/argv@8/envp@16。
 * 入口：writer 前置 5 槽 _start（argc/argv 装载 → JAL main → exit(a0)）。
 * 槽 i 的 tryte 地址 = 4*i；JAL 立即数 = 槽偏移。
 *
 * 约定：TCCState 形参名必须是 s1（tcc.h 的 TCC_STATE_VAR 宏按 `s1->成员` 改写
 * text_section/rodata_section 等成员名）；symtab/sections/nb_sections 是普通成员。
 * 错误处理：fprintf+exit（tcc_error 宏在此上下文不可用）。
 */
#ifdef TARGET_DEFS_ONLY

/* tccelf.c 编译期所需的最小 ELF 常量（运行期不走 ELF，值仅保编译） */
#define EM_TCC_TARGET EM_RISCV
#define R_DATA_32  R_RISCV_32
#define R_DATA_PTR R_RISCV_64
#define R_JMP_SLOT R_RISCV_JUMP_SLOT
#define R_GLOB_DAT R_RISCV_64
#define R_COPY     R_RISCV_COPY
#define R_RELATIVE R_RISCV_RELATIVE
#define R_NUM      R_RISCV_NUM
#define ELF_START_ADDR 0x00010000
#define ELF_PAGE_SIZE  0x1000
#define PCRELATIVE_DLLPLT 0
#define RELOCATE_DLLPLT 0

#else /* !TARGET_DEFS_ONLY */

#include "tcc.h"
#include "tri-isa.h"

/* 补丁表类型在 tri-isa.h；表本体由 tri-gen.c 定义（ONE_SOURCE 下单 TU） */
ST_FUNC int tri_output_file(TCCState *s1, const char *filename);
static int tri_write_elf_object(TCCState *s1, const char *filename);

static Section *TRI_SEC_DATA, *TRI_SEC_RODATA, *TRI_SEC_BSS, *TRI_SEC_COMMON;
static int TRI_LAYOUT_DONE;

/* 前置槽总数：_start 5 + __tri_syscall 9 = 14 槽（56 tryte）。
 * __tri_syscall 是链接器内建的 syscall 对接面（musl arch 层 syscall_arch.h
 * 的 TriRV 版——上游 riscv64 用内联汇编 ecall，TriRV 无内联汇编）：
 *   n→a7(x17)，a1..a6 整体下移一档到 a0..a5，ECALL（返回值写回 a0），
 *   JALR zero,ra,0 返回。C 侧原型：
 *   long __tri_syscall(long n, long a0, long a1, long a2, long a3, long a4, long a5);
 * 改槽数必须同步：sh_addr 基址 / n_inst / JAL 偏移 / 补丁 site / blob 槽位。 */
#define TRI_START_SLOTS  14
#define TRI_TEXT_BASE    (TRI_START_SLOTS * 4)   /* 56 */
#define TRI_SYSCALL_SLOT 5                        /* blob 首槽（_start 之后） */

static addr_t tri_get_section_base(TCCState *s1, Section *sec)
{
    addr_t pos = 100;                 /* rodata 起点（避开零页 argc/argv） */
    if (!TRI_LAYOUT_DONE) {
        TRI_SEC_RODATA = rodata_section;
        TRI_SEC_DATA   = data_section;
        TRI_SEC_BSS    = bss_section;
        TRI_SEC_COMMON = common_section;
        /* text 基址 = TRI_START_SLOTS 槽前置（TRI_TEXT_BASE 字节）——符号终址
           一次到位。坑实录：曾只给 rodata/data/bss/common 赋 sh_addr，text 恒 0，
           数据回填与 JAL 补丁各自散落 +20，TRI_R_LUI_ABS 分支漏加
           （&f 探针 exit=0，f 终址应 20）。 */
        if (text_section) text_section->sh_addr = TRI_TEXT_BASE;
        /* 段基址按 section_add 维护的 sh_addralign 对齐；默认 9，
           _Alignas 可抬高到 8/16 的 lcm（如 int alignas16 ->144）。
           旧实现只做 9 对齐，全局符号的绝对地址不满足更高对齐。 */
#define TRI_SEC_ALIGN_UP(x, a) ((((x) + ((a) < 1 ? 1 : (a)) - 1) / ((a) < 1 ? 1 : (a))) * ((a) < 1 ? 1 : (a)))
        if (TRI_SEC_RODATA) {
            pos = TRI_SEC_ALIGN_UP(pos, TRI_SEC_RODATA->sh_addralign);
            TRI_SEC_RODATA->sh_addr = pos; pos += TRI_SEC_RODATA->data_offset;
        }
        if (TRI_SEC_DATA) {
            pos = TRI_SEC_ALIGN_UP(pos, TRI_SEC_DATA->sh_addralign);
            TRI_SEC_DATA->sh_addr = pos; pos += TRI_SEC_DATA->data_offset;
        }
        if (TRI_SEC_BSS) {
            pos = TRI_SEC_ALIGN_UP(pos, TRI_SEC_BSS->sh_addralign);
            TRI_SEC_BSS->sh_addr = pos; pos += TRI_SEC_BSS->data_offset;
        }
        if (TRI_SEC_COMMON) {
            pos = TRI_SEC_ALIGN_UP(pos, TRI_SEC_COMMON->sh_addralign);
            TRI_SEC_COMMON->sh_addr = pos; pos += TRI_SEC_COMMON->data_offset;
        }
        /* 全局/字符串数据必须落在栈基址 262144 之下（向上栈从该址起）；
           与 trirv_cc 的 256K 数据区口径一致。曾允许 300K 全局，
           与 main 帧保存槽静默重叠。 */
        if (pos > 262144) {
            fprintf(stderr,
                    "TriRV: global data top %llu exceeds stack base 262144\n",
                    (unsigned long long)pos);
            exit(1);
        }
        TRI_LAYOUT_DONE = 1;
    }
    return sec->sh_addr;
}

/* 符号节界与解析校验（UNDEF→weak 置 0 / 否则 unresolved 报错；
   COMMON 干净报错；shndx 越界拒绝——曾对 UNDEF 取 sections[0]=NULL
   解引用 SIGSEGV）。返回符号终址；弱未解析返回 0。 */
static addr_t tri_sym_final(TCCState *s1, int symidx, int for_data)
{
    ElfW(Sym) *es;
    Section *sec;
    if (symidx <= 0 || (unsigned)symidx >= s1->symtab->data_offset / sizeof(ElfW(Sym))) {
        fprintf(stderr, "TriRV: symbol #%d has no elf entry\n", symidx);
        exit(1);
    }
    es = (ElfW(Sym) *)s1->symtab->data + symidx;
    if (es->st_shndx == SHN_UNDEF) {
        if (ELFW(ST_BIND)(es->st_info) == STB_WEAK)
          return 0;
        /* 链接器内建符号：__tri_syscall（TRI_SYSCALL_SLOT 前置块，见上方注释）。
           绝对地址 = text 基址 + 首槽偏移；三槽语义 = n→a7/参数下移/ECALL。 */
        if (!strcmp((char *)s1->symtab->data + es->st_name, "__tri_syscall"))
          return TRI_SYSCALL_SLOT * 4;   /* 前置区绝对地址（非 text 相对）：槽 5 → 20 */
        fprintf(stderr, "TriRV: unresolved reference to '%s'%s\n",
                (char *)s1->symtab->data + es->st_name,
                for_data ? " (data)" : "");
        exit(1);
    }
    if (es->st_shndx == SHN_COMMON) {
        fprintf(stderr, "TriRV: common symbol '%s' unsupported (avoid -fcommon)\n",
                (char *)s1->symtab->data + es->st_name);
        exit(1);
    }
    if (es->st_shndx >= s1->nb_sections) {
        fprintf(stderr, "TriRV: bad sym section #%d\n", es->st_shndx);
        exit(1);
    }
    sec = s1->sections[es->st_shndx];
    return tri_get_section_base(s1, sec) + es->st_value;
}

/* 快照索引是否已落成定义（非 UNDEF/COMMON）。静态函数的前向声明会在
 * 补丁创建时留下 UNDEF 符号索引；定义可能**另起**一个已定义符号，此时
 * 不能盲信快照，必须按名回退——否则 static 前向声明函数被误报 unresolved
 * （最小复现：static void foo(); main 调用; static void foo(){}）。 */
static int tri_sym_defined(TCCState *s1, int idx)
{
    ElfW(Sym) *es;
    if (idx <= 0 || (unsigned)idx >= s1->symtab->data_offset / sizeof(ElfW(Sym)))
        return 0;
    es = (ElfW(Sym) *)s1->symtab->data + idx;
    return es->st_shndx != SHN_UNDEF && es->st_shndx != SHN_COMMON;
}

/* 按名找“已定义”符号：同名可能有 UNDEF 声明条目与定义条目两条；
 * find_elf_sym 返回链上第一个，可能仍是 UNDEF。这里优先定义条目。 */
static int tri_find_defined_sym(TCCState *s1, const char *name)
{
    int n = s1->symtab->data_offset / sizeof(ElfW(Sym));
    ElfW(Sym) *syms = (ElfW(Sym) *)s1->symtab->data;
    const char *str = (const char *)s1->symtab->link->data;
    int fallback = 0;
    for (int i = 1; i < n; i++) {
        if (!syms[i].st_name || strcmp(str + syms[i].st_name, name))
            continue;
        if (tri_sym_defined(s1, i)) return i;
        if (!fallback) fallback = i;
    }
    return fallback;
}

/* 补丁符号解析：优先 elf_idx（补丁创建时快照，Sym 尚存活、索引精确），
   快照未定义或缺失时按名查 symtab（extern 声明在先、定义在后续 TU——
   声明 Sym 的 c 恒 0，跨 TU 解析靠名字）。均落空 → unresolved。 */
/* 链接器保留槽符号表（前置 blob 中的内建函数，绝不可被 symtab 定义顶掉）。
   S2/B1 真凶复盘（2026-12-31）：HOST 链接存根 `__tri_syscall` 被 ONE_SOURCE
   编入 guest 自举 tcc.c TU，symtab 出现 st_shndx≠UNDEF 的"真定义"→ 下方白名单
   （仅 idx<=0 生效）不命中 → JAL 跳到存根 → 所有 syscall 返 0 → brk(0)=0 →
   malloc(32)=16 → free 链污染 → seed 死循环。修复：保留符号**优先于** symtab
   直解，且检测到假定义时显式告警（下次再被静默顶掉会立刻暴露）。 */
static const char *const tri_reserved_syms[] = { "__tri_syscall", NULL };

static addr_t tri_patch_symbol(TCCState *s1, const char *name, int elf_idx)
{
    int idx;
    if (name) {
        for (int ri = 0; tri_reserved_syms[ri]; ri++) {
            if (!strcmp(name, tri_reserved_syms[ri])) {
                int di = tri_find_defined_sym(s1, name);
                if (di > 0 && tri_sym_defined(s1, di))
                    fprintf(stderr, "TriRV: WARNING: reserved symbol '%s' has a symtab "
                            "definition (text %lld); linker blob wins — remove the "
                            "guest-visible stub (hint: #ifndef __TRIRV__)\n",
                            name, (long long)tri_sym_final(s1, di, 0));
                return TRI_SYSCALL_SLOT * 4;
            }
        }
    }
    idx = tri_sym_defined(s1, elf_idx) ? elf_idx
        : (name ? tri_find_defined_sym(s1, name) : 0);
    if (idx > 0 && !tri_sym_defined(s1, idx)) idx = 0;
    if (idx <= 0) {
        fprintf(stderr, "TriRV: unresolved reference%s%s\n",
                name ? " to '" : "", name ? name : "");
        exit(1);
    }
    return tri_sym_final(s1, idx, 0);
}

/* 数据段重定位回填：R_DATA_PTR → 目标地址（40-trit 字，8 tryte LE）
 * 写入段数据 r_offset 处。文本符号地址经 text sh_addr=20 一次到位。 */
static Section *tri_find_section(TCCState *s1, const char *name)
{
    int i;
    for (i = 0; i < s1->nb_sections; i++)
      if (s1->sections[i] && !strcmp(s1->sections[i]->name, name))
        return s1->sections[i];
    return NULL;
}

static void tri_apply_data_relocs(TCCState *s1, Section *sec)
{
    char relname[64];
    Section *rel;
    int i, n;
    snprintf(relname, sizeof relname, ".rela%s", sec->name);
    rel = tri_find_section(s1, relname);
    if (!rel || rel->data_offset == 0)
      return;
    n = rel->data_offset / (int)sizeof(ElfW_Rel);
    for (i = 0; i < n; i++) {
        ElfW_Rel *relp = (ElfW_Rel *)rel->data + i;
        int symidx = ELFW(R_SYM)(relp->r_info);
        int type = ELFW(R_TYPE)(relp->r_info);
        addr_t val;
        int k;
        uint64_t v;
        if (type != R_DATA_PTR && type != R_DATA_32)
          continue;
        /* UNDEF→weak 置 0 / 否则 unresolved 报错（曾对 UNDEF 取
           sections[0]=NULL 解引用 SIGSEGV，extern 探针暴露） */
        val = tri_sym_final(s1, symidx, 1) + (addr_t)relp->r_addend;
        /* 40-trit 值按 base-243 小端写 8 tryte */
        v = (uint64_t)val;
        for (k = 0; k < PTR_SIZE; k++) {
            unsigned t = (unsigned)(v % 243);
            v /= 243;
            if (relp->r_offset + k < sec->data_offset)
              sec->data[relp->r_offset + k] = (unsigned char)t;
        }
    }
}

static void tri_write_le32(FILE *f, uint32_t v)
{
    /* 直接 fputc：guest native char 存不下 243..255，不能先落 char[4]。 */
    fputc(v & 0xff, f);
    fputc((v >> 8) & 0xff, f);
    fputc((v >> 16) & 0xff, f);
    fputc((v >> 24) & 0xff, f);
}

static void tri_write_le64(FILE *f, uint64_t v)
{
    tri_write_le32(f, (uint32_t)v);
    tri_write_le32(f, (uint32_t)(v >> 32));
}

/* P4：目标无关对象镜像 + writer 接口。镜像 = 已编码指令流 + 数据段 +
 * 入口；TRV/ELF writer 只负责序列化，不参与布局/补丁计算。 */
typedef struct {
    uint32_t *inst;
    int n_inst;
    Section *seg[4];
    int nseg;
    addr_t main_addr;
} TriObjImage;

typedef struct {
    const char *name;
    int (*write)(TCCState *s1, const char *filename, TriObjImage *img);
} TriObjWriter;

static int tri_build_image(TCCState *s1, TriObjImage *img)
{
    Section *text = text_section;
    int text_bytes = text->data_offset;
    int n_inst = TRI_START_SLOTS + text_bytes / 4;
    int i;
    addr_t main_addr;
    uint32_t *out;
    Section *segs[4]; int nsegc = 0;

    if (text_bytes & 3) {
        fprintf(stderr, "TriRV: text not 4-aligned\n");
        exit(1);
    }

    /* 入口符号 main（必须存在） */
    {
        int idx = find_elf_sym(s1->symtab, "main");
        ElfW(Sym) *es;
        if (!idx) {
            fprintf(stderr, "TriRV: no 'main' symbol\n");
            exit(1);
        } else {
        es = (ElfW(Sym) *)s1->symtab->data + idx;
        main_addr = tri_get_section_base(s1, s1->sections[es->st_shndx]) + es->st_value;
        /* _start JAL 目标必须用 text 内相对槽（st_value）：tri_sym_addr 返回
           绝对地址（含 text 基址 20），直接 /4 会把前置 5 槽再补一次——
           JAL 跳过序言、ra 未保存、ret 到 0、程序重启（位游标探针暴露）。 */
        main_addr = es->st_value;
        }
    }

    /* 段清单：只写 rodata/data（bss/common 是零初始化，VM 内存天然为零，
       其 sec->data 为 NULL——f6 char 数组踩坑；地址仍经 tri_get_section_base
       分配给符号补丁）。其余 ALLOC 节诚实报错（曾静默丢弃：
       __attribute__((section(".foo"))) 全局直接消失、无任何警告）。 */
    {
        Section *cand[2] = { rodata_section, data_section };
        for (i = 0; i < 2; i++)
          if (cand[i] && cand[i]->data_offset > 0 && cand[i]->data)
            segs[nsegc++] = cand[i];
        for (i = 0; i < s1->nb_sections; i++) {
            Section *sec = s1->sections[i];
            if (!sec || sec == text_section || sec == cand[0] ||
                sec == cand[1] || sec == bss_section || sec == common_section)
              continue;
            /* .eh_frame 是 tcc 自生成元数据：TRV1 无展开器，历来丢弃（无害）；
               其余用户 ALLOC 节（如 __attribute__((section))）诚实报错 */
            if ((sec->sh_flags & SHF_ALLOC) && sec->sh_type != SHT_NOBITS &&
                sec->data_offset > 0 && strncmp(sec->name, ".eh_", 4) != 0) {
                fprintf(stderr, "TriRV: unsupported alloc section '%s'\n", sec->name);
                exit(1);
            }
        }
    }

    out = tcc_malloc(n_inst * 4);
    /* _start 槽 0-4 */
    out[0] = TRI_ENC_I(TRI_OP_LOAD, 0, 0, 2, 10);            /* LW a0,0(zero)  argc */
    out[1] = TRI_ENC_I(TRI_OP_LOAD, 8, 0, 2, 11);            /* LW a1,8(zero)  argv（40-trit：字=8 tryte，VM 把 argv 指针写在零页地址 8） */
    out[2] = TRI_ENC_U(TRI_OP_JAL, main_addr / 4 + TRI_START_SLOTS - 2, 1); /* JAL ra,main：前置后 main 在槽 TRI_START_SLOTS */
    out[3] = TRI_ENC_I(TRI_OP_OPIMM, 93, 0, 0, 17);          /* ADDI a7,zero,93  exit */
    out[4] = TRI_ENC_I(TRI_OP_SYSTEM, 0, 0, 0, 0);           /* ECALL */
    /* __tri_syscall 槽 5-13（TRI_SYSCALL_SLOT 起；见文件头注释的约定） */
    out[5]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 10, 0, 17);         /* ADDI a7,a0,0   n→号 */
    out[6]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 11, 0, 10);         /* ADDI a0,a1,0   参数下移 */
    out[7]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 12, 0, 11);         /* ADDI a1,a2,0 */
    out[8]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 13, 0, 12);         /* ADDI a2,a3,0 */
    out[9]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 14, 0, 13);         /* ADDI a3,a4,0 */
    out[10] = TRI_ENC_I(TRI_OP_OPIMM, 0, 15, 0, 14);         /* ADDI a4,a5,0 */
    out[11] = TRI_ENC_I(TRI_OP_OPIMM, 0, 16, 0, 15);         /* ADDI a5,a6,0 */
    out[12] = TRI_ENC_I(TRI_OP_SYSTEM, 0, 0, 0, 0);          /* ECALL */
    out[13] = TRI_ENC_I(TRI_OP_JALR, 0, 1, 0, 0);            /* JALR zero,ra,0 */
    if (tri_text_n < text_bytes / 4) {
        fprintf(stderr, "TriRV: text side buffer short\n");
        exit(1);
    }
    for (i = 0; i < text_bytes / 4; i++)
      out[TRI_START_SLOTS + i] = tri_text_words[i];

    /* 补丁回填 */
    for (i = 0; i < NTP; i++) {
        struct tri_patch *p = &TRI_PATCHES[i];
        /* 符号终址含 text 基址 TRI_TEXT_BASE（tri_get_section_base 已赋 sh_addr） */
        addr_t tgt = tri_patch_symbol(s1, p->name, p->elf_idx) + p->addend;
            if (p->kind == TRI_R_JAL_SLOT) {
            /* 补丁槽自身随前置块前移（site 在 text 内 text_off 处） */
            int site_slot = (p->text_off + TRI_TEXT_BASE) / 4;
            int delta = (int)(tgt / 4) - site_slot;
            out[p->text_off / 4 + TRI_START_SLOTS] = TRI_ENC_U(TRI_OP_JAL, delta, p->rd);
            continue;
        }
        if (p->kind == TRI_R_LUI_ABS) {
            if (tgt >= (1 << 20)) {
                fprintf(stderr, "TriRV: symbol address %lld beyond VM memory\n", (long long)tgt);
                exit(1);
            }
            {
                long long hi = tgt / 2187, lo = tgt % 2187;
                if (lo > TRI_IMM7_MAX) { lo -= 2187; hi += 1; }
                out[p->text_off / 4 + TRI_START_SLOTS]     = TRI_ENC_U(TRI_OP_LUI, (unsigned)hi, p->rd);
                out[p->text_off / 4 + TRI_START_SLOTS + 1] = TRI_ENC_I(TRI_OP_OPIMM, (int)lo, p->rd, 0, p->rd);
            }
        }
    }

    img->inst = out;
    img->n_inst = n_inst;
    img->nseg = nsegc;
    img->main_addr = main_addr;
    for (i = 0; i < nsegc; i++)
        img->seg[i] = segs[i];
        if (getenv("A1_SYM")) {
        Section *symtab = NULL;
        int k, nsym;
        for (i = 0; i < s1->nb_sections; i++) {
            Section *sec = s1->sections[i];
            if (sec && sec->sh_type == SHT_SYMTAB) { symtab = sec; break; }
        }
        if (symtab && symtab->link >= 0) {
            Section *strtab = symtab->link;   /* link 字段是 strtab 指针 */
            nsym = symtab->data_offset / sizeof(ElfSym);
            for (k = 1; k < nsym; k++) {
                ElfSym *esym = (ElfSym *)symtab->data + k;
                const char *nm = strtab ? (const char *)strtab->data + esym->st_name : "?";
                if (esym->st_shndx && esym->st_value)
                    fprintf(stderr, "[A1SYM] %s = %lld\n", nm,
                            (long long)tri_sym_final(s1, k, 0));
            }
        }
    }
return 0;
}

/* ---- writer 1：TRV1（VM 直载格式；与 0.1.44 输出逐字节一致） ---- */
static int tri_write_trv(TCCState *s1, const char *filename, TriObjImage *img)
{
    FILE *f;
    int i;
    f = fopen(filename, "wb");
    if (!f) {
        fprintf(stderr, "TriRV: cannot write %s\n", filename);
        return -1;
    }
    fwrite("TRV1", 1, 4, f);
    tri_write_le32(f, 1);
    tri_write_le32(f, img->n_inst);
    tri_write_le32(f, img->nseg);
    for (i = 0; i < img->n_inst; i++)
        tri_write_le32(f, img->inst[i]);
    for (i = 0; i < img->nseg; i++) {
        Section *sec = img->seg[i];
        tri_apply_data_relocs(s1, sec);
        tri_write_le32(f, (uint32_t)sec->sh_addr);
        tri_write_le32(f, (uint32_t)sec->data_offset);
        fwrite(sec->data, 1, sec->data_offset, f);
    }
    fclose(f);
    return 0;
}

/* ---- writer 2：ELF64 可重定位对象（ET_REL） ----
 * 说明：TriRV VM 不加载 ELF；此 writer 是 P4 的「第二格式」产物，供
 * 工具链检查/后续 ELF loader 或宿主链接实验。布局/补丁已在镜像阶段
 * 完成，本函数只序列化：.text/.rodata/.data/.symtab/.strtab/.shstrtab。
 * e_machine 暂用 EM_RISCV(243) 占位（TriRV 尚无注册号）。 */
static void tri_write_le16(FILE *f, uint16_t v)
{
    fputc(v & 0xff, f);
    fputc((v >> 8) & 0xff, f);
}

static long tri_pad8(FILE *f, long pos)
{
    while (pos & 7) {
        fputc(0, f);
        pos++;
    }
    return pos;
}

static int tri_write_elf(TCCState *s1, const char *filename, TriObjImage *img)
{
    Section *ro = NULL, *da = NULL;
    FILE *f;
    long off_text, off_ro, off_data, off_sym, off_str, off_shstr, off_shoff;
    int text_bytes = img->n_inst * 4;
    int ro_size = 0, data_size = 0;
    int i;
    const char shstr[] = "\0.text\0.rodata\0.data\0.symtab\0.strtab\0.shstrtab\0";
    const char strtab[] = "\0main\0";
    int shstr_size = (int)sizeof(shstr) - 1;
    int strtab_size = (int)sizeof(strtab) - 1;
    enum { NSEG = 7 };

    for (i = 0; i < img->nseg; i++) {
        if (!strcmp(img->seg[i]->name, ".rodata"))
            ro = img->seg[i];
        else if (!strcmp(img->seg[i]->name, ".data"))
            da = img->seg[i];
    }
    if (ro) {
        tri_apply_data_relocs(s1, ro);
        ro_size = ro->data_offset;
    }
    if (da) {
        tri_apply_data_relocs(s1, da);
        data_size = da->data_offset;
    }

    off_text = 64;
    off_ro = (off_text + text_bytes + 7) & ~7L;
    off_data = (off_ro + ro_size + 7) & ~7L;
    off_sym = (off_data + data_size + 7) & ~7L;
    off_str = off_sym + 2 * 24;
    off_shstr = off_str + strtab_size;
    off_shoff = (off_shstr + shstr_size + 7) & ~7L;

    f = fopen(filename, "wb");
    if (!f) {
        fprintf(stderr, "TriRV: cannot write %s\n", filename);
        return -1;
    }

    /* Ehdr */
    fwrite("\177ELF\2\1\1", 1, 7, f);
    for (i = 0; i < 9; i++) fputc(0, f);
    tri_write_le16(f, 1);            /* e_type = ET_REL */
    tri_write_le16(f, 243);          /* e_machine = EM_RISCV 占位 */
    tri_write_le32(f, 1);            /* e_version */
    tri_write_le64(f, 0);            /* e_entry */
    tri_write_le64(f, 0);            /* e_phoff */
    tri_write_le64(f, (uint64_t)off_shoff);
    tri_write_le32(f, 0);            /* e_flags */
    tri_write_le16(f, 64);           /* e_ehsize */
    tri_write_le16(f, 0);            /* e_phentsize */
    tri_write_le16(f, 0);            /* e_phnum */
    tri_write_le16(f, 64);           /* e_shentsize */
    tri_write_le16(f, (uint16_t)NSEG);
    tri_write_le16(f, 6);            /* e_shstrndx */

    /* .text */
    for (i = 0; i < img->n_inst; i++)
        tri_write_le32(f, img->inst[i]);
    tri_pad8(f, ftell(f));
    /* .rodata */
    if (ro_size) fwrite(ro->data, 1, ro_size, f);
    tri_pad8(f, ftell(f));
    /* .data */
    if (data_size) fwrite(da->data, 1, data_size, f);
    tri_pad8(f, ftell(f));
    /* .symtab: null + main */
    {
        unsigned char z[24] = {0};
        fwrite(z, 1, 24, f);
        tri_write_le32(f, 1);                     /* st_name = "main" */
        fputc(0x12, f);                           /* GLOBAL|FUNC */
        fputc(0, f);
        tri_write_le16(f, 1);                     /* st_shndx = .text */
        tri_write_le64(f, (uint64_t)img->main_addr);
        tri_write_le64(f, 0);
    }
    /* .strtab / .shstrtab */
    fwrite(strtab, 1, strtab_size, f);
    fwrite(shstr, 1, shstr_size, f);
    tri_pad8(f, ftell(f));

    /* 7 个 section header */
    {
        struct { int name, type; uint64_t flags, addr, off, size;
                 uint32_t link, info, align, ent; } sh[NSEG];
        memset(sh, 0, sizeof sh);
        sh[1].name = 1;  sh[1].type = 1; sh[1].flags = 0x6;
        sh[1].addr = TRI_TEXT_BASE; sh[1].off = off_text;
        sh[1].size = text_bytes; sh[1].align = 1;
        sh[2].name = 7;  sh[2].type = 1; sh[2].flags = 0x2;
        sh[2].addr = ro ? ro->sh_addr : 0; sh[2].off = off_ro;
        sh[2].size = ro_size; sh[2].align = 1;
        sh[3].name = 15; sh[3].type = 1; sh[3].flags = 0x3;
        sh[3].addr = da ? da->sh_addr : 0; sh[3].off = off_data;
        sh[3].size = data_size; sh[3].align = 1;
        sh[4].name = 21; sh[4].type = 2; sh[4].off = off_sym;
        sh[4].size = 48; sh[4].link = 5; sh[4].info = 1;
        sh[4].align = 8; sh[4].ent = 24;
        sh[5].name = 29; sh[5].type = 3; sh[5].off = off_str;
        sh[5].size = strtab_size; sh[5].align = 1;
        sh[6].name = 37; sh[6].type = 3; sh[6].off = off_shstr;
        sh[6].size = shstr_size; sh[6].align = 1;
        for (i = 0; i < NSEG; i++) {
            tri_write_le32(f, (uint32_t)sh[i].name);
            tri_write_le32(f, (uint32_t)sh[i].type);
            tri_write_le64(f, sh[i].flags);
            tri_write_le64(f, sh[i].addr);
            tri_write_le64(f, sh[i].off);
            tri_write_le64(f, sh[i].size);
            tri_write_le32(f, sh[i].link);
            tri_write_le32(f, sh[i].info);
            tri_write_le64(f, sh[i].align);
            tri_write_le64(f, sh[i].ent);
        }
    }
    fclose(f);
    return 0;
}

/* ---- writer 分派：.o/.elf → ELF，其余 → TRV1（默认不变） ---- */
static int tri_write_object(TCCState *s1, const char *filename);

ST_FUNC int tri_output_file(TCCState *s1, const char *filename)
{
    TriObjImage img;
    const char *dot = strrchr(filename, '.');
    int rc;
    /* .trvo = P2 可重定位目标（不带 _start/入口，允许无 main、UNDEF）；
     * .o 继续走既有 ELF ET_REL 检查产物，保持 writer 契约。 */
    if (dot && !strcmp(dot, ".trvo"))
        return tri_write_object(s1, filename);
    if (dot && !strcmp(dot, ".o"))
        return tri_write_elf_object(s1, filename);
    memset(&img, 0, sizeof img);
    if (tri_build_image(s1, &img) != 0)
        return -1;
    if (dot && !strcmp(dot, ".elf"))
        rc = tri_write_elf(s1, filename, &img);
    else
        rc = tri_write_trv(s1, filename, &img);
    tcc_free(img.inst);
    return rc;
}

/* ---- ELF 时代接口桩（spike 不产生重定位；链接期不需要 GOT/PLT） ---- */
ST_FUNC void greloc(Section *sec, Sym *sym, unsigned long offset, int type)
{
    (void)sec; (void)sym; (void)offset; (void)type;
    fprintf(stderr, "TriRV: no ELF relocations (greloc)\n");
    exit(1);
}
ST_FUNC int code_reloc(int reloc_type) { return 1; }
ST_FUNC int gotplt_entry_type(int reloc_type) { return NO_GOTPLT_ENTRY; }
ST_FUNC unsigned create_plt_entry(TCCState *s1, unsigned got_offset, struct sym_attr *attr)
{
    (void)s1; (void)got_offset; (void)attr;
    fprintf(stderr, "TriRV: no PLT\n");
    exit(1);
}
ST_FUNC void relocate_plt(TCCState *s1) { (void)s1; }
ST_FUNC void relocate(TCCState *s1, ElfW_Rel *rel, int type, unsigned char *ptr,
                      addr_t addr, addr_t val)
{
    (void)s1; (void)rel; (void)type; (void)ptr; (void)addr; (void)val;
    fprintf(stderr, "TriRV: no ELF relocations\n");
    exit(1);
}


/* =====================================================================
 * P2：TRVOBJ 可重定位目标 + 多 TU 链接（2026-12-03）
 *
 * 目标文件只序列化“未应用补丁”的 TU：
 *   text words（不含 _start/__tri_syscall 前置块）
 *   rodata/data 原始字节 + .rela 记录
 *   symtab（含 local/global/UNDEF 名字与 section 相对偏移）
 *   TRI_PATCHES（JAL/LUI 的符号+加数+rd）
 * 链接时统一布局、解析符号、回填补丁，再写 TRV1。
 * ===================================================================== */
#define TRI_OBJ_MAGIC "TRVOBJ1\n"
#define TRI_OBJ_END   0x54525645u   /* "TRVE" */

typedef struct {
    int idx;            /* symtab 下标；动态 UNDEF 为 -1 */
    int bind;           /* 0 local, 1 global, 2 weak */
    int sec;            /* 0 undef, 1 text, 2 rodata, 3 data, 4 bss, 5 common */
    uint32_t value;
    uint32_t size;
    const char *name;
} TriObjSym;

typedef struct {
    TCCState *s1;
    TriObjSym *sym;
    int nsym, cap;
    int *map;           /* symtab 下标 -> 对象符号 id（1 基） */
    int nmap;
} TriObjCtx;

/* TRVOBJ 用 5 个 base-243 数字编码 u32（20 trit），所有文件字节
 * 0..242；guest 1-tryte char 与文本 fgetc 可无损直读，不依赖
 * write8/read8 的二进制双 tryte 通道。 */
static void tri_obj_wr32(FILE *f, uint32_t v)
{
    int i;
    for (i = 0; i < 6; i++) {          /* 6 tryte = 30 trit，完整容纳 u32/addend */
        fputc((int)(v % 243), f);
        v /= 243;
    }
}

static int tri_obj_secid(TCCState *s1, int shndx)
{
    Section *sec;
    if (shndx == SHN_UNDEF) return 0;
    if (shndx == SHN_COMMON) return 5;
    if (shndx < 0 || shndx >= s1->nb_sections) return 0;
    sec = s1->sections[shndx];
    if (!sec) return 0;
    if (sec == text_section) return 1;
    if (sec == rodata_section) return 2;
    if (sec == data_section) return 3;
    if (sec == bss_section) return 4;
    if (sec == common_section) return 5;
    return 0;
}

static int tri_obj_add(TriObjCtx *c, int idx, int bind, int sec,
                       uint32_t value, uint32_t size, const char *name)
{
    int id;
    if (c->nsym + 1 >= c->cap) {
        c->cap = c->cap ? c->cap * 2 : 64;
        c->sym = tcc_realloc(c->sym, c->cap * sizeof(*c->sym));
    }
    id = ++c->nsym;
    c->sym[id - 1].idx = idx;
    c->sym[id - 1].bind = bind;
    c->sym[id - 1].sec = sec;
    c->sym[id - 1].value = value;
    c->sym[id - 1].size = size;
    c->sym[id - 1].name = name;
    if (idx > 0 && idx < c->nmap) c->map[idx] = id;
    return id;
}

static int tri_obj_find_name(TCCState *s1, const char *name)
{
    int i, n = s1->symtab->data_offset / sizeof(ElfW(Sym));
    ElfW(Sym) *syms = (ElfW(Sym) *)s1->symtab->data;
    const char *str = (const char *)s1->symtab->link->data;
    int fallback = 0;
    for (i = 1; i < n; i++) {
        if (!syms[i].st_name || strcmp(str + syms[i].st_name, name))
            continue;
        if (syms[i].st_shndx != SHN_UNDEF && syms[i].st_shndx != SHN_COMMON)
            return i;
        if (!fallback) fallback = i;
    }
    return fallback;
}

/* 补丁/重定位符号 -> 对象符号 id。idx 快照优先，未定义时按名回退；
 * 都落空则登记 UNDEF（最终链接期诚实报错）。 */
static int tri_obj_sym_for(TriObjCtx *c, int idx, const char *name)
{
    TCCState *s1 = c->s1;
    ElfW(Sym) *syms = (ElfW(Sym) *)s1->symtab->data;
    const char *str = (const char *)s1->symtab->link->data;
    int n = s1->symtab->data_offset / sizeof(ElfW(Sym));
    if (idx > 0 && idx < n && c->map[idx] > 0)
        return c->map[idx];
    /* 同名 UNDEF 可能因声明/定义条目不同而重复登记；对象内按名复用，
     * 保证预扫描后补丁写回不会新增越过符号表计数的 id。 */
    if (name && *name) {
        int k;
        for (k = 0; k < c->nsym; k++)
            if (c->sym[k].sec == 0 && !strcmp(c->sym[k].name, name))
                return k + 1;
    }
    if (name && *name) {
        int fi = tri_obj_find_name(s1, name);
        if (fi > 0 && c->map[fi] > 0)
            return c->map[fi];
        if (fi > 0) {
            ElfW(Sym) *es = &syms[fi];
            int bind = ELFW(ST_BIND)(es->st_info);
            return tri_obj_add(c, fi, bind == STB_WEAK ? 2 : bind == STB_GLOBAL ? 1 : 0,
                               tri_obj_secid(s1, es->st_shndx), es->st_value,
                               es->st_size, str + es->st_name);
        }
        return tri_obj_add(c, -1, 1, 0, 0, 0, name);
    }
    if (idx > 0 && idx < n) {
        ElfW(Sym) *es = &syms[idx];
        int bind = ELFW(ST_BIND)(es->st_info);
        return tri_obj_add(c, idx, bind == STB_WEAK ? 2 : bind == STB_GLOBAL ? 1 : 0,
                           tri_obj_secid(s1, es->st_shndx), es->st_value,
                           es->st_size, es->st_name ? str + es->st_name : "");
    }
    return 0;
}

static int tri_write_object(TCCState *s1, const char *filename)
{
    FILE *f;
    Section *ro = rodata_section, *da = data_section;
    Section *bs = bss_section, *co = common_section;
    int text_bytes = text_section ? text_section->data_offset : 0;
    int nwords = text_bytes / 4;
    uint32_t rolen = ro ? ro->data_offset : 0;
    uint32_t dalen = da ? da->data_offset : 0;
    uint32_t blen = bs ? bs->data_offset : 0;
    uint32_t clen = co ? co->data_offset : 0;
    uint32_t roa = ro ? (uint32_t)ro->sh_addralign : 1;
    uint32_t daa = da ? (uint32_t)da->sh_addralign : 1;
    uint32_t bsa = bs ? (uint32_t)bs->sh_addralign : 1;
    uint32_t coa = co ? (uint32_t)co->sh_addralign : 1;
    TriObjCtx c;
    int i, nsyms;
    ElfW(Sym) *syms;

    if (text_bytes & 3) {
        fprintf(stderr, "TriRV: object text not 4-aligned\n");
        return -1;
    }
    if ((rolen && !ro->data) || (dalen && !da->data)) {
        fprintf(stderr, "TriRV: object data section without bytes\n");
        return -1;
    }
    memset(&c, 0, sizeof c);
    c.s1 = s1;
    nsyms = s1->symtab->data_offset / sizeof(ElfW(Sym));
    c.nmap = nsyms;
    c.map = tcc_malloc((nsyms ? nsyms : 1) * sizeof(int));
    for (i = 0; i < nsyms; i++) c.map[i] = 0;

    /* 先登记所有非空名字符号：全局定义供跨 TU 解析，local 定义供本 TU
     * 补丁/重定位按 id 引用；UNDEF global 也登记，链接期再解析。 */
    syms = (ElfW(Sym) *)s1->symtab->data;
    for (i = 1; i < nsyms; i++) {
        ElfW(Sym) *es = &syms[i];
        int bind, sec;
        const char *nm;
        if (!es->st_name) continue;
        nm = (const char *)s1->symtab->link->data + es->st_name;
        if (!nm || !*nm) continue;
        bind = ELFW(ST_BIND)(es->st_info);
        sec = tri_obj_secid(s1, es->st_shndx);
        if (sec == 0 && bind == STB_LOCAL) continue;
        if (c.map[i] > 0) continue;
        tri_obj_add(&c, i, bind == STB_WEAK ? 2 : bind == STB_GLOBAL ? 1 : 0,
                    sec, es->st_value, es->st_size, nm);
    }

    /* 补丁/重定位可能引入新的 UNDEF 符号；必须在写 SYMS 计数前
     * 预扫描，否则后续新增 id 会越过已写符号表。 */
    for (i = 0; i < NTP; i++) {
        struct tri_patch *p = &TRI_PATCHES[i];
        if (!tri_obj_sym_for(&c, p->elf_idx, p->name)) {
            fprintf(stderr, "TriRV: object patch has no symbol\n");
            return -1;
        }
    }
    {
        int secid;
        for (secid = 2; secid <= 3; secid++) {
            Section *sec = secid == 2 ? ro : da;
            char relname[64];
            Section *rel;
            int k, nr;
            if (!sec) continue;
            snprintf(relname, sizeof relname, ".rela%s", sec->name);
            rel = tri_find_section(s1, relname);
            if (!rel || !rel->data_offset) continue;
            nr = rel->data_offset / (int)sizeof(ElfW_Rel);
            for (k = 0; k < nr; k++) {
                ElfW_Rel *rp = (ElfW_Rel *)rel->data + k;
                int si = ELFW(R_SYM)(rp->r_info);
                const char *nm = NULL;
                if (si > 0 && si < nsyms && syms[si].st_name)
                    nm = (const char *)s1->symtab->link->data + syms[si].st_name;
                tri_obj_sym_for(&c, si, nm);
            }
        }
    }

    f = fopen(filename, "w");
    if (!f) {
        fprintf(stderr, "TriRV: cannot write %s\n", filename);
        return -1;
    }
    fwrite(TRI_OBJ_MAGIC, 1, 8, f);
    tri_obj_wr32(f, 2);             /* version 2: section align fields */
    tri_obj_wr32(f, (uint32_t)nwords);
    for (i = 0; i < nwords; i++)
        tri_obj_wr32(f, tri_text_words[i]);
    tri_obj_wr32(f, rolen);
    if (rolen) fwrite(ro->data, 1, rolen, f);
    tri_obj_wr32(f, dalen);
    if (dalen) fwrite(da->data, 1, dalen, f);
    tri_obj_wr32(f, blen);
    tri_obj_wr32(f, clen);
    tri_obj_wr32(f, roa);
    tri_obj_wr32(f, daa);
    tri_obj_wr32(f, bsa);
    tri_obj_wr32(f, coa);

    tri_obj_wr32(f, (uint32_t)c.nsym);
    for (i = 0; i < c.nsym; i++) {
        TriObjSym *sy = &c.sym[i];
        uint32_t nl = (uint32_t)strlen(sy->name);
        tri_obj_wr32(f, (uint32_t)sy->bind);
        tri_obj_wr32(f, (uint32_t)sy->sec);
        tri_obj_wr32(f, sy->value);
        tri_obj_wr32(f, sy->size);
        tri_obj_wr32(f, nl);
        if (nl) fwrite(sy->name, 1, nl, f);
    }

    tri_obj_wr32(f, (uint32_t)NTP);
    for (i = 0; i < NTP; i++) {
        struct tri_patch *p = &TRI_PATCHES[i];
        int sid = tri_obj_sym_for(&c, p->elf_idx, p->name);
        if (!sid) {
            fprintf(stderr, "TriRV: object patch has no symbol\n");
            fclose(f); return -1;
        }
        tri_obj_wr32(f, (uint32_t)p->text_off);
        tri_obj_wr32(f, (uint32_t)p->kind);
        tri_obj_wr32(f, (uint32_t)sid);
        tri_obj_wr32(f, (uint32_t)p->addend);
        tri_obj_wr32(f, (uint32_t)p->rd);
    }

    /* .rela.rodata / .rela.data：只序列化 R_DATA_PTR/R_DATA_32 及同类记录；
     * 链接器按目标 section 布局回填。 */
    {
        int nrel = 0, secid;
        for (secid = 2; secid <= 3; secid++) {
            Section *sec = secid == 2 ? ro : da;
            char relname[64];
            Section *rel;
            int k, nr;
            if (!sec) continue;
            snprintf(relname, sizeof relname, ".rela%s", sec->name);
            rel = tri_find_section(s1, relname);
            if (!rel || !rel->data_offset) continue;
            nrel += rel->data_offset / (int)sizeof(ElfW_Rel);
        }
        tri_obj_wr32(f, (uint32_t)nrel);
        for (secid = 2; secid <= 3; secid++) {
            Section *sec = secid == 2 ? ro : da;
            char relname[64];
            Section *rel;
            int k, nr;
            if (!sec) continue;
            snprintf(relname, sizeof relname, ".rela%s", sec->name);
            rel = tri_find_section(s1, relname);
            if (!rel || !rel->data_offset) continue;
            nr = rel->data_offset / (int)sizeof(ElfW_Rel);
            for (k = 0; k < nr; k++) {
                ElfW_Rel *rp = (ElfW_Rel *)rel->data + k;
                int si = ELFW(R_SYM)(rp->r_info);
                int ty = ELFW(R_TYPE)(rp->r_info);
                const char *nm = NULL;
                int sid;
                ElfW(Sym) *es;
                if (si > 0 && si < nsyms) {
                    es = &syms[si];
                    if (es->st_name)
                        nm = (const char *)s1->symtab->link->data + es->st_name;
                }
                sid = tri_obj_sym_for(&c, si, nm);
                tri_obj_wr32(f, (uint32_t)secid);
                tri_obj_wr32(f, (uint32_t)rp->r_offset);
                tri_obj_wr32(f, (uint32_t)sid);
                tri_obj_wr32(f, (uint32_t)rp->r_addend);
                tri_obj_wr32(f, (uint32_t)ty);
            }
        }
    }
    tri_obj_wr32(f, TRI_OBJ_END);
    fclose(f);
    tcc_free(c.map);
    tcc_free(c.sym);
    return 0;
}


/* ---- R6：ELF64 ET_REL 可重定位对象（TriRV 专用 reloc 编码） ---- */
enum {
    TRV_ELF_SEC_NULL = 0, TRV_ELF_SEC_TEXT, TRV_ELF_SEC_RELTEXT,
    TRV_ELF_SEC_RO, TRV_ELF_SEC_RELRO, TRV_ELF_SEC_DATA,
    TRV_ELF_SEC_RELDATA, TRV_ELF_SEC_BSS, TRV_ELF_SEC_SYM,
    TRV_ELF_SEC_STR, TRV_ELF_SEC_SHSTR, TRV_ELF_SEC_COUNT
};
#define TRV_ELF_R_TEXT 0x100u
#define TRV_ELF_R_LUI(rd)  (TRV_ELF_R_TEXT | (1u << 5) | ((rd) & 31u))
#define TRV_ELF_R_JAL(rd)  (TRV_ELF_R_TEXT | (2u << 5) | ((rd) & 31u))
#define TRV_ELF_R_DATA_PTR 3u
#define TRV_ELF_R_DATA_32  4u

static int tri_collect_obj(TCCState *s1, TriObjCtx *c, ElfW(Sym) **psyms, int *pnsyms)
{
    Section *ro = rodata_section, *da = data_section;
    int i, nsyms;
    ElfW(Sym) *syms;
    memset(c, 0, sizeof *c);
    c->s1 = s1;
    nsyms = s1->symtab->data_offset / sizeof(ElfW(Sym));
    c->nmap = nsyms;
    c->map = tcc_malloc((nsyms ? nsyms : 1) * sizeof(int));
    for (i = 0; i < nsyms; i++) c->map[i] = 0;
    syms = (ElfW(Sym) *)s1->symtab->data;
    for (i = 1; i < nsyms; i++) {
        ElfW(Sym) *es = &syms[i];
        int bind, sec;
        const char *nm;
        if (!es->st_name) continue;
        nm = (const char *)s1->symtab->link->data + es->st_name;
        if (!nm || !*nm) continue;
        bind = ELFW(ST_BIND)(es->st_info);
        sec = tri_obj_secid(s1, es->st_shndx);
        if (sec == 0 && bind == STB_LOCAL) continue;
        if (c->map[i] > 0) continue;
        tri_obj_add(c, i, bind == STB_WEAK ? 2 : bind == STB_GLOBAL ? 1 : 0,
                    sec, es->st_value, es->st_size, nm);
    }
    for (i = 0; i < NTP; i++) {
        struct tri_patch *p = &TRI_PATCHES[i];
        if (!tri_obj_sym_for(c, p->elf_idx, p->name)) return -1;
    }
    {
        int secid;
        for (secid = 2; secid <= 3; secid++) {
            Section *sec = secid == 2 ? ro : da;
            char relname[64]; Section *rel; int k, nr;
            if (!sec) continue;
            snprintf(relname, sizeof relname, ".rela%s", sec->name);
            rel = tri_find_section(s1, relname);
            if (!rel || !rel->data_offset) continue;
            nr = rel->data_offset / (int)sizeof(ElfW_Rel);
            for (k = 0; k < nr; k++) {
                ElfW_Rel *rp = (ElfW_Rel *)rel->data + k;
                int si = ELFW(R_SYM)(rp->r_info);
                const char *nm = NULL;
                if (si > 0 && si < nsyms && syms[si].st_name)
                    nm = (const char *)s1->symtab->link->data + syms[si].st_name;
                tri_obj_sym_for(c, si, nm);
            }
        }
    }
    *psyms = syms; *pnsyms = nsyms;
    return 0;
}

static void tri_elf_pad(FILE *f, uint64_t target)
{
    while ((uint64_t)ftell(f) < target) fputc(0, f);
}

static int tri_write_elf_object(TCCState *s1, const char *filename)
{
    TriObjCtx c;
    ElfW(Sym) *syms; int nsyms;
    Section *ro = rodata_section, *da = data_section, *bs = bss_section;
    uint32_t rolen = ro ? ro->data_offset : 0;
    uint32_t dalen = da ? da->data_offset : 0;
    uint32_t blen = bs ? bs->data_offset : 0;
    int text_bytes = tri_text_n * 4;
    int i, first_global = 1;
    uint64_t off_text, off_reltext, off_ro, off_relro, off_data, off_reldata;
    uint64_t off_sym, off_str, off_shstr, off_shoff;
    int nreltext = NTP, nrelro = 0, nreldata = 0;
    char *strtab; uint64_t strsz = 1; int *noff;
    const char shstr[] = "\0.text\0.rela.text\0.rodata\0.rela.rodata\0.data\0.rela.data\0.bss\0.symtab\0.strtab\0.shstrtab\0";
    FILE *f;
    if (tri_collect_obj(s1, &c, &syms, &nsyms)) return -1;
    if (ro) {
        Section *rel = tri_find_section(s1, ".rela.rodata");
        if (rel) nrelro = rel->data_offset / (int)sizeof(ElfW_Rel);
    }
    if (da) {
        Section *rel = tri_find_section(s1, ".rela.data");
        if (rel) nreldata = rel->data_offset / (int)sizeof(ElfW_Rel);
    }
    noff = tcc_malloc((c.nsym ? c.nsym : 1) * sizeof(int));
    for (i = 0; i < c.nsym; i++) strsz += strlen(c.sym[i].name) + 1;
    strtab = tcc_malloc(strsz);
    strtab[0] = 0;
    {
        uint64_t o = 1;
        for (i = 0; i < c.nsym; i++) {
            int n = (int)strlen(c.sym[i].name);
            noff[i] = (int)o;
            memcpy(strtab + o, c.sym[i].name, n + 1);
            o += n + 1;
            if (c.sym[i].bind != 0 && first_global == 1)
                first_global = i + 1;
        }
    }
    if (first_global == 1) first_global = c.nsym + 1;
    off_text = 64;
    off_reltext = (off_text + text_bytes + 7) & ~7ULL;
    off_ro = (off_reltext + (uint64_t)nreltext * 24 + 7) & ~7ULL;
    off_relro = (off_ro + rolen + 7) & ~7ULL;
    off_data = (off_relro + (uint64_t)nrelro * 24 + 7) & ~7ULL;
    off_reldata = (off_data + dalen + 7) & ~7ULL;
    off_sym = (off_reldata + (uint64_t)nreldata * 24 + 7) & ~7ULL;
    off_str = off_sym + (uint64_t)(c.nsym + 1) * 24;
    off_shstr = off_str + strsz;
    off_shoff = (off_shstr + sizeof(shstr) + 7) & ~7ULL;
    f = fopen(filename, "wb");
    if (!f) { fprintf(stderr, "TriRV: cannot write %s\n", filename); return -1; }
    fwrite("\177ELF\2\1\1", 1, 7, f);
    for (i = 0; i < 9; i++) fputc(0, f);
    tri_write_le16(f, 1); tri_write_le16(f, 243); tri_write_le32(f, 1);
    tri_write_le64(f, 0); tri_write_le64(f, 0); tri_write_le64(f, off_shoff);
    tri_write_le32(f, 0); tri_write_le16(f, 64); tri_write_le16(f, 0);
    tri_write_le16(f, 0); tri_write_le16(f, 64);
    tri_write_le16(f, TRV_ELF_SEC_COUNT); tri_write_le16(f, TRV_ELF_SEC_SHSTR);
    for (i = 0; i < tri_text_n; i++) tri_write_le32(f, tri_text_words[i]);
    tri_elf_pad(f, off_reltext);
    for (i = 0; i < NTP; i++) {
        struct tri_patch *p = &TRI_PATCHES[i];
        int sid = tri_obj_sym_for(&c, p->elf_idx, p->name);
        uint32_t ty = p->kind == TRI_R_JAL_SLOT ? TRV_ELF_R_JAL(p->rd)
                                              : TRV_ELF_R_LUI(p->rd);
        tri_write_le64(f, (uint64_t)p->text_off);
        tri_write_le64(f, ((uint64_t)sid << 32) | ty);
        tri_write_le64(f, (uint64_t)(int64_t)p->addend);
    }
    tri_elf_pad(f, off_ro);
    if (rolen) fwrite(ro->data, 1, rolen, f);
    tri_elf_pad(f, off_relro);
    if (ro) {
        Section *rel = tri_find_section(s1, ".rela.rodata");
        int nr = rel ? rel->data_offset / (int)sizeof(ElfW_Rel) : 0;
        for (i = 0; i < nr; i++) {
            ElfW_Rel *rp = (ElfW_Rel *)rel->data + i;
            int si = ELFW(R_SYM)(rp->r_info); int ty = ELFW(R_TYPE)(rp->r_info);
            int sid = tri_obj_sym_for(&c, si, si > 0 && si < nsyms && syms[si].st_name
                                      ? (const char *)s1->symtab->link->data + syms[si].st_name : NULL);
            uint32_t et = ty == R_DATA_PTR ? TRV_ELF_R_DATA_PTR
                                           : ty == R_DATA_32 ? TRV_ELF_R_DATA_32 : (uint32_t)ty;
            tri_write_le64(f, (uint64_t)rp->r_offset);
            tri_write_le64(f, ((uint64_t)sid << 32) | et);
            tri_write_le64(f, (uint64_t)(int64_t)rp->r_addend);
        }
    }
    tri_elf_pad(f, off_data);
    if (dalen) fwrite(da->data, 1, dalen, f);
    tri_elf_pad(f, off_reldata);
    if (da) {
        Section *rel = tri_find_section(s1, ".rela.data");
        int nr = rel ? rel->data_offset / (int)sizeof(ElfW_Rel) : 0;
        for (i = 0; i < nr; i++) {
            ElfW_Rel *rp = (ElfW_Rel *)rel->data + i;
            int si = ELFW(R_SYM)(rp->r_info); int ty = ELFW(R_TYPE)(rp->r_info);
            int sid = tri_obj_sym_for(&c, si, si > 0 && si < nsyms && syms[si].st_name
                                      ? (const char *)s1->symtab->link->data + syms[si].st_name : NULL);
            uint32_t et = ty == R_DATA_PTR ? TRV_ELF_R_DATA_PTR
                                           : ty == R_DATA_32 ? TRV_ELF_R_DATA_32 : (uint32_t)ty;
            tri_write_le64(f, (uint64_t)rp->r_offset);
            tri_write_le64(f, ((uint64_t)sid << 32) | et);
            tri_write_le64(f, (uint64_t)(int64_t)rp->r_addend);
        }
    }
    tri_elf_pad(f, off_sym);
    for (i = 0; i < 24; i++) fputc(0, f);
    for (i = 0; i < c.nsym; i++) {
        TriObjSym *sy = &c.sym[i];
        int shndx = sy->sec == 1 ? TRV_ELF_SEC_TEXT : sy->sec == 2 ? TRV_ELF_SEC_RO
                  : sy->sec == 3 ? TRV_ELF_SEC_DATA : sy->sec == 4 ? TRV_ELF_SEC_BSS
                  : sy->sec == 5 ? SHN_COMMON : SHN_UNDEF;
        tri_write_le32(f, (uint32_t)noff[i]);
        fputc((int)((sy->bind << 4) | (sy->sec == 1 ? STT_FUNC : STT_OBJECT)), f);
        fputc(0, f);
        tri_write_le16(f, (uint16_t)shndx);
        tri_write_le64(f, sy->value); tri_write_le64(f, sy->size);
    }
    tri_elf_pad(f, off_str);
    fwrite(strtab, 1, strsz, f);
    tri_elf_pad(f, off_shstr);
    fwrite(shstr, 1, sizeof(shstr), f);
    tri_elf_pad(f, off_shoff);
    {
        struct { int name, type; uint64_t flags, addr, off, size; uint32_t link, info; uint64_t align, ent; } sh[TRV_ELF_SEC_COUNT];
        memset(sh, 0, sizeof sh);
        sh[TRV_ELF_SEC_TEXT].name = 1; sh[TRV_ELF_SEC_TEXT].type = 1;
        sh[TRV_ELF_SEC_TEXT].flags = 0x6; sh[TRV_ELF_SEC_TEXT].off = off_text;
        sh[TRV_ELF_SEC_TEXT].size = text_bytes; sh[TRV_ELF_SEC_TEXT].align = 4;
        sh[TRV_ELF_SEC_RELTEXT].name = 7; sh[TRV_ELF_SEC_RELTEXT].type = 4;
        sh[TRV_ELF_SEC_RELTEXT].flags = 0; sh[TRV_ELF_SEC_RELTEXT].off = off_reltext;
        sh[TRV_ELF_SEC_RELTEXT].size = (uint64_t)nreltext * 24;
        sh[TRV_ELF_SEC_RELTEXT].link = TRV_ELF_SEC_SYM; sh[TRV_ELF_SEC_RELTEXT].info = TRV_ELF_SEC_TEXT;
        sh[TRV_ELF_SEC_RELTEXT].align = 8; sh[TRV_ELF_SEC_RELTEXT].ent = 24;
        sh[TRV_ELF_SEC_RO].name = 18; sh[TRV_ELF_SEC_RO].type = 1; sh[TRV_ELF_SEC_RO].flags = 2;
        sh[TRV_ELF_SEC_RO].off = off_ro; sh[TRV_ELF_SEC_RO].size = rolen;
        sh[TRV_ELF_SEC_RO].align = ro ? ro->sh_addralign : 1;
        sh[TRV_ELF_SEC_RELRO].name = 26; sh[TRV_ELF_SEC_RELRO].type = 4;
        sh[TRV_ELF_SEC_RELRO].off = off_relro; sh[TRV_ELF_SEC_RELRO].size = (uint64_t)nrelro * 24;
        sh[TRV_ELF_SEC_RELRO].link = TRV_ELF_SEC_SYM; sh[TRV_ELF_SEC_RELRO].info = TRV_ELF_SEC_RO;
        sh[TRV_ELF_SEC_RELRO].align = 8; sh[TRV_ELF_SEC_RELRO].ent = 24;
        sh[TRV_ELF_SEC_DATA].name = 39; sh[TRV_ELF_SEC_DATA].type = 1; sh[TRV_ELF_SEC_DATA].flags = 3;
        sh[TRV_ELF_SEC_DATA].off = off_data; sh[TRV_ELF_SEC_DATA].size = dalen;
        sh[TRV_ELF_SEC_DATA].align = da ? da->sh_addralign : 1;
        sh[TRV_ELF_SEC_RELDATA].name = 45; sh[TRV_ELF_SEC_RELDATA].type = 4;
        sh[TRV_ELF_SEC_RELDATA].off = off_reldata; sh[TRV_ELF_SEC_RELDATA].size = (uint64_t)nreldata * 24;
        sh[TRV_ELF_SEC_RELDATA].link = TRV_ELF_SEC_SYM; sh[TRV_ELF_SEC_RELDATA].info = TRV_ELF_SEC_DATA;
        sh[TRV_ELF_SEC_RELDATA].align = 8; sh[TRV_ELF_SEC_RELDATA].ent = 24;
        sh[TRV_ELF_SEC_BSS].name = 56; sh[TRV_ELF_SEC_BSS].type = 8; sh[TRV_ELF_SEC_BSS].flags = 3;
        sh[TRV_ELF_SEC_BSS].size = blen; sh[TRV_ELF_SEC_BSS].align = bs ? bs->sh_addralign : 1;
        sh[TRV_ELF_SEC_SYM].name = 61; sh[TRV_ELF_SEC_SYM].type = 2; sh[TRV_ELF_SEC_SYM].off = off_sym;
        sh[TRV_ELF_SEC_SYM].size = (uint64_t)(c.nsym + 1) * 24;
        sh[TRV_ELF_SEC_SYM].link = TRV_ELF_SEC_STR; sh[TRV_ELF_SEC_SYM].info = first_global;
        sh[TRV_ELF_SEC_SYM].align = 8; sh[TRV_ELF_SEC_SYM].ent = 24;
        sh[TRV_ELF_SEC_STR].name = 69; sh[TRV_ELF_SEC_STR].type = 3; sh[TRV_ELF_SEC_STR].off = off_str;
        sh[TRV_ELF_SEC_STR].size = strsz; sh[TRV_ELF_SEC_STR].align = 1;
        sh[TRV_ELF_SEC_SHSTR].name = 77; sh[TRV_ELF_SEC_SHSTR].type = 3; sh[TRV_ELF_SEC_SHSTR].off = off_shstr;
        sh[TRV_ELF_SEC_SHSTR].size = sizeof(shstr); sh[TRV_ELF_SEC_SHSTR].align = 1;
        for (i = 0; i < TRV_ELF_SEC_COUNT; i++) {
            tri_write_le32(f, (uint32_t)sh[i].name); tri_write_le32(f, (uint32_t)sh[i].type);
            tri_write_le64(f, sh[i].flags); tri_write_le64(f, sh[i].addr);
            tri_write_le64(f, sh[i].off); tri_write_le64(f, sh[i].size);
            tri_write_le32(f, sh[i].link); tri_write_le32(f, sh[i].info);
            tri_write_le64(f, sh[i].align); tri_write_le64(f, sh[i].ent);
        }
    }
    fclose(f);
    tcc_free(c.map); tcc_free(c.sym); tcc_free(noff); tcc_free(strtab);
    return 0;
}

/* ---------------- TRVOBJ 读取 / 链接 ---------------- */
typedef struct {
    uint32_t bind, sec, value, size;
    char *name;
} LdSym;

typedef struct {
    uint32_t text_off, kind, symid, rd;
    int32_t addend;
} LdPatch;

typedef struct {
    uint32_t sec, off, symid, type;
    int32_t addend;
} LdRel;

typedef struct {
    uint32_t *text;
    uint32_t nwords;
    unsigned char *ro, *data;
    uint32_t rolen, datalen, bsslen, commonlen;
    uint32_t roalign, dataalign, bssalign, commonalign; /* TRVOBJ v2 */
    LdSym *syms;
    uint32_t nsyms;
    LdPatch *patches;
    uint32_t npatches;
    LdRel *rels;
    uint32_t nrels;
    uint32_t text_base;         /* 绝对 tryte 地址（含 56 字节前置块） */
    uint32_t ro_base, data_base, bss_base, common_base;
} LdObj;

typedef struct {
    const char *name;
    uint32_t addr, size;
    int bind;                   /* 0 local, 1 global, 2 weak */
    int sec;
    LdObj *obj;
    uint32_t sid;
} LdGlobal;

/* 读一个 octet。guest 的 FILE 二进制流是 [lo,hi] 双 tryte 编码
 * （write8/read8 ABI），必须走 fread8 解码；宿主保持 fgetc。 */
static int ld_u32(FILE *f, uint32_t *v)
{
    uint64_t acc = 0, mul = 1;
    int i;
    for (i = 0; i < 6; i++) {
        int c = fgetc(f);
        if (c < 0) return -1;
        acc += (uint64_t)c * mul;
        mul *= 243;
    }
    *v = (uint32_t)acc;
    return 0;
}

static int ld_bytes(FILE *f, void *buf, uint32_t n)
{
    unsigned char *p = buf;
    uint32_t i;
    for (i = 0; i < n; i++) {
        int c = fgetc(f);
        if (c < 0) return -1;
        p[i] = (unsigned char)c;
    }
    return 0;
}

static void ld_tcc_free(LdObj *o, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        uint32_t j;
        tcc_free(o[i].text); tcc_free(o[i].ro); tcc_free(o[i].data);
        for (j = 0; j < o[i].nsyms; j++) tcc_free(o[i].syms[j].name);
        tcc_free(o[i].syms); tcc_free(o[i].patches); tcc_free(o[i].rels);
    }
    tcc_free(o);
}

/* ---- R6：读取 TriRV ELF64 ET_REL（writer 的对称面） ---- */
typedef struct {
    uint32_t name, type; uint64_t flags, off, size;
    uint32_t link, info; uint64_t align, entsize;
} TrvElfSec;

static int elf_read_at(FILE *f, uint64_t off, void *buf, size_t n)
{
    if (fseek(f, (long)off, SEEK_SET) != 0) return -1;
    return fread(buf, 1, n, f) == n ? 0 : -1;
}
static uint16_t rd16(const unsigned char *p){ return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const unsigned char *p){ return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static uint64_t rd64(const unsigned char *p){ return (uint64_t)rd32(p) | ((uint64_t)rd32(p+4)<<32); }

static int tri_ld_read_elf(const char *path, LdObj *o)
{
    FILE *f;
    unsigned char eh[64], *sh = NULL, *shstr = NULL, *str = NULL;
    TrvElfSec *secs = NULL;
    int i, nsec, shstrndx;
    int stext=-1, sro=-1, sdata=-1, sbss=-1, ssym=-1, sstr=-1;
    int sreltext=-1, srelro=-1, sreldata=-1;
    uint64_t shoff;
    int *smap = NULL;
    unsigned char *raw = NULL;
    memset(o, 0, sizeof *o);
    f = fopen(path, "rb");
    if (!f) return -1;
    if (fread(eh, 1, 64, f) != 64 || memcmp(eh, "\177ELF", 4) ||
        eh[4] != 2 || rd16(eh+16) != 1 || rd16(eh+18) != 243) {
        fclose(f); return -1;
    }
    shoff = rd64(eh + 40);
    nsec = rd16(eh + 60); shstrndx = rd16(eh + 62);
    if (nsec <= 0 || nsec > 1024) goto bad;
    sh = tcc_malloc((size_t)nsec * 64);
    if (elf_read_at(f, shoff, sh, (size_t)nsec * 64)) goto bad;
    secs = tcc_mallocz((size_t)nsec * sizeof(*secs));
    for (i = 0; i < nsec; i++) {
        unsigned char *p = sh + i * 64;
        secs[i].name = rd32(p); secs[i].type = rd32(p+4);
        secs[i].flags = rd64(p+8); secs[i].off = rd64(p+24);
        secs[i].size = rd64(p+32); secs[i].link = rd32(p+40);
        secs[i].info = rd32(p+44); secs[i].align = rd64(p+48);
        secs[i].entsize = rd64(p+56);
    }
    if (shstrndx <= 0 || shstrndx >= nsec) goto bad;
    shstr = tcc_malloc((size_t)secs[shstrndx].size + 1);
    if (elf_read_at(f, secs[shstrndx].off, shstr, (size_t)secs[shstrndx].size)) goto bad;
    shstr[secs[shstrndx].size] = 0;
#define SECNAME(s) ((char *)(shstr + (s).name))
    for (i = 1; i < nsec; i++) {
        const char *n = SECNAME(secs[i]);
        if (!strcmp(n, ".text")) stext = i;
        else if (!strcmp(n, ".rodata")) sro = i;
        else if (!strcmp(n, ".data")) sdata = i;
        else if (!strcmp(n, ".bss")) sbss = i;
        else if (!strcmp(n, ".symtab")) ssym = i;
        else if (!strcmp(n, ".strtab")) sstr = i;
        else if (!strcmp(n, ".rela.text")) sreltext = i;
        else if (!strcmp(n, ".rela.rodata")) srelro = i;
        else if (!strcmp(n, ".rela.data")) sreldata = i;
    }
    if (stext < 0 || ssym < 0 || sstr < 0) goto bad;
    o->nwords = (uint32_t)(secs[stext].size / 4);
    o->text = tcc_malloc((o->nwords ? o->nwords : 1) * sizeof(uint32_t));
    raw = tcc_malloc((size_t)secs[stext].size + 1);
    if (elf_read_at(f, secs[stext].off, raw, (size_t)secs[stext].size)) goto bad;
    for (i = 0; i < (int)o->nwords; i++) o->text[i] = rd32(raw + i * 4);
    tcc_free(raw); raw = NULL;
    if (sro >= 0) {
        o->rolen = (uint32_t)secs[sro].size;
        o->ro = tcc_malloc(o->rolen ? o->rolen : 1);
        if (elf_read_at(f, secs[sro].off, o->ro, o->rolen)) goto bad;
        o->roalign = (uint32_t)secs[sro].align;
    }
    if (sdata >= 0) {
        o->datalen = (uint32_t)secs[sdata].size;
        o->data = tcc_malloc(o->datalen ? o->datalen : 1);
        if (elf_read_at(f, secs[sdata].off, o->data, o->datalen)) goto bad;
        o->dataalign = (uint32_t)secs[sdata].align;
    }
    if (sbss >= 0) {
        o->bsslen = (uint32_t)secs[sbss].size;
        o->bssalign = (uint32_t)secs[sbss].align;
    }
    if (!o->roalign) o->roalign = 1;
    if (!o->dataalign) o->dataalign = 1;
    if (!o->bssalign) o->bssalign = 1;
    str = tcc_malloc((size_t)secs[sstr].size + 1);
    if (elf_read_at(f, secs[sstr].off, str, (size_t)secs[sstr].size)) goto bad;
    str[secs[sstr].size] = 0;
    {
        uint32_t ntotal = (uint32_t)(secs[ssym].size / 24);
        unsigned char *sym = tcc_malloc((size_t)ntotal * 24 + 1);
        if (elf_read_at(f, secs[ssym].off, sym, (size_t)ntotal * 24)) { tcc_free(sym); goto bad; }
        o->nsyms = ntotal ? ntotal - 1 : 0;
        o->syms = tcc_mallocz((o->nsyms ? o->nsyms : 1) * sizeof(LdSym));
        smap = tcc_mallocz((ntotal ? ntotal : 1) * sizeof(int));
        for (i = 1; i < (int)ntotal; i++) {
            unsigned char *p = sym + i * 24;
            LdSym *sy = &o->syms[i - 1];
            uint16_t shndx = rd16(p + 6);
            sy->bind = p[4] >> 4;
            if (sy->bind == STB_WEAK) sy->bind = 2;
            else if (sy->bind == STB_GLOBAL) sy->bind = 1;
            else sy->bind = 0;
            sy->value = (uint32_t)rd64(p + 8);
            sy->size = (uint32_t)rd64(p + 16);
            if (shndx == SHN_UNDEF) sy->sec = 0;
            else if (shndx == SHN_COMMON) sy->sec = 5;
            else if (shndx == stext) sy->sec = 1;
            else if (shndx == sro) sy->sec = 2;
            else if (shndx == sdata) sy->sec = 3;
            else if (shndx == sbss) sy->sec = 4;
            else sy->sec = 0;
            if (rd32(p) < secs[sstr].size) {
                const char *nm = (char *)(str + rd32(p));
                size_t nl = strlen(nm);
                sy->name = tcc_malloc(nl + 1); memcpy(sy->name, nm, nl + 1);
            } else {
                sy->name = tcc_malloc(1); sy->name[0] = 0;
            }
            smap[i] = i;
        }
        tcc_free(sym);
    }
#define REL_COUNT(idx) ((idx) >= 0 ? (int)(secs[idx].size / 24) : 0)
    o->npatches = REL_COUNT(sreltext);
    o->patches = tcc_mallocz((o->npatches ? o->npatches : 1) * sizeof(LdPatch));
    if (o->npatches) {
        unsigned char *p = tcc_malloc((size_t)o->npatches * 24);
        if (elf_read_at(f, secs[sreltext].off, p, (size_t)o->npatches * 24)) { tcc_free(p); goto bad; }
        for (i = 0; i < (int)o->npatches; i++) {
            uint64_t inf = rd64(p + i * 24 + 8);
            uint64_t ty = inf & 0xffffffffu;
            uint64_t si = inf >> 32;
            LdPatch *pp = &o->patches[i];
            if (!(ty & TRV_ELF_R_TEXT) || si >= 1u << 20 || si >= (uint64_t)(o->nsyms + 1)) { tcc_free(p); goto bad; }
            pp->text_off = (uint32_t)rd64(p + i * 24);
            pp->kind = (uint32_t)((ty >> 5) & 7);
            pp->rd = (uint32_t)(ty & 31);
            pp->symid = (uint32_t)si;
            pp->addend = (int32_t)rd64(p + i * 24 + 16);
        }
        tcc_free(p);
    }
    o->nrels = REL_COUNT(srelro) + REL_COUNT(sreldata);
    o->rels = tcc_mallocz((o->nrels ? o->nrels : 1) * sizeof(LdRel));
    {
        int ri = 0;
        for (int which = 0; which < 2; which++) {
            int idx = which ? sreldata : srelro;
            int nr = REL_COUNT(idx), k;
            unsigned char *p;
            if (!nr) continue;
            p = tcc_malloc((size_t)nr * 24);
            if (elf_read_at(f, secs[idx].off, p, (size_t)nr * 24)) { tcc_free(p); goto bad; }
            for (k = 0; k < nr; k++, ri++) {
                uint64_t inf = rd64(p + k * 24 + 8);
                uint64_t ty = inf & 0xffffffffu;
                uint64_t si = inf >> 32;
                LdRel *rp = &o->rels[ri];
                if (si >= (uint64_t)(o->nsyms + 1)) { tcc_free(p); goto bad; }
                rp->sec = which ? 3 : 2;
                rp->off = (uint32_t)rd64(p + k * 24);
                rp->symid = (uint32_t)si;
                rp->addend = (int32_t)rd64(p + k * 24 + 16);
                rp->type = ty == TRV_ELF_R_DATA_PTR ? R_DATA_PTR
                         : ty == TRV_ELF_R_DATA_32 ? R_DATA_32 : (uint32_t)ty;
            }
            tcc_free(p);
        }
    }
#undef REL_COUNT
    tcc_free(smap); tcc_free(str); tcc_free(shstr); tcc_free(secs); tcc_free(sh);
    fclose(f);
    return 0;
bad:
    tcc_free(smap); tcc_free(str); tcc_free(shstr); tcc_free(secs); tcc_free(sh);
    tcc_free(raw); fclose(f); return -1;
#undef SECNAME
}

static int tri_ld_read(const char *path, LdObj *o)
{
    FILE *f;
    char magic[8];
    uint32_t ver, end;
    uint32_t i;
    memset(o, 0, sizeof *o);
    f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "TriRV link: cannot open %s\n", path);
        return -1;
    }
    {
        unsigned char sig[4];
        if (fread(sig, 1, 4, f) == 4 && !memcmp(sig, "\177ELF", 4)) {
            fclose(f);
            return tri_ld_read_elf(path, o);
        }
        fseek(f, 0, SEEK_SET);
    }
    if (ld_bytes(f, magic, 8) || memcmp(magic, TRI_OBJ_MAGIC, 8)) {
        fprintf(stderr, "TriRV link: %s is not TRVOBJ\n", path);
        fclose(f); return -1;
    }
    if (ld_u32(f, &ver) || ver != 2) {
        fprintf(stderr, "TriRV link: %s bad version\n", path);
        fclose(f); return -1;
    }
    if (ld_u32(f, &o->nwords) || o->nwords > (1u << 26)) goto bad;
    o->text = tcc_malloc((o->nwords ? o->nwords : 1) * sizeof(uint32_t));
    for (i = 0; i < o->nwords; i++)
        if (ld_u32(f, &o->text[i])) goto bad;
    if (ld_u32(f, &o->rolen) || o->rolen > (1u << 26)) goto bad;
    o->ro = tcc_malloc(o->rolen ? o->rolen : 1);
    if (ld_bytes(f, o->ro, o->rolen)) goto bad;
    if (ld_u32(f, &o->datalen) || o->datalen > (1u << 26)) goto bad;
    o->data = tcc_malloc(o->datalen ? o->datalen : 1);
    if (ld_bytes(f, o->data, o->datalen)) goto bad;
    if (ld_u32(f, &o->bsslen) || ld_u32(f, &o->commonlen)) goto bad;
    if (ld_u32(f, &o->roalign) || ld_u32(f, &o->dataalign) ||
        ld_u32(f, &o->bssalign) || ld_u32(f, &o->commonalign)) goto bad;
    if (!o->roalign) o->roalign = 1;
    if (!o->dataalign) o->dataalign = 1;
    if (!o->bssalign) o->bssalign = 1;
    if (!o->commonalign) o->commonalign = 1;
    if (ld_u32(f, &o->nsyms) || o->nsyms > (1u << 22)) goto bad;
    o->syms = tcc_mallocz((o->nsyms ? o->nsyms : 1) * sizeof(LdSym));
    for (i = 0; i < o->nsyms; i++) {
        uint32_t nl;
        LdSym *sy = &o->syms[i];
        if (ld_u32(f, &sy->bind) || ld_u32(f, &sy->sec) ||
            ld_u32(f, &sy->value) || ld_u32(f, &sy->size) ||
            ld_u32(f, &nl) || nl > (1u << 20)) goto bad;
        sy->name = tcc_malloc(nl + 1);
        if (ld_bytes(f, sy->name, nl)) goto bad;
        sy->name[nl] = 0;
    }
    if (ld_u32(f, &o->npatches) || o->npatches > (1u << 22)) goto bad;
    o->patches = tcc_mallocz((o->npatches ? o->npatches : 1) * sizeof(LdPatch));
    for (i = 0; i < o->npatches; i++) {
        uint32_t add;
        LdPatch *pp = &o->patches[i];
        if (ld_u32(f, &pp->text_off) || ld_u32(f, &pp->kind) ||
            ld_u32(f, &pp->symid) || ld_u32(f, &add) ||
            ld_u32(f, &pp->rd)) goto bad;
        pp->addend = (int32_t)add;
    }
    if (ld_u32(f, &o->nrels) || o->nrels > (1u << 22)) goto bad;
    o->rels = tcc_mallocz((o->nrels ? o->nrels : 1) * sizeof(LdRel));
    for (i = 0; i < o->nrels; i++) {
        uint32_t add;
        LdRel *rp = &o->rels[i];
        if (ld_u32(f, &rp->sec) || ld_u32(f, &rp->off) ||
            ld_u32(f, &rp->symid) || ld_u32(f, &add) ||
            ld_u32(f, &rp->type)) goto bad;
        rp->addend = (int32_t)add;
    }
    if (ld_u32(f, &end) || end != TRI_OBJ_END) goto bad;
    fclose(f);
    return 0;
bad:
    fprintf(stderr, "TriRV link: corrupt object %s\n", path);
    fclose(f);
    return -1;
}

static uint32_t ld_align9(uint32_t x) { return (x + 8) / 9 * 9; }
static uint32_t ld_align(uint32_t x, uint32_t a) {
    if (a < 1) a = 1;
    return (x + a - 1) / a * a;
}

static LdGlobal *ld_find_global(LdGlobal *g, int n, const char *name)
{
    int i;
    for (i = 0; i < n; i++)
        if (!strcmp(g[i].name, name)) return &g[i];
    return NULL;
}

static uint32_t ld_resolve(LdObj *o, uint32_t sid, LdGlobal *g, int ng,
                           int *ok, const char *where)
{
    LdSym *sy;
    uint32_t base;
    LdGlobal *gg;
    *ok = 0;
    if (sid == 0 || sid > o->nsyms) {
        fprintf(stderr, "TriRV link: bad symbol id %u%s%s\n", sid,
                where ? " in " : "", where ? where : "");
        return 0;
    }
    sy = &o->syms[sid - 1];
    switch (sy->sec) {
    case 1: base = o->text_base; break;
    case 2: base = o->ro_base; break;
    case 3: base = o->data_base; break;
    case 4: base = o->bss_base; break;
    case 5: base = o->common_base; break;
    default:
        gg = ld_find_global(g, ng, sy->name);
        if (!gg) {
            if (sy->bind == 2) { *ok = 1; return 0; }   /* weak -> 0 */
            /* 链接器内建 __tri_syscall：与 tri_sym_final 白名单同口径，
             * 前置块槽 5 绝对地址（tryte 20）。 */
            if (!strcmp(sy->name, "__tri_syscall")) {
                *ok = 1;
                return TRI_SYSCALL_SLOT * 4;
            }
            fprintf(stderr, "TriRV link: unresolved reference to '%s'%s%s\n",
                    sy->name, where ? " in " : "", where ? where : "");
            return 0;
        }
        *ok = 1;
        return gg->addr;
    }
    *ok = 1;
    return base + sy->value;
}

static int tri_link_objects(char **paths, int np, const char *out)
{
    LdObj *objs;
    int i, ng = 0, capg = 0, ok;
    LdGlobal *g = NULL;
    uint32_t pos, text_words, *words;
    unsigned char *mem;
    uint32_t data_end, top;
    int main_found = 0;
    uint32_t main_addr = 0;

    objs = tcc_mallocz(np * sizeof(LdObj));
    for (i = 0; i < np; i++)
        if (tri_ld_read(paths[i], &objs[i])) {
            ld_tcc_free(objs, np);
            return 1;
        }

    /* 文本布局 */
    text_words = 0;
    for (i = 0; i < np; i++) {
        objs[i].text_base = 56 + text_words * 4;
        text_words += objs[i].nwords;
    }
    /* 数据布局：rodata 从 100 起；每个对象段按 8 tryte 对齐 */
    pos = 100;
    for (i = 0; i < np; i++) {
        if (!objs[i].rolen) { objs[i].ro_base = 0; continue; }
        pos = ld_align(pos, objs[i].roalign);
        objs[i].ro_base = pos;
        pos += objs[i].rolen;
    }
    for (i = 0; i < np; i++) {
        if (!objs[i].datalen) { objs[i].data_base = 0; continue; }
        pos = ld_align(pos, objs[i].dataalign);
        objs[i].data_base = pos;
        pos += objs[i].datalen;
    }
    data_end = pos;
    for (i = 0; i < np; i++) {
        if (!objs[i].bsslen) { objs[i].bss_base = 0; continue; }
        pos = ld_align(pos, objs[i].bssalign);
        objs[i].bss_base = pos;
        pos += objs[i].bsslen;
    }
    for (i = 0; i < np; i++) {
        if (!objs[i].commonlen) { objs[i].common_base = 0; continue; }
        pos = ld_align(pos, objs[i].commonalign);
        objs[i].common_base = pos;
        pos += objs[i].commonlen;
    }
    top = pos;
    if (top > 262144) {
        fprintf(stderr, "TriRV link: data top %u exceeds stack base 262144\n", top);
        ld_tcc_free(objs, np); return 1;
    }

    words = tcc_mallocz((14 + text_words) * sizeof(uint32_t));
    mem = tcc_mallocz(262144);
    for (i = 0; i < np; i++) {
        uint32_t k;
        for (k = 0; k < objs[i].nwords; k++)
            words[14 + (objs[i].text_base - 56) / 4 + k] = objs[i].text[k];
        for (k = 0; k < objs[i].rolen; k++)
            mem[objs[i].ro_base + k] = objs[i].ro[k];
        for (k = 0; k < objs[i].datalen; k++)
            mem[objs[i].data_base + k] = objs[i].data[k];
    }

    /* 全局符号表：strong 覆盖 weak，重复 strong 报错 */
    for (i = 0; i < np; i++) {
        uint32_t j;
        for (j = 0; j < objs[i].nsyms; j++) {
            LdSym *sy = &objs[i].syms[j];
            LdGlobal *old;
            uint32_t addr;
            int ok2;
            if (sy->sec == 0 || sy->bind == 0) continue;
            if (sy->sec == 5) {
                fprintf(stderr, "TriRV link: common symbol '%s' unsupported\n", sy->name);
                tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
            }
            addr = ld_resolve(&objs[i], j + 1, NULL, 0, &ok2, NULL);
            if (!ok2) {
                tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
            }
            old = ld_find_global(g, ng, sy->name);
            if (old) {
                if (old->bind == 1 && sy->bind == 1) {
                    fprintf(stderr, "TriRV link: duplicate symbol '%s'\n", sy->name);
                    tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
                }
                if (old->bind == 2 && sy->bind == 1) {
                    old->addr = addr; old->bind = 1; old->sec = sy->sec;
                    old->obj = &objs[i]; old->sid = j + 1;
                }
                continue;
            }
            if (ng == capg) {
                capg = capg ? capg * 2 : 64;
                g = tcc_realloc(g, capg * sizeof(*g));
            }
            g[ng].name = sy->name; g[ng].addr = addr; g[ng].size = sy->size;
            g[ng].bind = sy->bind; g[ng].sec = sy->sec;
            g[ng].obj = &objs[i]; g[ng].sid = j + 1;
            ng++;
        }
    }

    /* 文本补丁 */
    for (i = 0; i < np; i++) {
        LdObj *o = &objs[i];
        uint32_t k;
        for (k = 0; k < o->npatches; k++) {
            LdPatch *p = &o->patches[k];
            uint32_t tgt = ld_resolve(o, p->symid, g, ng, &ok, paths[i]);
            uint32_t site, slot, tslot;
            if (!ok) { tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1; }
            tgt += (uint32_t)p->addend;
            site = o->text_base + p->text_off;
            if (p->kind == TRI_R_JAL_SLOT) {
                slot = site / 4;
                tslot = tgt / 4;
                words[slot] = TRI_ENC_U(TRI_OP_JAL, (int)(tslot - slot), p->rd);
            } else if (p->kind == TRI_R_LUI_ABS) {
                uint32_t hi, lo;
                if (tgt >= (1u << 20)) {
                    fprintf(stderr, "TriRV link: symbol address %u beyond VM memory\n", tgt);
                    tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
                }
                hi = tgt / 2187; lo = tgt % 2187;
                if (lo > TRI_IMM7_MAX) { lo -= 2187; hi += 1; }
                words[site / 4] = TRI_ENC_U(TRI_OP_LUI, hi, p->rd);
                words[site / 4 + 1] = TRI_ENC_I(TRI_OP_OPIMM, (int)lo, p->rd, 0, p->rd);
            }
        }
    }

    /* 数据重定位 */
    for (i = 0; i < np; i++) {
        LdObj *o = &objs[i];
        uint32_t k;
        for (k = 0; k < o->nrels; k++) {
            LdRel *r = &o->rels[k];
            uint32_t tgt, addr, v;
            int j;
            if (r->type != R_DATA_PTR && r->type != R_DATA_32) continue;
            tgt = ld_resolve(o, r->symid, g, ng, &ok, paths[i]);
            if (!ok) { tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1; }
            tgt += (uint32_t)r->addend;
            addr = (r->sec == 2 ? o->ro_base : o->data_base) + r->off;
            if (addr + PTR_SIZE > 262144) {
                fprintf(stderr, "TriRV link: data reloc out of range\n");
                tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
            }
            v = tgt;
            for (j = 0; j < PTR_SIZE; j++) {
                mem[addr + j] = (unsigned char)(v % 243);
                v /= 243;
            }
        }
    }

    /* main */
    {
        LdGlobal *mg = ld_find_global(g, ng, "main");
        if (!mg || mg->sec != 1) {
            fprintf(stderr, "TriRV link: no 'main' text symbol\n");
            tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
        }
        main_addr = mg->addr;
        main_found = 1;
    }
    if (!main_found) { tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1; }

    /* 前置 14 槽：_start + __tri_syscall（与 tri_build_image 同编码） */
    words[0] = TRI_ENC_I(TRI_OP_LOAD, 0, 0, 2, 10);
    words[1] = TRI_ENC_I(TRI_OP_LOAD, 9, 0, 2, 11);
    words[2] = TRI_ENC_U(TRI_OP_JAL, (int)(main_addr / 4 - 2), 1);
    words[3] = TRI_ENC_I(TRI_OP_OPIMM, 93, 0, 0, 17);
    words[4] = TRI_ENC_I(TRI_OP_SYSTEM, 0, 0, 0, 0);
    words[5]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 10, 0, 17);
    words[6]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 11, 0, 10);
    words[7]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 12, 0, 11);
    words[8]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 13, 0, 12);
    words[9]  = TRI_ENC_I(TRI_OP_OPIMM, 0, 14, 0, 13);
    words[10] = TRI_ENC_I(TRI_OP_OPIMM, 0, 15, 0, 14);
    words[11] = TRI_ENC_I(TRI_OP_OPIMM, 0, 16, 0, 15);
    words[12] = TRI_ENC_I(TRI_OP_SYSTEM, 0, 0, 0, 0);
    words[13] = TRI_ENC_I(TRI_OP_JALR, 0, 1, 0, 0);

    {
        FILE *f = fopen(out, "wb");
        uint32_t nseg = data_end > 100 ? 1 : 0;
        if (!f) {
            fprintf(stderr, "TriRV link: cannot write %s\n", out);
            tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np); return 1;
        }
        fwrite("TRV1", 1, 4, f);
        tri_write_le32(f, 1);
        tri_write_le32(f, 14 + text_words);
        tri_write_le32(f, nseg);
        for (i = 0; i < (int)(14 + text_words); i++)
            tri_write_le32(f, words[i]);
        if (nseg) {
            tri_write_le32(f, 100);
            tri_write_le32(f, data_end - 100);
            fwrite(mem + 100, 1, data_end - 100, f);
        }
        fclose(f);
    }
    tcc_free(words); tcc_free(mem); tcc_free(g); ld_tcc_free(objs, np);
    return 0;
}

ST_FUNC int tri_link_driver(int argc, char **argv)
{
    char **files = tcc_mallocz((argc ? argc : 1) * sizeof(char *));
    const char *out = "a.trv";
    int i, nf = 0, has_obj = 0, has_c = 0;
    int rc;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        int L;
        if (!strcmp(a, "-o")) {
            if (++i < argc) out = argv[i];
            continue;
        }
        if (a[0] == '-') continue;
        L = (int)strlen(a);
        if ((L > 5 && !strcmp(a + L - 5, ".trvo")) ||
            (L > 2 && (!strcmp(a + L - 2, ".o") || !strcmp(a + L - 4, ".elf")))) {
            files[nf++] = argv[i];
            has_obj = 1;
        } else {
            has_c = 1;
        }
    }
    if (!has_obj || has_c) { tcc_free(files); return -1; }
    rc = tri_link_objects(files, nf, out);
    tcc_free(files);
    return rc;
}

#endif /* !TARGET_DEFS_ONLY */
