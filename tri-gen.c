/* tri-gen.c —— TriRV（三进制 RISC-V 风格）代码生成器。
 *
 * 结构对齐 riscv64-gen.c：两遍 include（tcc.h pass-1 定义宏 / libtcc.c pass-2 实现）。
 *
 * spike 范围（T-0.3/T-0.4，诚实门控——宁可报错不可错编）：
 *   - 标量 int/char/short/long/指针 的 load/store/算术/比较/调用（≤8 个寄存器实参）
 *   - 帧偏移与访存偏移 |off| ≤ TRI_IMM7_MAX=1093（大帧/大偏移 UNSUPPORTED）
 *   - 常量 |c| < 2^31（LUI+ADDI 两段）；>32-bit 常量 UNSUPPORTED（tccgen 常量本就 int64）
 *   - 浮点全部 UNSUPPORTED（F 扩展 T-1.6）；结构体按值传参/返回 UNSUPPORTED
 *   - 对齐简化：全 align=1（TriRV VM 无对齐约束，8-tryte 字自然布局）——真实 ABI
 *     的 8-对齐在 T-1 收尾时以专用 hook 重做
 *
 * 语义真相源：trirv 仓库 trirv_isa.py（96 条）→ tri-isa.h 自动生成，组装宏已
 * 与 isa.encode 96/96 逐位对齐验证。
 * 编码要点（三进制 3^lo 加权，非二进制移位）：
 *   字段权重 op=1 rd=27 funct=2187 rs1=19683 rs2=1594323 funct2=129140163
 *   I 型 imm7 在 t13..t19；S/B 型 imm 低 4 trit 在 t3..t6、高 3 trit 在 t17..t19；
 *   U/J 型 imm13 在 t7..t19。3^20 = 3486784401 < 2^32 → u32 直发 o()。
 * 寄存器：tcc 索引 0..7→x10..x17(a0-a7)，8..15 浮点（spike 不用），TREG_RA→x1，TREG_SP→x2。
 * 帧：8-tryte 字，loc 以 tryte 计；ra 存 s0-8，s0 存 s0-16=sp。
 * PC：4*i（槽 i 的 tryte 地址）；J/B 立即数 = 槽偏移。
 * 三进制语义红线：布尔取反一律 SLTU/SLTIU（XORI 1 是逐 trit mod-3 加，不是取反）。
 */
#ifdef TARGET_DEFS_ONLY

/* ---- 寄存器分配器视图（tccgen 用） ---- */
#define NB_REGS 19              /* a0-a7(0-7) + fa0-fa7(8-15,spike 不用) + 0 + ra + sp */
#define TREG_R(x) (x)
#define TREG_F(x) (x + 8)
#define RC_INT (1 << 0)
#define RC_FLOAT (1 << 1)
#define RC_R(x) (1 << (2 + (x)))
#define RC_F(x) (1 << (10 + (x)))
#define RC_IRET (RC_R(0))
#define RC_IRE2 (RC_R(1))
#define RC_FRET (RC_F(0))
#define REG_IRET (TREG_R(0))
#define REG_IRE2 (TREG_R(1))
#define REG_FRET (TREG_F(0))
/* ---- 目标常量：单一来源（P1 进制中立） ----
 * #if 只能吃宏，所以编译期用这些宏；运行期 tri_target 镜像同一组值。
 * word_trits = radix^unit 的位宽；unit = 地址单位（tryte）。 */
#define TRI_RADIX 3
#define TRI_UNIT_TRITS 5
#define TRI_UNITS_PER_WORD 8
#define TRI_WORD_TRITS 40
#define TRI_ADDR_UNIT_TRITS 5
#define TRI_CHAR_TRITS 5
#define TRI_CHAR_BITS_VIEW 8
#define TRI_P20 3486784401LL             /* 3^20 */
#define TRI_UNIT_VALUES 243              /* 3^5 */
#define TRI_WORD_MOD tri_u128_make(0u, 0xa8b8b452291fe820ULL + 1u) /* 3^40 */
#define TRI_HALF_X tri_u128_make(0u, 0x545c5a29148ff410ULL)   /* (3^40-1)/2 */

/* 一致性检查：字宽/单位/字数必须自洽 */
typedef char tri_target_layout_check[
    (TRI_WORD_TRITS == TRI_UNIT_TRITS * TRI_UNITS_PER_WORD
     && TRI_UNIT_VALUES == 243 && TRI_RADIX == 3 && TRI_P20 == 3486784401LL)
    ? 1 : -1];

#define PTR_SIZE TRI_UNITS_PER_WORD     /* TriRV 指针 = 8 tryte（40 trit） */
#define LDOUBLE_SIZE TRI_UNITS_PER_WORD
#define LDOUBLE_ALIGN TRI_UNITS_PER_WORD
#define MAX_ALIGN TRI_UNITS_PER_WORD
#define CHAR_IS_UNSIGNED        /* TriRV char = 0..242 无符号（与 RISC-V psABI 一致） */
#define PROMOTE_RET
#define TREG_RA 17
#define TREG_SP 18

#else /* !TARGET_DEFS_ONLY —— 第二遍：实现 */

#define USING_GLOBALS
#include "tcc.h"
#include <assert.h>
#include "tri-isa.h"

#define XLEN TRI_UNITS_PER_WORD /* TriRV 字宽 = 8 tryte */

/* P1：运行期目标描述符。编译期宏与这里必须一致（见 pass1 的
 * tri_target_layout_check）；通用层/后端新增查询走 tcc_target_info()。 */
ST_DATA const TargetInfo tri_target = {
    .radix = TRI_RADIX,
    .word_trits = TRI_WORD_TRITS,
    .unit_trits = TRI_UNIT_TRITS,
    .units_per_word = TRI_UNITS_PER_WORD,
    .addr_unit_trits = TRI_ADDR_UNIT_TRITS,
    .char_trits = TRI_CHAR_TRITS,
    .char_bits_view = TRI_CHAR_BITS_VIEW,
    .ptr_size = PTR_SIZE,
    .short_size = PTR_SIZE,
    .int_size = PTR_SIZE,
    .long_size = PTR_SIZE,
    .llong_size = PTR_SIZE,
    .long_double_size = LDOUBLE_SIZE,
    .long_double_align = LDOUBLE_ALIGN,
    .max_align = MAX_ALIGN,
    .char_is_unsigned = 1,
    .stack_grows_up = 1,
    .stack_base = 262144,
};

ST_FUNC const TargetInfo *tcc_target_info(void)
{
    return &tri_target;
}

#define TRI_STR2(x) #x
#define TRI_STR(x) TRI_STR2(x)

ST_DATA const int reg_classes[NB_REGS] = {
  RC_INT | RC_R(0), RC_INT | RC_R(1), RC_INT | RC_R(2), RC_INT | RC_R(3),
  RC_INT | RC_R(4), RC_INT | RC_R(5), RC_INT | RC_R(6), RC_INT | RC_R(7),
  RC_FLOAT | RC_F(0), RC_FLOAT | RC_F(1), RC_FLOAT | RC_F(2), RC_FLOAT | RC_F(3),
  RC_FLOAT | RC_F(4), RC_FLOAT | RC_F(5), RC_FLOAT | RC_F(6), RC_FLOAT | RC_F(7),
  0, 1 << TREG_RA, 1 << TREG_SP
};
ST_DATA int func_bound_add_epilog;
ST_DATA const char * const target_machine_defs =
    "__trirv\0"
    "__trirv_xlen " TRI_STR(TRI_WORD_TRITS) "\0"
    "__trirv_radix " TRI_STR(TRI_RADIX) "\0"
    "__trirv_word_trits " TRI_STR(TRI_WORD_TRITS) "\0"
    "__trirv_unit_trits " TRI_STR(TRI_UNIT_TRITS) "\0"
    "__trirv_units_per_word " TRI_STR(TRI_UNITS_PER_WORD) "\0"
    "__trirv_addr_unit_trits " TRI_STR(TRI_ADDR_UNIT_TRITS) "\0"
    "__trirv_char_trits " TRI_STR(TRI_CHAR_TRITS) "\0"
    ;

/* ---- 寄存器映射 ---- */
static int ireg(int r)
{
    if (r == TREG_RA) return TRI_RA;
    if (r == TREG_SP) return TRI_SP;
    assert(r >= 0 && r < 8);
    return 10 + r;              /* tcc r0..r7 -> a0..a7 = x10..x17 */
}
static int is_ireg(int r)
{
    return (unsigned)r < 8 || r == TREG_RA || r == TREG_SP;
}
/* 浮点寄存器：tcc 浮点槽 r8-15 → freg 索引 0-7（fa0-fa7，独立 freg 堆，
 * 与整数 x0-x31 分离——TriRV F 扩展在两套 VM 各有 freg[32]） */
static int freg(int r)
{
    assert(r >= 8 && r < 16);
    return r - 8;
}
static int is_freg(int r) { return r >= 8 && r < 16; }

/* ---- 指令直发（20-trit 编码进 u32） ---- */
/* 侧带原始 u32 指令流：guest 的 Section.data 是 1-tryte 字节，write32le
 * 会丢 243..255 的 octet。tri-link 用本数组写 TRV；host 侧语义一致。 */
ST_DATA unsigned int *tri_text_words;
ST_DATA int tri_text_n, tri_text_cap;
ST_DATA Section *tri_text_sec;

ST_FUNC void o(unsigned int c)
{
    int ind1 = ind + 4;
    if (nocode_wanted)
        return;
    if (cur_text_section != tri_text_sec) {
        tri_text_sec = cur_text_section;
        tri_text_n = 0;
    }
    {
        int wi = ind / 4;
        if (wi >= tri_text_cap) {
            int ncap = tri_text_cap ? tri_text_cap : 4096;
            int oldcap = tri_text_cap;
            while (wi >= ncap)
                ncap *= 2;
            tri_text_words = tcc_realloc(tri_text_words,
                                         ncap * sizeof(unsigned int));
            memset(tri_text_words + oldcap, 0,
                   (ncap - oldcap) * sizeof(unsigned int));
            tri_text_cap = ncap;
        }
        tri_text_words[wi] = c;
        if (wi + 1 > tri_text_n)
            tri_text_n = wi + 1;
    }
    if (ind1 > cur_text_section->data_allocated)
        section_realloc(cur_text_section, ind1);
    write32le(cur_text_section->data + ind, c);
    ind = ind1;
}

static void TRI_JAL(unsigned rd, int slot_off)
{
    o(TRI_ENC_U(TRI_OP_JAL, slot_off, rd));   /* 宏内做符号安全取模 */
}
static void TRI_ADDI(unsigned rd, unsigned rs1, int imm7)
{
    assert(-TRI_IMM7_MAX <= imm7 && imm7 <= TRI_IMM7_MAX);
    o(TRI_ENC_I(TRI_OP_OPIMM, imm7, rs1, 0 /* ADDI funct=0 */, rd));
}
static void TRI_NOP(void)   /* ADDI zero,zero,0 */
{
    o(TRI_ENC_I(TRI_OP_OPIMM, 0, 0, 0, 0));
}
static void TRI_JALR(unsigned rd, unsigned rs1)
{
    o(TRI_ENC_I(TRI_OP_JALR, 0, rs1, 0, rd));
}
/* 布尔取反（唯一正确方式；XORI 1 是逐 trit mod-3 加，禁用） */
static void TRI_SEQZ_NOT(unsigned rd) { o(TRI_ENC_I(TRI_OP_OPIMM, 1, rd, 5, rd)); } /* SLTIU rd,rd,1 */
/* SNEZ：SLTU rd,zero,rd = (0 <u rd) = rd≠0。坑实录：曾把宏实参写成
   (0, rd)——TRI_ENC_R 第 3 参是 rs2，结果编成 SLTU rd,rd,zero ≡ 恒 0
   （NE 物化恒 0 / EQ 物化恒 1，3!=4 探针暴露）。 */
static void TRI_SNEZ(unsigned rd)     { o(TRI_ENC_R(TRI_SLTU_OP, TRI_SLTU_FUNCT2, rd, 0, TRI_SLTU_FUNCT, rd)); }

/* ---- 符号地址补丁表（类型在 tri-isa.h；LUI 绝对/ JAL 槽偏移） ---- */
#if !ONE_SOURCE
/* ONE_SOURCE=0：tri-isa.h 只给 extern 声明，真正定义落在本 TU。 */
struct tri_patch *TRI_PATCHES;
int NTP;
#endif

ST_FUNC void tri_add_patch(int kind, int text_off, Sym *sym, int addend, unsigned rd)
{
    /* 与上游 greloca 的 nocode_wanted 守卫对齐：死代码 o() 未发射，
     * text_off（ind-4/ind-8）会指向上一槽，登记即污染 return 跳转。 */
    if (nocode_wanted) return;
    /* 引用 static inline 时先建 ELF 条目：gen_inline_functions 以
       sym->c!=0 判定“被引用”，否则函数体永不生成（cstr_ccat 等 ST_INLN
       自举链接缺失的根因）。 */
    if (!sym->c && (sym->type.t & VT_INLINE))
        put_extern_sym(sym, NULL, 0, 0);
    if (!(NTP & 15)) TRI_PATCHES = tcc_realloc(TRI_PATCHES, (NTP + 16) * sizeof *TRI_PATCHES);
    TRI_PATCHES[NTP].text_off = text_off;
    TRI_PATCHES[NTP].kind = kind;
    /* Sym 存活窗口内快照名字 + elf 索引（writer 期 Sym* 悬垂实证：
       extern 声明与定义是不同 Sym（声明 c 恒 0）、static 符号 Sym 在其
       TU 后回收——垃圾 c 曾致 "symbol #1719946136"。匿名符号（字符串
       数据）无名但创建即有 elf 条目，靠 elf_idx 解析。 */
    TRI_PATCHES[NTP].elf_idx = sym->c;
    TRI_PATCHES[NTP].name = (sym->v >= SYM_FIRST_ANOM)
        ? NULL : tcc_strdup(get_tok_str(sym->v, NULL));
    TRI_PATCHES[NTP].addend = addend;
    TRI_PATCHES[NTP].rd = rd;
    NTP++;
}

