/* tri-link.c —— TriRV 目标产物：TRV1 直写（绕过 ELF/tccelf）。
 *
 * TRV1 格式（trirv 仓库 write_trv/load_trv 同款）：
 *   "TRV1" + u32 version=1 + u32 n_inst + u32 n_seg
 *   + n_inst × u32（20-trit 指令，3^20 < 2^32）
 *   + n_seg × (u32 addr + u32 len + bytes)
 * 段布局（对齐 trirv-unified-memory-abi.md）：rodata@100 起，data 接后，
 * bss/common 只记账不写（VM 内存零初始化）；栈 4096+ 向上，零页 argc@0/argv@9/envp@18。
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
        if (TRI_SEC_RODATA) { TRI_SEC_RODATA->sh_addr = pos; pos += TRI_SEC_RODATA->data_offset; }
        pos = (pos + 8) / 9 * 9;
        if (TRI_SEC_DATA)   { TRI_SEC_DATA->sh_addr   = pos; pos += TRI_SEC_DATA->data_offset; }
        pos = (pos + 8) / 9 * 9;
        if (TRI_SEC_BSS)    { TRI_SEC_BSS->sh_addr    = pos; pos += TRI_SEC_BSS->data_offset; }
        pos = (pos + 8) / 9 * 9;
        if (TRI_SEC_COMMON) { TRI_SEC_COMMON->sh_addr = pos; pos += TRI_SEC_COMMON->data_offset; }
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
static addr_t tri_patch_symbol(TCCState *s1, const char *name, int elf_idx)
{
    int idx = tri_sym_defined(s1, elf_idx) ? elf_idx
            : (name ? tri_find_defined_sym(s1, name) : 0);
    if (idx > 0 && !tri_sym_defined(s1, idx)) idx = 0;
    if (idx <= 0) {
        /* 链接器内建符号白名单（tri_sym_final 同款）：__tri_syscall 的
           extern 声明可能被 symtab 剪枝（idx<=0 走到这里）——按名直解。 */
        if (name && !strcmp(name, "__tri_syscall"))
          return TRI_SYSCALL_SLOT * 4;   /* 前置区绝对地址（非 text 相对）：槽 5 → 20 */
        fprintf(stderr, "TriRV: unresolved reference%s%s\n",
                name ? " to '" : "", name ? name : "");
        exit(1);
    }
    return tri_sym_final(s1, idx, 0);
}

/* 数据段重定位回填：R_DATA_PTR → 目标地址（45-trit 字，9 tryte LE）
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
        /* 45-trit 值按 base-243 小端写 9 tryte */
        v = (uint64_t)val;
        for (k = 0; k < 9; k++) {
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
    out[1] = TRI_ENC_I(TRI_OP_LOAD, 9, 0, 2, 11);            /* LW a1,9(zero)  argv */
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
ST_FUNC int tri_output_file(TCCState *s1, const char *filename)
{
    TriObjImage img;
    const char *dot = strrchr(filename, '.');
    int rc;
    memset(&img, 0, sizeof img);
    if (tri_build_image(s1, &img) != 0)
        return -1;
    if (dot && (!strcmp(dot, ".o") || !strcmp(dot, ".elf")))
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

#endif /* !TARGET_DEFS_ONLY */