static int tri_const_fits(int64_t v);
ST_FUNC void tri_add_patch_idx(int kind, int text_off, int elf_idx, int addend, unsigned rd);
/* 全局/静态/函数地址：双槽 LUI(hi13) + ADDI(lo7) 占位，writer 按
 * addr = hi*3^7 + lo（平衡分段，带借位）回填。VM 内存 1<<20 < 3^21，
 * hi ≤ 479 ✓。绝对 tryte 地址必须经此拆分——LUI 语义 = imm×3^7，
 * 单槽 LUI 直填地址是错的（f1 全局 int 踩坑）。 */
static void tri_lui_load(unsigned rr, Sym *sym, int addend)
{
    o(TRI_ENC_U(TRI_OP_LUI, 0, rr));
    o(TRI_ENC_I(TRI_OP_OPIMM, 0, rr, 0, rr));      /* ADDI rr,rr,0 占位 */
    tri_add_patch(TRI_R_LUI_ABS, ind - 8, sym, addend, rr);
}

/* 绝对地址装载（编译期已建 elf 条目：rodata 浮点常量池） */
static void tri_lui_load_idx(unsigned rr, int elf_idx, int addend)
{
    o(TRI_ENC_U(TRI_OP_LUI, 0, rr));
    o(TRI_ENC_I(TRI_OP_OPIMM, 0, rr, 0, rr));
    tri_add_patch_idx(TRI_R_LUI_ABS, ind - 8, elf_idx, addend, rr);
}

/* ---- 跳转与补丁链 ---- */
ST_FUNC void gsym_addr(int t_, int a_)
{
    uint32_t t = t_;
    while (t) {
        unsigned char *ptr = cur_text_section->data + t;
        uint32_t next = tri_text_words[t / 4];
        /* 坑实录：曾用 uint32_t 的 (a - t) 做槽差——无符号减法对后向跳转
           回绕（(64-96) → 4294967264 → /4 = 1073741816 槽），JAL 编成垃圾。
           前向（if/else、while 退出）侥幸全对，第一个后向用例（for 的
           continue 绑定 a<site）由双工具链差分套件暴露。 */
        int slot_off = (int)((a_ - (int)t) / 4);
        assert(((a_ - (int)t) & 3) == 0);
        {
            unsigned val = TRI_ENC_U(TRI_OP_JAL, slot_off, 0);
            write32le(ptr, val);
            if ((int)(t / 4) < tri_text_cap)
                tri_text_words[t / 4] = val;
        }
        t = next;
    }
}

ST_FUNC int gjmp(int t)
{
    if (nocode_wanted)
        return t;
    o(t);
    return ind - 4;
}

ST_FUNC void gjmp_addr(int a)
{
    int r = a - ind;
    assert((r & 3) == 0);
    TRI_JAL(0, r / 4);
}

/* 比较 + 条件跳转：TriRV B 型 funct BEQ0 BNE1 BLT2 BGE3 BLTU4 BGEU5。
 * invert-branch-over 技巧：发"取反比较 +1 槽"分支，跳过 gjmp 槽。
 * LE/GT/ULE/UGT 无指令：交换操作数后取反（a<=b ⟺ ¬(b<a) 等）。 */
ST_FUNC int gjmp_cond(int op, int t)
{
    int a = vtop->cmp_r & 0xff;
    int b = (vtop->cmp_r >> 8) & 0xff;
    int funct;
    switch (op) {
    case TOK_EQ:  funct = 1; break;
    case TOK_NE:  funct = 0; break;
    case TOK_LT:  funct = 3; break;
    case TOK_GE:  funct = 2; break;
    case TOK_ULT: funct = 5; break;
    case TOK_UGE: funct = 4; break;
    case TOK_LE:  funct = 2; { int x = a; a = b; b = x; } break;
    case TOK_GT:  funct = 3; { int x = a; a = b; b = x; } break;
    case TOK_ULE: funct = 4; { int x = a; a = b; b = x; } break;
    case TOK_UGT: funct = 5; { int x = a; a = b; b = x; } break;
    default: tcc_error("TriRV: bad cond op %d", op); return t;
    }
    o(TRI_ENC_S(TRI_OP_BRANCH, 2 /* 取反分支 +2 槽：越过 gjmp 槽（对齐 riscv64 的 imm=8 字节=2 槽） */, b, a, funct));
    return gjmp(t);
}

ST_FUNC int gjmp_append(int n, int t)
{
    void *p;
    if (n) {
        uint32_t n1 = n, n2;
        while ((n2 = tri_text_words[n1 / 4]))
            n1 = n2;
        p = cur_text_section->data + n1;
        write32le(p, t);
        { int off = (int)((unsigned char *)p - cur_text_section->data);
          if (off / 4 < tri_text_cap)
              tri_text_words[off / 4] = t; }
        t = n;
    }
    return t;
}

ST_FUNC void gen_fill_nops(int bytes)
{
    if ((bytes & 3))
      tcc_error("alignment of code section not multiple of 4");
    while (bytes > 0) { TRI_NOP(); bytes -= 4; }
}

static void tri_load_imm_hw(unsigned hw, tri_u128 v);   /* 定义在下方 */

/* 大帧偏移物化：T0 = s0 + off（off 超 ADDI 7-trit 窗口时用）。
 * trirv_cc 后端同款分段装载；tri-tcc spike 原先直接报错。 */
static int tri_local_base_large(int off)
{
    tri_u128 x = tri_u128_from_i64((int64_t)off);
    if ((int64_t)off < 0)
        x = tri_u128_add(x, TRI_WORD_MOD);       /* 3^40：负数取模字域 */
    tri_load_imm_hw(TRI_T1, x);
    o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T1, TRI_S0,
                TRI_ADD_FUNCT, TRI_T0));              /* ADD t0, s0, t1 */
    return TRI_T0;
}

/* ---- 地址准备：返回基址寄存器（TriRV 号），*fc 出参最终偏移 ---- */
static int tri_addr_base(SValue *sv, int forstore, int *fc)
{
    int v = sv->r & VT_VALMASK;
    *fc = (int)(int64_t)sv->c.i;
    if (sv->r & VT_SYM) {
        /* 全局/静态：LUI 占位 + 补丁；偏移并入 addend */
        tri_lui_load(TRI_T0, sv->sym, *fc);
        *fc = 0;
        return TRI_T0;
    }
    if (v == VT_LOCAL) {
        if (*fc < -TRI_IMM7_MAX || *fc > TRI_IMM7_MAX) {
            (void)tri_local_base_large(*fc);
            *fc = 0;
            return TRI_T0;
        }
        return TRI_S0;
    }
    if (v == VT_LLOCAL) {
        /* 栈槽里存的是目标指针（tcc 的“局部变量的地址在栈上”形态）。
         * 这里只做一次指针加载，得到目标地址；对目标的值加载/存储由
         * 调用方（load/store）在 base+fc 上完成。坑实录：曾在此多做一次
         * LW t0,0(t0)，于是调用方又加载一次——结构体指针成员访问多解
         * 一层引用（md->b 读成 md->b->k），tricpp 方法体全挂。
         * 大偏移：先把 s0+fc 物化进 t0，再 LW t0,0(t0) 取指针。 */
        if (*fc < -TRI_IMM7_MAX || *fc > TRI_IMM7_MAX) {
            (void)tri_local_base_large(*fc);
            o(TRI_ENC_I(TRI_OP_LOAD, 0, TRI_T0, 2, TRI_T0));    /* LW t0, 0(t0) */
        } else {
            o(TRI_ENC_I(TRI_OP_LOAD, *fc, TRI_S0, 2, TRI_T0));  /* LW t0, fc(s0) */
        }
        *fc = 0;
        return TRI_T0;
    }
    if (v < VT_CONST) {
        *fc = 0;                 /* spike：寄存器带偏移 UNSUPPORTED */
        return ireg(v);
    }
    tcc_error("TriRV spike: bad addr class %d", v);
    return 0;
}

static void tri_check_off(int fc)
{
    if (fc < -TRI_IMM7_MAX || fc > TRI_IMM7_MAX)
      tcc_error("TriRV spike: mem offset %d too large", fc);
}

/* 无 Sym 的补丁（rodata 常量池等编译期已建 elf 条目的场合） */
ST_FUNC void tri_add_patch_idx(int kind, int text_off, int elf_idx, int addend, unsigned rd)
{
    if (nocode_wanted) return;
    if (!(NTP & 15)) TRI_PATCHES = tcc_realloc(TRI_PATCHES, (NTP + 16) * sizeof *TRI_PATCHES);
    TRI_PATCHES[NTP].text_off = text_off;
    TRI_PATCHES[NTP].kind = kind;
    TRI_PATCHES[NTP].elf_idx = elf_idx;
    TRI_PATCHES[NTP].name = NULL;
    TRI_PATCHES[NTP].addend = addend;
    TRI_PATCHES[NTP].rd = rd;
    NTP++;
}

static int tri_const_fits(int64_t v) { return v >= -TRI_IMM7_MAX && v <= TRI_IMM7_MAX; }

/* 正数段装载：LUI(hi13) [+ ADDI(lo7)]；对齐 trirv_cc load_seg（非负路径） */
static void tri_load_seg_abs(unsigned rr, long long n)
{
    long long h = n / 2187, lo = n % 2187;
    const long long HALF7 = 1093;
    if (lo > HALF7) { lo -= 2187; h += 1; }
    if (h == 0) {
        if (lo) TRI_ADDI(rr, 0, (int)lo); else TRI_NOP();
    } else {
        o(TRI_ENC_U(TRI_OP_LUI, (unsigned)h, rr));
        if (lo) TRI_ADDI(rr, rr, (int)lo);
    }
}

/* 3^40（__int128 常量表达式 = 3^20·3^20）；40-trit 字域 [0,3^40) */
#define TRI_PWORD TRI_WORD_MOD

/* 2^k mod 3^40 辅助已随方案 A 退役（2026-11-22 三值本征方言：常量移位走
 * SLLI/SRLI/SRAI 单指令，k≥40 恒 0（截断商），无需任何 2^k/3^k 常量装载）。 */

/* 通用分段常量装载：把 < 3^40 的值（raw 位模式）按 2×20-trit 平衡分段装进
 * 硬件寄存器 hw。段间借位双向归一（trirv_cc load_imm128 同款），负数段经
 * SUB zero,reg 取负。修 D6：旧 LUI+ADDI 两槽路径负 hi 回绕成 LUI 正数
 * （差 k×3^20）、lo 借位只处理上界、|v|>1743392200 误报窗口溢出——全部删除，
 * 非 ADDI 常量一律走这里。 */
static void tri_load_imm_hw(unsigned hw, tri_u128 v)
{
    long long segs[4];
    int ns = 0, si;
    long long n;
    while (!tri_u128_is_zero(v)) {
        int64_t seg = (int64_t)tri_u128_to_u64(
            tri_u128_umod(v, tri_u128_from_u64(TRI_P20)));
        v = tri_u128_udiv(v, tri_u128_from_u64(TRI_P20));
        if (seg > (int64_t)(TRI_P20 / 2)) {
            seg -= TRI_P20;
            v = tri_u128_add(v, tri_u128_from_u64(1));
        }
        segs[ns++] = seg;
    }
    if (ns == 0) { TRI_NOP(); return; }
    n = segs[ns - 1];
    if (n < 0) {
        tri_load_seg_abs(hw, -n);
        o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, hw, 0, TRI_SUB_FUNCT, hw)); /* SUB hw,zero,hw */
    } else {
        tri_load_seg_abs(hw, n);
    }
    for (si = ns - 2; si >= 0; si--) {
        n = segs[si];
        if (n == 0) {
            /* 中段 0：只移位不装载不加——坑实录：曾无条件 ADD T0，而
               tri_load_seg_abs(T0,0) 是 NOP 不清 T0——T0 的残留垃圾被加进
               累加器（strtod 的 mag<=-14130 判断装 -14130=3^40-14130 两段
               含中段 0 → 判断恒错 → return 0；负多段常量首暴露）。 */
            o(TRI_ENC_I(TRI_OP_OPIMM, 20, hw, 4 /* SLLI */, hw)); /* hw *= 3^20 */
            continue;
        }
        o(TRI_ENC_I(TRI_OP_OPIMM, 20, hw, 4 /* SLLI */, hw)); /* hw *= 3^20 */
        if (n < 0) {
            tri_load_seg_abs(TRI_T0, -n);
            o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, TRI_T0, 0, TRI_SUB_FUNCT, TRI_T0));
        } else {
            tri_load_seg_abs(TRI_T0, n);
        }
        o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T0, hw, TRI_ADD_FUNCT, hw)); /* ADD hw,hw,t0 */
    }
}

/* P5：把寄存器值窄化到 n trit 值域。无符号：rem = v mod 3^n；
 * 有符号：rem >(3^n-1)/2 时减 3^n（无分支：比较结果 0/1 × 3^n）。
 * 值在 vtop 中；调用前已 gv 到整数寄存器。 */
ST_FUNC void gen_tritn_narrow(int n, int uns)
{
    tri_u128 mod = tri_u128_from_u64(1), half;
    int i, rd;
    for (i = 0; i < n; i++)
        mod = tri_u128_mul(mod, tri_u128_from_u64(3));
    half = tri_u128_udiv(tri_u128_sub(mod, tri_u128_from_u64(1)),
                         tri_u128_from_u64(2));
    gv(RC_INT);
    rd = ireg(vtop->r);
    tri_load_imm_hw(TRI_T1, mod);
    o(TRI_ENC_R(TRI_REMU_OP, TRI_REMU_FUNCT2, TRI_T1, rd,
                TRI_REMU_FUNCT, rd));          /* rd = rd mod 3^n */
    if (!uns) {
        tri_load_imm_hw(TRI_T1, half);
        o(TRI_ENC_R(TRI_SLTU_OP, TRI_SLTU_FUNCT2, rd, TRI_T1,
                    TRI_SLTU_FUNCT, TRI_T2));   /* t2 = (half < rd) */
        tri_load_imm_hw(TRI_T1, mod);
        o(TRI_ENC_R(TRI_MUL_OP, TRI_MUL_FUNCT2, TRI_T1, TRI_T2,
                    TRI_MUL_FUNCT, TRI_T2));    /* t2 *= 3^n */
        o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, TRI_T2, rd,
                    TRI_SUB_FUNCT, rd));        /* rd -= t2 */
    }
}

/* B1.1：把寄存器值窄化到 n-bit 二进制 raw（v mod 2^n）。 */
ST_FUNC void gen_binint_narrow(int n)
{
    tri_u128 mod = tri_u128_from_u64(1);
    int i, rd;
    for (i = 0; i < n; i++)
        mod = tri_u128_mul(mod, tri_u128_from_u64(2));
    gv(RC_INT);
    rd = ireg(vtop->r);
    tri_load_imm_hw(TRI_T1, mod);
    o(TRI_ENC_R(TRI_REMU_OP, TRI_REMU_FUNCT2, TRI_T1, rd,
                TRI_REMU_FUNCT, rd));
}

/* B2.0：_BinChar 窄化到 0..255。 */
ST_FUNC void gen_binchar_narrow(void)
{
    gv(RC_INT);
    tri_load_imm_hw(TRI_T1, tri_u128_from_u64(256));
    o(TRI_ENC_R(TRI_REMU_OP, TRI_REMU_FUNCT2, TRI_T1,
                ireg(vtop->r), TRI_REMU_FUNCT, ireg(vtop->r)));
}

/* 大小 -> mem funct（TriRV: 1/2/8 tryte；LBU/LHU funct3/4 零扩展，LB/LH 0/1 符号） */
static int tri_mem_funct(int size, int *ok)
{
    *ok = 1;
    switch (size) {
    case 1: return 0;
    case 2: return 1;
    case 4: return 3;   /* __tint2 档（C2 方案 A）：store 侧 funct（SW4）；load 侧在 load() 覆写为 5（LW4） */
    case TRI_UNITS_PER_WORD: return 2;
    default: *ok = 0; return 0;
    }
}

/* ---- TF40 编码（对齐 trirv_float.py TF40.encode：exp_trits=10, mant_trits=29,
 * bias=29524；ADR-01 v2）---- raw = s·3^39 + E·3^29 + M，v = ±(M/3^28)×3^(E-29524)。
 * long double 路径（arm64 宿主 = 128-bit quad，113-bit 尾数）：全 double 值域
 * 覆盖（exp3 ∈ [-678, 646]）。精确性论证：M = round(mant×3^28) 需 54 bit
 * 有效位，113-bit 中间精度的绝对误差 ≈ 1.7e16×2^-113 ≈ 2e-18 ≪ 0.5 → 非平局
 * 情形精确。已知边界（记档）：平局（a×3^(33-e) 恰为 x.5，可构造）舍入方向
 * 可能翻转——powl 误差 2^-113 下无法区分；实际常量命中概率 ~0。
 * e 边界判定可靠性：相邻 3 倍间隔 ≫ powl 相对误差；a 为 double（53-bit），
 * e>33 时 3^e 非双精度可表 → a 距边界至少 2^-53 相对 → 判定绝对可靠。 ---- */
#define TRI_TF_P_MANT   tri_u128_make(0u, 0x3e6b41437d93ULL) /* 3^29 */
#define TRI_TF_P_SIGN   tri_u128_make(0u, 0x383d9170b85ff80bULL) /* 3^39 < 2^64 */
#define TRI_TF_MAX_EXP  59048L
#define TRI_TF_BIAS     29524L

/* 整数值 double 的精确 TF40 编码（3.0 等常量不再经 log/pow 的 1ulp 误差）。 */
static tri_u128 tri_tf40_int(int64_t val)
{
    int sign = val < 0;
    uint64_t x = sign ? (uint64_t)(-val) : (uint64_t)val;
    tri_u128 p = tri_u128_from_u64(1), raw, M;
    uint64_t mul, div, r, m;
    long e = 0, E;
    int i, k = 28;
    if (!x)
        return sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
    while (tri_u128_cmpu(tri_u128_from_u64(x),
                         tri_u128_mul(p, tri_u128_from_u64(3))) >= 0) {
        p = tri_u128_mul(p, tri_u128_from_u64(3));
        e++;
    }
    if (e <= k) {
        mul = 1;
        for (i = (int)e; i < k; i++) mul *= 3;
        m = x * mul;
    } else {
        div = 1;
        for (i = k; i < (int)e; i++) div *= 3;
        m = x / div;
        r = x % div;
        if (2 * r >= div) m++;
    }
    E = e + TRI_TF_BIAS;
    if (m >= tri_u128_to_u64(TRI_TF_P_MANT)) { m /= 3; E++; }
    if (E >= TRI_TF_MAX_EXP)
        return tri_u128_add(sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0),
                            TRI_WORD_MOD);
    if (E <= 0)
        return sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
    M = tri_u128_add(
            tri_u128_make(0, m),
            tri_u128_mul(tri_u128_from_u64((uint64_t)E), TRI_TF_P_MANT));
    return tri_u128_add(sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0), M);
}

#if !defined(__TRIRV__)
/* 精确 host 回退：IEEE-754 binary64 -> TF40。
 * 53/64-bit long double 的 mx=la*3^28 会丢低位；这里直接拆 double
 * 位域（m×2^e），用 32-bit limb bignum 做 3^k 缩放与长除，舍入到
 * 29-trit 尾数。仅 host 编译使用，guest 路径仍是 raw 恒等。 */
#define TRI_BN_LIMBS 80
typedef struct { uint32_t w[TRI_BN_LIMBS]; int n; } TriBn;
static void tri_bn_zero(TriBn *a) { memset(a, 0, sizeof *a); }
static void tri_bn_trim(TriBn *a) { while (a->n > 0 && a->w[a->n - 1] == 0) a->n--; }
static void tri_bn_from_u64(TriBn *a, uint64_t v) {
    tri_bn_zero(a);
    a->w[0] = (uint32_t)v; a->w[1] = (uint32_t)(v >> 32); a->n = 2;
    tri_bn_trim(a);
}
static void tri_bn_copy(TriBn *d, const TriBn *s) { memcpy(d, s, sizeof *d); }
static int tri_bn_cmp(const TriBn *a, const TriBn *b) {
    int i;
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    for (i = a->n - 1; i >= 0; i--)
        if (a->w[i] != b->w[i]) return a->w[i] < b->w[i] ? -1 : 1;
    return 0;
}
static void tri_bn_shl(TriBn *a, int bits) {
    int words, i;
    if (bits <= 0 || a->n == 0) return;
    words = bits / 32; bits %= 32;
    if (words) {
        for (i = TRI_BN_LIMBS - 1; i >= 0; i--)
            a->w[i] = (i >= words) ? a->w[i - words] : 0;
        a->n += words; if (a->n > TRI_BN_LIMBS) a->n = TRI_BN_LIMBS;
    }
    if (bits) {
        uint32_t carry = 0;
        for (i = 0; i < a->n; i++) {
            uint32_t nw = (a->w[i] << bits) | carry;
            carry = a->w[i] >> (32 - bits);
            a->w[i] = nw;
        }
        if (carry && a->n < TRI_BN_LIMBS) a->w[a->n++] = carry;
    }
    tri_bn_trim(a);
}
static void tri_bn_mul3(TriBn *a) {
    uint64_t carry = 0; int i;
    for (i = 0; i < a->n; i++) {
        uint64_t x = (uint64_t)a->w[i] * 3 + carry;
        a->w[i] = (uint32_t)x; carry = x >> 32;
    }
    if (carry && a->n < TRI_BN_LIMBS) a->w[a->n++] = (uint32_t)carry;
}
static void tri_bn_mul3n(TriBn *a, int n) { while (n-- > 0) tri_bn_mul3(a); }
static void tri_bn_sub(TriBn *a, const TriBn *b) {
    int64_t borrow = 0; int i;
    for (i = 0; i < a->n; i++) {
        int64_t x = (int64_t)a->w[i] - (i < b->n ? b->w[i] : 0) - borrow;
        borrow = x < 0; a->w[i] = (uint32_t)(x + (borrow << 32));
    }
    tri_bn_trim(a);
}
static int tri_bn_bitlen(const TriBn *a) {
    uint32_t top; int b = 0;
    if (a->n == 0) return 0;
    top = a->w[a->n - 1];
    while (top) { b++; top >>= 1; }
    return (a->n - 1) * 32 + b;
}
static int tri_bn_bit(const TriBn *a, int i) {
    if (i < 0 || i / 32 >= a->n) return 0;
    return (a->w[i / 32] >> (i % 32)) & 1;
}
/* 正 N/D 四舍五入（半上）；商预期 <= 3^29，返回 uint64。 */
static uint64_t tri_bn_div_round(const TriBn *N, const TriBn *D) {
    TriBn rem, tmp; uint64_t q = 0; int i, bl = tri_bn_bitlen(N);
    tri_bn_zero(&rem);
    for (i = bl - 1; i >= 0; i--) {
        tri_bn_shl(&rem, 1);
        if (tri_bn_bit(N, i)) {
            rem.w[0] |= 1;
            if (rem.n == 0) rem.n = 1;
        }
        tri_bn_trim(&rem);
        if (tri_bn_cmp(&rem, D) >= 0) {
            tri_bn_sub(&rem, D);
            if (i < 64) q |= (uint64_t)1 << i;
        }
    }
    tri_bn_copy(&tmp, &rem); tri_bn_shl(&tmp, 1);
    if (tri_bn_cmp(&tmp, D) >= 0) q++;
    return q;
}
/* v = m*2^e2（m>0）；与 3^k 比较。 */
static int tri_bin64_cmp_pow3(uint64_t m, int e2, long k) {
    TriBn N, D, L, R;
    tri_bn_from_u64(&N, m); tri_bn_from_u64(&D, 1);
    if (e2 >= 0) tri_bn_shl(&N, e2); else tri_bn_shl(&D, -e2);
    tri_bn_copy(&L, &N); tri_bn_copy(&R, &D);
    if (k >= 0) tri_bn_mul3n(&R, (int)k); else tri_bn_mul3n(&L, (int)-k);
    return tri_bn_cmp(&L, &R);
}
static tri_u128 tri_tf40_bin64_exact(double v) {
    union { double d; uint64_t u; } bits;
    uint64_t frac, m;
    int exp, e2, sign = 0;
    long e3, k;
    TriBn N, D;
    uint64_t M, mant29 = tri_u128_to_u64(TRI_TF_P_MANT);
    long E;
    bits.d = v;
    sign = (bits.u >> 63) != 0;
    exp = (int)((bits.u >> 52) & 0x7ff);
    frac = bits.u & ((1ULL << 52) - 1);
    if (exp == 0) { m = frac; e2 = -1074; }
    else { m = frac | (1ULL << 52); e2 = exp - 1075; }
    if (!m) return sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
    {
        double av = sign ? -v : v;
        int fe;
        double f = frexp(av, &fe);
        e3 = (long)floor(((double)(fe - 1) + log2(f)) / log2(3.0));
        while (tri_bin64_cmp_pow3(m, e2, e3) < 0) e3--;
        while (tri_bin64_cmp_pow3(m, e2, e3 + 1) >= 0) e3++;
    }
    k = 28 - e3;
    tri_bn_from_u64(&N, m); tri_bn_from_u64(&D, 1);
    if (e2 >= 0) tri_bn_shl(&N, e2); else tri_bn_shl(&D, -e2);
    if (k >= 0) tri_bn_mul3n(&N, (int)k); else tri_bn_mul3n(&D, (int)-k);
    M = tri_bn_div_round(&N, &D);
    E = e3 + TRI_TF_BIAS;
    if (M >= mant29) { M /= 3; E++; }
    if (E >= TRI_TF_MAX_EXP)
        return tri_u128_add(sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0),
                            tri_u128_mul(tri_u128_from_u64((uint64_t)TRI_TF_MAX_EXP), TRI_TF_P_MANT));
    if (E <= 0) return sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
    return tri_u128_add(sign ? TRI_TF_P_SIGN : tri_u128_make(0, 0),
        tri_u128_add(tri_u128_mul(tri_u128_from_u64((uint64_t)E), TRI_TF_P_MANT),
                     tri_u128_from_u64(M)));
}
#endif

ST_FUNC tri_u128 tri_tf40_raw(double v)
{
#if !defined(__TRIRV__) && __LDBL_MANT_DIG__ < 53
#error "tri_tf40_raw host path needs >=53-bit long double; use a binary64+ host"
#endif
/* Host 路径统一走精确 binary64 位拆解（tri_tf40_bin64_exact），
 * 不再依赖 long double 宽度；旧 long double 代码仅保留作历史对照，
 * 运行时不可达。guest 路径仍是 TF40 raw 恒等。 */
#ifdef __TRIRV__
    /* guest 的 double 就是 TF40 raw（8 tryte）：编码恒等，直接返回。
     * 不再做任何浮点归一化/舍入，因此编码器自身不依赖 3.0/0.5 等
     * 浮点常量，彻底断开“常量池跨代漂移”的反馈环。 */
    {
        /* raw 是 9 个 base-243 tryte，不是 64-bit 位模式。旧 union/2^64
           只保留低 64 位，raw >= 2^64 的大常量（100.5/1e8）被截成 0。
           按 8 字节累加，任何 TF40 raw 都完整保留。 */
        const unsigned char *p = (const unsigned char *)&v;
        tri_u128 r = tri_u128_from_u64(0);
        int i;
        /* p[0] 是低 tryte；Horner 必须从最高字节往低走。 */
        for (i = TRI_UNITS_PER_WORD - 1; i >= 0; i--)
            r = tri_u128_add(tri_u128_mul(r, tri_u128_from_u64(243)),
                             tri_u128_from_u64(p[i]));
        return r;
    }
#else

    tri_u128 base = tri_u128_mul(tri_u128_from_u64((uint64_t)TRI_TF_MAX_EXP),
                                 TRI_TF_P_MANT);
#if !defined(__TRIRV__)
    if (isnan(v))
        return tri_u128_add(base, tri_u128_from_u64(1));
    if (isinf(v))
        return tri_u128_add(v < 0 ? TRI_TF_P_SIGN : tri_u128_make(0, 0), base);
    if (v == 0.0)
        return signbit(v) ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
    return tri_tf40_bin64_exact(v);
#endif
    long double lim;
    if (isnan(v))
        return tri_u128_add(base, tri_u128_from_u64(1));
    if (isinf(v))
      return tri_u128_add(v < 0 ? TRI_TF_P_SIGN : tri_u128_make(0, 0), base);
    if (v == 0.0)
      return signbit(v) ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
    /* 2^63 边界用整数常量转 float（精确），避免依赖浮点字面量解析：
       guest strtold 对大十进制字面量有 1–16 ulp 误差，曾使该常量逐代
       漂移（stage2 rodata 变 inf/0）并引发 miscompile。 */
    lim = (long double)(-9223372036854775807LL - 1);
    if ((long double)v >= lim && (long double)v < -lim
        && (double)(int64_t)v == v)
      return tri_tf40_int((int64_t)v);
    {
        int s = v < 0;
        long double la = s ? -(long double)v : (long double)v;
        long e = 0, E;
        long double mx;
        uint64_t M;
        /* 三进制归一化：guest TF40 下 ÷3/×3 是精确的指数移位；
           不调用 logl/powl/floorl，也不嵌入 ln3/2^63 等浮点常量，
           因此同一解析值在各代编译器得到同一 raw（自举常量稳定）。 */
        while (la >= 3.0L) { la /= 3.0L; e++; }
        while (la < 1.0L)  { la *= 3.0L; e--; }
        /* 一次乘 3^28（22876792454961 < 2^53，整数常量→float 精确）。
           坑实录：写成 33 次 `mx *= 3.0L` 时宿主 binary64 每步舍入累积，
           全局 double g=2.5 被编码成 2.5-ε，`(int)(g*2)` 得 4（门禁实证）。 */
        mx = la * (long double)22876792454961ULL;
        M = (uint64_t)(mx + 0.5L);          /* mx>0：截断即 floor */
        E = e + TRI_TF_BIAS;
        if (M >= tri_u128_to_u64(TRI_TF_P_MANT)) { M /= 3; E += 1; }
        if (E >= TRI_TF_MAX_EXP)
          return tri_u128_add(s ? TRI_TF_P_SIGN : tri_u128_make(0, 0), base);
        if (E <= 0) return s ? TRI_TF_P_SIGN : tri_u128_make(0, 0);
        return tri_u128_add(
            tri_u128_add(s ? TRI_TF_P_SIGN : tri_u128_make(0, 0),
                         tri_u128_mul(tri_u128_from_u64((uint64_t)E),
                                      TRI_TF_P_MANT)),
            tri_u128_from_u64(M));
    }
#endif
}

/* 浮点常量 → rodata 8 tryte（base-243），返回 elf 符号索引（LUI 补丁用） */
static int tri_tf40_rodata(double v)
{
    tri_u128 raw = tri_tf40_raw(v);
    int roff = rodata_section->data_offset;
    unsigned char *p = section_ptr_add(rodata_section, TRI_UNITS_PER_WORD);
    int k;
    for (k = 0; k < TRI_UNITS_PER_WORD; k++) {
        p[k] = (unsigned char)tri_u128_to_u64(
            tri_u128_umod(raw, tri_u128_from_u64(TRI_UNIT_VALUES)));
        raw = tri_u128_udiv(raw, tri_u128_from_u64(TRI_UNIT_VALUES));
    }
    return put_elf_sym(symtab_section, roff, TRI_UNITS_PER_WORD, 0, 0,
                       rodata_section->sh_num, NULL);
}

ST_FUNC void load(int r, SValue *sv)
{
    int fr = sv->r, v = fr & VT_VALMASK;
    /* fc 初值 = 跳转链头（VT_JMP 的链头在 c.i，tccgen vset_VT_JMP）。
       坑实录：曾不初始化——VT_JMP 物化 gsym(fc) 用到未初始化栈值
       （(a&&a<5) 取值探针 SIGTRAP；对齐上游 riscv64-gen.c `int fc = sv->c.i`）。 */
    int fc = (int)(int64_t)sv->c.i, base, funct, ok;
    unsigned rr = is_ireg(r) ? ireg(r) : freg(r);
    int bt = sv->type.t & VT_BTYPE;
    int align, size = type_size(&sv->type, &align);

    if (bt == VT_FLOAT || bt == VT_DOUBLE || bt == VT_LDOUBLE) {
        /* F 扩展（TF40）：LVAL → FLW fd,fc(base)；常量 → TF40 raw 编码进
           rodata（8 tryte base-243）后 LUI t0 + FLW（TriRV 无 FMOV-imm，
           上游 riscv64 同款常量池形态）。FLW/FSW 搬 raw 与档位无关。 */
        if (fr & VT_LVAL) {
            base = tri_addr_base(sv, 0, &fc);
            tri_check_off(fc);
            o(TRI_ENC_I(TRI_FLW_OP, fc, base, 1, rr));   /* FLW fd,fc(base) */
            return;
        }
        if (v == VT_CONST) {
            double d;
            int idx;
            if (bt == VT_FLOAT) d = sv->c.f;
            else if (bt == VT_DOUBLE) d = sv->c.d;
            else d = (double)sv->c.ld;
            idx = tri_tf40_rodata(d);
            tri_lui_load_idx(TRI_T0, idx, 0);
            o(TRI_ENC_I(TRI_FLW_OP, 0, TRI_T0, 1, rr));  /* FLW fd,0(t0) */
            return;
        }
        if (v < VT_CONST) {
            /* freg→freg：TriRV 无 FMOV，经 0(sp) 暂存一槽。 */
            int sr = freg(v);
            o(TRI_ENC_S(TRI_FSW_OP, 0, sr, TRI_SP, 3));
            o(TRI_ENC_I(TRI_FLW_OP, 0, TRI_SP, 1, rr));
            return;
        }
        tcc_error("TriRV: float load class %d", v);
        return;
    }

    if (fr & VT_LVAL) {
        if (bt == VT_PTR || bt == VT_FUNC)
          size = PTR_SIZE;
        funct = tri_mem_funct(size, &ok);
        if (!ok) tcc_error("TriRV spike: bad load size %d", size);
        base = tri_addr_base(sv, 0, &fc);
        tri_check_off(fc);
        {
            unsigned funct_l = funct;
            if (size == 1) funct_l = (sv->type.t & VT_UNSIGNED) ? 3 : 0;  /* LBU/LB */
            else if (size == 2) funct_l = (sv->type.t & VT_UNSIGNED) ? 4 : 1; /* LHU/LH */
            else if (size == 4) funct_l = 5;  /* LW4（__tint2 档）：20-trit 半阈值符号扩展 */
            o(TRI_ENC_I(TRI_OP_LOAD, fc, base, funct_l, rr));
        }
        return;
    }
    if ((fr & VT_BIGLIT) && v == VT_CONST) {
        tri_load_imm_hw(rr, tri_biglit_get((int)sv->c.i));
        return;
    }
    if (v == VT_CONST) {
        if (fr & VT_SYM) {
            tri_lui_load(rr, sv->sym, (int)(int64_t)sv->c.i);
            return;
        }
        if (!((sv->type.t & VT_BININT)
              && (uint64_t)sv->c.i > (uint64_t)INT64_MAX)
            && !((sv->type.t & VT_UNSIGNED)
              && (uint64_t)sv->c.i > (uint64_t)INT64_MAX)
            && tri_const_fits((int64_t)sv->c.i)) {
            TRI_ADDI(rr, 0, (int)(int64_t)sv->c.i);
        } else {
            /* 其余一律走 2×20-trit 平衡分段（tri_load_imm_hw）。
               坑实录 1：CValue.i 是 uint64_t（tcc.h CValue 联合），裸写
               `sv->c.i >= -(int64_t)2147483647` 触发 usual arithmetic
               conversions——负常量转巨大无符号数，条件恒 FALSE。比较必须
               显式 (int64_t) 转换。
               坑实录 2（D6）：旧 LUI+ADDI 两槽路径负 hi 回绕成 LUI 正数
               （差 k×3^20）、lo 借位只处理上界（lo<-1093 不归一）、
               |v|>1743392200 误报窗口溢出（int x=-1300 断言 / x=2000000007
               编译错探针暴露）——统一删除，负数 = 3^40+v 转正分段。 */
            tri_u128 x;
            if (sv->type.t & VT_BININT) {
                /* _BinInt 常量本身就是二进制 raw（含 2^63..2^64-1），
                   不能按有符号负数加 3^40。 */
                if (getenv("TRV_BIDBG")) fprintf(stderr,"[bidbg] VT_CONST BININT c.i=%lld(0x%llx) width=%d\n",(long long)sv->c.i,(unsigned long long)sv->c.i,binint_width(sv->type.t));
                x = tri_u128_from_u64((uint64_t)sv->c.i);
            } else if (sv->type.t & VT_UNSIGNED) {
                /* 无符号 64-bit 常量高半区（2^63..2^64-1）必须按正
                   raw 物化；旧路径 (int64_t)c.i 为负会误加 3^40。 */
                x = tri_u128_from_u64((uint64_t)sv->c.i);
            } else {
                x = tri_u128_from_i64((int64_t)sv->c.i);
                if ((int64_t)sv->c.i < 0)
                    x = tri_u128_add(x, TRI_PWORD);  /* 负数 → 3^40+v */
            }
            tri_load_imm_hw(rr, x);
        }
        return;
    }
    if (v == VT_LOCAL || v == VT_LLOCAL) {
        base = tri_addr_base(sv, 0, &fc);
        tri_check_off(fc);
        TRI_ADDI(rr, base, fc);
        return;
    }
    if (v < VT_CONST) {
        /* reg-reg move：ADDI rr, src, 0 */
        TRI_ADDI(rr, ireg(v), 0);
        return;
    }
    if (v == VT_CMP) {
        /* 比较物化：全部经 SLT/SLTU + SLTIU-取反（三进制语义红线） */
        int op = vtop->cmp_op;
        int a = vtop->cmp_r & 0xff;
        int b = (vtop->cmp_r >> 8) & 0xff;
        int swap, notafter;
        /* 归一：GE/LE/GT/UGT/UGE/ULE → SLT/SLTU + 可选取反。
           SLT rd,rs1,rs2 = (rs1<rs2)；swap 表示 rs1/rs2 互换。
           坑实录：旧表 GT(0,1)/GE(1,1)/LE(1,0) 把 GT 物化成 a>=b、GE 成
           a<=b、LE 成 a>b（3>3→1 / 3>=4→1 / 4<=3→1 探针暴露）。 */
        switch (op) {
        case TOK_LT:  swap = 0, notafter = 0; goto do_slt;
        case TOK_GT:  swap = 1, notafter = 0; goto do_slt;   /* a>b ⟺ SLT b,a */
        case TOK_GE:  swap = 0, notafter = 1; goto do_slt;   /* a>=b ⟺ ¬(a<b) */
        case TOK_LE:  swap = 1, notafter = 1; goto do_slt;   /* a<=b ⟺ ¬(b<a) */
        do_slt:
            o(TRI_ENC_R(TRI_SLT_OP, TRI_SLT_FUNCT2, swap ? a : b, swap ? b : a, TRI_SLT_FUNCT, rr)); /* SLT */
            if (notafter) TRI_SEQZ_NOT(rr);
            break;
        case TOK_ULT: swap = 0, notafter = 0; goto do_sltu;
        case TOK_UGT: swap = 1, notafter = 0; goto do_sltu;
        case TOK_UGE: swap = 0, notafter = 1; goto do_sltu;
        case TOK_ULE: swap = 1, notafter = 1; goto do_sltu;
        do_sltu:
            o(TRI_ENC_R(TRI_SLTU_OP, TRI_SLTU_FUNCT2, swap ? a : b, swap ? b : a, TRI_SLTU_FUNCT, rr)); /* SLTU */
            if (notafter) TRI_SEQZ_NOT(rr);
            break;
        case TOK_NE:
            /* 坑实录：此处曾裸写 (TRI_OP_OP, 0, b, a, 1, rr)——funct=1 是
               SLL 不是 SUB（gen_opil 主路径 77fe1128 修过，此处漏改）。
               一律走 tri-isa.h 生成宏（单一真相源）。 */
            o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, b, a, TRI_SUB_FUNCT, rr)); /* SUB rr,a,b */
            TRI_SNEZ(rr);
            break;
        case TOK_EQ:
            o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, b, a, TRI_SUB_FUNCT, rr));
            TRI_SNEZ(rr);
            TRI_SEQZ_NOT(rr);
            break;
        default: tcc_error("TriRV: bad cmp op");
        }
        return;
    }
    if ((v & ~1) == VT_JMP) {
        int tval = v & 1;
        assert(is_ireg(r));
        TRI_ADDI(rr, 0, tval);
        gjmp_addr(ind + 8);
        gsym(fc);
        TRI_ADDI(rr, 0, tval ^ 1);
        return;
    }
    tcc_error("TriRV spike: load class %d", v);
}

ST_FUNC void store(int r, SValue *sv)
{
    int fr = sv->r & VT_VALMASK;
    int fc, base, funct, ok;
    unsigned rr = is_ireg(r) ? ireg(r) : freg(r);
    int bt = sv->type.t & VT_BTYPE;
    int align, size = type_size(&sv->type, &align);

    if (bt == VT_FLOAT || bt == VT_DOUBLE || bt == VT_LDOUBLE) {
        base = tri_addr_base(sv, 1, &fc);
        tri_check_off(fc);
        o(TRI_ENC_S(TRI_FSW_OP, fc, rr, base, 3));   /* FSW fs2,fc(base) */
        return;
    }
    if (bt == VT_STRUCT)
      tcc_error("TriRV spike: store(struct)");
    if (size > XLEN) tcc_error("TriRV spike: large store %d", size);
    assert(sv->r & VT_LVAL);
    funct = tri_mem_funct(size, &ok);
    if (!ok) tcc_error("TriRV spike: bad store size %d", size);
    base = tri_addr_base(sv, 1, &fc);
    tri_check_off(fc);
    o(TRI_ENC_S(TRI_OP_STORE, fc, rr, base, funct));
}

/* ---- 调用 ABI 辅助（2026-11-30 T1/T2，对齐 trirv_cc） ----
 * 参数槽一律 8 tryte；显式实参按声明序进参数块（块内索引不含隐藏 sret）；
 * t6 = 块基址；返回 struct 走隐藏 a0（sret）。 */
static void tri_addr_s0(int off, int dst)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        TRI_ADDI(dst, TRI_S0, off);
    } else {
        tri_u128 x = tri_u128_from_i64((int64_t)off);
        if ((int64_t)off < 0)
            x = tri_u128_add(x, TRI_WORD_MOD);       /* 3^40：负数取模字域 */
        tri_load_imm_hw(TRI_T1, x);
        o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T1, TRI_S0,
                    TRI_ADD_FUNCT, dst));
    }
}

static void tri_store_s0(int off, int reg, int funct)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_S(TRI_OP_STORE, off, reg, TRI_S0, funct));
    } else {
        tri_addr_s0(off, TRI_T2);
        o(TRI_ENC_S(TRI_OP_STORE, 0, reg, TRI_T2, funct));
    }
}

/* s0+dst_off 起的本地对象，从 src_reg 指向的源逐 8-tryte 字拷入。
 * src_reg 会被推进（调用方此后不再需要该实参寄存器）。 */
static void tri_fstore_s0(int off, int freg)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_S(TRI_FSW_OP, off, freg, TRI_S0, 3));
    } else {
        tri_addr_s0(off, TRI_T2);
        o(TRI_ENC_S(TRI_FSW_OP, 0, freg, TRI_T2, 3));
    }
}

static void tri_copy_s0(int dst_off, int src_reg, int bytes)
{
    int words = (bytes + XLEN - 1) / XLEN;
    tri_addr_s0(dst_off, TRI_T2);
    for (int i = 0; i < words; i++) {
        o(TRI_ENC_I(TRI_OP_LOAD, 0, src_reg, 2, TRI_T1));
        o(TRI_ENC_S(TRI_OP_STORE, 0, TRI_T1, TRI_T2, 2));
        TRI_ADDI(src_reg, src_reg, XLEN);
        TRI_ADDI(TRI_T2, TRI_T2, XLEN);
    }
}

/* 调用前后抬/落 sp（参数块在 [sp, sp+n)）。 */
static void tri_sp_adjust(long long n)
{
    if (n == 0)
        return;
    if (n >= -TRI_IMM7_MAX && n <= TRI_IMM7_MAX) {
        TRI_ADDI(TRI_SP, TRI_SP, (int)n);
    } else {
        tri_u128 x = tri_u128_from_i64((int64_t)(n < 0 ? -n : n));
        tri_load_imm_hw(TRI_T1, x);
        if (n < 0)
            o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, TRI_T1, TRI_SP,
                        TRI_SUB_FUNCT, TRI_SP));
        else
            o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T1, TRI_SP,
                        TRI_ADD_FUNCT, TRI_SP));
    }
}

/* sp + off 物化到 rd（off 可负；超 7-trit 窗用 40-trit 补码）。 */
static void tri_sp_addr(int rd, long long off)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        TRI_ADDI(rd, TRI_SP, (int)off);
    } else {
        tri_u128 x = tri_u128_from_i64((int64_t)off);
        if (off < 0)
            x = tri_u128_add(x, TRI_WORD_MOD);
        tri_load_imm_hw(TRI_T0, x);
        o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, rd, TRI_SP,
                    TRI_ADD_FUNCT, TRI_T0));
    }
}

static void tri_store_sp(int off, int reg)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_S(TRI_OP_STORE, off, reg, TRI_SP, 2));
    } else {
        tri_sp_addr(TRI_T0, off);
        o(TRI_ENC_S(TRI_OP_STORE, 0, reg, TRI_T0, 2));
    }
}

static void tri_fstore_sp(long long off, int freg)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_S(TRI_FSW_OP, (int)off, freg, TRI_SP, 3));
    } else {
        tri_sp_addr(TRI_T0, off);
        o(TRI_ENC_S(TRI_FSW_OP, 0, freg, TRI_T0, 3));
    }
}

static void tri_load_t6(int rd, int off)
{
    if (off >= 0 && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_I(TRI_OP_LOAD, off, TRI_T6, 2, rd));
    } else {
        tri_load_imm_hw(TRI_T1, tri_u128_from_i64((int64_t)off));
        o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T1, TRI_T6,
                    TRI_ADD_FUNCT, TRI_T0));
        o(TRI_ENC_I(TRI_OP_LOAD, 0, TRI_T0, 2, rd));
    }
}

static void tri_load_sp(int rd, int off)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_I(TRI_OP_LOAD, off, TRI_SP, 2, rd));
    } else {
        tri_sp_addr(TRI_T0, off);
        o(TRI_ENC_I(TRI_OP_LOAD, 0, TRI_T0, 2, rd));
    }
}

static void tri_fload_sp(int rd, long long off)
{
    if (off >= -TRI_IMM7_MAX && off <= TRI_IMM7_MAX) {
        o(TRI_ENC_I(TRI_FLW_OP, (int)off, TRI_SP, 1, rd));
    } else {
        tri_sp_addr(TRI_T0, off);
        o(TRI_ENC_I(TRI_FLW_OP, 0, TRI_T0, 1, rd));
    }
}

/* ---- 函数序/跋（向上帧：保存槽 @S/S+9；s0=S+d+18；序言回填 20 槽） ---- */
static int func_sub_sp_offset, num_va_regs, func_va_list_ofs;
static int vla_base_pending;

ST_FUNC void gfunc_prolog(Sym *func_sym)
{
    CType *func_type = &func_sym->type;
    Sym *sym;
    int align, areg = 0, param_addr, pidx = 0;

    sym = func_type->ref;
    loc = -(2 * XLEN);
    vla_base_pending = 0;
    func_sub_sp_offset = ind;
    ind += 20 * 4;                               /* 预留 20 槽（epilog 回填；大帧物化需要） */

    /* sret：返回 struct（任意大小，对齐 trirv_cc）或 >40-trit 返回对象
       走隐藏 a0；显式参数寄存器窗口整体后移一位（a1..a7）。 */
    if ((func_vt.t & VT_BTYPE) == VT_STRUCT ||
        type_size(&func_vt, &align) > XLEN) {
        loc -= XLEN;
        func_vc = loc;
        tri_store_s0(loc, TRI_A0, 2);             /* SW a0,loc(s0) 隐藏返回指针 */
        areg++;
    }
    while ((sym = sym->next) != NULL) {
        CType *type = &sym->type;
        int is_struct = (type->t & VT_BTYPE) == VT_STRUCT;
        int size;
        if (type->t & VT_ARRAY) {
            type = &char_pointer_type;
            is_struct = 0;
        }
        size = type_size(type, &align);
        if (is_struct) {
            /* 按值传参：aN / 参数块槽里是源地址，逐 8-tryte 字拷入本地
               副本。此后就是普通 struct 局部变量，修改与调用方隔离。 */
            int csize = ((size + XLEN - 1) / XLEN) * XLEN;
            int src;
            loc -= csize;
            param_addr = loc;
            if (areg < 8) {
                src = 10 + areg;
            } else {
                tri_load_t6(TRI_T0, pidx * XLEN);
                src = TRI_T0;
            }
            tri_copy_s0(param_addr, src, csize);
            gfunc_set_param(sym, param_addr, 0);
        } else {
            int pbt = type->t & VT_BTYPE;
            if (size > XLEN) size = XLEN;
            loc -= XLEN;
            param_addr = loc;
            if (areg < 8) {
                if (pbt == VT_FLOAT || pbt == VT_DOUBLE || pbt == VT_LDOUBLE)
                    tri_fstore_s0(param_addr, areg);          /* FSW faX */
                else
                    tri_store_s0(param_addr, 10 + areg, 2);   /* SW aX */
            } else {
                /* 第 9 个及以后：参数块槽（块内索引=显式参数序号，不含
                   隐藏 sret）。浮点也按 8-tryte raw 搬运，保位型。 */
                tri_load_t6(TRI_T0, pidx * XLEN);
                tri_store_s0(param_addr, TRI_T0, 2);
            }
            gfunc_set_param(sym, param_addr, 0);
        }
        areg++;
        pidx++;
    }
    /* 变参：调用方总建参数块并把 t6 指向显式参数 0。va_list 槽存首变参
       地址 = t6 + nfixed*8；va_arg 取后 +8（与 trirv_cc 同向）。 */
    func_va_list_ofs = 0;
    num_va_regs = 0;
    if (func_var) {
        int off = pidx * XLEN;
        loc -= XLEN;
        func_va_list_ofs = loc;
        if (off <= TRI_IMM7_MAX)
            TRI_ADDI(TRI_T0, TRI_T6, off);
        else {
            tri_load_imm_hw(TRI_T1, tri_u128_from_i64((int64_t)off));
            o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T1, TRI_T6,
                        TRI_ADD_FUNCT, TRI_T0));
        }
        tri_store_s0(func_va_list_ofs, TRI_T0, 2);
    }
}

ST_FUNC int gfunc_sret(CType *vt, int variadic, CType *ret,
                       int *ret_align, int *regsize)
{
    int align, size = type_size(vt, &align);
    *ret_align = 1; *regsize = XLEN;
    /* 方言 ABI：所有 struct 返回一律 sret（隐藏 a0 指针），与 trirv_cc
       的 FUNC_SRET 判定一致；不能因 size<=9 改走寄存器返回，否则两列
       struct 返回 ABI 分叉。 */
    if ((vt->t & VT_BTYPE) == VT_STRUCT)
      return 0;
    if (size > XLEN)
      return 0;
    ret->t = vt->t & (VT_BTYPE | VT_UNSIGNED);
    ret->ref = NULL;
    return 1;
}

ST_FUNC void arch_transfer_ret_regs(int aftercall)
{
    tcc_error("TriRV spike: arch_transfer_ret_regs");
}

ST_FUNC void gfunc_epilog(void)
{
    int d, saved_ind;
    long long total;

    d = ((-loc + XLEN - 1) / XLEN) * XLEN;       /* 字对齐帧大小 */
    total = (long long)d + 2 * XLEN;             /* 帧 + 保存槽（s0@0,ra@XLEN） */

    /* 向上栈：s0 = 旧 sp + d + 18；局部/形参 s0+负偏移落在帧内。
       epilog：sp = s0 - (d+18) = 旧 sp，恢复 s0/ra 后返回。 */
    if (total <= TRI_IMM7_MAX) {
        TRI_ADDI(TRI_SP, TRI_S0, -(int)total);
    } else {
        tri_load_imm_hw(TRI_T1, tri_u128_from_i64((int64_t)total));
        o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, TRI_T1, TRI_S0,
                    TRI_SUB_FUNCT, TRI_SP));
    }
    o(TRI_ENC_I(TRI_OP_LOAD, XLEN, TRI_SP, 2, TRI_RA));    /* LW ra,XLEN(sp) */
    o(TRI_ENC_I(TRI_OP_LOAD, 0, TRI_SP, 2, TRI_S0));      /* LW s0,0(sp) */
    TRI_JALR(0, TRI_RA);

    saved_ind = ind;
    ind = func_sub_sp_offset;
    int pstart = ind;
    if (total <= TRI_IMM7_MAX) {
        o(TRI_ENC_S(TRI_OP_STORE, 0, TRI_S0, TRI_SP, 2));  /* SW s0,0(sp) */
        o(TRI_ENC_S(TRI_OP_STORE, XLEN, TRI_RA, TRI_SP, 2));  /* SW ra,XLEN(sp) */
        TRI_ADDI(TRI_S0, TRI_SP, (int)total);              /* s0 = S+d+18 */
        TRI_ADDI(TRI_SP, TRI_SP, d);                       /* sp = S+d */
    } else {
        /* 大帧：先存 s0/ra，再物化帧顶 S+d */
        tri_load_imm_hw(TRI_T1, tri_u128_from_i64((int64_t)d));
        o(TRI_ENC_S(TRI_OP_STORE, 0, TRI_S0, TRI_SP, 2));
        o(TRI_ENC_S(TRI_OP_STORE, XLEN, TRI_RA, TRI_SP, 2));
        o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, TRI_T1, TRI_SP,
                    TRI_ADD_FUNCT, TRI_T0));               /* t0 = S+d */
        TRI_ADDI(TRI_SP, TRI_T0, 0);                       /* sp = S+d */
        TRI_ADDI(TRI_S0, TRI_T0, 2 * XLEN);                /* s0 = S+d+2*XLEN */
    }
    while (ind - pstart < 20 * 4) TRI_NOP();
    ind = saved_ind;
}

/* ---- 调用 ---- */
static void gcall_or_jmp(int docall)
{
    int tr = docall ? TRI_RA : TRI_T0;
    if ((vtop->r & (VT_VALMASK | VT_LVAL)) == VT_CONST &&
        (vtop->r & VT_SYM)) {
        o(TRI_ENC_U(TRI_OP_JAL, 0, tr));
        tri_add_patch(TRI_R_JAL_SLOT, ind - 4, vtop->sym, (int)(int64_t)vtop->c.i, tr);
    } else if (vtop->r < VT_CONST) {
        TRI_JALR(tr, ireg(vtop->r));
    } else {
        int r = TREG_RA;
        load(r, vtop);
        if (tr == (unsigned)ireg(r)) {
            /* JALR 先写 rd 后读 rs1（双 VM 语义）：rd==rs1 跳到旧 pc+1 槽
               （fp()/gfp() 函数指针探针 exit=0≠7 暴露）。目标经 ra 装载
               时改道 t0。 */
            TRI_ADDI(TRI_T0, TRI_RA, 0);
            TRI_JALR(TRI_RA, TRI_T0);
        } else {
            TRI_JALR(tr, ireg(r));
        }
    }
}

extern int tri_host_c_mode;   /* tccgen.c 定义（S2/B1 HOST_C TU 位运算语义） */
ST_FUNC void gfunc_call(int nb_args)
{
    int i, s, abase = 0, hidden = 0, nreg, explicit_n, need_block, block_bytes = 0;
    Sym *fs = vtop[-nb_args].type.ref;
    int variadic = 0;
    int *is_float = tcc_malloc((nb_args + 1) * sizeof(int));

    if (fs) {
        variadic = (fs->f.func_type == FUNC_ELLIPSIS);
        if ((fs->type.t & VT_BTYPE) == VT_STRUCT) {
            hidden = 1;                 /* 所有 struct 返回走隐藏 a0（sret） */
            abase = 1;
        }
    }
    nreg = 8 - abase;                   /* 显式实参的寄存器窗口 */
    explicit_n = nb_args - hidden;
    if (explicit_n < 0)
        explicit_n = 0;
    need_block = variadic || explicit_n > nreg;
    block_bytes = need_block ? explicit_n * XLEN : 0;

    for (i = 0; i < nb_args; i++) {
        int bt = vtop[-nb_args + 1 + i].type.t & VT_BTYPE;
        is_float[i] = (bt == VT_FLOAT || bt == VT_DOUBLE || bt == VT_LDOUBLE);
    }

    /* 向上栈：参数块放在当前 sp 之上 [S, S+block)，sp 抬到块顶；
       被调方帧继续向上，不会覆盖块。块基址相对 sp 为 -block_bytes。 */
    int block_off = -block_bytes;
    if (block_bytes)
        tri_sp_adjust(block_bytes);

    for (i = 0; i < nb_args; i++) {
        int ii = nb_args - 1 - i;        /* 本次装载 arg_ii（逆序，隐藏 sret 最后） */
        int abt;
        vrotb(i + 1);
        abt = vtop->type.t & VT_BTYPE;
        if (hidden && ii == 0) {
            /* 隐藏 sret 指针最后装入 a0；此前其它实参已落块/寄存器。 */
            gv(RC_R(0));
            if (vtop->r != 0)
                TRI_ADDI(TRI_A0, ireg(vtop->r), 0);
        } else if (need_block) {
            int slot = ii - hidden;
            if (abt == VT_STRUCT) {
                gaddrof();               /* struct 实参传地址 */
                vtop->type.t = VT_PTR;   /* 让 gv 真正加载地址值 */
                gv(RC_INT);
                tri_store_sp(block_off + slot * XLEN, ireg(vtop->r));
            } else if (is_float[ii]) {
                int fr = (ii < 8) ? ii : -1;
                gv(fr >= 0 ? RC_F(fr) : RC_FLOAT);
                {
                    int fidx = freg(vtop->r);
                    tri_fstore_sp(block_off + slot * XLEN, fidx);
                }
            } else {
                gv(RC_INT);
                tri_store_sp(block_off + slot * XLEN, ireg(vtop->r));
            }
        } else {
            if (abt == VT_STRUCT) {
                gaddrof();
                vtop->type.t = VT_PTR;   /* 让 gv 真正加载地址值 */
                gv(RC_R(ii));
                if (vtop->r != ii)
                    TRI_ADDI(ireg(ii), ireg(vtop->r), 0);
            } else if (is_float[ii]) {
                gv(RC_F(ii));
            } else {
                gv(RC_R(ii));
                if (vtop->r != ii)
                    TRI_ADDI(ireg(ii), ireg(vtop->r), 0);
            }
        }
        vrott(i + 1);
    }

    vrotb(nb_args + 1);                  /* 函数标记到顶 */
    save_regs(nb_args + 1);

    if (need_block) {
        /* 前 nreg 个显式实参从参数块装回 a/fa；sret 的 a0 已就位。 */
        for (s = 0; s < nreg && s < explicit_n; s++) {
            int abs = hidden + s;
            if (is_float[abs])
                tri_fload_sp(abase + s, block_off + s * XLEN);
            else
                tri_load_sp(10 + abase + s, block_off + s * XLEN);
        }
        tri_sp_addr(TRI_T6, block_off);  /* t6 = 参数块基址（sp-block） */
    }

    gcall_or_jmp(1);

    if (block_bytes)
        tri_sp_adjust(-block_bytes);
    tcc_free(is_float);

    vtop -= nb_args + 1;
}

/* ---- 整数运算（spike 子集；const 融合限 ADDI 窗口） ---- */
static void gen_opil(int op)
{
    int a, b, d;
    if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST
        && !(vtop->r & VT_BIGLIT)) {
        /* fc 必须按 int64 读：曾写 (int) 截断——VT_LLONG 常量如 2^32+1
           截成 1 误入 ADDI 融合（错误值差 2^32）。 */
        long long fc = (int64_t)vtop->c.i;
        if (tri_const_fits(fc)) {
            int fuse = 0;
            long long im = fc;
            switch (op) {
            case '-': im = -fc; fuse = 1; break;
            case '+': fuse = 1; break;
            /* & | ^ 不再融合 ANDI/ORI/XORI：它们是逐 trit 语义（XORI 是
               mod-3 加），与 C 二进制语义不符——一律走下方方案 A 位游标。 */
            default: break;
            }
            if (fuse) {
                vswap();
                gv(RC_INT);
                a = ireg(vtop[0].r);
                --vtop;
                d = get_reg(RC_INT);
                ++vtop;
                vswap();
                if (fuse == 1) TRI_ADDI(ireg(d), a, (int)im);
                else o(TRI_ENC_I(TRI_OP_OPIMM, im, a,
                                 fuse == 2 ? 6 : fuse == 3 ? 3 : 2, ireg(d)));
                --vtop;
                vtop[0].r = d;
                return;
            }
        }
    }
    /* 三值本征（2026-11-22 方言拍板，方案 A 位游标退役）：& | ^ = 逐 trit
       TAND(min) / TOR(max) / XOR((ta+tb) mod 3) 单条直发——各 1 指令，无工作
       寄存器。~a 由 tccgen 一元门直发 TNOT（(2-t)/trit），不经过 ^ 路径。
       勿混口径：a ^ -1 是 XOR 加全 trit 2 = 逐 trit (t+2)%3（数字递减），
       ≠ TNOT（2-t）——t=1 时两者分叉（XOR(12,-1)=-25，TNOT(12)=-13）。
       本征 XOR 不自反：a^a = 逐 trit 2a mod 3 ≠ 0（三进制固有，勿按二进制
       直觉用）。 */
    if ((op == '&' || op == '|' || op == '^') && tri_host_c_mode) {
        /* S2/B1：HOST_C TU（tri-tcc 自身源码，标准 C）位运算=二进制语义，
           发射 bin.c helper；方言 TU 保持三值本征（2026-11-22 拍板，ABI-01
           bitwise_golden trirv 列冻结）。 */
        /* H2 修复（ADR-01 v2 补充裁决）：C 原生负 int 是 40-trit 三补码
           word（3^40−x），直送 __bin_*(·,64) 的 %2^63 得垃圾（22&-8=22、
           -1&15=14 实证）。int 操作数先 __bin_from_native(·,32) 归一到
           mod 2^32 raw（域内精确），helper n=32；结果 raw 再 from_native
           语义即 C int 位型（0xFFFFFFF8 → 赋回 int 时三补码正确）。 */
        const char *hn = (op == '&') ? "__bin_and"
                       : (op == '|') ? "__bin_or" : "__bin_xor";
        int w_ = ((vtop[-1].type.t & VT_BTYPE) == VT_LLONG
                   || (vtop[0].type.t & VT_BTYPE) == VT_LLONG) ? 63 : 32;   /* 按较宽操作数分流 */
        gv2(RC_INT, RC_INT);
        vpushi(w_); vpush_helper_name("__bin_from_native"); vrott(3); gfunc_call(2); vpushi(0); vtop->r = REG_IRET;
        vswap();
        vpushi(w_); vpush_helper_name("__bin_from_native"); vrott(3); gfunc_call(2); vpushi(0); vtop->r = REG_IRET;
        vswap();
        vpushi(w_);
        vpush_helper_name(hn);
        vrott(4);
        gfunc_call(3);
        vpushi(0);
        vtop->r = REG_IRET;
        return;
    }
    if (op == '&' || op == '|' || op == '^') {
        gv2(RC_INT, RC_INT);
        a = ireg(vtop[-1].r);
        b = ireg(vtop[0].r);
        vtop -= 2;
        d = get_reg(RC_INT);
        vtop++;
        vtop[0].r = d;
        if (op == '&')
          o(TRI_ENC_R(TRI_TAND_OP, TRI_TAND_FUNCT2, b, a, TRI_TAND_FUNCT, ireg(d)));
        else if (op == '|')
          o(TRI_ENC_R(TRI_TOR_OP, TRI_TOR_FUNCT2, b, a, TRI_TOR_FUNCT, ireg(d)));
        else
          o(TRI_ENC_R(TRI_XOR_OP, TRI_XOR_FUNCT2, b, a, TRI_XOR_FUNCT, ireg(d)));
        return;
    }
    /* 三值本征移位（2026-11-22 方言拍板）：<< = ×3^k（SLLI），>> 无符号 =
       raw ÷3^k（SRLI），>> 有符号 = ÷3^k 向零截断（SRAI，与 DIV 同口径——
       a>>k ≡ a/3^k，含负数；-65>>3 = -2 非 floor 的 -3）。k≥45：×3^k ≡ 0
       mod 3^40 → 左移/无符号右移恒 0；有符号右移 |x|<3^40=除数 → 截断商亦恒 0。k<0 /
       k>4096 编译期报错（NEG 门控）。方案 A ×2^k 路径（ADD 链/MUL/DIVU+
       floor 修正）整体退役。 */
    if (tri_host_c_mode && (op == TOK_SHL || op == TOK_SHR || op == TOK_SAR)) {
        /* HOST_C TU 移位=二进制 ×2^k（三值 SLLI=×3^k 仅方言）。
           T1 修复（裁决 D2）：按操作数类型分流——int/unsigned → n=32 域内精确；
           long/unsigned long → n=63（ADR-01 v2 bootstrap 63 位承载）。被移位数先
           from_native(·,n) 归一；sar/shr 结果仅在操作数 signed 时 to_native
           符号化（unsigned 保留 raw：0x80000000u>>1 不得符号化）。 */
        int t1_ = vtop[-1].type.t;
        int w_ = ((t1_ & VT_BTYPE) == VT_LLONG) ? 63 : 32;
        int sg_ = !(t1_ & VT_UNSIGNED);
        const char *hn = (op == TOK_SHL) ? "__bin_shl"
                       : (op == TOK_SHR) ? "__bin_shr" : "__bin_sar";
        gv2(RC_INT, RC_INT);
        vswap();
        vpushi(w_); vpush_helper_name("__bin_from_native"); vrott(3); gfunc_call(2); vpushi(0); vtop->r = REG_IRET;
        vswap();
        vpushi(w_);
        vpush_helper_name(hn);
        vrott(4);
        gfunc_call(3);
        vpushi(0);
        vtop->r = REG_IRET;
        if (sg_ && op != TOK_SHL) {
            vpushi(w_); vpush_helper_name("__bin_to_native"); vrott(3); gfunc_call(2); vpushi(0); vtop->r = REG_IRET;
        }
        return;
    }
    if ((op == TOK_SHL || op == TOK_SHR || op == TOK_SAR)
        && (vtop[0].r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST
        && !(vtop[0].r & VT_BIGLIT)) {
        long long k = (int64_t)vtop[0].c.i;
        int uns = (op == TOK_SHR);
        if (k < 0 || k > 4096)
          tcc_error("TriRV: shift constant %lld outside [0,4096]", k);
        gv2(RC_INT, RC_INT);
        a = ireg(vtop[-1].r);
        b = ireg(vtop[0].r);
        vtop -= 2;
        d = get_reg(RC_INT);
        vtop++;
        vtop[0].r = d;
        d = ireg(d);
        if (k == 0) { if (d != a) TRI_ADDI(d, a, 0); }
        else if (op == TOK_SHL) {
            if (k >= 40) TRI_ADDI(d, 0, 0);        /* ×3^k ≡ 0 mod 3^40 */
            else o(TRI_ENC_I(TRI_SLLI_OP, (int)k, a, TRI_SLLI_FUNCT, d));
        } else if (uns) {
            if (k >= 40) TRI_ADDI(d, 0, 0);        /* raw ÷3^k → 0 */
            else o(TRI_ENC_I(TRI_SRLI_OP, (int)k, a, TRI_SRLI_FUNCT, d));
        } else { /* SAR：向零截断（≡ 除以 3^k） */
            if (k >= 40) {                         /* |x| < 3^40 = 除数 → 截断商恒 0 */
                TRI_ADDI(d, 0, 0);
            } else {
                o(TRI_ENC_I(TRI_SRAI_OP, (int)k, a, TRI_SRAI_FUNCT, d));
            }
        }
        return;
    }
    gv2(RC_INT, RC_INT);
    a = ireg(vtop[-1].r);
    b = ireg(vtop[0].r);
    vtop -= 2;
    d = get_reg(RC_INT);
    vtop++;
    vtop[0].r = d;
    d = ireg(d);
    switch (op) {
    default:
        if (op >= TOK_ULT && op <= TOK_GT) {
            vset_VT_CMP(op);
            vtop->cmp_r = a | b << 8;
            break;
        }
        tcc_error("TriRV spike: implement me %s", get_tok_str(op, NULL));
        break;
    /* R 型编码一律走 tri-isa.h 生成宏（op/funct/funct2 与 isa.encode 96/96 对齐）。
       坑实录：此处曾误用 RISC-V funct3 语义直填 funct——SUB 发成 SLL、
       比较物化发成 OR 等 6 类错码（t4/t 减 暴露）。 */
    case '+': o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, b, a, TRI_ADD_FUNCT, d)); break;
    case '-': o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, b, a, TRI_SUB_FUNCT, d)); break;
    case '*': o(TRI_ENC_R(TRI_MUL_OP, TRI_MUL_FUNCT2, b, a, TRI_MUL_FUNCT, d)); break;
    case '/': case TOK_PDIV: o(TRI_ENC_R(TRI_DIV_OP, TRI_DIV_FUNCT2, b, a, TRI_DIV_FUNCT, d)); break;
    case TOK_UDIV: o(TRI_ENC_R(TRI_DIVU_OP, TRI_DIVU_FUNCT2, b, a, TRI_DIVU_FUNCT, d)); break;
    case '%': o(TRI_ENC_R(TRI_REM_OP, TRI_REM_FUNCT2, b, a, TRI_REM_FUNCT, d)); break;
    case TOK_UMOD: o(TRI_ENC_R(TRI_REMU_OP, TRI_REMU_FUNCT2, b, a, TRI_REMU_FUNCT, d)); break;
    /* 变量移位：单条原生 SLL/SRL/SRA（2026-11-22 本征方言；硬件取移位量
       mod 3^7，负移位量按 ISA 语义处理，不再走方案 A 循环的 0 次特判）。
       有符号右移 = SRA 向零截断，与常量路径 SRAI 同口径。 */
    case TOK_SHL: o(TRI_ENC_R(TRI_SLL_OP, TRI_SLL_FUNCT2, b, a, TRI_SLL_FUNCT, d)); break;
    case TOK_SHR: o(TRI_ENC_R(TRI_SRL_OP, TRI_SRL_FUNCT2, b, a, TRI_SRL_FUNCT, d)); break;
    case TOK_SAR: o(TRI_ENC_R(TRI_SRA_OP, TRI_SRA_FUNCT2, b, a, TRI_SRA_FUNCT, d)); break;
    }
}

ST_FUNC void gen_opi(int op) { gen_opil(op); }
ST_FUNC void gen_opl(int op) { gen_opil(op); }

/* ---- __tint 三值逻辑（Kleene 系统；批次 C1） ----
   语义锚：TAND=min（假优先）、TOR=max（真优先）、TNOT=2-x（0<->2、1->1）。
   == != 走整数路径（位型全等：SUB + SEQZ/SNEZ）；^ / 序比较 / 算术
   全部门控报错——__tint 不是 int 的别名，是独立代数系统。 */
ST_FUNC void gen_opit(int op)
{
    if (op == '&' || op == '|') {
        int a, b, d;
        gv2(RC_INT, RC_INT);
        a = ireg(vtop[-1].r);
        b = ireg(vtop[0].r);
        vtop -= 2;
        d = get_reg(RC_INT);
        vtop++;
        vtop[0].r = d;
        /* R 型编码走 tri-isa.h 生成宏（TRI_ENC_R 第 3 参 rs2 第 4 参 rs1） */
        if (op == '&')
          o(TRI_ENC_R(TRI_TAND_OP, TRI_TAND_FUNCT2, b, a, TRI_TAND_FUNCT, ireg(d)));
        else
          o(TRI_ENC_R(TRI_TOR_OP, TRI_TOR_FUNCT2, b, a, TRI_TOR_FUNCT, ireg(d)));
        vtop[0].type.t |= VT_TINT;
        return;
    }
    if (op == TOK_EQ || op == TOK_NE) {
        gen_opil(op); /* 位型全等：整数路径复用（结果 int 0/1，CMP_OP 已定） */
        return;
    }
    if (op == '^')
      tcc_error("TriRV: __tint has no '^' (Kleene system; use ~ for not)");
    /* 序比较门控：显式 switch（记档坑——比较族 token 不连续，
       TOK_ULT..TOK_GT 区间还涵盖 EQ/NE/Nset/Nclear，禁区间检查） */
    switch (op) {
    case TOK_ULT: case TOK_UGE: case TOK_ULE: case TOK_UGT:
    case TOK_LT:  case TOK_GE:  case TOK_LE:  case TOK_GT:
      tcc_error("TriRV: __tint has no ordering ('<' etc: ternary values are unordered)");
    default: break;
    }
    tcc_error("TriRV: __tint has no arithmetic ops (+ - * / % << >>)");
}

ST_FUNC void gen_tnot(void)
{
    int a, d;
    gv(RC_INT);
    if (tri_host_c_mode) {
        /* HOST_C TU ~ = 二进制取反（TNOT=2-x 仅方言）。T2 修复（裁决 D3）：按
           操作数类型分流——int → n=32（~0 → −1 ✓）；long/unsigned long → n=63
           （~7UL 不得截到 32 位丢 bit 32+，0x100000007UL & ~7UL 实证）。 */
        int w_ = ((vtop->type.t & VT_BTYPE) == VT_LLONG) ? 63 : 32;
        vpushi(w_);
        vpush_helper_name("__bin_not");
        vrott(3);
        gfunc_call(2);
        vpushi(0);
        vtop->r = REG_IRET;
        return;
    }
    a = ireg(vtop[0].r);
    vtop--;
    d = get_reg(RC_INT);
    vtop++;
    vtop[0].r = d;
    o(TRI_ENC_R(TRI_TNOT_OP, TRI_TNOT_FUNCT2, 0, a, TRI_TNOT_FUNCT, ireg(d)));
}

/* ---- 浮点运算（F 扩展 TF40 档；独立 freg 堆 fa0-fa7） ---- */
ST_FUNC void gen_opf(int op)
{
    int a, b, d;
    if (op == TOK_NEG) {
        /* -x = 0 - x（TriRV 无 FNEG；FCVT.F 读整数 0 产 +0.0）。
           记档：-(-0.0) = +0.0（IEEE 要求 -0.0）——ISA 语义边界。 */
        int fr = freg(gv(RC_FLOAT));
        int zd, fd;
        /* 先在 x 仍存活时分配目标：若先 vtop-- 再 get_reg，分配器会复用
           x 的寄存器，FCVT.F 清零后 0-x 变成 0-0=0（raw 全零实证）。
           binary op 单指令可 dest==src，unary 是两条指令，不能复用。 */
        zd = get_reg(RC_FLOAT);
        vtop->r = zd;
        /* 坑实录：zd 是 tcc 槽位 8..15，须经 freg() 映射到物理 0..7 再编码，
           否则 rd/rs1 字段溢出（-x 返回 +x，raw 逐位实证）。 */
        fd = freg(zd);
        o(TRI_ENC_R(TRI_FCVT_F_OP, TRI_FCVT_F_FUNCT2, 0, 0, TRI_FCVT_F_FUNCT, fd)); /* FCVT.F fd,zero */
        o(TRI_ENC_R(TRI_FSUB_OP, TRI_FSUB_FUNCT2, fr, fd, TRI_FSUB_FUNCT, fd));  /* fd = 0-x */
        return;
    }
    /* 比较族用显式列举（坑实录：tcc token 顺序 GE=0x9d 在 LE/GT 之前——
       区间检查 op<=TOK_GE 会把 LE/GT 排除，"bad float op 159" 暴露） */
    switch (op) {
    case TOK_EQ: case TOK_NE: case TOK_LT:
    case TOK_LE: case TOK_GT: case TOK_GE: {
        /* 浮点比较立即物化为 int 0/1（FEQ/FLT/FLE 写整数 rd；非 VT_CMP——
           条件分支走通用 !=0 路径）。GT/GE 交换操作数（b?a 与 LE/GT 同构）。 */
        gv2(RC_FLOAT, RC_FLOAT);
        a = freg(vtop[-1].r);
        b = freg(vtop[0].r);
        vtop -= 2;
        d = get_reg(RC_INT);
        vtop++;
        vtop[0].r = d;
        d = ireg(d);
        switch (op) {
        case TOK_EQ: o(TRI_ENC_R(TRI_FEQ_OP, TRI_FEQ_FUNCT2, b, a, TRI_FEQ_FUNCT, d)); break;
        case TOK_NE: o(TRI_ENC_R(TRI_FEQ_OP, TRI_FEQ_FUNCT2, b, a, TRI_FEQ_FUNCT, d));
                     TRI_SEQZ_NOT(d); break;
        case TOK_LT: o(TRI_ENC_R(TRI_FLT_OP, TRI_FLT_FUNCT2, b, a, TRI_FLT_FUNCT, d)); break;
        case TOK_LE: o(TRI_ENC_R(TRI_FLE_OP, TRI_FLE_FUNCT2, b, a, TRI_FLE_FUNCT, d)); break;
        case TOK_GT: o(TRI_ENC_R(TRI_FLT_OP, TRI_FLT_FUNCT2, a, b, TRI_FLT_FUNCT, d)); break;
        case TOK_GE: o(TRI_ENC_R(TRI_FLE_OP, TRI_FLE_FUNCT2, a, b, TRI_FLE_FUNCT, d)); break;
        }
        return;
    }
    }
    gv2(RC_FLOAT, RC_FLOAT);
    a = freg(vtop[-1].r);
    b = freg(vtop[0].r);
    vtop -= 2;
    d = get_reg(RC_FLOAT);
    vtop++;
    vtop[0].r = d;
    d = freg(d);
    switch (op) {
    case '+': o(TRI_ENC_R(TRI_FADD_OP, TRI_FADD_FUNCT2, b, a, TRI_FADD_FUNCT, d)); break;
    case '-': o(TRI_ENC_R(TRI_FSUB_OP, TRI_FSUB_FUNCT2, b, a, TRI_FSUB_FUNCT, d)); break;
    case '*': o(TRI_ENC_R(TRI_FMUL_OP, TRI_FMUL_FUNCT2, b, a, TRI_FMUL_FUNCT, d)); break;
    case '/': o(TRI_ENC_R(TRI_FDIV_OP, TRI_FDIV_FUNCT2, b, a, TRI_FDIV_FUNCT, d)); break;
    default: tcc_error("TriRV: bad float op %d", op);
    }
}

ST_FUNC void gen_cvt_itof(int t)
{
    int rr = ireg(gv(RC_INT));
    int dr;
    vtop--;
    dr = get_reg(RC_FLOAT);
    vtop++;
    vtop->r = dr;
    /* FCVT.F fd,rs1：整数（40-trit 三进制读法）→ TF40（VM round 到 mant 精度） */
    o(TRI_ENC_R(TRI_FCVT_F_OP, TRI_FCVT_F_FUNCT2, 0, rr, TRI_FCVT_F_FUNCT, freg(dr)));
}

ST_FUNC void gen_cvt_ftoi(int t)
{
    int fr = freg(gv(RC_FLOAT));
    int dr;
    vtop--;
    dr = get_reg(RC_INT);
    vtop++;
    vtop->r = dr;
    /* FCVT.W.T rd,fs1：TF40 → 整数，向零截断（rtz）——C 的 (int) cast 语义
       （拍板 2026-11-21 新指令；FCVT.W 的 round 语义保留给数学转换）。 */
    o(TRI_ENC_R(TRI_FCVT_W_T_OP, TRI_FCVT_W_T_FUNCT2, 0, fr, TRI_FCVT_W_T_FUNCT, ireg(dr)));
}

/* R 值窄化（寄存器驻留值）：char → mod 243、short → mod 59049；有符号再
 * 5/10-trit 符号扩展（阈值 122/29525，3^k 偶容量恰平衡）。对齐硬件 SB/LB/LBU
 * 与 trirv_cc:2350。内存驻留值无需此路径——LBU/LH 读低 tryte 天然 mod。 */
ST_FUNC void gen_cvt_tri_narrow(int bt, int uns)
{
    int rr = ireg(gv(RC_INT));
    int d;
    int mod = (bt == VT_BYTE) ? 243 : 59049;
    int half = (bt == VT_BYTE) ? 122 : 29525;
    vtop--;
    d = get_reg(RC_INT);
    vtop++;
    vtop->r = d;
    d = ireg(d);
    if (mod == 243) TRI_ADDI(TRI_T0, 0, 243);
    else o(TRI_ENC_U(TRI_OP_LUI, 27, TRI_T0));   /* 27×3^7 = 59049 */
    o(TRI_ENC_R(TRI_REMU_OP, TRI_REMU_FUNCT2, TRI_T0, rr, TRI_REMU_FUNCT, d)); /* d = rr mod */
    if (!uns) {
        /* 符号扩展：d ≥ half → d -= mod（SLTU+SEQZ_NOT+MUL+SUB） */
        TRI_ADDI(TRI_T1, 0, half);
        o(TRI_ENC_R(TRI_SLTU_OP, TRI_SLTU_FUNCT2, TRI_T1, d, TRI_SLTU_FUNCT, TRI_T1)); /* t1 = d<half */
        TRI_SEQZ_NOT(TRI_T1);                    /* t1 = d>=half */
        o(TRI_ENC_R(TRI_MUL_OP, TRI_MUL_FUNCT2, TRI_T0, TRI_T1, TRI_MUL_FUNCT, TRI_T1));
        o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, TRI_T1, d, TRI_SUB_FUNCT, d));  /* d -= flag×mod */
    }
}

/* __builtin_tri_lit(x, a)：Post 文字运算直发（§6.1，2026-11-23 内建拍板）。
 * a 编译期常量 0..2 → LIT0/LIT1/LIT2（R 型，rs2=0 忽略）；超界诚实报错。
 * 结果类型同 x（词级 int 语义，寄存器驻留）。 */
ST_FUNC void gen_builtin_tri_lit(int a)
{
    int rr, d;
    if (a < 0 || a > 2)
      tcc_error("TriRV: __builtin_tri_lit expects constant a in 0..2");
    rr = ireg(gv(RC_INT));
    vtop--;
    d = get_reg(RC_INT);
    vtop++;
    vtop->r = d;
    if (a == 0)
      o(TRI_ENC_R(TRI_LIT0_OP, TRI_LIT0_FUNCT2, 0, rr, TRI_LIT0_FUNCT, ireg(d)));
    else if (a == 1)
      o(TRI_ENC_R(TRI_LIT1_OP, TRI_LIT1_FUNCT2, 0, rr, TRI_LIT1_FUNCT, ireg(d)));
    else
      o(TRI_ENC_R(TRI_LIT2_OP, TRI_LIT2_FUNCT2, 0, rr, TRI_LIT2_FUNCT, ireg(d)));
}

/* __tint2 寄存器值窄化（2026-11-23 C2 方案 A）：d = rr mod 3^20，再按 20-trit
 * 半阈值符号扩展（(3^20-1)/2 = 1743392200，与 LW4 读回口径一致）。
 * 3^20 = ADDI+SLLI 两槽（LUI imm13 装不下）；半阈值 = LUI 797161×3^7 − 6。 */
ST_FUNC void gen_cvt_tri_narrow20(void)
{
    int rr = ireg(gv(RC_INT));
    int d;
    vtop--;
    d = get_reg(RC_INT);
    vtop++;
    vtop->r = d;
    d = ireg(d);
    TRI_ADDI(TRI_T0, 0, 1);
    o(TRI_ENC_I(TRI_OP_OPIMM, 20, TRI_T0, 4 /* SLLI */, TRI_T0));   /* t0 = 3^20 */
    o(TRI_ENC_R(TRI_REMU_OP, TRI_REMU_FUNCT2, TRI_T0, rr, TRI_REMU_FUNCT, d)); /* d = rr mod 3^20 */
    o(TRI_ENC_U(TRI_OP_LUI, 797161, TRI_T1));                       /* t1 = 1743392207 */
    TRI_ADDI(TRI_T1, TRI_T1, -6);                                   /* t1 = 1743392201 = 半阈值+1 */
    o(TRI_ENC_R(TRI_SLTU_OP, TRI_SLTU_FUNCT2, TRI_T1, d, TRI_SLTU_FUNCT, TRI_T1)); /* t1 = d<half */
    TRI_SEQZ_NOT(TRI_T1);                                           /* t1 = d>=half（负） */
    o(TRI_ENC_R(TRI_MUL_OP, TRI_MUL_FUNCT2, TRI_T0, TRI_T1, TRI_MUL_FUNCT, TRI_T1));
    o(TRI_ENC_R(TRI_SUB_OP, TRI_SUB_FUNCT2, TRI_T1, d, TRI_SUB_FUNCT, d));  /* d -= flag×3^20 */
}

ST_FUNC void gen_cvt_ftof(int dt)
{
    /* float/double/long double 统一 TF40 档（type_size 均 8 tryte）——
       TF20 档（funct2=0 算术）留待后续；C 的 float 精度损失不建模，记档。 */
}
ST_FUNC void gen_cvt_sxtw(void) { /* 40-trit 单宽，无 32→64 问题：no-op */ }
ST_FUNC void gen_cvt_csti(int t) { tcc_error("TriRV spike: gen_cvt_csti"); }
ST_FUNC void gen_increment_tcov(SValue *sv) { tcc_error("TriRV spike: tcov"); }
/* va_start：vtop 为 ap 左值、其下为 last；丢掉 last，把“首变参槽地址”
 * （序言 spill 区首槽，func_va_list_ofs）作为 char* 值存回 ap。 */
ST_FUNC void gen_va_start(void)
{
    vtop--;
    /* 槽里存的是“首变参地址 = t6 + nfixed*8”这一指针值，必须按左值
       加载（VT_LVAL）；用纯 VT_LOCAL 会得到槽自身的地址。 */
    vset(&char_pointer_type, VT_LOCAL | VT_LVAL, func_va_list_ofs);
}

/* va_arg：ap 存的是首个未取变参的地址（参数块内正向增长，对齐
 * trirv_cc）。r1 = *ap（结果左值地址）；*ap = r1 + 9；返回值按类型
 * t 从 r1 读。 */
ST_FUNC void gen_va_arg(CType *t)
{
    int align, size = type_size(t, &align);
    int r0, r1, r2;
    (void)size; (void)align;               /* 槽固定 8 tryte；对齐 1 */
    gaddrof();                             /* vtop = va_list 变量的地址 */
    vtop->type.t = VT_PTR;
    r0 = ireg(gv(RC_INT));                 /* r0 = &ap（vtop 标记活跃） */
    r1 = get_reg(RC_INT);                  /* 当前变参槽地址 */
    o(TRI_ENC_I(TRI_OP_LOAD, 0, r0, 2, ireg(r1)));       /* LW r1,0(r0) */
    /* 不用固定 scratch：r1 可能正好是 T1，T1=r1+9 会把结果左值指针
       改成下一槽。先 +9 写回 ap，再 -9 还原槽地址。 */
    TRI_ADDI(ireg(r1), ireg(r1), XLEN);
    o(TRI_ENC_S(TRI_OP_STORE, 0, ireg(r1), r0, 2));      /* SW r1,0(r0) */
    TRI_ADDI(ireg(r1), ireg(r1), -XLEN);
    if ((t->t & VT_BTYPE) == VT_STRUCT) {
        /* 变参 block 的 struct 槽存的是地址（gfunc_call 的约定）；
           va_arg(ap, struct S) 返回该地址处的 S 左值。必须在 ap 前进
           之后做，否则游标会变成“结构体字段值 + 9”。 */
        o(TRI_ENC_I(TRI_OP_LOAD, 0, ireg(r1), 2, ireg(r1))); /* LW r1,0(r1) */
    }
    vtop[0].r = r1 | VT_LVAL;              /* 结果 lvalue 最后落位 */
    vtop[0].type = *t;
}
ST_FUNC void gen_clear_cache(void) { /* no-op */ }

/* ---- VLA（TriRV 栈向上生长） ----
 * TCC 通用 VLA 模型假定向下栈：分配后 SP=数组基址，vla.loc 同时作
 * 基址槽和嵌套恢复点。TriRV 反过来：分配抬高 SP，基址=旧 SP，
 * 栈顶=新 SP；两者必须分槽保存（vla.loc/vla.topslot）。 */

ST_FUNC void gen_vla_sp_save(int addr) {
    tri_store_s0(addr, TRI_SP, 2);
}

ST_FUNC void gen_vla_sp_save_base(int addr)
{
    if (!vla_base_pending)
        tcc_error("TriRV: VLA base slot missing");
    tri_store_s0(addr, TRI_T6, 2);
    vla_base_pending = 0;
}

ST_FUNC void gen_vla_sp_restore(int addr)
{
    tri_addr_s0(addr, TRI_T0);
    o(TRI_ENC_I(TRI_OP_LOAD, 0, TRI_T0, 2, TRI_SP));   /* LW sp,0(t0) */
}

ST_FUNC void gen_vla_alloc(CType *type, int align)
{
    int rr = ireg(gv(RC_INT));
    (void)type;
    (void)align;
    /* size 向上取整到 8 tryte：((n+7)/8)*8；除法走原生 DIV，
       不用三值移位当二进制除。 */
    TRI_ADDI(rr, rr, 7);
    TRI_ADDI(TRI_T1, 0, 8);
    o(TRI_ENC_R(TRI_DIV_OP, TRI_DIV_FUNCT2, TRI_T1, rr,
                TRI_DIV_FUNCT, rr));
    o(TRI_ENC_R(TRI_MUL_OP, TRI_MUL_FUNCT2, TRI_T1, rr,
                TRI_MUL_FUNCT, rr));
    /* 入口 SP 不保证 8 对齐；VLA 基址取对齐后的旧 SP。 */
    TRI_ADDI(TRI_T6, TRI_SP, 7);
    o(TRI_ENC_R(TRI_DIV_OP, TRI_DIV_FUNCT2, TRI_T1, TRI_T6,
                TRI_DIV_FUNCT, TRI_T6));
    o(TRI_ENC_R(TRI_MUL_OP, TRI_MUL_FUNCT2, TRI_T1, TRI_T6,
                TRI_MUL_FUNCT, TRI_T6));
    o(TRI_ENC_R(TRI_ADD_OP, TRI_ADD_FUNCT2, rr, TRI_T6,
                TRI_ADD_FUNCT, TRI_SP));               /* sp = base + size */
    vpop();
    vla_base_pending = 1;
}


ST_FUNC void ggoto(void)
{
    gcall_or_jmp(0);
    vtop--;
}

#endif /* !TARGET_DEFS_ONLY */
