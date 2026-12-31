/*
 *  TCC - Tiny C Compiler
 *
 *  Copyright (c) 2001-2004 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/* TriRV 对齐 = 8 tryte（2 的幂）——掩码圆整 (c+a-1)&-a 对 a=8 清 bit3
   而非圆整（struct{char c; int *p} 的 p 曾落 offset 1/8），必须整除式圆整。
   拍板 2026-11-21：成员起始一律 word-对齐、尺寸 word-圆整（ABI §6 = trirv_cc 现状；40-trit 后为 8） */
#ifdef TCC_TARGET_TRIRV
#define TRI_ALIGN_UP(c, a)   ((((c) + (a) - 1) / (a)) * (a))
#define TRI_ALIGN_DOWN(c, a) ((c) - ((((c) % (a)) + (a)) % (a)))
static int tri_lcm(int a, int b)
{
    int x = a, y = b;
    while (y) { int t = x % y; x = y; y = t; }
    return a / x * b;
}
#endif

#define USING_GLOBALS
#include "tcc.h"
#ifndef INT64_MIN
#define INT64_MIN (-(9223372036854775807LL) - 1)   /* native 模式无 stdint.h：9223372036854775808>3^40? 否——9.22e18<1.216e19，域内 */
#define INT64_MAX 9223372036854775807LL
#endif

#ifdef TCC_TARGET_TRIRV
/* 单对象上限：3^14=4,782,969 tryte（16MiB 栈约 29%，留多对象余量）。
 * 与 trirv_cc 0.1.39 同界；数组界/多维乘积在 tccgen 统一守。 */
#define TRI_MAX_ARRAY_BYTES 4782969
#endif

/********************************************************/
/* global variables */

/* loc : local variable index
   ind : output code index
   rsym: return symbol
   anon_sym: anonymous symbol index
*/
ST_DATA int rsym, anon_sym, ind, loc;

ST_DATA Sym *global_stack;
ST_DATA Sym *local_stack;
ST_DATA Sym *define_stack;
ST_DATA Sym *global_label_stack;
ST_DATA Sym *local_label_stack;

static Sym *sym_free_first;
static void **sym_pools;
static int nb_sym_pools;

static Sym *all_cleanups, *pending_gotos;
static int local_scope;
ST_DATA char debug_modes;

ST_DATA SValue *vtop;
static SValue _vstack[1 + VSTACK_SIZE];
#define vstack (_vstack + 1)

ST_DATA int nocode_wanted; /* no code generation wanted */
/* S2/B1 层 6 根因修复：原为 (nocode_wanted > 0)，依赖 DATA_ONLY_WANTED=0x80000000
   在 32 位补码下为负。TriRV 原生 int（非 32 位补码）中 0x80000000=2147483648 为正，
   致数据模式（nocode_wanted=DATA_ONLY_WANTED）被误判为 NODATA_WANTED，
   put_extern_sym 早退、全局变量定义全部丢弃（a–d 全 UND 实证）。语义等价改写：
   仅当存在 DATA_ONLY 以外的位时才算 NODATA（= 原 int32 下 "> 0" 的真值）。 */
#define NODATA_WANTED (nocode_wanted != 0 && !(nocode_wanted & DATA_ONLY_WANTED)) /* no static data output wanted either */
#define DATA_ONLY_WANTED 0x80000000 /* ON outside of functions and for static initializers */

/* no code output after unconditional jumps such as with if (0) ... */
#define CODE_OFF_BIT 0x20000000
#define CODE_OFF() if(!nocode_wanted)(nocode_wanted |= CODE_OFF_BIT)
#define CODE_ON() (nocode_wanted &= ~CODE_OFF_BIT)

/* no code output when parsing sizeof()/typeof() etc. (using nocode_wanted++/--) */
#define NOEVAL_MASK 0x0000FFFF
#define NOEVAL_WANTED (nocode_wanted & NOEVAL_MASK)

/* no code output when parsing constant expressions */
#define CONST_WANTED_BIT  0x00010000
#define CONST_WANTED_MASK 0x0FFF0000
#define CONST_WANTED  (nocode_wanted & CONST_WANTED_MASK)

ST_DATA int global_expr;  /* true if compound literals must be allocated globally (used during initializers parsing */
ST_DATA CType func_vt; /* current function return type (used by return instruction) */
ST_DATA int func_var; /* true if current function is variadic (used by return instruction) */
ST_DATA int func_vc; /* stack address for implicit struct return storage */
ST_DATA int func_ind; /* function start address */
static int func_old;
ST_DATA const char *funcname;
ST_DATA CType int_type, func_old_type, char_type, char_pointer_type;
ST_DATA CType byte_pointer_type;
static CString initstr;

#if PTR_SIZE == 4
#define VT_SIZE_T (VT_INT | VT_UNSIGNED)
#define VT_PTRDIFF_T VT_INT
#elif LONG_SIZE == 4
#define VT_SIZE_T (VT_LLONG | VT_UNSIGNED)
#define VT_PTRDIFF_T VT_LLONG
#else
#define VT_SIZE_T (VT_LONG | VT_LLONG | VT_UNSIGNED)
#define VT_PTRDIFF_T (VT_LONG | VT_LLONG)
#endif

/* B2.2a/B2.2b：binary-int / binary-char 试验 profile。 */
ST_DATA int tri_binary_int;
ST_DATA int tri_host_c_mode;   /* S2/B1：HOST_C TU（__TRIRV_HOST_C__）位运算=二进制 helper（正交于 tri_binary_int 的整型表示维度） */
ST_DATA int tri_binary_char;
static int tri_binary_int_init;
ST_FUNC void tri_lang_mode_reset(void)
{
    tri_binary_int_init = 0;
    tri_binary_int = 0;
    /* S2/B1 根因（终）：HOST_C/opt-out 是**被编译 TU** 的 -D 宏，但 -D 文本到首次
       next() 才 parse，此处 define_find 恒 NULL——改读 args 解析期同步的 TCCState 字段。 */
    tri_host_c_mode = tcc_state->tri_dialect_host_c;
}


static struct switch_t {
    struct case_t {
        int64_t v1, v2;
#ifdef TCC_TARGET_TRIRV
        /* P2a：40-trit case 域。q 是 raw 字域 [0,3^40)；b 标记端点
           来自 BIGLIT（需经侧表物化，不能用 64-bit vpush64）。 */
        tri_u128 q1, q2;
        int b1, b2;
#endif
        int ind, line;
    } **p; int n; /* list of case ranges */
    int def_sym; /* default symbol */
    int nocode_wanted;
    int *bsym;
    struct scope *scope;
    struct switch_t *prev;
    SValue sv;
} *cur_switch; /* current switch */

#define MAX_TEMP_LOCAL_VARIABLE_NUMBER 8
/*list of temporary local variables on the stack in current function. */
static struct temp_local_variable {
	int location; //offset on stack. Svalue.c.i
	short size;
	short align;
} arr_temp_local_vars[MAX_TEMP_LOCAL_VARIABLE_NUMBER];
static int nb_temp_local_vars;

static struct scope {
    struct scope *prev;
    struct { int loc, locorig, num, topslot; } vla;
    struct { Sym *s; int n; } cl;
    int *bsym, *csym;
    Sym *lstk, *llstk;
} *cur_scope, *loop_scope, *root_scope;

typedef struct {
    Section *sec;
    int local_offset;
    Sym *flex_array_ref;
} init_params;

#if 1
#define precedence_parser
static void init_prec(void);
#endif

static void block(int flags);
#define STMT_EXPR 1
#define STMT_COMPOUND 2

static void gen_cast(CType *type);
static void gen_binop(int op);
static void bitint_narrow(void);
static void gen_cast_s(int t);
static inline CType *pointed_type(CType *type);
static void check_restrict_type(CType *type);
static int type_qualifiers(CType *type);
static void parse_btype_qualify(CType *type, int qualifiers);
static int is_compatible_types(CType *type1, CType *type2);
static int parse_btype(CType *type, AttributeDef *ad, int ignore_label);
/* set by parse_btype() when a C23 'constexpr' specifier was seen, consumed
   by decl() right after the declarator is known */
static int constexpr_seen;
/* set by parse_btype() when C23 'auto' was used as a type specifier;
   decl() then infers the type from the initializer */
static int auto_decl;
/* [[fallthrough]] seen and not yet followed by a case/default label */
static int pending_fallthrough;
/* [[nodiscard]] support without touching vtop->sym: block() marks that the
   value of the statement expression will be discarded, the call generation
   notes a nodiscard callee whose result is the whole statement, and the
   discard site warns unless the value was cast to void. */
static int stmt_discard;
static int pending_nodiscard;
static const char *pending_nodiscard_name;
static CType *type_decl(CType *type, AttributeDef *ad, int *v, int td);
static void parse_expr_type(CType *type);
static void init_putv(init_params *p, CType *type, unsigned long c);
static void decl_initializer(init_params *p, CType *type, unsigned long c, int flags);
static void decl_initializer_alloc(CType *type, AttributeDef *ad, int r, int has_init, int v, int scope);
static int decl(int l);
static void expr_eq(void);
static void vpush_type_size(CType *type, int *a);
static int is_compatible_unqualified_types(CType *type1, CType *type2);
static inline int64_t expr_const64(void);
static void expr_const1(void);
static void vpush64(int ty, unsigned long long v);
static void vpush(CType *type);
static int gvtst(int inv, int t);
static void binint_to_native_index(void);
static void gen_inline_functions(TCCState *s);
static void free_inline_functions(TCCState *s);
static void skip_or_save_block(TokenString **str);
static void gv_dup(void);
static int get_temp_local_var(int size,int align,int *r2);
static void cast_error(CType *st, CType *dt);
static void end_switch(void);
static void do_Static_assert(void);

/* ------------------------------------------------------------------------- */
/* Automagical code suppression */

/* Clear 'nocode_wanted' at forward label if it was used */
ST_FUNC void gsym(int t)
{
  if (t) {
    gsym_addr(t, ind);
    CODE_ON();
  }
}

/* Clear 'nocode_wanted' if current pc is a label */
static int gind()
{
  int t = ind;
  CODE_ON();
  if (debug_modes)
    tcc_tcov_block_begin(tcc_state);
  return t;
}

/* Set 'nocode_wanted' after unconditional (backwards) jump */
static void gjmp_addr_acs(int t)
{
  gjmp_addr(t);
  CODE_OFF();
}

/* Set 'nocode_wanted' after unconditional (forwards) jump */
static int gjmp_acs(int t)
{
  t = gjmp(t);
  CODE_OFF();
  return t;
}

/* These are #undef'd at the end of this file */
#define gjmp_addr gjmp_addr_acs
#define gjmp gjmp_acs
/* ------------------------------------------------------------------------- */

ST_INLN int is_float(int t)
{
    int bt = t & VT_BTYPE;
    return bt == VT_LDOUBLE
        || bt == VT_DOUBLE
        || bt == VT_FLOAT
        || bt == VT_QFLOAT;
}

static inline int is_integer_btype(int bt)
{
    return bt == VT_BYTE
        || bt == VT_BOOL
        || bt == VT_SHORT
        || bt == VT_INT
        || bt == VT_LLONG;
}

static int btype_size(int bt)
{
    return bt == VT_BYTE || bt == VT_BOOL ? 1 :
        bt == VT_SHORT ? 2 :
        bt == VT_INT ? 4 :
        bt == VT_LLONG ? 8 :
        bt == VT_PTR ? PTR_SIZE : 0;
}

/* returns function return register from type */
static int R_RET(int t)
{
    if (!is_float(t))
        return REG_IRET;
#ifdef TCC_TARGET_X86_64
    if ((t & VT_BTYPE) == VT_LDOUBLE)
        return TREG_ST0;
#elif defined TCC_TARGET_RISCV64
    if ((t & VT_BTYPE) == VT_LDOUBLE)
        return REG_IRET;
#endif
    return REG_FRET;
}

/* returns 2nd function return register, if any */
static int R2_RET(int t)
{
    t &= VT_BTYPE;
#if PTR_SIZE == 4
    if (t == VT_LLONG)
        return REG_IRE2;
#elif defined TCC_TARGET_X86_64
    if (t == VT_QLONG)
        return REG_IRE2;
    if (t == VT_QFLOAT)
        return REG_FRE2;
#elif defined TCC_TARGET_RISCV64
    if (t == VT_LDOUBLE)
        return REG_IRE2;
#endif
    return VT_CONST;
}

/* returns true for two-word types */
#define USING_TWO_WORDS(t) (R2_RET(t) != VT_CONST)

/* put function return registers to stack value */
static void PUT_R_RET(SValue *sv, int t)
{
    sv->r = R_RET(t), sv->r2 = R2_RET(t);
}

/* returns function return register class for type t */
static int RC_RET(int t)
{
    return reg_classes[R_RET(t)] & ~(RC_FLOAT | RC_INT);
}

/* returns generic register class for type t */
static int RC_TYPE(int t)
{
    if (!is_float(t))
        return RC_INT;
#ifdef TCC_TARGET_X86_64
    if ((t & VT_BTYPE) == VT_LDOUBLE)
        return RC_ST0;
    if ((t & VT_BTYPE) == VT_QFLOAT)
        return RC_FRET;
#elif defined TCC_TARGET_RISCV64
    if ((t & VT_BTYPE) == VT_LDOUBLE)
        return RC_INT;
#endif
    return RC_FLOAT;
}

/* returns 2nd register class corresponding to t and rc */
static int RC2_TYPE(int t, int rc)
{
    if (!USING_TWO_WORDS(t))
        return 0;
#ifdef RC_IRE2
    if (rc == RC_IRET)
        return RC_IRE2;
#endif
#ifdef RC_FRE2
    if (rc == RC_FRET)
        return RC_FRE2;
#endif
    if (rc & RC_FLOAT)
        return RC_FLOAT;
    return RC_INT;
}

/* we use our own 'finite' function to avoid potential problems with
   non standard math libs */
/* XXX: endianness dependent */
ST_FUNC int ieee_finite(double d)
{
    int p[4];
    memcpy(p, &d, sizeof(double));
    return ((unsigned)((p[1] | 0x800fffff) + 1)) >> 31;
}

ST_FUNC void test_lvalue(void)
{
    if (!(vtop->r & VT_LVAL))
        expect("lvalue");
}

ST_FUNC void check_vstack(void)
{
    if (vtop != vstack - 1)
        tcc_error("internal compiler error: vstack leak (%d)",
                  (int)(vtop - vstack + 1));
}

#if 0
/* dump 'b' vstack entries starting with 'a'  */
void pv (const char *lbl, int a, int b)
{
    int i;
    for (i = a; i < a + b; ++i) {
        SValue *p = &vtop[-i];
        printf("%s vtop[-%d] : type.t:%04x  r:%04x  r2:%04x  c.i:%d\n",
            lbl, i, p->type.t, p->r, p->r2, (int)p->c.i);
    }
}

/* dump symbols on stack from s ... last */
static inline void psyms(const char *msg, Sym *s, Sym *last)
{
    printf("%-8s scope         v        c        r   type.t\n", msg);
    while (s && s != last) {
        printf("      %8x  %08x %08x %08x %08x %s\n",
            s->sym_scope, s->v, s->c, s->r, s->type.t, get_tok_str(s->v, 0));
        s = s->prev;
    }
}

static void type_to_str(char *buf, int buf_size, CType *type, const char *varstr);

/* print type */
static void ptype(const char *msg, CType *type, int v)
{
    char buf[500];
    type_to_str(buf, sizeof(buf), type,
        (v & ~SYM_FIELD) ? get_tok_str(v, NULL) : NULL);
    printf("%s : %s;\n", msg, buf);
}
#endif

/* ------------------------------------------------------------------------- */
/* initialize vstack and types.  This must be done also for tcc -E */
ST_FUNC void tccgen_init(TCCState *s1)
{
    vtop = vstack - 1;
    memset(vtop, 0, sizeof *vtop);

    /* define some often used types */
    int_type.t = VT_INT;

#ifdef TCC_TARGET_TRIRV
    {
        const char *e = getenv("TRV_BINARY_CHAR");
        tri_binary_char = e && *e && *e != '0';
    }
#endif

    char_type.t = VT_BYTE;
#ifdef TCC_TARGET_TRIRV
    if (tri_binary_char)
        char_type.t = VT_INT | VT_UNSIGNED | VT_BINCHAR;
#endif
    if (s1->char_is_unsigned)
        char_type.t |= VT_UNSIGNED;
    char_pointer_type = char_type;
    mk_pointer(&char_pointer_type);
    /* 字段偏移以 tryte 计；不能用 char* 做加法（binary-char 下
       sizeof(char)=2 会把偏移再乘 2）。用 1-tryte 指针。 */
    byte_pointer_type.t = VT_BYTE | VT_UNSIGNED;
    byte_pointer_type.ref = NULL;
    mk_pointer(&byte_pointer_type);

    func_old_type.t = VT_FUNC;
    func_old_type.ref = sym_push(SYM_FIELD, &int_type, 0, 0);
    func_old_type.ref->f.func_call = FUNC_CDECL;
    func_old_type.ref->f.func_type = FUNC_OLD;
#ifdef precedence_parser
    init_prec();
#endif
    cstr_new(&initstr);
}

ST_FUNC int tccgen_compile(TCCState *s1)
{
    funcname = "";
    func_ind = -1;
    anon_sym = SYM_FIRST_ANOM;
    nocode_wanted = DATA_ONLY_WANTED; /* no code outside of functions */
    debug_modes = (s1->do_debug ? 1 : 0) | s1->test_coverage << 1;
    global_expr = 0;

    tcc_debug_start(s1);
    tcc_tcov_start (s1);
#ifdef TCC_TARGET_ARM
    arm_init(s1);
#endif
#ifdef INC_DEBUG
    printf("%s: **** new file\n", file->filename);
#endif
    parse_flags = PARSE_FLAG_PREPROCESS | PARSE_FLAG_TOK_NUM | PARSE_FLAG_TOK_STR;
    next();
    decl(VT_CONST);
    gen_inline_functions(s1);
    check_vstack();
    /* end of translation unit info */
#if TCC_EH_FRAME
    tcc_eh_frame_end(s1);
#endif
    tcc_debug_end(s1);
    tcc_tcov_end(s1);
    return 0;
}

ST_FUNC void tccgen_finish(TCCState *s1)
{
    tcc_debug_end(s1); /* just in case of errors: free memory */
    free_inline_functions(s1);
    sym_pop(&global_stack, NULL, 0);
    sym_pop(&local_stack, NULL, 0);
    /* free preprocessor macros */
    free_defines(NULL);
    /* free sym_pools */
    dynarray_reset(&sym_pools, &nb_sym_pools);
    cstr_free(&initstr);
    dynarray_reset(&stk_data, &nb_stk_data);
    while (cur_switch)
        end_switch();
    local_scope = 0;
    loop_scope = NULL;
    all_cleanups = NULL;
    pending_gotos = NULL;
    nb_temp_local_vars = 0;
    global_label_stack = NULL;
    local_label_stack = NULL;
    cur_text_section = NULL;
    sym_free_first = NULL;
}

/* ------------------------------------------------------------------------- */
ST_FUNC ElfSym *elfsym(Sym *s)
{
  if (!s || !s->c)
    return NULL;
  return &((ElfSym *)symtab_section->data)[s->c];
}

/* apply storage attributes to Elf symbol */
ST_FUNC void update_storage(Sym *sym)
{
    ElfSym *esym;
    int sym_bind, old_sym_bind;

    esym = elfsym(sym);
    if (!esym)
        return;

    if (sym->a.visibility)
        esym->st_other = (esym->st_other & ~ELFW(ST_VISIBILITY)(-1))
            | sym->a.visibility;

    if (sym->type.t & (VT_STATIC | VT_INLINE))
        sym_bind = STB_LOCAL;
    else if (sym->a.weak)
        sym_bind = STB_WEAK;
    else
        sym_bind = STB_GLOBAL;
    old_sym_bind = ELFW(ST_BIND)(esym->st_info);
    if (sym_bind != old_sym_bind) {
        esym->st_info = ELFW(ST_INFO)(sym_bind, ELFW(ST_TYPE)(esym->st_info));
    }

#ifdef TCC_TARGET_PE
    if (sym->a.dllimport)
        esym->st_other |= ST_PE_IMPORT;
    if (sym->a.dllexport)
        esym->st_other |= ST_PE_EXPORT;
#endif

#if 0
    printf("storage %s: bind=%c vis=%d exp=%d imp=%d\n",
        get_tok_str(sym->v, NULL),
        sym_bind == STB_WEAK ? 'w' : sym_bind == STB_LOCAL ? 'l' : 'g',
        sym->a.visibility,
        sym->a.dllexport,
        sym->a.dllimport
        );
#endif
}

/* ------------------------------------------------------------------------- */
/* update sym->c so that it points to an external symbol in section
   'section' with value 'value' */

ST_FUNC void put_extern_sym2(Sym *sym, int sh_num,
                            addr_t value, unsigned long size,
                            int can_add_underscore)
{
    int sym_type, sym_bind, info, other, t;
    ElfSym *esym;
    const char *name;
    char buf1[256];

    if (!sym->c) {
        name = get_tok_str(sym->v, NULL);
        t = sym->type.t;
        if ((t & VT_BTYPE) == VT_FUNC) {
            sym_type = STT_FUNC;
        } else if ((t & VT_BTYPE) == VT_VOID) {
            sym_type = STT_NOTYPE;
            if (IS_ASM_FUNC(t))
                sym_type = STT_FUNC;
        } else if (t & VT_TLS) {
            sym_type = STT_TLS;
        } else {
            sym_type = STT_OBJECT;
        }
        if (t & (VT_STATIC | VT_INLINE))
            sym_bind = STB_LOCAL;
        else
            sym_bind = STB_GLOBAL;
        other = 0;

#ifdef TCC_TARGET_PE
        if (sym_type == STT_FUNC && sym->type.ref) {
            Sym *ref = sym->type.ref;
            if (ref->a.nodecorate) {
                can_add_underscore = 0;
            }
            if (ref->f.func_call == FUNC_STDCALL && can_add_underscore) {
                sprintf(buf1, "_%s@%d", name, ref->f.func_args * PTR_SIZE);
                name = buf1;
                other |= ST_PE_STDCALL;
                can_add_underscore = 0;
            }
        }
#endif

        if (sym->asm_label) {
            name = get_tok_str(sym->asm_label, NULL);
            can_add_underscore = 0;
        }

        if (tcc_state->leading_underscore && can_add_underscore) {
            buf1[0] = '_';
            pstrcpy(buf1 + 1, sizeof(buf1) - 1, name);
            name = buf1;
        }

        info = ELFW(ST_INFO)(sym_bind, sym_type);
        sym->c = put_elf_sym(symtab_section, value, size, info, other, sh_num, name);

        if (debug_modes)
            tcc_debug_extern_sym(tcc_state, sym, sh_num, sym_bind, sym_type);

    } else {
        esym = elfsym(sym);
        esym->st_value = value;
        esym->st_size = size;
        esym->st_shndx = sh_num;
    }
    update_storage(sym);
}

ST_FUNC void put_extern_sym(Sym *sym, Section *s, addr_t value, unsigned long size)
{
    if (nocode_wanted && (NODATA_WANTED || (s && s == cur_text_section)))
        return;
    put_extern_sym2(sym, s ? s->sh_num : SHN_UNDEF, value, size, 1);
}

/* add a new relocation entry to symbol 'sym' in section 's' */
ST_FUNC void greloca(Section *s, Sym *sym, unsigned long offset, int type,
                     addr_t addend)
{
    int c = 0;

    if (nocode_wanted && s == cur_text_section)
        return;

    if (sym) {
        if (0 == sym->c) {
            put_extern_sym(sym, NULL, 0, 0);
            if (sym->sym_scope
                && (sym->type.t & (VT_STATIC|VT_EXTERN)) == (VT_STATIC|VT_EXTERN)) {
                /* when a local function declaraion redeclares a global static one
                   then tccelf would not resolve them to the same symbol. */
                Sym *s = sym;
                while (s->prev_tok)
                    s = s->prev_tok;
                s->c = sym->c;
            }
        }
        c = sym->c;
    }

    /* now we can add ELF relocation info */
    put_elf_reloca(symtab_section, s, offset, type, c, addend);
}

#if PTR_SIZE == 4
ST_FUNC void greloc(Section *s, Sym *sym, unsigned long offset, int type)
{
    greloca(s, sym, offset, type, 0);
}
#endif

/* ------------------------------------------------------------------------- */
/* symbol allocator */
static Sym *__sym_malloc(void)
{
    Sym *sym_pool, *sym, *last_sym;
    int i;

    sym_pool = tcc_malloc(SYM_POOL_NB * sizeof(Sym));
    dynarray_add(&sym_pools, &nb_sym_pools, sym_pool);

    last_sym = sym_free_first;
    sym = sym_pool;
    for(i = 0; i < SYM_POOL_NB; i++) {
        sym->next = last_sym;
        last_sym = sym;
        sym++;
    }
    sym_free_first = last_sym;
    return last_sym;
}

static inline Sym *sym_malloc(void)
{
    Sym *sym;
#ifndef SYM_DEBUG
    sym = sym_free_first;
    if (!sym)
        sym = __sym_malloc();
    sym_free_first = sym->next;
    return sym;
#else
    sym = tcc_malloc(sizeof(Sym));
    return sym;
#endif
}

ST_INLN void sym_free(Sym *sym)
{
#ifndef SYM_DEBUG
    sym->next = sym_free_first;
    sym_free_first = sym;
#else
    tcc_free(sym);
#endif
}

/* push, without hashing */
ST_FUNC Sym *sym_push2(Sym **ps, int v, int t, int c)
{
    Sym *s;

    s = sym_malloc();
    memset(s, 0, sizeof *s);
    s->v = v;
    s->type.t = t;
    s->c = c;
    /* add in stack */
    s->prev = *ps;
    *ps = s;
    return s;
}

/* find a symbol and return its associated structure. 's' is the top
   of the symbol stack */
ST_FUNC Sym *sym_find2(Sym *s, int v)
{
    while (s) {
        if (s->v == v)
            return s;
        s = s->prev;
    }
    return NULL;
}

/* structure lookup */
ST_INLN Sym *struct_find(int v)
{
    v -= TOK_IDENT;
    if ((unsigned)v >= (unsigned)(tok_ident - TOK_IDENT))
        return NULL;
    return table_ident[v]->sym_struct;
}

/* find an identifier */
ST_INLN Sym *sym_find(int v)
{
    v -= TOK_IDENT;
    if ((unsigned)v >= (unsigned)(tok_ident - TOK_IDENT))
        return NULL;
    return table_ident[v]->sym_identifier;
}

/* make sym in-/visible to the parser */
static inline void sym_link(Sym *s, int yes)
{
    TokenSym *ts = table_ident[(s->v & ~SYM_STRUCT) - TOK_IDENT];
    Sym **ps;
    if (s->v & SYM_STRUCT)
        ps = &ts->sym_struct;
    else
        ps = &ts->sym_identifier;
    if (yes) {
        s->prev_tok = *ps, *ps = s;
        s->sym_scope = local_scope;
    } else {
        *ps = s->prev_tok;
    }
}

static inline int sym_scope_ex(Sym *s)
{
    /* enums have 'sym_scope' overwritten by 'enum_val' */
    return IS_ENUM_VAL (s->type.t)
        ? s->type.ref->sym_scope
        : s->sym_scope;
}

/* push a given symbol on the symbol stack */
ST_FUNC Sym *sym_push(int v, CType *type, int r, int c)
{
    Sym *s, **ps;
    if (local_stack)
        ps = &local_stack;
    else
        ps = &global_stack;
    s = sym_push2(ps, v, type->t, c);
    s->type.ref = type->ref;
    s->r = r;
    /* don't record fields or anonymous symbols */
    if ((v & ~SYM_STRUCT) < SYM_FIRST_ANOM) {
        /* record symbol in token array */
        sym_link(s, 1);
        if (s->prev_tok && sym_scope_ex(s->prev_tok) == local_scope)
            tcc_error("redeclaration of '%s'", get_tok_str(s->v, NULL));
    }
    return s;
}

/* push a global identifier */
ST_FUNC Sym *global_identifier_push(int v, int t, int c)
{
    Sym *s, **ps;
    s = sym_push2(&global_stack, v, t, c);
    s->r = VT_CONST | VT_SYM;
    /* don't record anonymous symbol */
    if (v < SYM_FIRST_ANOM) {
        ps = &table_ident[v - TOK_IDENT]->sym_identifier;
        /* modify the top most local identifier, so that sym_identifier will
           point to 's' when popped; happens when called from inline asm */
        while (*ps != NULL && (*ps)->sym_scope)
            ps = &(*ps)->prev_tok;
        s->prev_tok = *ps;
        *ps = s;
    }
    return s;
}

/* pop symbols until top reaches 'b'.  If KEEP is non-zero don't really
   pop them yet from the list, but do remove them from the token array.  */
ST_FUNC void sym_pop(Sym **ptop, Sym *b, int keep)
{
    Sym *s, *ss;
    int v;

    s = *ptop;
    while(s != b) {
        ss = s->prev;
        v = s->v;
        /* remove symbol in token array */
        if ((v & ~SYM_STRUCT) < SYM_FIRST_ANOM)
            sym_link(s, 0);
	if (!keep)
	    sym_free(s);
        s = ss;
    }
    if (!keep)
	*ptop = b;
}

/* label lookup */
ST_FUNC Sym *label_find(int v)
{
    v -= TOK_IDENT;
    if ((unsigned)v >= (unsigned)(tok_ident - TOK_IDENT))
        return NULL;
    return table_ident[v]->sym_label;
}

ST_FUNC Sym *label_push(Sym **ptop, int v, int flags)
{
    Sym *s, **ps;
    s = sym_push2(ptop, v, VT_STATIC, 0);
    s->r = flags;
    ps = &table_ident[v - TOK_IDENT]->sym_label;
    if (ptop == &global_label_stack) {
        /* modify the top most local identifier, so that
           sym_identifier will point to 's' when popped */
        while (*ps != NULL)
            ps = &(*ps)->prev_tok;
    }
    s->prev_tok = *ps;
    *ps = s;
    return s;
}

/* pop labels until element last is reached. Look if any labels are
   undefined. Define symbols if '&&label' was used. */
ST_FUNC void label_pop(Sym **ptop, Sym *slast, int keep)
{
    Sym *s, *s1;
    for(s = *ptop; s != slast; s = s1) {
        s1 = s->prev;
        if (s->r == LABEL_DECLARED) {
            tcc_warning_c(warn_all)("label '%s' declared but not used", get_tok_str(s->v, NULL));
        } else if (s->r == LABEL_FORWARD) {
                tcc_error("label '%s' used but not defined",
                      get_tok_str(s->v, NULL));
        } else {
            if (s->c) {
                /* define corresponding symbol. A size of
                   1 is put. */
                put_extern_sym(s, cur_text_section, s->jind, 1);
            }
        }
        /* remove label */
        if (s->r != LABEL_GONE)
            table_ident[s->v - TOK_IDENT]->sym_label = s->prev_tok;
        if (!keep)
            sym_free(s);
        else
            s->r = LABEL_GONE;
    }
    if (!keep)
        *ptop = slast;
}

/* ------------------------------------------------------------------------- */
static void vcheck_cmp(void)
{
    /* cannot let cpu flags if other instruction are generated. Also
       avoid leaving VT_JMP anywhere except on the top of the stack
       because it would complicate the code generator.

       Don't do this when nocode_wanted.  vtop might come from
       !nocode_wanted regions (see 88_codeopt.c) and transforming
       it to a register without actually generating code is wrong
       as their value might still be used for real.  All values
       we push under nocode_wanted will eventually be popped
       again, so that the VT_CMP/VT_JMP value will be in vtop
       when code is unsuppressed again. */

    /* However if it's just automatic suppression via CODE_OFF/ON()
       then it seems that we better let things work undisturbed.
       How can it work at all under nocode_wanted?  Well, gv() will
       actually clear it at the gsym() in load()/VT_JMP in the
       generator backends */

    if (vtop->r == VT_CMP && 0 == (nocode_wanted & ~CODE_OFF_BIT))
        gv(RC_INT);
}

static void vsetc(CType *type, int r, CValue *vc)
{
    if (vtop >= vstack + (VSTACK_SIZE - 1))
        tcc_error("memory full (vstack)");
    vcheck_cmp();
    vtop++;
    vtop->type = *type;
    vtop->r = r;
    vtop->r2 = VT_CONST;
    vtop->c = *vc;
    vtop->sym = NULL;
}

ST_FUNC void vswap(void)
{
    SValue tmp;

    vcheck_cmp();
    tmp = vtop[0];
    vtop[0] = vtop[-1];
    vtop[-1] = tmp;
}

/* pop stack value */
ST_FUNC void vpop(void)
{
    int v;
    v = vtop->r & VT_VALMASK;
#if defined(TCC_TARGET_I386) || defined(TCC_TARGET_X86_64)
    /* for x86, we need to pop the FP stack */
    if (v == TREG_ST0) {
        o(0xd8dd); /* fstp %st(0) */
    } else
#endif
    if (v == VT_CMP) {
        /* need to put correct jump if && or || without test */
        gsym(vtop->jtrue);
        gsym(vtop->jfalse);
    }
    vtop--;
}

/* push constant of type "type" with useless value */
static void vpush(CType *type)
{
    vset(type, VT_CONST, 0);
}

/* push arbitrary 64bit constant */
static void vpush64(int ty, unsigned long long v)
{
    CValue cval;
    CType ctype = {0};
    ctype.t = ty;
    ctype.ref = NULL;
    cval.i = v;
    vsetc(&ctype, VT_CONST, &cval);
}

/* push integer constant */
ST_FUNC void vpushi(int v)
{
    vpush64(VT_INT, v);
}

/* push a pointer sized constant */
static void vpushs(addr_t v)
{
    vpush64(VT_SIZE_T, v);
}

/* push long long constant */
static inline void vpushll(long long v)
{
    vpush64(VT_LLONG, v);
}

ST_FUNC void vset(CType *type, int r, int v)
{
    CValue cval;
    cval.i = v;
    vsetc(type, r, &cval);
}

static void vseti(int r, int v)
{
    CType type = {0};
    type.t = VT_INT;
    type.ref = NULL;
    vset(&type, r, v);
}

ST_FUNC void vpushv(SValue *v)
{
    if (vtop >= vstack + (VSTACK_SIZE - 1))
        tcc_error("memory full (vstack)");
    vtop++;
    *vtop = *v;
}

static void vdup(void)
{
    vpushv(vtop);
}

/* rotate the stack element at position n-1 to the top */
ST_FUNC void vrotb(int n)
{
    SValue tmp;
    int i;
    if (--n < 1)
        return;
    vcheck_cmp();
    tmp = vtop[-n];
    for (i = 0; i < n; i++)
        vtop[-n + i] = vtop[-n + i + 1];
    vtop[0] = tmp;
}

/* rotate the top stack element into position n-1 */
ST_FUNC void vrott(int n)
{
    SValue tmp;
    int i;
    if (--n < 1)
        return;
    vcheck_cmp();
    tmp = vtop[0];
    for (i = n; i > 0; i--)
        vtop[-n + i] = vtop[-n + i - 1];
    vtop[-n] = tmp;
}

/* reverse order of the the first n stack elements */
ST_FUNC void vrev(int n)
{
    int i;
    SValue tmp;
    vcheck_cmp();
    for (i = 0, n = -n; i > ++n; --i)
        tmp = vtop[i], vtop[i] = vtop[n], vtop[n] = tmp;
}

/* ------------------------------------------------------------------------- */
/* vtop->r = VT_CMP means CPU-flags have been set from comparison or test. */

/* called from generators to set the result from relational ops  */
ST_FUNC void vset_VT_CMP(int op)
{
    vtop->r = VT_CMP;
    vtop->cmp_op = op;
    vtop->jfalse = 0;
    vtop->jtrue = 0;
}

/* called once before asking generators to load VT_CMP to a register */
static void vset_VT_JMP(void)
{
    int op = vtop->cmp_op;

    if (vtop->jtrue || vtop->jfalse) {
        int origt = vtop->type.t;
        /* we need to jump to 'mov $0,%R' or 'mov $1,%R' */
        int inv = op & (op < 2); /* small optimization */
        vseti(VT_JMP+inv, gvtst(inv, 0));
        vtop->type.t |= origt & (VT_UNSIGNED | VT_DEFSIGN);
    } else {
        /* otherwise convert flags (rsp. 0/1) to register */
        vtop->c.i = op;
        if (op < 2) /* doesn't seem to happen */
            vtop->r = VT_CONST;
    }
}

/* Set CPU Flags, doesn't yet jump */
static void gvtst_set(int inv, int t)
{
    int *p;

    if (vtop->r != VT_CMP) {
        vpushi(0);
        gen_op(TOK_NE);
        /* _BinInt 比较物化成 0/1 寄存器值，不产生 VT_CMP；再对
           该值做一次零测试，让分支拿到真实标志位（旧代码误读 c.i）。 */
        if (vtop->r != VT_CMP && (vtop->r & VT_VALMASK) < VT_CONST) {
            vpushi(0);
            gen_op(TOK_NE);
        }
        if (vtop->r != VT_CMP) /* must be VT_CONST then */
            vset_VT_CMP(vtop->c.i != 0);
    }

    p = inv ? &vtop->jfalse : &vtop->jtrue;
    *p = gjmp_append(*p, t);
}

/* Generate value test
 *
 * Generate a test for any value (jump, comparison and integers) */
static int gvtst(int inv, int t)
{
    int op, x, u;

    gvtst_set(inv, t);
    t = vtop->jtrue, u = vtop->jfalse;
    if (inv)
        x = u, u = t, t = x;
    op = vtop->cmp_op;

    /* jump to the wanted target */
    if (op > 1)
        t = gjmp_cond(op ^ inv, t);
    else if (op != inv)
        t = gjmp(t);
    /* resolve complementary jumps to here */
    gsym(u);

    vtop--;
    return t;
}

/* generate a zero or nozero test */
static void gen_test_zero(int op)
{
    if (vtop->r == VT_CMP) {
        int j;
        if (op == TOK_EQ) {
            j = vtop->jfalse;
            vtop->jfalse = vtop->jtrue;
            vtop->jtrue = j;
            vtop->cmp_op ^= 1;
        }
    } else {
        vpushi(0);
        gen_op(op);
    }
}

/* ------------------------------------------------------------------------- */
/* push a symbol value of TYPE */
ST_FUNC void vpushsym(CType *type, Sym *sym)
{
    CValue cval;
    cval.i = 0;
    vsetc(type, VT_CONST | VT_SYM, &cval);
    vtop->sym = sym;
}

/* Return a static symbol pointing to a section */
ST_FUNC Sym *get_sym_ref(CType *type, Section *sec, unsigned long offset, unsigned long size)
{
    int v;
    Sym *sym;

    v = anon_sym++;
    sym = sym_push(v, type, VT_CONST | VT_SYM, 0);
    sym->type.t |= VT_STATIC;
    put_extern_sym(sym, sec, offset, size);
    return sym;
}

/* push a reference to a section offset by adding a dummy symbol */
static void vpush_ref(CType *type, Section *sec, unsigned long offset, unsigned long size)
{
    vpushsym(type, get_sym_ref(type, sec, offset, size));  
}

/* define a new external reference to a symbol 'v' of type 'u' */
ST_FUNC Sym *external_global_sym(int v, CType *type)
{
    Sym *s;

    s = sym_find(v);
    if (!s) {
        /* push forward reference */
        s = global_identifier_push(v, type->t | VT_EXTERN, 0);
        s->type.ref = type->ref;
    } else if (IS_ASM_SYM(s)) {
        s->type.t = type->t | (s->type.t & VT_EXTERN);
        s->type.ref = type->ref;
        update_storage(s);
    }
    return s;
}

/* create an external reference with no specific type similar to asm labels.
   This avoids type conflicts if the symbol is used from C too */
ST_FUNC Sym *external_helper_sym(int v)
{
    CType ct = { VT_ASM_FUNC, NULL };
    return external_global_sym(v, &ct);
}

/* push a reference to an helper function (such as memmove) */
ST_FUNC void vpush_helper_func(int v)
{
    vpushsym(&func_old_type, external_helper_sym(v));
}

/* B1.1：按名字构造 helper（不把 __bin_* 注册成关键字，用户可声明同名）。 */
ST_FUNC void vpush_helper_name(const char *name)
{
    CType ct = { VT_ASM_FUNC, NULL };
    int tok = tok_alloc_const(name);
    vpushsym(&func_old_type, external_global_sym(tok, &ct));
}

/* Merge symbol attributes.  */
static void merge_symattr(struct SymAttr *sa, struct SymAttr *sa1)
{
    if ((sa1->aligned || sa1->aligned_bytes)
        && !(sa->aligned || sa->aligned_bytes)) {
      sa->aligned = sa1->aligned;
      sa->aligned_bytes = sa1->aligned_bytes;
      sa->alignas_spec = sa1->alignas_spec;
    }
    sa->packed |= sa1->packed;
    sa->weak |= sa1->weak;
    sa->nodebug |= sa1->nodebug;
    if (sa1->visibility != STV_DEFAULT) {
	int vis = sa->visibility;
	if (vis == STV_DEFAULT
	    || vis > sa1->visibility)
	  vis = sa1->visibility;
	sa->visibility = vis;
    }
    sa->dllexport |= sa1->dllexport;
    sa->nodecorate |= sa1->nodecorate;
    sa->dllimport |= sa1->dllimport;
    sa->deprecated |= sa1->deprecated;
}

/* Merge function attributes.  */
static void merge_funcattr(struct FuncAttr *fa, struct FuncAttr *fa1)
{
    if (fa1->func_call && !fa->func_call)
      fa->func_call = fa1->func_call;
    if (fa1->func_type && !fa->func_type)
      fa->func_type = fa1->func_type;
    if (fa1->func_args && !fa->func_args)
      fa->func_args = fa1->func_args;
    if (fa1->func_noreturn)
      fa->func_noreturn = 1;
    if (fa1->func_ctor)
      fa->func_ctor = 1;
    if (fa1->func_dtor)
      fa->func_dtor = 1;
    if (fa1->func_nodiscard)
      fa->func_nodiscard = 1;
    if (fa1->func_alwinl)
      fa->func_alwinl = 1;
    if (fa1->func_trirv_native)
      fa->func_trirv_native = 1;
}

/* Merge attributes.  */
static void merge_attr(AttributeDef *ad, AttributeDef *ad1)
{
    merge_symattr(&ad->a, &ad1->a);
    merge_funcattr(&ad->f, &ad1->f);

    if (ad1->section)
      ad->section = ad1->section;
    if (ad1->alias_target)
      ad->alias_target = ad1->alias_target;
    if (ad1->asm_label)
      ad->asm_label = ad1->asm_label;
    if (ad1->attr_mode)
      ad->attr_mode = ad1->attr_mode;
}

/* Merge some type attributes.  */
static void patch_type(Sym *sym, CType *type)
{
    if (!(type->t & VT_EXTERN) || IS_ENUM_VAL(sym->type.t)) {
        if (!(sym->type.t & VT_EXTERN))
            tcc_error("redefinition of '%s'", get_tok_str(sym->v, NULL));
        sym->type.t &= ~VT_EXTERN;
    }

    if (IS_ASM_SYM(sym)) {
        /* stay static if both are static */
        sym->type.t = type->t & (sym->type.t | ~VT_STATIC);
        sym->type.ref = type->ref;
        if ((type->t & VT_BTYPE) != VT_FUNC && !(type->t & VT_ARRAY))
            sym->r |= VT_LVAL;
    }

    if (!is_compatible_types(&sym->type, type)) {
        tcc_error("incompatible types for redefinition of '%s'",
                  get_tok_str(sym->v, NULL));

    } else if ((sym->type.t & VT_BTYPE) == VT_FUNC) {
        int static_proto = sym->type.t & VT_STATIC;
        int ft1 = sym->type.ref->f.func_type;
        int ft2 = type->ref->f.func_type;

        /* warn if static follows non-static function declaration */
        if ((type->t & VT_STATIC) && !static_proto
            /* XXX this test for inline shouldn't be here.  Until we
               implement gnu-inline mode again it silences a warning for
               mingw caused by our workarounds.  */
            && !((type->t | sym->type.t) & VT_INLINE))
            tcc_warning("static storage ignored for redefinition of '%s'",
                get_tok_str(sym->v, NULL));

        /* set 'inline' if both agree or if one has static */
        if ((type->t | sym->type.t) & VT_INLINE) {
            if (!((type->t ^ sym->type.t) & VT_INLINE)
             || ((type->t | sym->type.t) & VT_STATIC))
                static_proto |= VT_INLINE;
        }

        if (0 == (type->t & VT_EXTERN)) {
            struct FuncAttr f = sym->type.ref->f;
            /* put complete type, use static from prototype */
            sym->type.t = (type->t & ~(VT_STATIC|VT_INLINE)) | static_proto;
            if (ft1 != FUNC_OLD)
                type->ref->f.func_type = ft1;
            sym->type.ref = type->ref;
            merge_funcattr(&sym->type.ref->f, &f);
        } else {
            sym->type.t &= ~VT_INLINE | static_proto;
            if (ft1 == FUNC_OLD && ft2 != FUNC_OLD)
                sym->type.ref = type->ref;
        }

    } else {
        if ((sym->type.t & VT_ARRAY) && type->ref->c >= 0) {
            /* set array size if it was omitted in extern declaration */
            sym->type.ref->c = type->ref->c;
        }
        if ((type->t ^ sym->type.t) & VT_STATIC)
            tcc_warning("storage mismatch for redefinition of '%s'",
                get_tok_str(sym->v, NULL));
    }
}

/* Merge some storage attributes.  */
static void patch_storage(Sym *sym, AttributeDef *ad, CType *type)
{
    if (type)
        patch_type(sym, type);

#ifdef TCC_TARGET_PE
    if (sym->a.dllimport != ad->a.dllimport)
        tcc_error("incompatible dll linkage for redefinition of '%s'",
            get_tok_str(sym->v, NULL));
#endif
    merge_symattr(&sym->a, &ad->a);
    if (ad->asm_label)
        sym->asm_label = ad->asm_label;
    update_storage(sym);
}

/* copy sym to other stack */
static Sym *sym_copy(Sym *s0, Sym **ps)
{
    Sym *s;
    s = sym_malloc(), *s = *s0;
    s->prev = *ps, *ps = s;
    if ((s->v & ~SYM_STRUCT) < SYM_FIRST_ANOM)
        sym_link(s, 1);
    return s;
}

/* Symbol 's' was locally declared 'extern' (or as function), and is
   on global_stack.  Now must copy its 'ref' to global_stack too */
static void move_ref_to_global(Sym *s)
{
    Sym *l, **lp;
    int n, bt;

    bt = s->type.t & VT_BTYPE;
    if (!(bt == VT_PTR
       || bt == VT_FUNC
       || bt == VT_STRUCT
       || IS_ENUM(s->type.t)))
        return;

    for (s = s->type.ref, n = 0; s; s = s->next) {
        for (lp = &local_stack; !!(l = *lp); lp = &l->prev) {
            if (l == s) {
                *lp = s->prev;
                s->prev = global_stack, global_stack = s;
                if (n || bt == VT_PTR || bt == VT_FUNC) {
                    move_ref_to_global(s);
                } else {
                    if ((s->v & ~SYM_STRUCT) < SYM_FIRST_ANOM) {
                        /* copy struct/enum tag to local scope */
                        s->v |= SYM_FIELD;
                        l = sym_copy(s, lp);
                        l->v &= ~SYM_FIELD;
                    }
                }
                if (bt != VT_PTR)
                    n = 1;
                break;
            }
        }
        if (n == 0) /* no next (VT_PTR) or ref not on local_stack */
            break;
    }
}

/* define a new external reference to a symbol 'v' */
static Sym *external_sym(int v, CType *type, int r, AttributeDef *ad)
{
    Sym *s;

    /* look for global symbol */
    s = sym_find(v);
    while (s && s->sym_scope)
        s = s->prev_tok;

    if (!s) {
        /* push forward reference */
        s = global_identifier_push(v, type->t, 0);
        s->r |= r;
        s->a = ad->a;
        s->asm_label = ad->asm_label;
        s->type.ref = type->ref;
    } else {
        patch_storage(s, ad, type);
    }
    if (local_stack) {
        /* make sure that type->ref is on global stack */
        move_ref_to_global(s);
        /* put into local scope */
        sym_copy(s, &local_stack);
    }
    return s;
}

/* save registers up to (vtop - n) stack entry */
ST_FUNC void save_regs(int n)
{
    SValue *p, *p1;
    for(p = vstack, p1 = vtop - n; p <= p1; p++)
        save_reg(p->r);
}

/* save r to the memory stack, and mark it as being free */
ST_FUNC void save_reg(int r)
{
    save_reg_upstack(r, 0);
}

/* save r to the memory stack, and mark it as being free,
   if seen up to (vtop - n) stack entry */
ST_FUNC void save_reg_upstack(int r, int n)
{
    int l, size, align, bt, r2;
    SValue *p, *p1, sv;

    if ((r &= VT_VALMASK) >= VT_CONST)
        return;
    if (nocode_wanted)
        return;
    l = r2 = 0;
    for(p = vstack, p1 = vtop - n; p <= p1; p++) {
        if ((p->r & VT_VALMASK) == r || p->r2 == r) {
            /* must save value on stack if not already done */
            if (!l) {
                bt = p->type.t & VT_BTYPE;
                if (bt == VT_VOID)
                    continue;
                if ((p->r & VT_LVAL) || bt == VT_FUNC)
                    bt = VT_PTR;
                sv.type.t = bt;
                size = type_size(&sv.type, &align);
                l = get_temp_local_var(size, align, &r2);
                sv.r = VT_LOCAL | VT_LVAL;
                sv.c.i = l;
		sv.sym = NULL;
                store(p->r & VT_VALMASK, &sv);
#if defined(TCC_TARGET_I386) || defined(TCC_TARGET_X86_64)
                /* x86 specific: need to pop fp register ST0 if saved */
                if (r == TREG_ST0) {
                    o(0xd8dd); /* fstp %st(0) */
                }
#endif
                /* special long long case */
                if (p->r2 < VT_CONST && USING_TWO_WORDS(bt)) {
                    sv.c.i += PTR_SIZE;
                    store(p->r2, &sv);
                }
            }
            /* mark that stack entry as being saved on the stack */
            if (p->r & VT_LVAL) {
                /* also clear the bounded flag because the
                   relocation address of the function was stored in
                   p->c.i */
                p->r = (p->r & ~(VT_VALMASK | VT_BOUNDED)) | VT_LLOCAL;
            } else {
                p->r = VT_LVAL | VT_LOCAL;
                p->type.t &= ~VT_ARRAY; /* cannot combine VT_LVAL with VT_ARRAY */
            }
            p->sym = NULL;
            p->r2 = r2;
            p->c.i = l;
        }
    }
}

#ifdef TCC_TARGET_ARM
/* find a register of class 'rc2' with at most one reference on stack.
 * If none, call get_reg(rc) */
ST_FUNC int get_reg_ex(int rc, int rc2)
{
    int r;
    SValue *p;
    
    for(r=0;r<NB_REGS;r++) {
        if (reg_classes[r] & rc2) {
            int n;
            n=0;
            for(p = vstack; p <= vtop; p++) {
                if ((p->r & VT_VALMASK) == r ||
                    p->r2 == r)
                    n++;
            }
            if (n <= 1)
                return r;
        }
    }
    return get_reg(rc);
}
#endif

/* find a free register of class 'rc'. If none, save one register */
ST_FUNC int get_reg(int rc)
{
    int r;
    SValue *p;

    /* find a free register */
    for(r=0;r<NB_REGS;r++) {
        if (reg_classes[r] & rc) {
            if (nocode_wanted)
                return r;
            for(p=vstack;p<=vtop;p++) {
                if ((p->r & VT_VALMASK) == r ||
                    p->r2 == r)
                    goto notfound;
            }
            return r;
        }
    notfound: ;
    }
    
    /* no register left : free the first one on the stack (VERY
       IMPORTANT to start from the bottom to ensure that we don't
       spill registers used in gen_opi()) */
    for(p=vstack;p<=vtop;p++) {
        /* look at second register (if long long) */
        r = p->r2;
        if (r < VT_CONST && (reg_classes[r] & rc))
            goto save_found;
        r = p->r & VT_VALMASK;
        if (r < VT_CONST && (reg_classes[r] & rc)) {
        save_found:
            save_reg(r);
            return r;
        }
    }
    /* Should never comes here */
    return -1;
}

/* find a free temporary local variable (return the offset on stack) match
   size and align. If none, add new temporary stack variable */
static int get_temp_local_var(int size,int align, int *r2)
{
    int i;
    struct temp_local_variable *temp_var;
    SValue *p;
    int r;
    unsigned used = 0;

    /* mark locations that are still in use */
    for (p = vstack; p <= vtop; p++) {
	r = p->r & VT_VALMASK;
	if (r == VT_LOCAL || r == VT_LLOCAL) {
	    r = p->r2 - (VT_CONST + 1);
	    if (r >= 0 && r < MAX_TEMP_LOCAL_VARIABLE_NUMBER)
	        used |= 1<<r;
	}
    }
    for (i=0;i<nb_temp_local_vars;i++) {
	temp_var=&arr_temp_local_vars[i];
	if(!(used & 1<<i)
	 && temp_var->size>=size
	 && temp_var->align>=align) {
ret_tmp:
	    *r2 = (VT_CONST + 1) + i;
	    return temp_var->location;
	}
    }
#ifdef TCC_TARGET_TRIRV
    loc = TRI_ALIGN_DOWN(loc - size, align);
#else
    loc = (loc - size) & -align;
#endif
    if (nb_temp_local_vars<MAX_TEMP_LOCAL_VARIABLE_NUMBER) {
	temp_var=&arr_temp_local_vars[i];
	temp_var->location=loc;
	temp_var->size=size;
	temp_var->align=align;
	nb_temp_local_vars++;
	goto ret_tmp;
    }
    *r2 = VT_CONST;
    return loc;
}

/* move register 's' (of type 't') to 'r', and flush previous value of r to memory
   if needed */
static void move_reg(int r, int s, int t)
{
    SValue sv;

    if (r != s) {
        save_reg(r);
        sv.type.t = t;
        sv.type.ref = NULL;
        sv.r = s;
        sv.c.i = 0;
        load(r, &sv);
    }
}

/* get address of vtop (vtop MUST BE an lvalue) */
ST_FUNC void gaddrof(void)
{
    vtop->r &= ~VT_LVAL;
    /* tricky: if saved lvalue, then we can go back to lvalue */
    if ((vtop->r & VT_VALMASK) == VT_LLOCAL)
        vtop->r = (vtop->r & ~VT_VALMASK) | VT_LOCAL | VT_LVAL;
}

#ifdef CONFIG_TCC_BCHECK
/* generate a bounded pointer addition */
static void gen_bounded_ptr_add(void)
{
    int save = (vtop[-1].r & VT_VALMASK) == VT_LOCAL;
    if (save) {
      vpushv(&vtop[-1]);
      vrott(3);
    }
    vpush_helper_func(TOK___bound_ptr_add);
    vrott(3);
    gfunc_call(2);
    vtop -= save;
    vpushi(0);
    /* returned pointer is in REG_IRET */
    vtop->r = REG_IRET | VT_BOUNDED;
    if (nocode_wanted)
        return;
    /* relocation offset of the bounding function call point */
    vtop->c.i = (cur_text_section->reloc->data_offset - sizeof(ElfW_Rel));
}

/* patch pointer addition in vtop so that pointer dereferencing is
   also tested */
static void gen_bounded_ptr_deref(void)
{
    addr_t func;
    int size, align;
    ElfW_Rel *rel;
    Sym *sym;

    if (nocode_wanted)
        return;

    size = type_size(&vtop->type, &align);
    switch(size) {
    case  1: func = TOK___bound_ptr_indir1; break;
    case  2: func = TOK___bound_ptr_indir2; break;
    case  4: func = TOK___bound_ptr_indir4; break;
    case  8: func = TOK___bound_ptr_indir8; break;
    case 12: func = TOK___bound_ptr_indir12; break;
    case 16: func = TOK___bound_ptr_indir16; break;
    default:
        /* may happen with struct member access */
        return;
    }
    sym = external_helper_sym(func);
    if (!sym->c)
        put_extern_sym(sym, NULL, 0, 0);
    /* patch relocation */
    /* XXX: find a better solution ? */
    rel = (ElfW_Rel *)(cur_text_section->reloc->data + vtop->c.i);
    rel->r_info = ELFW(R_INFO)(sym->c, ELFW(R_TYPE)(rel->r_info));
}

/* generate lvalue bound code */
static void gbound(void)
{
    CType type1 = {0};

    vtop->r &= ~VT_MUSTBOUND;
    /* if lvalue, then use checking code before dereferencing */
    if (vtop->r & VT_LVAL) {
        /* if not VT_BOUNDED value, then make one */
        if (!(vtop->r & VT_BOUNDED)) {
            /* must save type because we must set it to int to get pointer */
            type1 = vtop->type;
            vtop->type.t = VT_PTR;
            gaddrof();
            vpushi(0);
            gen_bounded_ptr_add();
            vtop->r |= VT_LVAL;
            vtop->type = type1;
        }
        /* then check for dereferencing */
        gen_bounded_ptr_deref();
    }
}

/* we need to call __bound_ptr_add before we start to load function
   args into registers */
ST_FUNC void gbound_args(int nb_args)
{
    int i, v;
    SValue *sv;

    for (i = 1; i <= nb_args; ++i)
        if (vtop[1 - i].r & VT_MUSTBOUND) {
            vrotb(i);
            gbound();
            vrott(i);
        }

    sv = vtop - nb_args;
    if (sv->r & VT_SYM) {
        v = sv->sym->v;
        if (v == TOK_setjmp
          || v == TOK__setjmp
#ifndef TCC_TARGET_PE
          || v == TOK_sigsetjmp
          || v == TOK___sigsetjmp
#endif
          ) {
            vpush_helper_func(TOK___bound_setjmp);
            vpushv(sv + 1);
            gfunc_call(1);
            func_bound_add_epilog = 1;
        }
        if (v == TOK_alloca)
            func_bound_add_epilog = 1;
#if TARGETOS_NetBSD
        if (v == TOK_longjmp) /* undo rename to __longjmp14 */
            sv->sym->asm_label = TOK___bound_longjmp;
#endif
    }
}

/* Add bounds for local symbols from S to E (via ->prev) */
static void add_local_bounds(Sym *s, Sym *e)
{
    for (; s != e; s = s->prev) {
        if (!s->v || (s->r & VT_VALMASK) != VT_LOCAL)
          continue;
        /* Add arrays/structs/unions because we always take address */
        if ((s->type.t & VT_ARRAY)
            || (s->type.t & VT_BTYPE) == VT_STRUCT
            || s->a.addrtaken) {
            /* add local bound info */
            int align, size = type_size(&s->type, &align);
            addr_t *bounds_ptr = section_ptr_add(lbounds_section,
                                                 2 * sizeof(addr_t));
            bounds_ptr[0] = s->c;
            bounds_ptr[1] = size;
        }
    }
}
#endif

/* add debug info for locals or function parameters, optionally
   register bounds */
static void tcc_debug_end_scope(Sym *b, int bounds)
{
#ifdef CONFIG_TCC_BCHECK
    if (tcc_state->do_bounds_check && bounds)
        add_local_bounds(local_stack, b);
#endif
    tcc_add_debug_info (tcc_state, local_stack, b);
}

/* increment an lvalue pointer */
static void incr_offset(int offset)
{
    int t = vtop->type.t;
    gaddrof(); /* remove VT_LVAL */
    vtop->type.t = VT_PTRDIFF_T; /* set scalar type */
    vpushs(offset);
    gen_op('+');
    vtop->r |= VT_LVAL;
    vtop->type.t = t;
}

static void incr_bf_adr(int o)
{
    vtop->type.t = VT_BYTE | VT_UNSIGNED;
    incr_offset(o);
}

/* single-byte load mode for packed or otherwise unaligned bitfields */
static void load_packed_bf(CType *type, int bit_pos, int bit_size)
{
    int n, o, bits;
    save_reg_upstack(vtop->r, 1);
    vpush64(type->t & VT_BTYPE, 0); // B X
    bits = 0, o = bit_pos >> 3, bit_pos &= 7;
    do {
        vswap(); // X B
        incr_bf_adr(o);
        vdup(); // X B B
        n = 8 - bit_pos;
        if (n > bit_size)
            n = bit_size;
        if (bit_pos)
            vpushi(bit_pos), gen_op(TOK_SHR), bit_pos = 0; // X B Y
        if (n < 8)
            vpushi((1 << n) - 1), gen_op('&');
        gen_cast(type);
        if (bits)
            vpushi(bits), gen_op(TOK_SHL);
        vrotb(3); // B Y X
        gen_op('|'); // B X
        bits += n, bit_size -= n, o = 1;
    } while (bit_size);
    vswap(), vpop();
    if (!(type->t & VT_UNSIGNED)) {
        n = ((type->t & VT_BTYPE) == VT_LLONG ? 64 : 32) - bits;
        vpushi(n), gen_op(TOK_SHL);
        vpushi(n), gen_op(TOK_SAR);
    }
}

/* single-byte store mode for packed or otherwise unaligned bitfields */
static void store_packed_bf(int bit_pos, int bit_size)
{
    int bits, n, o, m, c;
    c = (vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST;
    vswap(); // X B
    save_reg_upstack(vtop->r, 1);
    bits = 0, o = bit_pos >> 3, bit_pos &= 7;
    do {
        incr_bf_adr(o); // X B
        vswap(); //B X
        c ? vdup() : gv_dup(); // B V X
        vrott(3); // X B V
        if (bits)
            vpushi(bits), gen_op(TOK_SHR);
        if (bit_pos)
            vpushi(bit_pos), gen_op(TOK_SHL);
        n = 8 - bit_pos;
        if (n > bit_size)
            n = bit_size;
        if (n < 8) {
            m = ((1 << n) - 1) << bit_pos;
            vpushi(m), gen_op('&'); // X B V1
            vpushv(vtop-1); // X B V1 B
            vpushi(m & 0x80 ? ~m & 0x7f : ~m);
            gen_op('&'); // X B V1 B1
            gen_op('|'); // X B V2
        }
        vdup(), vtop[-1] = vtop[-2]; // X B B V2
        vstore(), vpop(); // X B
        bits += n, bit_size -= n, bit_pos = 0, o = 1;
    } while (bit_size);
    vpop(), vpop();
}

static int adjust_bf(SValue *sv, int bit_pos, int bit_size)
{
    int t;
    if (0 == sv->type.ref)
        return 0;
    t = sv->type.ref->auxtype;
    if (t != -1 && t != VT_STRUCT) {
        sv->type.t = (sv->type.t & ~(VT_BTYPE | VT_LONG)) | t;
        sv->r |= VT_LVAL;
    }
    return t;
}

/* store vtop a register belonging to class 'rc'. lvalues are
   converted to values. Cannot be used if cannot be converted to
   register value (such as structures). */
ST_FUNC int gv(int rc)
{
    int r, r2, r_ok, r2_ok, rc2, bt;
    int bit_pos, bit_size, size, align;

    /* NOTE: get_reg can modify vstack[] */
    if (vtop->type.t & VT_BITFIELD) {
        CType type = {0};

        bit_pos = BIT_POS(vtop->type.t);
        bit_size = BIT_SIZE(vtop->type.t);
        /* remove bit field info to avoid loops */
        vtop->type.t &= ~VT_STRUCT_MASK;

        type.ref = NULL;
        type.t = vtop->type.t & VT_UNSIGNED;
        if ((vtop->type.t & VT_BTYPE) == VT_BOOL)
            type.t |= VT_UNSIGNED;

        r = adjust_bf(vtop, bit_pos, bit_size);

        if ((vtop->type.t & VT_BTYPE) == VT_LLONG)
            type.t |= VT_LLONG;
        else
            type.t |= VT_INT;

        if (r == VT_STRUCT) {
            load_packed_bf(&type, bit_pos, bit_size);
        } else {
            int bits = (type.t & VT_BTYPE) == VT_LLONG ? 64 : 32;
            /* cast to int to propagate signedness in following ops */
            gen_cast(&type);
            /* generate shifts */
            vpushi(bits - (bit_pos + bit_size));
            gen_op(TOK_SHL);
            vpushi(bits - bit_size);
            /* NOTE: transformed to SHR if unsigned */
            gen_op(TOK_SAR);
        }
        r = gv(rc);
    } else {
        if (is_float(vtop->type.t) && 
            (vtop->r & (VT_VALMASK | VT_LVAL)) == VT_CONST) {
            /* CPUs usually cannot use float constants, so we store them
               generically in data segment */
            init_params p = { rodata_section };
            unsigned long offset;
            size = type_size(&vtop->type, &align);
            if (NODATA_WANTED)
                size = 0, align = 1;
            offset = section_add(p.sec, size, align);
            vpush_ref(&vtop->type, p.sec, offset, size);
	    vswap();
	    init_putv(&p, &vtop->type, offset);
	    vtop->r |= VT_LVAL;
        }
#ifdef CONFIG_TCC_BCHECK
        if (vtop->r & VT_MUSTBOUND) 
            gbound();
#endif

        bt = vtop->type.t & VT_BTYPE;
        if (bt == VT_VOID || bt == VT_STRUCT) /* should not happen */
            return vtop->r;

#ifdef TCC_TARGET_RISCV64
        /* XXX mega hack */
        if (bt == VT_LDOUBLE && rc == RC_FLOAT)
          rc = RC_INT;
#endif
        rc2 = RC2_TYPE(bt, rc);

        /* need to reload if:
           - constant
           - lvalue (need to dereference pointer)
           - already a register, but not in the right class */
        r = vtop->r & VT_VALMASK;
        r_ok = !(vtop->r & VT_LVAL) && (r < VT_CONST) && (reg_classes[r] & rc);
        r2_ok = !rc2 || ((vtop->r2 < VT_CONST) && (reg_classes[vtop->r2] & rc2));

        if (!r_ok || !r2_ok) {

            if (!r_ok) {
                if (1 /* we can 'mov (r),r' in cases */
                    && r < VT_CONST
                    && (reg_classes[r] & rc)
                    && !rc2
                    )
                    save_reg_upstack(r, 1);
                else
                    r = get_reg(rc);
            }

            if (rc2) {
                int load_type = (bt == VT_QFLOAT) ? VT_DOUBLE : VT_PTRDIFF_T;
                int original_type = vtop->type.t;

                /* two register type load :
                   expand to two words temporarily */
                if ((vtop->r & (VT_VALMASK | VT_LVAL)) == VT_CONST) {
                    /* load constant */
                    unsigned long long ll = vtop->c.i;
                    vtop->c.i = ll; /* first word */
                    load(r, vtop);
                    vtop->r = r; /* save register value */
                    vpushi(ll >> 32); /* second word */
                } else if (vtop->r & VT_LVAL) {
                    /* We do not want to modifier the long long pointer here.
                       So we save any other instances down the stack */
                    save_reg_upstack(vtop->r, 1);
                    /* load from memory */
                    vtop->type.t = load_type;
                    load(r, vtop);
                    vdup();
                    vtop[-1].r = r; /* save register value */
                    /* increment pointer to get second word */
                    incr_offset(PTR_SIZE);
                } else {
                    /* move registers */
                    if (!r_ok)
                        load(r, vtop);
                    if (r2_ok && vtop->r2 < VT_CONST)
                        goto done;
                    vdup();
                    vtop[-1].r = r; /* save register value */
                    vtop->r = vtop[-1].r2;
                }
                /* Allocate second register. Here we rely on the fact that
                   get_reg() tries first to free r2 of an SValue. */
                r2 = get_reg(rc2);
                load(r2, vtop);
                vpop();
                /* write second register */
                vtop->r2 = r2;
            done:
                vtop->type.t = original_type;
            } else {
                if (vtop->r == VT_CMP)
                    vset_VT_JMP();
                /* one register type load */
                load(r, vtop);
            }
        }
        vtop->r = r;
#ifdef TCC_TARGET_C67
        /* uses register pairs for doubles */
        if (bt == VT_DOUBLE)
            vtop->r2 = r+1;
#endif
    }
    return r;
}

/* generate vtop[-1] and vtop[0] in resp. classes rc1 and rc2 */
ST_FUNC void gv2(int rc1, int rc2)
{
    /* generate more generic register first. But VT_JMP or VT_CMP
       values must be generated first in all cases to avoid possible
       reload errors */
    if (vtop->r != VT_CMP && rc1 <= rc2) {
        vswap();
        gv(rc1);
        vswap();
        gv(rc2);
        /* test if reload is needed for first register */
        if ((vtop[-1].r & VT_VALMASK) >= VT_CONST) {
            vswap();
            gv(rc1);
            vswap();
        }
    } else {
        gv(rc2);
        vswap();
        gv(rc1);
        vswap();
        /* test if reload is needed for first register */
        if ((vtop[0].r & VT_VALMASK) >= VT_CONST) {
            gv(rc2);
        }
    }
}

#if PTR_SIZE == 4
/* expand 64bit on stack in two ints */
ST_FUNC void lexpand(void)
{
    int u, v;
    u = vtop->type.t & (VT_DEFSIGN | VT_UNSIGNED);
    v = vtop->r & (VT_VALMASK | VT_LVAL);
    if (v == VT_CONST) {
        vdup();
        vtop[0].c.i >>= 32;
    } else if (v == (VT_LVAL|VT_CONST) || v == (VT_LVAL|VT_LOCAL)) {
        vdup();
        vtop[0].c.i += 4;
    } else {
        gv(RC_INT);
        vdup();
        vtop[0].r = vtop[-1].r2;
        vtop[0].r2 = vtop[-1].r2 = VT_CONST;
    }
    vtop[0].type.t = vtop[-1].type.t = VT_INT | u;
}
#endif

#if PTR_SIZE == 4
/* build a long long from two ints */
static void lbuild(int t)
{
    gv2(RC_INT, RC_INT);
    vtop[-1].r2 = vtop[0].r;
    vtop[-1].type.t = t;
    vpop();
}
#endif

/* convert stack entry to register and duplicate its value in another
   register */
static void gv_dup(void)
{
    int t, rc, r;

    t = vtop->type.t;
#if PTR_SIZE == 4
    if ((t & VT_BTYPE) == VT_LLONG) {
        if (t & VT_BITFIELD) {
            gv(RC_INT);
            t = vtop->type.t;
        }
        lexpand();
        gv_dup();
        vswap();
        vrotb(3);
        gv_dup();
        vrotb(4);
        /* stack: H L L1 H1 */
        lbuild(t);
        vrotb(3);
        vrotb(3);
        vswap();
        lbuild(t);
        vswap();
        return;
    }
#endif
    /* duplicate value */
    rc = RC_TYPE(t);
    gv(rc);
    r = get_reg(rc);
    vdup();
    load(r, vtop);
    vtop->r = r;
}

#if PTR_SIZE == 4
/* generate CPU independent (unsigned) long long operations */
static void gen_opl(int op)
{
    int t, a, b, op1, c, i;
    int func;
    unsigned short reg_iret = REG_IRET;
    unsigned short reg_lret = REG_IRE2;
    SValue tmp;

    switch(op) {
    case '/':
    case TOK_PDIV:
        func = TOK___divdi3;
        goto gen_func;
    case TOK_UDIV:
        func = TOK___udivdi3;
        goto gen_func;
    case '%':
        func = TOK___moddi3;
        goto gen_mod_func;
    case TOK_UMOD:
        func = TOK___umoddi3;
    gen_mod_func:
#ifdef TCC_ARM_EABI
        reg_iret = TREG_R2;
        reg_lret = TREG_R3;
#endif
    gen_func:
        /* call generic long long function */
        vpush_helper_func(func);
        vrott(3);
        gfunc_call(2);
        vpushi(0);
        vtop->r = reg_iret;
        vtop->r2 = reg_lret;
        break;
    case '^':
    case '&':
    case '|':
    case '*':
    case '+':
    case '-':
        //pv("gen_opl A",0,2);
        t = vtop->type.t;
        vswap();
        lexpand();
        vrotb(3);
        lexpand();
        /* stack: L1 H1 L2 H2 */
        tmp = vtop[0];
        vtop[0] = vtop[-3];
        vtop[-3] = tmp;
        tmp = vtop[-2];
        vtop[-2] = vtop[-3];
        vtop[-3] = tmp;
        vswap();
        /* stack: H1 H2 L1 L2 */
        //pv("gen_opl B",0,4);
        if (op == '*') {
            vpushv(vtop - 1);
            vpushv(vtop - 1);
            gen_op(TOK_UMULL);
            lexpand();
            /* stack: H1 H2 L1 L2 ML MH */
            for(i=0;i<4;i++)
                vrotb(6);
            /* stack: ML MH H1 H2 L1 L2 */
            tmp = vtop[0];
            vtop[0] = vtop[-2];
            vtop[-2] = tmp;
            /* stack: ML MH H1 L2 H2 L1 */
            gen_op('*');
            vrotb(3);
            vrotb(3);
            gen_op('*');
            /* stack: ML MH M1 M2 */
            gen_op('+');
            gen_op('+');
        } else if (op == '+' || op == '-') {
            /* XXX: add non carry method too (for MIPS or alpha) */
            if (op == '+')
                op1 = TOK_ADDC1;
            else
                op1 = TOK_SUBC1;
            gen_op(op1);
            /* stack: H1 H2 (L1 op L2) */
            vrotb(3);
            vrotb(3);
            gen_op(op1 + 1); /* TOK_xxxC2 */
        } else {
            gen_op(op);
            /* stack: H1 H2 (L1 op L2) */
            vrotb(3);
            vrotb(3);
            /* stack: (L1 op L2) H1 H2 */
            gen_op(op);
            /* stack: (L1 op L2) (H1 op H2) */
        }
        /* stack: L H */
        lbuild(t);
        break;
    case TOK_SAR:
    case TOK_SHR:
    case TOK_SHL:
        if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST) {
            t = vtop[-1].type.t;
            vswap();
            lexpand();
            vrotb(3);
            /* stack: L H shift */
            c = (int)vtop->c.i;
            /* constant: simpler */
            /* NOTE: all comments are for SHL. the other cases are
               done by swapping words */
            vpop();
            if (op != TOK_SHL)
                vswap();
            if (c >= 32) {
                /* stack: L H */
                vpop();
                if (c > 32) {
                    vpushi(c - 32);
                    gen_op(op);
                }
                if (op != TOK_SAR) {
                    vpushi(0);
                } else {
                    gv_dup();
                    vpushi(31);
                    gen_op(TOK_SAR);
                }
                vswap();
            } else {
                vswap();
                gv_dup();
                /* stack: H L L */
                vpushi(c);
                gen_op(op);
                vswap();
                vpushi(32 - c);
                if (op == TOK_SHL)
                    gen_op(TOK_SHR);
                else
                    gen_op(TOK_SHL);
                vrotb(3);
                /* stack: L L H */
                vpushi(c);
                if (op == TOK_SHL)
                    gen_op(TOK_SHL);
                else
                    gen_op(TOK_SHR);
                gen_op('|');
            }
            if (op != TOK_SHL)
                vswap();
            lbuild(t);
        } else {
            /* XXX: should provide a faster fallback on x86 ? */
            switch(op) {
            case TOK_SAR:
                func = TOK___ashrdi3;
                goto gen_func;
            case TOK_SHR:
                func = TOK___lshrdi3;
                goto gen_func;
            case TOK_SHL:
                func = TOK___ashldi3;
                goto gen_func;
            }
        }
        break;
    default:
        /* compare operations */
        t = vtop->type.t;
        vswap();
        lexpand();
        vrotb(3);
        lexpand();
        /* stack: L1 H1 L2 H2 */
        tmp = vtop[-1];
        vtop[-1] = vtop[-2];
        vtop[-2] = tmp;
        /* stack: L1 L2 H1 H2 */
        if (!cur_switch || cur_switch->bsym) {
            /* avoid differnt registers being saved in branches.
               This is not needed when comparing switch cases */
            save_regs(4);
        }
        /* compare high */
        op1 = op;
        /* when values are equal, we need to compare low words. since
           the jump is inverted, we invert the test too. */
        if (op1 == TOK_LT)
            op1 = TOK_LE;
        else if (op1 == TOK_GT)
            op1 = TOK_GE;
        else if (op1 == TOK_ULT)
            op1 = TOK_ULE;
        else if (op1 == TOK_UGT)
            op1 = TOK_UGE;
        a = 0;
        b = 0;
        gen_op(op1);
        if (op == TOK_NE) {
            b = gvtst(0, 0);
        } else {
            a = gvtst(1, 0);
            if (op != TOK_EQ) {
                /* generate non equal test */
                vpushi(0);
                vset_VT_CMP(TOK_NE);
                b = gvtst(0, 0);
            }
        }
        /* compare low. Always unsigned */
        op1 = op;
        if (op1 == TOK_LT)
            op1 = TOK_ULT;
        else if (op1 == TOK_LE)
            op1 = TOK_ULE;
        else if (op1 == TOK_GT)
            op1 = TOK_UGT;
        else if (op1 == TOK_GE)
            op1 = TOK_UGE;
        gen_op(op1);
#if 0//def TCC_TARGET_I386
        if (op == TOK_NE) { gsym(b); break; }
        if (op == TOK_EQ) { gsym(a); break; }
#endif
        gvtst_set(1, a);
        gvtst_set(0, b);
        break;
    }
}
#endif

/* normalize values */
static uint64_t value64(uint64_t l1, int t)
{
    if ((t & VT_BTYPE) == VT_LLONG
        || (PTR_SIZE == 8 && (t & VT_BTYPE) == VT_PTR))
        return l1;
#if defined TCC_TARGET_TRIRV
    /* TriRV int = 40 trit（全域 ≈1.2e19）> 2^32：VT_INT 常量不截 32 位——
       保持词法的 64 位值（覆盖 |v| < 2^63 ≈ 3^38.7；超限字面量在 tccpp 词法
       int64 上限诚实失败，>2^63 特殊值常量由 musl_tri 惰性运行时计算）。
       坑实录：曾 32 位截断——strtod_tri 的 10^16/3^28 系数全错（T-2.4 暴露，
       trirv_cc 同源码 oracle 全对——差异即此）。gen_opic 折叠仍 uint64
       （§1.3 LP32 折叠拍板不变：分歧仅大数乘溢出场景，比 32 位截断严格更好）。 */
    if ((t & VT_BTYPE) == VT_INT)
        return l1;
#endif
    else if (t & VT_UNSIGNED)
        return (uint32_t)l1;
    else
        return (uint32_t)l1 | -(l1 & 0x80000000);
}

static uint64_t gen_opic_sdiv(uint64_t a, uint64_t b)
{
    uint64_t x = (a >> 63 ? -a : a) / (b >> 63 ? -b : b);
    return (a ^ b) >> 63 ? -x : x;
}

static int gen_opic_lt(uint64_t a, uint64_t b)
{
    return (a ^ (uint64_t)1 << 63) < (b ^ (uint64_t)1 << 63);
}

#if defined TCC_TARGET_TRIRV
/* 三值本征常量折叠辅助（2026-11-22 方言拍板，方案 A 折叠退役）：
 * 40-trit 域逐 trit 运算，__int128 全域（3^40 ≈ 1.2e19 < 2^64，u64 亦可容）。
 * 负 int64 常量先映回 raw（+3^40）。结果 ≥ 2^63 装不回 CValue.i，
 * 由调用方回退 general_case（寄存器全域运行时）。 */
/* 3^40 本身超 40-trit 单字上界 1：写作常量表达式（MAX+1）会在两种方言下都被
 * expr_const/域检查拒（T-0 实录）。u128 是 80-trit 容器，运行期合成即可：
 * MAX 由域内字面量构造（0xa8b8b452291fe820 = 3^40-1 恰在上界），MOD=MAX+1 运行期加。 */
#define TRI_FOLD_MAX tri_u128_make(0u, 0xa8b8b452291fe820ULL)
static tri_u128 tri_fold_mod(void)
{
    static tri_u128 v;
    static int init;
    if (!init) {
        v = tri_u128_add(TRI_FOLD_MAX, tri_u128_from_u64(1u));
        init = 1;
    }
    return v;
}
#define TRI_FOLD_MOD tri_fold_mod()
#define TRI_U3 tri_u128_from_u64(3)

static tri_u128 tri_fold_raw(int64_t v)
{
    tri_u128 r = tri_u128_from_i64(v);
    if (v < 0)
        r = tri_u128_add(r, TRI_FOLD_MOD);
    return r;
}

static tri_u128 tri_pow3(int k)
{
    tri_u128 r = tri_u128_from_u64(1);
    int i;
    for (i = 0; i < k; i++)
        r = tri_u128_mul(r, TRI_U3);
    return r;
}

static tri_u128 tri_fold_tritwise(tri_u128 a, tri_u128 b, int op)
{
    tri_u128 r = tri_u128_from_u64(0), p = tri_u128_from_u64(1);
    int i;
    for (i = 0; i < 45; i++) {
        uint64_t ta = tri_u128_to_u64(tri_u128_umod(a, TRI_U3));
        uint64_t tb = tri_u128_to_u64(tri_u128_umod(b, TRI_U3));
        uint64_t t;
        a = tri_u128_udiv(a, TRI_U3);
        b = tri_u128_udiv(b, TRI_U3);
        if (op == 0) t = ta < tb ? ta : tb;        /* & = TAND 逐 trit min */
        else if (op == 1) t = ta > tb ? ta : tb;   /* | = TOR 逐 trit max */
        else t = tri_u128_to_u64(tri_u128_umod(
                     tri_u128_add(tri_u128_from_u64(ta),
                                  tri_u128_from_u64(tb)), TRI_U3));
        r = tri_u128_add(r, tri_u128_mul(tri_u128_from_u64(t), p));
        p = tri_u128_mul(p, TRI_U3);
    }
    return r;
}
#endif

/* handle integer constant optimizations and various machine
   independent opt */
static void gen_opic(int op)
{
    SValue *v1 = vtop - 1;
    SValue *v2 = vtop;
    int t1 = v1->type.t & VT_BTYPE;
    int t2 = v2->type.t & VT_BTYPE;
#ifdef TCC_TARGET_TRIRV
    /* >2^63 的 40-trit 字面量不在带符号 64-bit 常量槽里：一律回退运行时，
       由后端 load() 物化 raw 字、ISA 的 40-trit 加减乘除/比较处理。
       常量折叠不得读 c.i（那是侧表索引）。 */
    if ((v1->r | v2->r) & VT_BIGLIT)
        goto general_case;
#endif
    int c1 = (v1->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST;
    int c2 = (v2->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST;
    uint64_t l1 = c1 ? value64(v1->c.i, v1->type.t) : 0;
    uint64_t l2 = c2 ? value64(v2->c.i, v2->type.t) : 0;
#if !defined TCC_TARGET_TRIRV
    int shm = (t1 == VT_LLONG) ? 63 : 31;   /* 上游二进制折叠的 32/64 移位掩码；本征移位无此口径 */
#endif
    int r;

    if (c1 && c2) {
#if defined TCC_TARGET_TRIRV
        /* ADR-01 v2：2^63..3^40 的常量是 raw 字（mod 3^40），二进制 u64
           折叠语义错误（(3^40-1)+1 应 ≡ 0；u64 折叠得 3^40≠0 实证）。
           这类操作数一律按三值域（原生有符号 40-trit）折叠。 */
        if ((uint64_t)v1->c.i >= ((uint64_t)1 << 63)
            || (uint64_t)v2->c.i >= ((uint64_t)1 << 63)) {
            /* 无符号类型的 c.i ≥2^63 是 raw 位模式本身；有符号类型经
               gen_cast 规范化后是原生负值 → tri_fold_raw 映回 raw。 */
            tri_u128 A = (v1->type.t & VT_UNSIGNED)
                ? tri_u128_from_u64((uint64_t)v1->c.i)
                : tri_fold_raw((int64_t)v1->c.i);
            tri_u128 B = (v2->type.t & VT_UNSIGNED)
                ? tri_u128_from_u64((uint64_t)v2->c.i)
                : tri_fold_raw((int64_t)v2->c.i);
            long long na, nb;
            na = tri_u128_to_i64(
                tri_u128_cmpu(A, tri_u128_from_u64(0x545c5a29148ff410ULL)) > 0
                ? tri_u128_sub(A, TRI_FOLD_MOD) : A);
            nb = tri_u128_to_i64(
                tri_u128_cmpu(B, tri_u128_from_u64(0x545c5a29148ff410ULL)) > 0
                ? tri_u128_sub(B, TRI_FOLD_MOD) : B);
            tri_u128 halfv = tri_u128_from_u64(0x545c5a29148ff410ULL); /* (3^40-1)/2 */
            #define TRI_NATIVE_FROM(x) (tri_u128_to_i64(                 tri_u128_cmpu((x), halfv) > 0                 ? tri_u128_sub((x), TRI_FOLD_MOD) : (x)))
            #define TRI_TO_NATIVE(x) (tri_u128_to_i64(                 tri_u128_cmpu((x), halfv) > 0                 ? tri_u128_sub((x), TRI_FOLD_MOD) : (x)))
            switch (op) {
            case '+': case '-': case '*': {
                tri_u128 P;
                if (op == '+')
                    P = tri_u128_add(A, B);
                else if (op == '-')
                    /* S2/B1 挂账修复：A<B 时 tri_u128_sub 下溢加 2^128，而
                       2^128 mod 3^40 ≠ 0 → 泄漏（-(-5) = 0-(3^40-5) 折叠成
                       -558778513335778809 实证）。raw 域模减：A+M-B。 */
                    P = tri_u128_cmpu(A, B) >= 0
                        ? tri_u128_sub(A, B)
                        : tri_u128_sub(tri_u128_add(A, TRI_FOLD_MOD), B);
                else
                    P = tri_u128_mul(A, B);   /* S2/B1 层 4 根因：* 必须用 A×B（128 位 raw 域）——旧 na×nb 走 int64 截断值，
                                              TRI_NATIVE_FROM(3^40−1)=−1 是 2^128−1 符号扩展，umod(3^40) 得
                                              (2^128−1)%3^40=0xa0f786393d9fea22 垃圾（p[-1] 的 −1×1 折叠错 → 地址越界） */
                P = tri_u128_umod(P, TRI_FOLD_MOD);
                l1 = (uint64_t)TRI_TO_NATIVE(P);
                break;
            }
            case '/': case TOK_PDIV:
                if (nb == 0) goto general_case;
                l1 = (uint64_t)(na / nb); break;
            case '%': case TOK_UMOD:
                if (nb == 0) goto general_case;
                l1 = (uint64_t)(na % nb); break;
            case TOK_EQ: l1 = na == nb; break;
            case TOK_NE: l1 = na != nb; break;
            case TOK_LT: l1 = na < nb; break;
            case TOK_GT: l1 = na > nb; break;
            case TOK_LE: l1 = na <= nb; break;
            case TOK_GE: l1 = na >= nb; break;
            case TOK_ULT: l1 = tri_u128_cmpu(A, B) < 0; break;
            case TOK_UGE: l1 = tri_u128_cmpu(A, B) >= 0; break;
            case TOK_ULE: l1 = tri_u128_cmpu(A, B) <= 0; break;
            case TOK_UGT: l1 = tri_u128_cmpu(A, B) > 0; break;
            default: goto general_case;
            }
            /* 有符号结果类型：value64 会按位模式取回；无符号结果若 raw ≥ 2^63
               装不回带符号语义槽 → 回退运行时（load() 全域物化）。 */
            if ((v1->type.t & VT_UNSIGNED)
                && l1 >= ((uint64_t)1 << 63))
              goto general_case;
            v1->c.i = value64(l1, v1->type.t);
            v1->r |= v2->r & VT_NONCONST;
            vtop--;
            goto folded_done;
        }
#endif
        switch(op) {
        case '+': l1 += l2; break;
        case '-': l1 -= l2; break;
#if defined TCC_TARGET_TRIRV
        /* 三值本征：逐 trit TAND/TOR/XOR（raw 域全域折叠）。结果 ≥ 2^63
           装不回常量槽 → 回退运行时（后端寄存器全域单指令）。注意本征
           XOR 不自反：a^a = 逐 trit 2a mod 3 ≠ 0。 */
        case '&': case '^': case '|':
            if (tri_host_c_mode) {   /* HOST_C TU：常量折叠用标准二进制语义（S2/B1） */
                if (op == '&') l1 &= l2; else if (op == '|') l1 |= l2; else l1 ^= l2;
                break;
            }
            {
                tri_u128 rr =
                    tri_fold_tritwise(tri_fold_raw((int64_t)l1),
                                      tri_fold_raw((int64_t)l2),
                                      op == '&' ? 0 : op == '|' ? 1 : 2);
                if (tri_u128_cmpu(rr, tri_u128_shl(tri_u128_from_u64(1), 63)) >= 0)
                    goto general_case;
                l1 = tri_u128_to_u64(rr);
            }
            break;
#else
        case '&': l1 &= l2; break;
        case '^': l1 ^= l2; break;
        case '|': l1 |= l2; break;
#endif
        case '*': l1 *= l2; break;

        case TOK_PDIV:
        case '/':
        case '%':
        case TOK_UDIV:
        case TOK_UMOD:
            /* if division by zero, generate explicit division */
            if (l2 == 0) {
                if (CONST_WANTED && !NOEVAL_WANTED)
                    tcc_error("division by zero in constant");
                goto general_case;
            }
            switch(op) {
            default: l1 = gen_opic_sdiv(l1, l2); break;
            case '%': l1 = l1 - l2 * gen_opic_sdiv(l1, l2); break;
            case TOK_UDIV: l1 = l1 / l2; break;
            case TOK_UMOD: l1 = l1 % l2; break;
            }
            break;
#if defined TCC_TARGET_TRIRV
        /* 三值本征移位：<< = ×3^k mod 3^40，>> 无符号 = raw ÷3^k，>> 有符号
           = ÷3^k 向零截断（≡ 除法口径，后端 SRAI 同语义）。k ≤ 44 折叠；
           k ≥ 45 回退后端（k∈[45,4096] 发 0/符号，>4096 编译期报错）。 */
        case TOK_SHL:
            if (tri_host_c_mode) {   /* HOST_C：常量折叠二进制语义（T1 同族，0x80000000u>>1 实证三值残留） */
                int shm_ = ((vtop[-1].type.t & VT_BTYPE) == VT_LLONG) ? 63 : 31;
                if (l2 < 0 || l2 > shm_) goto general_case;
                l1 = (uint64_t)l1 << l2; break;
            }
            if (l2 > 44) goto general_case;
            {
                tri_u128 rr = tri_u128_mul(tri_fold_raw((int64_t)l1),
                                           tri_pow3((int)l2));
                rr = tri_u128_umod(rr, TRI_FOLD_MOD);
                if (tri_u128_cmpu(rr, tri_u128_shl(tri_u128_from_u64(1), 63)) >= 0)
                    goto general_case;
                l1 = tri_u128_to_u64(rr);
            }
            break;
        case TOK_SHR:
            if (tri_host_c_mode) {
                int shm_ = ((vtop[-1].type.t & VT_BTYPE) == VT_LLONG) ? 63 : 31;
                if (l2 < 0 || l2 > shm_) goto general_case;
                l1 = (uint64_t)l1 >> l2; break;
            }
            if (l2 > 44) goto general_case;
            l1 = tri_u128_to_u64(tri_u128_udiv(tri_fold_raw((int64_t)l1),
                                               tri_pow3((int)l2)));
            break;
        case TOK_SAR:
            if (tri_host_c_mode) {
                int shm_ = ((vtop[-1].type.t & VT_BTYPE) == VT_LLONG) ? 63 : 31;
                if (l2 < 0 || l2 > shm_) goto general_case;
                l1 = (uint64_t)((int64_t)l1 >> l2); break;
            }
            if (l2 > 44) goto general_case;
            l1 = (uint64_t)((int64_t)l1 / tri_u128_to_i64(tri_pow3((int)l2)));  /* C / 向零截断 = SRA 口径 */
            break;
#else
        case TOK_SHL: l1 <<= (l2 & shm); break;
        case TOK_SHR: l1 >>= (l2 & shm); break;
        case TOK_SAR:
            l1 = (l1 >> 63) ? ~(~l1 >> (l2 & shm)) : l1 >> (l2 & shm);
            break;
#endif
            /* tests */
        case TOK_ULT: l1 = l1 < l2; break;
        case TOK_UGE: l1 = l1 >= l2; break;
        case TOK_EQ: l1 = l1 == l2; break;
        case TOK_NE: l1 = l1 != l2; break;
        case TOK_ULE: l1 = l1 <= l2; break;
        case TOK_UGT: l1 = l1 > l2; break;
        case TOK_LT: l1 = gen_opic_lt(l1, l2); break;
        case TOK_GE: l1 = !gen_opic_lt(l1, l2); break;
        case TOK_LE: l1 = !gen_opic_lt(l2, l1); break;
        case TOK_GT: l1 = gen_opic_lt(l2, l1); break;
            /* logical */
        case TOK_LAND: l1 = l1 && l2; break;
        case TOK_LOR: l1 = l1 || l2; break;
        default:
            goto general_case;
        }
        v1->c.i = value64(l1, v1->type.t);
        v1->r |= v2->r & VT_NONCONST;
        vtop--;
        goto folded_done;
    } else {
        /* if commutative ops, put c2 as constant */
        if (c1 && (op == '+' || op == '&' || op == '^' || 
                   op == '|' || op == '*' || op == TOK_EQ || op == TOK_NE)) {
            vswap();
            c2 = c1; //c = c1, c1 = c2, c2 = c;
            l2 = l1; //l = l1, l1 = l2, l2 = l;
        }
        if (c1 && (l1 == 0 &&
                   (op == TOK_SHL || op == TOK_SHR || op == TOK_SAR)
#if !defined TCC_TARGET_TRIRV
                   /* 本征 SRA 向零截断：-1 >> x = 0 非 -1，此恒等式失效 */
                   || (l1 == -1 && op == TOK_SAR)
#endif
                   )) {
            /* treat (0 << x), (0 >> x) and (-1 >> x) as constant */
            vpop();
        } else if (c2 && ((l2 == 0 && (op == '&' || op == '*')) ||
                          (op == '|' &&
                            (l2 == -1
#if !defined TCC_TARGET_TRIRV
                             /* 本征域 raw 0xFFFFFFFF 是普通正数非全 trit 2 */
                             || (l2 == 0xFFFFFFFF && t2 != VT_LLONG)
#endif
                            )) ||
                          (l2 == 1 && (op == '%' || op == TOK_UMOD)))) {
            /* treat (x & 0), (x * 0), (x | -1) and (x % 1) as constant */
            if (l2 == 1)
                vtop->c.i = 0;
            vswap();
            vtop--;
        } else if (c2 && (((op == '*' || op == '/' || op == TOK_UDIV ||
                          op == TOK_PDIV) &&
                           l2 == 1) ||
                          ((op == '+' || op == '-' || op == '|' || op == '^' ||
                            op == TOK_SHL || op == TOK_SHR || op == TOK_SAR) &&
                           l2 == 0) ||
                          (op == '&' &&
                            (l2 == -1
#if !defined TCC_TARGET_TRIRV
                             || (l2 == 0xFFFFFFFF && t2 != VT_LLONG)
#endif
                            )))) {
            /* filter out NOP operations like x*1, x-0, x&-1...
               （本征域有效性已核：TAND 全 trit 2 = min(t,2)=t ✓、TOR/XOR 零元 ✓、
               0xFFFFFFFF 变体 ✗ 已守卫排除） */
            vtop--;
        } else if (c2 && (op == '*' || op == TOK_PDIV || op == TOK_UDIV || op == TOK_UMOD)) {
#if !defined TCC_TARGET_TRIRV
            /* try to use shifts instead of muls or divs
               （×2^n→<<、÷2^n→>>、%2^n→& 是二进制恒等式，本征域 ×3^n/÷3^n
               语义不同——TRIRV 保持 MUL/DIV/REMU 原样，勿强度削减） */
            if (l2 > 0 && (l2 & (l2 - 1)) == 0) {
                int n = -1;
                if (op == TOK_UMOD) {
                    vtop->c.i = l2 - 1;
                    op = '&';
                    goto general_case;
                }
                while (l2) {
                    l2 >>= 1;
                    n++;
                }
                vtop->c.i = n;
                if (op == '*')
                    op = TOK_SHL;
                else if (op == TOK_PDIV)
                    op = TOK_SAR;
                else
                    op = TOK_SHR;
            }
#endif
            goto general_case;
        } else if (c2 && (op == '+' || op == '-') &&
                   (r = vtop[-1].r & (VT_VALMASK | VT_LVAL | VT_SYM),
                    r == (VT_CONST | VT_SYM) || r == VT_LOCAL)) {
            /* symbol + constant case */
            if (op == '-')
                l2 = -l2;
	    l2 += vtop[-1].c.i;
	    /* The backends can't always deal with addends to symbols
	       larger than +-1<<31.  Don't construct such.  */
	    if ((int)l2 != l2)
	        goto general_case;
            vtop--;
            vtop->c.i = l2;
        } else {
        general_case:
                /* call low level op generator */
                if (t1 == VT_LLONG || t2 == VT_LLONG ||
                    (PTR_SIZE == 8 && (t1 == VT_PTR || t2 == VT_PTR)))
                    gen_opl(op);
                else
                    gen_opi(op);
        }
        if (vtop->r == VT_CONST)
            vtop->r |= VT_NONCONST; /* is const, but only by optimization */
    }
    return;
folded_done:
    vtop->type.t &= ~(VT_QUAL|VT_ARRAY|VT_TLS);
}

#if defined TCC_TARGET_X86_64 || defined TCC_TARGET_I386 || defined TCC_TARGET_ARM64 \
    || defined TCC_TARGET_TRIRV
# define gen_negf gen_opf      /* TriRV：TOK_NEG = 0-x（FSUB），禁 IEEE 位翻转 */
#elif defined TCC_TARGET_ARM
void gen_negf(int op)
{
    /* arm will detect 0-x and replace by vneg */
    vpushi(0), vswap(), gen_op('-');
}
#else
/* XXX: implement in gen_opf() for other backends too */
void gen_negf(int op)
{
    /* In IEEE negate(x) isn't subtract(0,x).  Without NaNs it's
       subtract(-0, x), but with them it's really a sign flip
       operation.  We implement this with bit manipulation and have
       to do some type reinterpretation for this, which TCC can do
       only via memory.  */
    int align, size, bt;
    size = type_size(&vtop->type, &align);
    bt = vtop->type.t & VT_BTYPE;
#if defined TCC_TARGET_X86_64 || defined TCC_TARGET_I386
    /* sizeof long double is 12 or 16 here, but it's really the 80bit
       extended float format.  */
    if (bt == VT_LDOUBLE)
        size = 10;
#endif
    if (nocode_wanted) /* save_reg() wont work */
        goto gv2;
    save_reg(gv(RC_TYPE(bt)));
    vdup();
    incr_bf_adr(size - 1);
    vdup();
    vpushi(0x80); /* flip sign */
    gen_op('^');
    vstore();
    vpop();
gv2:
    gv(RC_TYPE(bt)); /* -n is not a lvalue */
}
#endif

/* generate a floating point operation with constant propagation */
static void gen_opif(int op)
{
    int c1, c2, i, bt;
    SValue *v1, *v2;
#if defined _MSC_VER && defined __x86_64__
    /* avoid bad optimization with f1 -= f2 for f1:-0.0, f2:0.0 */
    volatile
#endif
    long double f1, f2;

    v1 = vtop - 1;
    v2 = vtop;
    if (op == TOK_NEG)
        v1 = v2;
    bt = v1->type.t & VT_BTYPE;

    /* currently, we cannot do computations with forward symbols */
    c1 = (v1->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST;
    c2 = (v2->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST;
    if (c1 && c2) {
        if (bt == VT_FLOAT) {
            f1 = v1->c.f;
            f2 = v2->c.f;
        } else if (bt == VT_DOUBLE) {
            f1 = v1->c.d;
            f2 = v2->c.d;
        } else {
            f1 = v1->c.ld;
            f2 = v2->c.ld;
        }
        /* NOTE: we only do constant propagation if finite number (not
           NaN or infinity) (ANSI spec) */
        if (!(ieee_finite(f1) || !ieee_finite(f2)) && !CONST_WANTED)
            goto general_case;
        switch(op) {
        case '+': f1 += f2; break;
        case '-': f1 -= f2; break;
        case '*': f1 *= f2; break;
        case '/': 
            if (f2 == 0.0) {
                union { float f; unsigned u; } x1, x2, y;
		/* If not in initializer we need to potentially generate
		   FP exceptions at runtime, otherwise we want to fold.  */
                if (!CONST_WANTED)
                    goto general_case;
                /* the run-time result of 0.0/0.0 on x87, also of other compilers
                   when used to compile the f1 /= f2 below, would be -nan */
                x1.f = f1, x2.f = f2;
                if (f1 == 0.0)
                    y.u = 0x7fc00000; /* nan */
                else
                    y.u = 0x7f800000; /* infinity */
                y.u |= (x1.u ^ x2.u) & 0x80000000; /* set sign */
                f1 = y.f;
                break;
            }
            f1 /= f2;
            break;
        case TOK_NEG:
            f1 = -f1;
            goto unary_result;
        case TOK_EQ:
            i = f1 == f2;
	make_int:
            vtop -= 2;
            vpushi(i);
            return;
        case TOK_NE:
            i = f1 != f2;
	    goto make_int;
        case TOK_LT:
            i = f1 < f2;
	    goto make_int;
        case TOK_GE:
            i = f1 >= f2;
	    goto make_int;
        case TOK_LE:
            i = f1 <= f2;
	    goto make_int;
        case TOK_GT:
            i = f1 > f2;
	    goto make_int;
        default:
            goto general_case;
        }
        vtop--;
    unary_result:
        /* XXX: overflow test ? */
        if (bt == VT_FLOAT) {
            v1->c.f = f1;
        } else if (bt == VT_DOUBLE) {
            v1->c.d = f1;
        } else {
            v1->c.ld = f1;
        }
    } else {
    general_case:
        if (op == TOK_NEG) {
            gen_negf(op);
        } else {
            gen_opf(op);
        }
    }
}

/* print a type. If 'varstr' is not NULL, then the variable is also
   printed in the type */
/* XXX: union */
/* XXX: add array and function pointers */
static void type_to_str(char *buf, int buf_size,
                 CType *type, const char *varstr)
{
    int bt, v, t;
    Sym *s, *sa;
    char buf1[256];
    const char *tstr;

    t = type->t;
    bt = t & VT_BTYPE;
    buf[0] = '\0';

    if (t & VT_EXTERN)
        pstrcat(buf, buf_size, "extern ");
    if (t & VT_STATIC)
        pstrcat(buf, buf_size, "static ");
    if (t & VT_TYPEDEF)
        pstrcat(buf, buf_size, "typedef ");
    if (t & VT_INLINE)
        pstrcat(buf, buf_size, "inline ");
    if (bt != VT_PTR) {
        if (t & VT_RESTRICT)
            pstrcat(buf, buf_size, "restrict ");
        if (t & VT_VOLATILE)
            pstrcat(buf, buf_size, "volatile ");
        if (t & VT_CONSTANT)
            pstrcat(buf, buf_size, "const ");
    }
    if (((t & VT_DEFSIGN) && bt == VT_BYTE)
        || ((t & VT_UNSIGNED)
            && (bt == VT_SHORT || bt == VT_INT || bt == VT_LLONG)
            && !IS_ENUM(t)
            ))
        pstrcat(buf, buf_size, (t & VT_UNSIGNED) ? "unsigned " : "signed ");

    buf_size -= strlen(buf);
    buf += strlen(buf);

    switch(bt) {
    case VT_VOID:
        tstr = "void";
        goto add_tstr;
    case VT_BOOL:
        tstr = "_Bool";
        goto add_tstr;
    case VT_BYTE:
        tstr = (t & VT_TINT) ? "__tbool" : "char";
        goto add_tstr;
    case VT_SHORT:
        tstr = "short";
        goto add_tstr;
    case VT_INT:
        tstr = (t & VT_TINT) ? "__tint" : (t & VT_TINT2) ? "__tint2" : "int";
        goto maybe_long;
    case VT_LLONG:
        tstr = "long long";
    maybe_long:
        if (t & VT_LONG)
            tstr = "long";
        if (!IS_ENUM(t))
            goto add_tstr;
        tstr = "enum ";
        goto tstruct;
    case VT_FLOAT:
        tstr = "float";
        goto add_tstr;
    case VT_DOUBLE:
        tstr = "double";
        if (!(t & VT_LONG))
            goto add_tstr;
    case VT_LDOUBLE:
        tstr = "long double";
    add_tstr:
        pstrcat(buf, buf_size, tstr);
        break;
    case VT_STRUCT:
        tstr = "struct ";
        if (IS_UNION(t))
            tstr = "union ";
    tstruct:
        pstrcat(buf, buf_size, tstr);
        v = type->ref->v & ~SYM_STRUCT;
        if (v >= SYM_FIRST_ANOM)
            pstrcat(buf, buf_size, "<anonymous>");
        else
            pstrcat(buf, buf_size, get_tok_str(v, NULL));
        break;
    case VT_FUNC:
        s = type->ref;
        buf1[0]=0;
        if (varstr && '*' == *varstr) {
            pstrcat(buf1, sizeof(buf1), "(");
            pstrcat(buf1, sizeof(buf1), varstr);
            pstrcat(buf1, sizeof(buf1), ")");
        }
        pstrcat(buf1, sizeof(buf1), "(");
        sa = s->next;
        while (sa != NULL) {
            char buf2[256];
            type_to_str(buf2, sizeof(buf2), &sa->type, NULL);
            pstrcat(buf1, sizeof(buf1), buf2);
            sa = sa->next;
            if (sa)
                pstrcat(buf1, sizeof(buf1), ", ");
        }
        if (s->f.func_type == FUNC_ELLIPSIS)
            pstrcat(buf1, sizeof(buf1), ", ...");
        pstrcat(buf1, sizeof(buf1), ")");
        type_to_str(buf, buf_size, &s->type, buf1);
        goto no_var;
    case VT_PTR:
        s = type->ref;
        if (t & (VT_ARRAY|VT_VLA)) {
            if (varstr && '*' == *varstr)
                snprintf(buf1, sizeof(buf1), "(%s)[%d]", varstr, s->c);
            else
                snprintf(buf1, sizeof(buf1), "%s[%d]", varstr ? varstr : "", s->c);
            type_to_str(buf, buf_size, &s->type, buf1);
            goto no_var;
        }
        pstrcpy(buf1, sizeof(buf1), "*");
        if (t & VT_RESTRICT)
            pstrcat(buf1, sizeof(buf1), "restrict ");
        if (t & VT_CONSTANT)
            pstrcat(buf1, sizeof(buf1), "const ");
        if (t & VT_VOLATILE)
            pstrcat(buf1, sizeof(buf1), "volatile ");
        if (varstr)
            pstrcat(buf1, sizeof(buf1), varstr);
        type_to_str(buf, buf_size, &s->type, buf1);
        goto no_var;
    }
    if (varstr) {
        pstrcat(buf, buf_size, " ");
        pstrcat(buf, buf_size, varstr);
    }
 no_var: ;
}

static void type_incompatibility_error(CType* st, CType* dt, const char* fmt)
{
    char buf1[256], buf2[256];
    type_to_str(buf1, sizeof(buf1), st, NULL);
    type_to_str(buf2, sizeof(buf2), dt, NULL);
    tcc_error(fmt, buf1, buf2);
}

static void type_incompatibility_warning(CType* st, CType* dt, const char* fmt)
{
    char buf1[256], buf2[256];
    type_to_str(buf1, sizeof(buf1), st, NULL);
    type_to_str(buf2, sizeof(buf2), dt, NULL);
    tcc_warning(fmt, buf1, buf2);
}

static int pointed_size(CType *type)
{
    int align;
    return type_size(pointed_type(type), &align);
}

static inline int is_null_pointer(SValue *p)
{
    if ((p->r & (VT_VALMASK | VT_LVAL | VT_SYM | VT_NONCONST)) != VT_CONST)
        return 0;
    return ((p->type.t & VT_BTYPE) == VT_INT && (uint32_t)p->c.i == 0) ||
        ((p->type.t & VT_BTYPE) == VT_LLONG && p->c.i == 0) ||
        ((p->type.t & VT_BTYPE) == VT_PTR &&
         (PTR_SIZE == 4 ? (uint32_t)p->c.i == 0 : p->c.i == 0) &&
         ((pointed_type(&p->type)->t & VT_BTYPE) == VT_VOID) &&
         0 == (pointed_type(&p->type)->t & VT_QUAL)
         );
}

/* compare function types. OLD functions match any new functions */
static int is_compatible_func(CType *type1, CType *type2)
{
    Sym *s1, *s2;

    s1 = type1->ref;
    s2 = type2->ref;
    if (s1->f.func_call != s2->f.func_call)
        return 0;
    if (s1->f.func_type != s2->f.func_type
        && s1->f.func_type != FUNC_OLD
        && s2->f.func_type != FUNC_OLD)
        return 0;
    for (;;) {
        if (!is_compatible_unqualified_types(&s1->type, &s2->type))
            return 0;
        if (s1->f.func_type == FUNC_OLD || s2->f.func_type == FUNC_OLD )
            return 1;
        s1 = s1->next;
        s2 = s2->next;
        if (!s1)
            return !s2;
        if (!s2)
            return 0;
    }
}

/* return true if type1 and type2 are the same.  If unqualified is
   true, qualifiers on the types are ignored.
 */
static int compare_types(CType *type1, CType *type2, int unqualified)
{
    int bt1, t1, t2;

    if (IS_ENUM(type1->t)) {
        if (IS_ENUM(type2->t))
            return type1->ref == type2->ref;
        type1 = &type1->ref->type;
    } else if (IS_ENUM(type2->t))
        type2 = &type2->ref->type;

    t1 = type1->t & VT_TYPE;
    t2 = type2->t & VT_TYPE;
    if (unqualified) {
        /* strip qualifiers before comparing */
        t1 &= ~VT_QUAL;
        t2 &= ~VT_QUAL;
    }

    /* Default Vs explicit signedness only matters for char */
    if ((t1 & VT_BTYPE) != VT_BYTE) {
        t1 &= ~VT_DEFSIGN;
        t2 &= ~VT_DEFSIGN;
    }
    /* XXX: bitfields ? */
    if (t1 != t2)
        return 0;

    if ((t1 & VT_ARRAY)
        && !(type1->ref->c < 0
          || type2->ref->c < 0
          || type1->ref->c == type2->ref->c))
            return 0;

    /* test more complicated cases */
    bt1 = t1 & VT_BTYPE;
    if (bt1 == VT_PTR) {
        type1 = pointed_type(type1);
        type2 = pointed_type(type2);
        if (unqualified && (t1 & VT_ARRAY))
            return compare_types(type1, type2, 1);
        return is_compatible_types(type1, type2);
    } else if (bt1 == VT_STRUCT) {
        return (type1->ref == type2->ref);
    } else if (bt1 == VT_FUNC) {
        return is_compatible_func(type1, type2);
    } else {
        return 1;
    }
}

#define CMP_OP 'C'
#define SHIFT_OP 'S'

/* Check if OP1 and OP2 can be "combined" with operation OP, the combined
   type is stored in DEST if non-null (except for pointer plus/minus) . */
static int combine_types(CType *dest, SValue *op1, SValue *op2, int op)
{
    CType *type1, *type2, type;
    int t1, t2, bt1, bt2;
    int ret = 1;

    /* for shifts, 'combine' only left operand */
    if (op == SHIFT_OP)
        op2 = op1;

    type1 = &op1->type, type2 = &op2->type;
    t1 = type1->t, t2 = type2->t;
    bt1 = t1 & VT_BTYPE, bt2 = t2 & VT_BTYPE;

    type.t = VT_VOID;
    type.ref = NULL;

    if (bt1 == VT_VOID || bt2 == VT_VOID) {
        if (op != '?')
            tcc_error("operation on void value");
        /* NOTE: as an extension, we accept void on only one side */
        type.t = VT_VOID;
    } else if (bt1 == VT_PTR || bt2 == VT_PTR) {
        if (op == '+') {
          if (!is_integer_btype(bt1 == VT_PTR ? bt2 : bt1))
            ret = 0;
        }
        /* http://port70.net/~nsz/c/c99/n1256.html#6.5.15p6 */
        /* If one is a null ptr constant the result type is the other.  */
        else if (is_null_pointer (op2)) type = *type1;
        else if (is_null_pointer (op1)) type = *type2;
        else if (bt1 != bt2) {
            /* accept comparison or cond-expr between pointer and integer
               with a warning */
            if ((op == '?' || op == CMP_OP)
                && (is_integer_btype(bt1) || is_integer_btype(bt2)))
              tcc_warning("pointer/integer mismatch in %s",
                          op == '?' ? "conditional expression" : "comparison");
            else if (op != '-' || !is_integer_btype(bt2))
              ret = 0;
            type = *(bt1 == VT_PTR ? type1 : type2);
        } else {
            CType *pt1 = pointed_type(type1);
            CType *pt2 = pointed_type(type2);
            int pbt1 = pt1->t & VT_BTYPE;
            int pbt2 = pt2->t & VT_BTYPE;
            int newquals, copied = 0;
            if (pbt1 != VT_VOID && pbt2 != VT_VOID
                && !compare_types(pt1, pt2, 1/*unqualif*/)) {
                if (op != '?' && op != CMP_OP)
                  ret = 0;
                else
                  type_incompatibility_warning(type1, type2,
                    op == '?'
                     ? "pointer type mismatch in conditional expression ('%s' and '%s')"
                     : "pointer type mismatch in comparison('%s' and '%s')");
            }
            if (op == '?') {
                /* pointers to void get preferred, otherwise the
                   pointed to types minus qualifs should be compatible */
                type = *((pbt1 == VT_VOID) ? type1 : type2);
                /* combine qualifs */
                newquals = type_qualifiers(pt1) | type_qualifiers(pt2);
                if ((~type_qualifiers(pointed_type(&type))) & newquals)
                  {
                    /* copy the pointer target symbol */
                    type.ref = sym_push(SYM_FIELD, &type.ref->type,
                                        0, type.ref->c);
                    copied = 1;
                    parse_btype_qualify(pointed_type(&type), newquals);
                  }
                /* pointers to incomplete arrays get converted to
                   pointers to completed ones if possible */
                if (pt1->t & VT_ARRAY
                    && pt2->t & VT_ARRAY
                    && pointed_type(&type)->ref->c < 0
                    && (pt1->ref->c > 0 || pt2->ref->c > 0))
                  {
                    if (!copied)
                      type.ref = sym_push(SYM_FIELD, &type.ref->type,
                                          0, type.ref->c);
                    pointed_type(&type)->ref =
                        sym_push(SYM_FIELD, &pointed_type(&type)->ref->type,
                                 0, pointed_type(&type)->ref->c);
                    pointed_type(&type)->ref->c =
                        0 < pt1->ref->c ? pt1->ref->c : pt2->ref->c;
                  }
            }
        }
        if (op == CMP_OP)
          type.t = VT_SIZE_T;
    } else if (bt1 == VT_STRUCT || bt2 == VT_STRUCT) {
        if (op != '?' || !compare_types(type1, type2, 1))
          ret = 0;
        type = *type1;
    } else if (is_float(bt1) || is_float(bt2)) {
        if (bt1 == VT_LDOUBLE || bt2 == VT_LDOUBLE) {
            type.t = VT_LDOUBLE;
        } else if (bt1 == VT_DOUBLE || bt2 == VT_DOUBLE) {
            type.t = VT_DOUBLE;
        } else {
            type.t = VT_FLOAT;
        }
    } else if (IS_BININT(t1) || IS_BININT(t2)) {
        /* binary_c：?: 等普通类型组合也要保留 _BinInt 宽度/符号，
           否则分支常量被当原生 40-trit int 重解释。 */
        int w1 = IS_BININT(t1) ? binint_width(t1) : 32;
        int w2 = IS_BININT(t2) ? binint_width(t2) : 32;
        int u1 = IS_BININT(t1) ? !!(t1 & VT_UNSIGNED) : !!(t1 & VT_UNSIGNED);
        int u2 = IS_BININT(t2) ? !!(t2 & VT_UNSIGNED) : !!(t2 & VT_UNSIGNED);
        int w, u;
        if (u1 == u2)
            w = w1 > w2 ? w1 : w2, u = u1;
        else if (u1)
            u = w1 >= w2, w = u ? w1 : w2;
        else
            u = w2 >= w1, w = u ? w2 : w1;
        type.t = binint_make(w, u, ((t1 | t2) & VT_BININT_EXACT) != 0);
    } else if (bt1 == VT_LLONG || bt2 == VT_LLONG) {
        /* cast to biggest op */
        type.t = VT_LLONG | VT_LONG;
        if (bt1 == VT_LLONG)
          type.t &= t1;
        if (bt2 == VT_LLONG)
          type.t &= t2;
        /* convert to unsigned if it does not fit in a long long */
        if ((t1 & (VT_BTYPE | VT_UNSIGNED)) == (VT_LLONG | VT_UNSIGNED) ||
            (t2 & (VT_BTYPE | VT_UNSIGNED)) == (VT_LLONG | VT_UNSIGNED))
          type.t |= VT_UNSIGNED;
    } else if (IS_BITINT(t1) && IS_BITINT(t2)) {
        /* C23: bit-precise integers are not promoted.  The result keeps the
           wider width; with mixed signedness the unsigned operand wins when
           it is at least as wide, otherwise the signed one does. */
        int w1 = BITINT_WIDTH(t1), w2 = BITINT_WIDTH(t2);
        int u1 = (t1 & VT_UNSIGNED) != 0, u2 = (t2 & VT_UNSIGNED) != 0;
        int w, u, bt;
        if (u1 == u2)
            w = w1 > w2 ? w1 : w2, u = u1;
        else if (u1)
            u = w1 >= w2, w = u ? w1 : w2;
        else
            u = w2 >= w1, w = u ? w2 : w1;
        bt = w <= 8 ? VT_BYTE : w <= 16 ? VT_SHORT
           : w <= 32 ? VT_INT : VT_LLONG;
        type.t = bt | (u ? VT_UNSIGNED : 0) | VT_BINT | VT_BINT_W(w);
    } else {
        /* integer operations */
        type.t = VT_INT | (VT_LONG & (t1 | t2));
        /* convert to unsigned if it does not fit in an integer */
        if (((t1 & (VT_BTYPE | VT_UNSIGNED)) == (VT_INT | VT_UNSIGNED)
                && (!(t1 & VT_BITFIELD) || BIT_SIZE(t1) == 32))
         || ((t2 & (VT_BTYPE | VT_UNSIGNED)) == (VT_INT | VT_UNSIGNED)
                && (!(t2 & VT_BITFIELD) || BIT_SIZE(t2) == 32)))
          type.t |= VT_UNSIGNED;
    }
    if (dest)
      *dest = type;
    return ret;
}

/* generic gen_op: handles types problems */
ST_FUNC void gen_op(int op)
{
    int t1, t2, bt1, bt2, t;
    CType type1, combtype;
    int op_class = op;
#ifdef TCC_TARGET_TRIRV
    int is_tint_op = 0; /* __tint 分派标志（std_op 内计算，须在 gen_cast_s 前） */
#endif

    if (op == TOK_SHR || op == TOK_SAR || op == TOK_SHL)
        op_class = SHIFT_OP;
    else if (TOK_ISCOND(op)) /* == != > ... */
        op_class = CMP_OP;

redo:
    t1 = vtop[-1].type.t;
    t2 = vtop[0].type.t;
    bt1 = t1 & VT_BTYPE;
    bt2 = t2 & VT_BTYPE;
        
    if (bt1 == VT_FUNC || bt2 == VT_FUNC) {
	if (bt2 == VT_FUNC) {
	    mk_pointer(&vtop->type);
	    gaddrof();
	}
	if (bt1 == VT_FUNC) {
	    vswap();
	    mk_pointer(&vtop->type);
	    gaddrof();
	    vswap();
	}
	goto redo;
    }
#ifdef TCC_TARGET_TRIRV
    if ((IS_BININT(t1) || IS_BININT(t2))
        && !is_float(t1) && !is_float(t2)
        && bt1 != VT_PTR && bt2 != VT_PTR
        && bt1 != VT_FUNC && bt2 != VT_FUNC) {
        /* 浮点操作数排除（B3 修复）：61.0 == 61 在 binary_int 下曾落入
           gen_binop——把 double 常量的 c.ld 位模式当整数 canon，恒假。 */
        gen_binop(op);
        return;
    }
#endif
    if (!combine_types(&combtype, vtop - 1, vtop, op_class)) {
op_err:
        tcc_error("invalid operand types for binary operation");
    } else if (bt1 == VT_PTR || bt2 == VT_PTR) {
        /* at least one operand is a pointer */
        /* relational op: must be both pointers */
        int align;
        if (op_class == CMP_OP)
            goto std_op;
        /* if both pointers, then it must be the '-' op */
        if (bt1 == VT_PTR && bt2 == VT_PTR) {
            if (op != '-')
                goto op_err;
            vpush_type_size(pointed_type(&vtop[-1].type), &align);
            vtop->type.t &= ~VT_UNSIGNED;
            vrott(3);
            gen_opic(op);
            vtop->type.t = VT_PTRDIFF_T;
            vswap();
            gen_op(TOK_PDIV);
        } else {
            /* exactly one pointer : must be '+' or '-'. */
            if (op != '-' && op != '+')
                goto op_err;
            /* Put pointer as first operand */
            if (bt2 == VT_PTR) {
                vswap();
                t = t1, t1 = t2, t2 = t;
                bt2 = bt1;
            }
#if PTR_SIZE == 4
            if (bt2 == VT_LLONG)
                /* XXX: truncate here because gen_opl can't handle ptr + long long */
                gen_cast_s(VT_INT);
#endif
            type1 = vtop[-1].type;
            if (tri_binary_int && IS_BININT(vtop->type.t))
                binint_to_native_index();
            vpush_type_size(pointed_type(&vtop[-1].type), &align);
            vtop->type.t &= ~VT_UNSIGNED;
            gen_op('*');
#ifdef CONFIG_TCC_BCHECK
            if (tcc_state->do_bounds_check && !CONST_WANTED) {
                /* if bounded pointers, we generate a special code to
                   test bounds */
                if (op == '-') {
                    vpushi(0);
                    vswap();
                    gen_op('-');
                }
                gen_bounded_ptr_add();
            } else
#endif
            {
                gen_opic(op);
            }
            type1.t &= ~(VT_ARRAY|VT_VLA);
            /* put again type if gen_opic() swaped operands */
            vtop->type = type1;
        }
    } else {
        /* floats can only be used for a few operations */
        if (is_float(combtype.t)
            && op != '+' && op != '-' && op != '*' && op != '/'
            && op_class != CMP_OP) {
            goto op_err;
        }
    std_op:
        t = t2 = combtype.t;
#ifdef TCC_TARGET_TRIRV
        /* __tint：进制混用检查 + 分派标志。
           标志必须在 gen_cast_s 之前计算——cast 会把操作数类型归一到
           combine 结果（剥掉 VT_TINT 修饰位）；尾部结果类型恢复同用。 */
        if ((vtop[-1].type.t & VT_TINT) != (vtop[0].type.t & VT_TINT)) {
            /* 豁免：if(x)/!x 语境合成的 x != 0 / x == 0——0 是 TINT
               中性零（全 trit 0），位语义一致，不是进制混用 */
            int zero_side = (vtop[0].r == VT_CONST
                             && (int64_t)vtop[0].c.i == 0);
            if (!((op == TOK_NE || op == TOK_EQ) && zero_side))
              tcc_error("TriRV: implicit mixing of int and __tint is not allowed (use explicit cast)");
        }
        is_tint_op = (((t & VT_BTYPE) == VT_INT || (t & VT_BTYPE) == VT_BYTE)
                      && (vtop[-1].type.t & VT_TINT)
                      && (vtop[0].type.t & VT_TINT));
#endif
        /* special case for shifts and long long: we keep the shift as
           an integer */
        if (op_class == SHIFT_OP)
            t2 = VT_INT;
        /* XXX: currently, some unsigned operations are explicit, so
           we modify them here */
        if (t & VT_UNSIGNED) {
            if (op == TOK_SAR)
                op = TOK_SHR;
            else if (op == '/')
                op = TOK_UDIV;
            else if (op == '%')
                op = TOK_UMOD;
            else if (op == TOK_LT)
                op = TOK_ULT;
            else if (op == TOK_GT)
                op = TOK_UGT;
            else if (op == TOK_LE)
                op = TOK_ULE;
            else if (op == TOK_GE)
                op = TOK_UGE;
        }
        vswap();
        gen_cast_s(t);
        vswap();
        gen_cast_s(t2);
        if (is_float(t))
            gen_opif(op);
#ifdef TCC_TARGET_TRIRV
        else if (is_tint_op)
            gen_opit(op); /* __tint：& | 直发 TT 门，== != 位型全等，其余门控 */
#endif
        else
            gen_opic(op);
        if (op_class == CMP_OP) {
            /* relational op: the result is an int */
            vtop->type.t = VT_INT;
        } else {
#ifdef TCC_TARGET_TRIRV
            /* __tint：combine 剥修饰位——结果恢复 VT_TINT（链式运算的
               ~ 拦截依赖此位；gen_opit 已直发 TT 门） */
            vtop->type.t = t | (is_tint_op ? VT_TINT : 0);
#else
            vtop->type.t = t;
#endif
            bitint_narrow(); /* the result may exceed the width */
        }
    }
    // Make sure that we have converted to an rvalue:
    if (vtop->r & VT_LVAL)
        gv(RC_TYPE(vtop->type.t));
}

#ifdef TCC_TARGET_TRIRV
/* B1.1：_BinInt 运算降级为 __bin_* helper 调用。 */
static void binint_canon_runtime(int n, int uns, int from_native);
static uint64_t tri_canon64(uint64_t a, int n, int uns);
static int tri_binint_fold(int op, int n, int uns, CType *rt);
static void binint_sext_runtime(int wn, int n);
static void binint_to_native_index(void);

static void gen_binop(int op)
{
    int t1 = vtop[-1].type.t, t2 = vtop[0].type.t;
    int n, uns, nargs = 3, invert = 0, swap = 0, cmp, w1o;
    const char *helper;
    CType rt;

    if (!IS_BININT(t1) && IS_BININT(t2)) {
        /* 左原生、右 _BinInt。交换只对可交换运算合法；减法/除法/取模/
           移位必须保持顺序（否则 0-1 变 1-0，-1 字面量被编成 1）。 */
        int noncomm = (op == '-' || op == '/' || op == '%'
                       || op == TOK_SHL || op == TOK_SHR || op == TOK_SAR);
        if (noncomm) {
            int n2 = binint_width(t2), u2 = !!(t2 & VT_UNSIGNED);
            CType lt = vtop[-1].type;
            lt.ref = NULL;
            lt.t = (lt.t & ~(VT_BTYPE|VT_UNSIGNED|VT_DEFSIGN))
                 | binint_make(n2, u2, ((t1 | t2) & VT_BININT_EXACT) != 0)
                 | (u2 ? VT_UNSIGNED : 0);
            if ((vtop[-1].r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
                vtop[-1].r &= ~VT_BIGLIT;
                vtop[-1].c.i = tri_canon64((uint64_t)vtop[-1].c.i, n2, u2);
                vtop[-1].r = VT_CONST;
            } else {
                vswap();
                binint_canon_runtime(n2, u2, 1);
                vswap();
            }
            vtop[-1].type = lt;
            t1 = vtop[-1].type.t;
        } else {
            vswap();
            t1 = vtop[-1].type.t;
            t2 = vtop[0].type.t;
        }
    } else if (!IS_BININT(t1)) {
        vswap();
        t1 = vtop[-1].type.t;
        t2 = vtop[0].type.t;
    }
    if (!IS_BININT(t1))
        tcc_error("_BinInt operation requires a _BinInt left operand");
    n = binint_width(t1);
    uns = !!(t1 & VT_UNSIGNED);
    rt = vtop[-1].type;
    w1o = n;   /* 提升前左宽（混合宽度重编码用） */
    if (IS_BININT(t2) && op != TOK_SHL && op != TOK_SHR && op != TOK_SAR) {
        int w2 = binint_width(t2), u2 = !!(t2 & VT_UNSIGNED);
        int u1 = uns, w1 = n;
        if (u1 == u2)
            n = w1 > w2 ? w1 : w2, uns = u1;
        else if (u1)
            uns = w1 >= w2, n = uns ? w1 : w2;
        else
            uns = w2 >= w1, n = uns ? w2 : w1;
    }
    /* 目标类型无关：操作数 raw 已是 64-bit 规范数值（有符号负值
       符号扩展），helper 内部按 n 截断。 */
    if (op != TOK_SHL && op != TOK_SHR && op != TOK_SAR) {
        rt.ref = NULL;
        rt.t = (rt.t & ~(VT_BTYPE|VT_UNSIGNED|VT_DEFSIGN))
             | binint_make(n, uns, (t1 & VT_BININT_EXACT) != 0);
        if (!IS_BININT(t2)) {
            /* 原生 int 常量（如 i-- 的 -1）按目标 n/uns 归一；
               运行期原生值先转二补码再符号扩展。_BinChar/_TritInt
               先按自身容器装载，再转。转换右侧会插入 helper 调用，
               先把左侧 lvalue 落成寄存器值，避免地址被当值。 */
            if (IS_BINCHAR(t2) || IS_TRITN(t2)) {
                CType cv = rt;
                if (vtop->r & VT_LVAL) {
                    vswap();
                    gv(RC_INT);
                    vswap();
                }
                gen_cast(&cv);
            } else if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
                vtop->r &= ~VT_BIGLIT;
                vtop->c.i = tri_canon64((uint64_t)vtop->c.i, n, uns);
                vtop->r = VT_CONST;
            } else {
                vswap();
                gv(RC_INT);
                vswap();
                binint_canon_runtime(n, uns, 1);
            }
            vtop->type = rt;
        }
    }
    /* P0-1/W2 混合宽度重编码（raw 域）：两个 _BinInt 提升到公共宽度 n
       后，有符号语义下窄侧 raw 须按值语义 sext 到宽侧——_BitInt(8)
       a=240 与 -16（raw32=4294967280）都是 -16，直接比数值 240 !=
       4294967280 全错（bi2 实证 exit=3）。无符号提升时窄 raw 恒等（值
       mod 2^n = raw）；混合符号性时窄侧恒为 unsigned 同理恒等——只有
       「两侧有符号、宽度不同」需要 sext。常量在编译期重编码（顺带修正
       tri_binint_fold 同源缺陷：fold 直接 canon64 窄 raw 不做值语义）。 */
    if (IS_BININT(t2) && op != TOK_SHL && op != TOK_SHR && op != TOK_SAR
        && !uns) {
        int w2 = binint_width(t2);
        if (w2 < n && !(t2 & VT_UNSIGNED)) {
            if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
                uint64_t a = (uint64_t)vtop->c.i;
                if (w2 < 64)
                    a &= (((uint64_t)1 << w2) - 1);
                if (w2 > 0 && (a >> (w2 - 1)) & 1)
                    a -= (uint64_t)1 << w2;      /* int64 有符号值 */
                vtop->r &= ~VT_BIGLIT;
                vtop->c.i = (int64_t)tri_canon64(a, n, 0);
                vtop->r = VT_CONST;
            } else {
                gv(RC_INT);
                vpushi(w2);
                vpushi(n);
                vpush_helper_name("__bin_sext");
                vrott(4);
                gfunc_call(3);
                vpushi(0);
                vtop->r = REG_IRET;
            }
            vtop->type = rt;
        }
        if (w1o < n && !(t1 & VT_UNSIGNED)) {
            vswap();
            if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
                uint64_t a = (uint64_t)vtop->c.i;
                if (w1o < 64)
                    a &= (((uint64_t)1 << w1o) - 1);
                if (w1o > 0 && (a >> (w1o - 1)) & 1)
                    a -= (uint64_t)1 << w1o;
                vtop->r &= ~VT_BIGLIT;
                vtop->c.i = (int64_t)tri_canon64(a, n, 0);
                vtop->r = VT_CONST;
            } else {
                gv(RC_INT);
                vpushi(w1o);
                vpushi(n);
                vpush_helper_name("__bin_sext");
                vrott(4);
                gfunc_call(3);
                vpushi(0);
                vtop->r = REG_IRET;
            }
            vtop->type = rt;
            vswap();
        }
    }
    cmp = TOK_ISCOND(op);
    switch (op) {
    case '+': helper = "__bin_add"; break;
    case '-': helper = "__bin_sub"; break;
    case '*': helper = "__bin_mul"; break;
    case '/': helper = uns ? "__bin_udiv" : "__bin_sdiv"; break;
    case '%': helper = uns ? "__bin_umod" : "__bin_smod"; break;
    case '&': helper = "__bin_and"; break;
    case '|': helper = "__bin_or";  break;
    case '^': helper = "__bin_xor"; break;
    case TOK_SHL: helper = "__bin_shl"; break;
    case TOK_SHR: case TOK_SAR:
        helper = uns ? "__bin_shr" : "__bin_sar";
        break;
    case TOK_EQ: case TOK_NE:
        helper = "__bin_eq";
        invert = (op == TOK_NE);
        break;
    case TOK_LT:
        helper = uns ? "__bin_cmpu" : "__bin_cmps";
        break;
    case TOK_GT:
        swap = 1;
        helper = uns ? "__bin_cmpu" : "__bin_cmps";
        break;
    case TOK_LE:
        swap = 1;
        helper = uns ? "__bin_cmpu" : "__bin_cmps";
        invert = 1;
        break;
    case TOK_GE:
        helper = uns ? "__bin_cmpu" : "__bin_cmps";
        invert = 1;
        break;
    default:
        tcc_error("_BinInt: unsupported operator %s", get_tok_str(op, NULL));
        return;
    }
    if (tri_binint_fold(op, n, uns, &rt))
        return;
    if (swap)
        vswap();
    vpushi(n);
    vpush_helper_name(helper);
    vrott(nargs + 1);
    gfunc_call(nargs);
    vpushi(0);
    vtop->r = REG_IRET;
    if (cmp) {
        vtop->type.t = VT_INT;
        vtop->type.ref = NULL;
        if (invert) {
            vpushi(1);
            vswap();
            gen_op('-');
        }
    } else {
        if (!uns && n < 64)
            binint_canon_runtime(n, uns, 0);
        vtop->type = rt;
    }
}
#endif

#if defined TCC_TARGET_ARM64 || defined TCC_TARGET_RISCV64 || defined TCC_TARGET_ARM
#define gen_cvt_itof1 gen_cvt_itof
#else
/* generic itof for unsigned long long case */
static void gen_cvt_itof1(int t)
{
    if ((vtop->type.t & (VT_BTYPE | VT_UNSIGNED)) == 
        (VT_LLONG | VT_UNSIGNED)) {

        if (t == VT_FLOAT)
            vpush_helper_func(TOK___floatundisf);
#if LDOUBLE_SIZE != 8
        else if (t == VT_LDOUBLE)
            vpush_helper_func(TOK___floatundixf);
#endif
        else
            vpush_helper_func(TOK___floatundidf);
        vrott(2);
        gfunc_call(1);
        vpushi(0);
        PUT_R_RET(vtop, t);
    } else {
        gen_cvt_itof(t);
    }
}
#endif

#if defined TCC_TARGET_ARM64 || defined TCC_TARGET_RISCV64
#define gen_cvt_ftoi1 gen_cvt_ftoi
#else
/* generic ftoi for unsigned long long case */
static void gen_cvt_ftoi1(int t)
{
    int st;
    if (t == (VT_LLONG | VT_UNSIGNED)) {
        /* not handled natively */
        st = vtop->type.t & VT_BTYPE;
        if (st == VT_FLOAT)
            vpush_helper_func(TOK___fixunssfdi);
#if LDOUBLE_SIZE != 8
        else if (st == VT_LDOUBLE)
            vpush_helper_func(TOK___fixunsxfdi);
#endif
        else
            vpush_helper_func(TOK___fixunsdfdi);
        vrott(2);
        gfunc_call(1);
        vpushi(0);
        PUT_R_RET(vtop, t);
    } else {
        gen_cvt_ftoi(t);
    }
}
#endif

/* special delayed cast for char/short */
static void force_charshort_cast(void)
{
    int sbt = BFGET(vtop->r, VT_MUSTCAST) == 2 ? VT_LLONG : VT_INT;
    int dbt = vtop->type.t;
    vtop->r &= ~VT_MUSTCAST;
    vtop->type.t = sbt;
    gen_cast_s(dbt == VT_BOOL ? VT_BYTE|VT_UNSIGNED : dbt);
    vtop->type.t = dbt;
}

static void gen_cast_s(int t)
{
    CType type = {0};
    type.t = t;
    type.ref = NULL;
    gen_cast(&type);
}

/* cast 'vtop' to 'type'. Casting to bitfields is forbidden. */
/* C23 _BitInt(N): narrow the value on top of the stack to its width.  The
   shift happens in 64-bit arithmetic so that it does not depend on the
   container: SHL drops the high bits, then SAR (signed) or SHR (unsigned)
   brings the sign back (gen_op turns SAR into SHR for unsigned types). */
static void bitint_narrow(void)
{
    int w, uns, ctype, sh;
    CType wide, narrow;
    static int in_narrow;

    /* gen_cast and gen_op below reenter here (the widening cast itself runs
       through gen_op), so guard against unbounded recursion. */
    if (in_narrow || !IS_BITINT(vtop->type.t))
        return;
#ifdef TCC_TARGET_TRIRV
    /* TriRV 的 _BitInt 已映射到 _BinInt 精确宽度，运行时 helper 负责
       截断；这里再走二进制 SHL/SAR 会误用三值移位。 */
    if (IS_BININT(vtop->type.t))
        return;
#endif
    w = BITINT_WIDTH(vtop->type.t);
    if (w >= 64)
        return;
    in_narrow = 1;
    uns = (vtop->type.t & VT_UNSIGNED) != 0;
    ctype = vtop->type.t & VT_BTYPE;
    sh = 64 - w;
    /* Go through gen_cast rather than poking type.t: on the 32-bit targets a
       VT_LLONG value needs a register pair (r2), and setting the type by hand
       leaves that unallocated, which corrupts the vstack there. */
    wide.t = VT_LLONG | (uns ? VT_UNSIGNED : 0);
    wide.ref = NULL;
    gen_cast(&wide);
    vpushi(sh);
    gen_op(TOK_SHL);
    vpushi(sh);
    gen_op(uns ? TOK_SHR : TOK_SAR);
    narrow.t = ctype | (uns ? VT_UNSIGNED : 0);
    narrow.ref = NULL;
    gen_cast(&narrow);
    in_narrow = 0;
}

#ifdef TCC_TARGET_TRIRV
static tri_u128 tritn_pow3(int n)
{
    tri_u128 v = tri_u128_from_u64(1);
    while (n-- > 0)
        v = tri_u128_mul(v, TRI_U3);
    return v;
}

static void binchar_cast(CType *type)
{
    if (IS_BINCHAR(vtop->type.t)) {
        vtop->type = *type;
        return;
    }
    if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
        vtop->r &= ~VT_BIGLIT;
        vtop->c.i = (uint64_t)((uint64_t)vtop->c.i % 256);
        vtop->type = *type;
        return;
    }
    {
        CType it = *type;
        it.ref = NULL;
        it.t = (it.t & ~(VT_BTYPE|VT_UNSIGNED|VT_DEFSIGN)) | VT_INT;
        it.t &= ~(VT_BINCHAR | VT_BININT | VT_BININT_EXACT | VT_BINT
                  | (0x3fu << VT_STRUCT_SHIFT));
        gen_cast(&it);
        gen_binchar_narrow();
        vtop->type = *type;
    }
}

/* 编译期 canonical raw：低 n 位；有符号且 n<64 时符号扩展到 64。 */
static uint64_t tri_canon64(uint64_t a, int n, int uns)
{
    uint64_t m, u;
    if (n >= 64)
        return a & (((uint64_t)1 << 63) - 1);   /* S2 63 位承载：2^63−1 < 3^40−1 域内（64 位全域仍超域=损耗登记） */
    m = (uint64_t)1 << n;
    u = a % m;
    /* 40-trit 语义修订（P0-1/W2 根因）：不符号扩展到 64 位——2^64−16 之类的
     * 规范值超 3^40−1 单字上界，存入 guest word 即回绕成确定性垃圾
     * （_BitInt(8) a=240 曾存成 0xD6E017CF = 三值 −16 word 的低 32 位）。
     * canonical raw 恒为 0..2^n-1 ⊂ 0..3^40-1，域内恒可存；符号解释在
     * 读路径 __bin_to_native/__bin_cmps（二者均带 n 参数）。 */
    return u;
}

/* 两个常量都已知时按二进制 n/uns 折叠；使 typedef/enum/数组尺寸等
 * 常量表达式可用于 _BinInt 运算。除数为 0 不折叠（交运行期/报错）。 */
static int tri_binint_fold(int op, int n, int uns, CType *rt)
{
    SValue *v1 = vtop - 1, *v2 = vtop;
    uint64_t a, b, mask, m, res;
    int64_t sa, sb;
    int k, cmp = TOK_ISCOND(op);

    if ((v1->r & (VT_VALMASK|VT_LVAL|VT_SYM)) != VT_CONST
        || (v2->r & (VT_VALMASK|VT_LVAL|VT_SYM)) != VT_CONST)
        return 0;
    if ((v1->r | v2->r) & VT_BIGLIT)
        return 0;
    mask = n >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << n) - 1;
    m = mask + 1;
    a = tri_canon64((uint64_t)v1->c.i, n, uns);
    if (op == TOK_SHL || op == TOK_SHR || op == TOK_SAR) {
        b = (uint64_t)v2->c.i;
    } else {
        b = tri_canon64((uint64_t)v2->c.i, n, uns);
    }
    if (n < 64) {
        sa = (int64_t)(a << (64 - n)) >> (64 - n);
        sb = (int64_t)(b << (64 - n)) >> (64 - n);
    } else {
        sa = (int64_t)a;
        sb = (int64_t)b;
    }
    switch (op) {
    case '+': res = a + b; break;
    case '-': res = a - b; break;
    case '*': res = a * b; break;
    case '&': res = a & b; break;
    case '|': res = a | b; break;
    case '^': res = a ^ b; break;
    case '/': case '%':
        if (b == 0)
            return 0;
        if (uns)
            res = op == '/' ? a / b : a % b;
        else
            res = op == '/' ? (uint64_t)(sa / sb) : (uint64_t)(sa % sb);
        break;
    case TOK_SHL:
        k = (int)b;
        res = (k >= n || k < 0) ? 0 : (a << k);
        break;
    case TOK_SHR:
        k = (int)b;
        res = (k >= n || k < 0) ? 0 : (a >> k);
        break;
    case TOK_SAR:
        k = (int)b;
        if (k < 0)
            return 0;
        res = k >= n ? (uint64_t)(sa < 0 ? -1 : 0) : (uint64_t)(sa >> k);
        break;
    case TOK_EQ: res = a == b; break;
    case TOK_NE: res = a != b; break;
    case TOK_LT: res = uns ? a < b : sa < sb; break;
    case TOK_LE: res = uns ? a <= b : sa <= sb; break;
    case TOK_GT: res = uns ? a > b : sa > sb; break;
    case TOK_GE: res = uns ? a >= b : sa >= sb; break;
    default: return 0;
    }
    if (!cmp)
        res = tri_canon64(res & mask, n, uns);
    v1->r = VT_CONST;
    v1->c.i = (uint64_t)res;
    if (cmp) {
        v1->type.t = VT_INT;
        v1->type.ref = NULL;
    } else {
        v1->type = *rt;
    }
    vtop--;
    return 1;
}

/* 对 vtop[0] 调 __bin_canon(val,n,uns) 或 __bin_from_native(val,n)。 */
static void binint_canon_runtime(int n, int uns, int from_native)
{
    vpushi(n);
    if (from_native) {
        vpush_helper_name("__bin_from_native");
        vrott(3);
        gfunc_call(2);
        vpushi(0);
        vtop->r = REG_IRET;
        if (!uns && n < 64)
            binint_canon_runtime(n, uns, 0);
        return;
    }
    vpushi(uns);
    vpush_helper_name("__bin_canon");
    vrott(4);
    gfunc_call(3);
    vpushi(0);
    vtop->r = REG_IRET;
}

/* 混合宽度值语义重编码（P0-1/W2）：窄 _BinInt raw 按有符号值语义
 * sext 到宽侧（raw240(8) = −16 → raw4294967280(32)）。 */
static void binint_sext_runtime(int wn, int n)
{
    vpushi(wn);
    vpushi(n);
    vpush_helper_name("__bin_sext");
    vrott(4);
    gfunc_call(3);
    vpushi(0);
    vtop->r = REG_IRET;
}

/* 指针索引：_BinInt 规范 raw 先转原生有符号 40-trit，否则负数在
   strip 宽度位后会被当巨大正数。 */
static void binint_to_native_value(void)
{
    int n = binint_width(vtop->type.t);
    if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST
        && !(vtop->r & VT_BIGLIT)) {
        /* 常量必须在编译期折叠：静态初始化器（如 offsetof）不允许
           退化成 __bin_to_native 调用。raw 为 n 位二补码，先按符号
           扩展成原生 40-trit 值。 */
        uint64_t u = (uint64_t)vtop->c.i;
        if (!(vtop->type.t & VT_UNSIGNED) && n < 64) {
            uint64_t m = (uint64_t)1 << n;
            if ((u & (m >> 1)) != 0)
                u |= ~(m - 1);
        }
        vtop->c.i = (int64_t)u;
        vtop->r = VT_CONST;
        vtop->type.t = VT_LLONG | (vtop->type.t & VT_UNSIGNED);
        vtop->type.ref = NULL;
        return;
    }
    if (vtop->type.t & VT_UNSIGNED) {
        /* raw 0..2^n-1 < 3^40；直接重标为原生无符号 40-trit。 */
        vtop->type.t = VT_LLONG | VT_UNSIGNED;
        return;
    }
    vpushi(n);
    vpush_helper_name("__bin_to_native");
    vrott(3);
    gfunc_call(2);
    vpushi(0);
    vtop->r = REG_IRET;
    vtop->type.t = VT_LLONG;
    vtop->type.ref = NULL;
}

static void binint_to_native_index(void)
{
    binint_to_native_value();
}

static void binint_cast(CType *type)
{
    int n = binint_width(type->t), uns = !!(type->t & VT_UNSIGNED);
    if (IS_BININT(vtop->type.t) && binint_width(vtop->type.t) == n
        && !!(vtop->type.t & VT_UNSIGNED) == uns) {
        if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
            vtop->r = VT_CONST;
            vtop->c.i = tri_canon64((uint64_t)vtop->c.i, n, uns);
        }
        vtop->type = *type;
        return;
    }
    if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST
        && is_float(vtop->type.t & VT_BTYPE)) {
        /* 浮点常量→_BinInt：必须按数值转，不能把 c.ld 的位模式当整数
           规范化（旧实现 (long long)61.0L 编译期折叠成 0）。 */
        int sbt = vtop->type.t & VT_BTYPE;
        long long iv = sbt == VT_FLOAT ? (long long)vtop->c.f
                     : sbt == VT_DOUBLE ? (long long)vtop->c.d
                     : (long long)vtop->c.ld;
        vtop->r &= ~VT_BIGLIT;
        vtop->c.i = tri_canon64((uint64_t)iv, n, uns);
        vtop->r = VT_CONST;
        vtop->type = *type;
        return;
    }
    if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
        uint64_t av = (uint64_t)vtop->c.i;
        /* P0-1/W2：源 _BinInt 窄 raw + 目标有符号宽 → 先按源宽度值语义
           展开（raw240(8) = −16 → raw4294967280(32)）再 canon；源无符号
           时值恒非负、raw 恒等，无需展开。 */
        if (IS_BININT(vtop->type.t) && !uns
            && !(vtop->type.t & VT_UNSIGNED)) {
            int ws = binint_width(vtop->type.t);
            if (ws < 64)
                av &= (((uint64_t)1 << ws) - 1);
            if (ws > 0 && (av >> (ws - 1)) & 1)
                av -= (uint64_t)1 << ws;
        }
        vtop->r &= ~VT_BIGLIT;
        vtop->c.i = (int64_t)tri_canon64(av, n, uns);
        vtop->r = VT_CONST;
        vtop->type = *type;
        return;
    }
    if (is_float(vtop->type.t & VT_BTYPE)) {
        /* 浮点→_BinInt：先走真实 ftoi 到原生 long long，再二补码归一。
           直接调 __bin_from_native 会按整数传浮点位模式。 */
        CType it = {0};
        it.t = VT_LLONG;
        it.ref = NULL;
        gen_cast(&it);
    }
    if (IS_BININT(vtop->type.t) && !uns
        && !(vtop->type.t & VT_UNSIGNED)
        && binint_width(vtop->type.t) < n)
        binint_sext_runtime(binint_width(vtop->type.t), n);
    binint_canon_runtime(n, uns, !IS_BININT(vtop->type.t));
    vtop->type = *type;
}

/* P5：cast/赋值到 _TritInt(N)。常量在编译期归一；运行期走
 * gen_tritn_narrow（mod 3^N + N-trit 符号）。 */
static void tritn_cast(CType *type)
{
    int n = TRITN_WIDTH(type->t), uns = !!(type->t & VT_UNSIGNED);
    tri_u128 mod, halfn;
    if (IS_TRITN(vtop->type.t) && TRITN_WIDTH(vtop->type.t) == n
        && !!(vtop->type.t & VT_UNSIGNED) == uns) {
        vtop->type = *type;
        return;
    }
    if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM)) == VT_CONST) {
        tri_u128 raw = tri_u128_make(0, 0);
        tri_i128 sv, r;
        mod = tritn_pow3(n);
        halfn = tri_u128_udiv(tri_u128_sub(mod, tri_u128_from_u64(1)),
                              tri_u128_from_u64(2));
        if (vtop->r & VT_BIGLIT) {
            raw = tri_biglit_get((int)vtop->c.i);
            if (!(vtop->type.t & VT_UNSIGNED)
                && tri_u128_cmpu(raw,
                       tri_u128_udiv(
                           tri_u128_sub(TRI_WORD_MOD, tri_u128_from_u64(1)),
                           tri_u128_from_u64(2))) > 0)
                sv = tri_u128_sub(raw, TRI_WORD_MOD);
            else
                sv = raw;
        } else if (vtop->type.t & VT_UNSIGNED) {
            sv = tri_u128_from_u64((uint64_t)vtop->c.i);
        } else {
            sv = tri_u128_from_i64((int64_t)vtop->c.i);
        }
        r = tri_u128_smod(sv, mod);
        if (tri_u128_cmps(r, tri_u128_make(0, 0)) < 0)
            r = tri_u128_add(r, mod);
        if (!uns && tri_u128_cmps(r, halfn) > 0)
            r = tri_u128_sub(r, mod);
        vtop->r &= ~VT_BIGLIT;
        if (tri_u128_cmps(r, tri_u128_from_i64(INT64_MIN)) >= 0
            && tri_u128_cmps(r, tri_u128_from_i64(INT64_MAX)) <= 0) {
            vtop->c.i = tri_u128_to_u64(r);
        } else {
            tri_u128 rr = tri_u128_cmps(r, tri_u128_make(0, 0)) < 0
                ? tri_u128_add(TRI_WORD_MOD, r) : r;
            int idx = tri_biglit_add(rr);
            vtop->r |= VT_BIGLIT;
            vtop->c.i = (uint64_t)idx;
        }
        vtop->type = *type;
        return;
    }
    {
        CType it = *type;
        it.ref = NULL;
        it.t = (it.t & ~(VT_BTYPE|VT_UNSIGNED|VT_DEFSIGN)) | VT_INT;
        it.t &= ~(VT_TRITN | (0x3fu << VT_STRUCT_SHIFT));
        gen_cast(&it);
        gen_tritn_narrow(n, uns);
        vtop->type = *type;
    }
}
#endif

static void gen_cast(CType *type)
{
    int sbt, dbt, sf, df, c;
    int dbt_bt, sbt_bt, ds, ss, bits, trunc;

    /* special delayed cast for char/short */
    if (vtop->r & VT_MUSTCAST)
        force_charshort_cast();

    /* bitfields first get cast to ints */
    if (vtop->type.t & VT_BITFIELD)
        gv(RC_INT);

    if (IS_ENUM(type->t) && type->ref->c < 0)
        tcc_error("cast to incomplete type");

#ifdef TCC_TARGET_TRIRV
    if (IS_BINCHAR(vtop->type.t) && !IS_BINCHAR(type->t)) {
        /* 先按 _BinChar 的 2-tryte 容器装载，再按 int 使用；
           否则 gv 会按目标 int 的 8-tryte 尺寸整字读。 */
        gv(RC_INT);
        vtop->type.t = VT_INT | VT_UNSIGNED;
        vtop->type.ref = NULL;
    }
    if (IS_BINCHAR(type->t)) {
        binchar_cast(type);
        return;
    }
    if (IS_BININT(type->t)) {
        binint_cast(type);
        return;
    }
    if (IS_TRITN(type->t)) {
        tritn_cast(type);
        return;
    }
    /* 源 _BinInt/_BitInt → 原生整数/指针：先把二进制 raw 还原成
       40-trit 有符号值；否则 (int)(_BitInt(4)9) 得到 2^64-7。 */
    if (IS_BININT(vtop->type.t) && !is_float(type->t)) {
        binint_to_native_value();
    }
#endif

#ifdef TCC_TARGET_TRIRV
    if ((vtop->r & VT_BIGLIT) && (vtop->r & VT_VALMASK) == VT_CONST) {
        int bbt = type->t & VT_BTYPE;
        tri_u128 w;
        if (bbt == VT_BYTE || bbt == VT_BOOL) {
            w = tri_biglit_get((int)vtop->c.i);
            {
                unsigned raw = (unsigned)tri_u128_to_u64(
                    tri_u128_umod(w, tri_u128_from_u64(243)));
                if (!(type->t & VT_UNSIGNED) && raw > 121)
                    raw -= 243;
                vtop->r &= ~VT_BIGLIT;
                vtop->c.i = (int64_t)(int)raw;
            }
            vtop->type = *type;
            return;
        }
        if (bbt != VT_FLOAT && bbt != VT_DOUBLE && bbt != VT_LDOUBLE) {
            /* 8-tryte 容器/指针：40-trit raw 字不变，仅改类型 */
            vtop->type = *type;
            return;
        }
        /* 浮点目标：先把 BIGLIT 物化成整数寄存器（raw 40-trit），
           清掉 BIGLIT 后走常规 gen_cvt_itof（FCVT.F）路径。 */
        vtop->type.t = VT_INT;
        gv(RC_INT);
    }
#endif

    dbt = type->t & (VT_BTYPE | VT_UNSIGNED);
    sbt = vtop->type.t & (VT_BTYPE | VT_UNSIGNED);
    if (sbt == VT_FUNC)
        sbt = VT_PTR;

again:
    /* TriRV：__tint2 与 int 同 BTYPE 槽（掩码后相等）但容器宽不同（4 vs 9
       tryte）——修饰位有差异时必须进转换体，否则左值被静默重打类型后按
       新容器宽读内存（(int)arr[1] 实证读 8 tryte 越槽界）。 */
    if (sbt != dbt || (((vtop->type.t ^ type->t) & VT_TINT2)
                       && !IS_TRITN(vtop->type.t) && !IS_TRITN(type->t))) {
        sf = is_float(sbt);
        df = is_float(dbt);
        dbt_bt = dbt & VT_BTYPE;
        sbt_bt = sbt & VT_BTYPE;
        if (dbt_bt == VT_VOID) {
            /* do not confuse backends with VT_VOID in registers */
            vpop(), vpushi(0);
            goto done;
        }
        if (sbt_bt == VT_VOID) {
error:
            cast_error(&vtop->type, type);
        }

        if (df && !sf && !is_integer_btype(sbt_bt))
            goto error;
        c = (vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST;
        if (c) {
            /* constant case: we can do it now */
            /* XXX: in ISOC, cannot do it if error in convert */
            if (sbt == VT_FLOAT)
                vtop->c.ld = vtop->c.f;
            else if (sbt == VT_DOUBLE)
                vtop->c.ld = vtop->c.d;

            if (df) {
                if (sbt_bt == VT_LLONG) {
                    if ((sbt & VT_UNSIGNED) || !(vtop->c.i >> 63))
                        vtop->c.ld = vtop->c.i;
                    else
                        vtop->c.ld = -(long double)-vtop->c.i;
                } else if(!sf) {
#if defined TCC_TARGET_TRIRV
                    /* TriRV：VT_INT 源 64 位（>>31/(uint32) 是 32 位 int 口径） */
                    if (sbt_bt == VT_INT) {
                        vtop->c.ld = vtop->c.i;
                    } else
#endif
                    {
                        if ((sbt & VT_UNSIGNED) || !(vtop->c.i >> 31))
                            vtop->c.ld = (uint32_t)vtop->c.i;
                        else
                            vtop->c.ld = -(long double)-(uint32_t)vtop->c.i;
                    }
                }

                if (dbt == VT_FLOAT)
                    vtop->c.f = (float)vtop->c.ld;
                else if (dbt == VT_DOUBLE)
                    vtop->c.d = (double)vtop->c.ld;
            } else if (sf && dbt == VT_BOOL) {
                vtop->c.i = (vtop->c.ld != 0);
            } else {
                if(sf) {
                    if (dbt & VT_UNSIGNED)
                        vtop->c.i = (uint64_t)vtop->c.ld;
                    else
                        vtop->c.i = (int64_t)vtop->c.ld;
                }
                else if (sbt_bt == VT_LLONG || (PTR_SIZE == 8 && sbt == VT_PTR)) {
#if defined TCC_TARGET_TRIRV
                    /* TriRV：u64 大常量（2^63..3^40）转有符号 64 位时，按 word
                       语义把 c.i 规范化为原生 40-trit 有符号值（w mod 3^40，即
                       w-3^40）。否则下游 load()/init_putv 把 (int64)c.i 当负数
                       +3^40，物化成错误字（`long x=12157665459056928800;` 实证
                       x=+5.87e18 而非 -1）。 */
                    if (!(dbt & VT_UNSIGNED) && (sbt & VT_UNSIGNED)
                        && (uint64_t)vtop->c.i >= (uint64_t)1 << 63)
                        vtop->c.i = (int64_t)((uint64_t)vtop->c.i
                                              - ((uint64_t)0xa8b8b452291fe820ULL + 1u));
#endif
                }
#if defined TCC_TARGET_TRIRV
                /* 源端 VT_INT 同 value64：不截 32 位（40-trit 域）。
                   H2 根因修复（B1，ADR-01 v2 补充裁决）：有符号 int 源 → 无符号
                   llong 目标时，c.i 为 host int64 负值（2^64 域补码），物化时按
                   %3^40 回绕成 (2^64−x)%3^40 垃圾（`(bin_uw)-8`→0x57474badd6e017d7，
                   应为 3^40−8）。运行期 cast 走三补码正确，仅此常量折叠泄漏
                   （host 侧 [GC] sbt=3 dbt=14 c.i=-8 实证命中本分支）。按 guest
                   word 语义归一：负 → +3^40。 */
                else if (sbt_bt == VT_INT) {
                    if ((dbt & VT_UNSIGNED) && !(sbt & VT_UNSIGNED)
                        && (int64_t)vtop->c.i < 0)
                        vtop->c.i = (int64_t)((uint64_t)vtop->c.i
                                              + 0xa8b8b452291fe820ULL + 1ULL);   /* +3^40，拆字面量避 40-trit 超域 */
                }
#endif
                else if (sbt & VT_UNSIGNED)
                    vtop->c.i = (uint32_t)vtop->c.i;
                else
                    vtop->c.i = ((uint32_t)vtop->c.i | -(vtop->c.i & 0x80000000));

                if (dbt_bt == VT_LLONG || (PTR_SIZE == 8 && dbt == VT_PTR))
                    ;
                else if (dbt == VT_BOOL)
                    vtop->c.i = (vtop->c.i != 0);
                else {
#if defined TCC_TARGET_TRIRV
                    /* TriRV 完整分支链（坑实录：曾写成 "if(B/S){...} else if(INT);"，
                       #endif 后的 uint32 块变无条件执行——VT_INT 豁免被二次掩码
                       击穿；char 57 碰巧再掩无害，5e9 被截成 705032704）。
                       char/short = tryte 域（拍板 2026-11-21：mod 243/59049，
                       unsigned 0..242 / signed -121..121，与硬件 SB/LB/LBU、
                       trirv_cc、charsign 契约一致）；VT_INT = 40-trit 全域不掩码
                       （同 value64）。 */
                    if (dbt_bt == VT_BYTE || dbt_bt == VT_SHORT) {
                        long long mod = dbt_bt == VT_BYTE ? 243 : 59049;
                        long long half = dbt_bt == VT_BYTE ? 122 : 29525;
                        long long t = ((vtop->c.i % mod) + mod) % mod;
                        if (!(dbt & VT_UNSIGNED) && t >= half)
                          t -= mod;
                        vtop->c.i = t;
                    } else if (dbt_bt == VT_INT)
                        ;
                    else {
                        uint32_t m = 0xffffffff;
                        vtop->c.i &= m;
                        if (!(dbt & VT_UNSIGNED))
                            vtop->c.i |= -(vtop->c.i & ((m >> 1) + 1));
                    }
#else
                    {
                        uint32_t m = dbt_bt == VT_BYTE ? 0xff :
                                     dbt_bt == VT_SHORT ? 0xffff :
                                      0xffffffff;
                        vtop->c.i &= m;
                        if (!(dbt & VT_UNSIGNED))
                            vtop->c.i |= -(vtop->c.i & ((m >> 1) + 1));
                    }
#endif
                }
            }
            goto done;

        } else if (dbt == VT_BOOL
            && (vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM))
                == (VT_CONST | VT_SYM)) {
            /* addresses are considered non-zero (see tcctest.c:sinit23) */
            vtop->r = VT_CONST;
            vtop->c.i = 1;
            goto done;
        }

        /* cannot generate code for global or static initializers */
        if (nocode_wanted & DATA_ONLY_WANTED) {
            if (df)
                vtop->r = get_reg(RC_FLOAT); /* don't confuse backends */
            goto done;
        }

        /* non constant case: generate code */
        if (dbt == VT_BOOL) {
            gen_test_zero(TOK_NE);
            goto done;
        }

        if (df && IS_BININT(vtop->type.t)) {
            /* _BinInt → float：
               - 无符号：raw 0..2^n-1 < 3^40，重标 VT_LLONG 后 FCVT.F 直接读值；
               - 有符号：canonical raw 是 64-bit 二补码（-1 = 2^64-1），
                 必须先 __bin_to_native 转原生 40-trit 有符号值，否则
                 FCVT.F 把 2^64-1 当 +1.8e19。tri_tf40_raw 的
                 `(long double)e`（e 为负指数）曾因此把 powl(3,e) 推成
                 溢出，0.5/0.1/1e-300 常量全部 e-underflow。 */
            if (!(vtop->type.t & VT_UNSIGNED)) {
                binint_to_native_index();
            } else {
                vtop->type.t = VT_LLONG | VT_UNSIGNED;
                vtop->type.ref = NULL;
            }
        }
        if (sf || df) {
            if (sf && df) {
                /* convert from fp to fp */
                gen_cvt_ftof(dbt);
            } else if (df) {
                /* convert int to fp */
                gen_cvt_itof1(dbt);
            } else {
                /* convert fp to int */
                sbt = dbt;
                if (dbt_bt != VT_LLONG && dbt_bt != VT_INT)
                    sbt = VT_INT;
                gen_cvt_ftoi1(sbt);
                goto again; /* may need char/short cast */
            }
            goto done;
        }

        ds = btype_size(dbt_bt);
        ss = btype_size(sbt_bt);
        if (ds == 0 || ss == 0)
            goto error;

#if defined TCC_TARGET_TRIRV
        /* __tint2(4 tryte) 与 int(8 tryte) 同 BTYPE 槽（VT_INT|VT_TINT2）：
           修饰位存在差异时，「同尺寸短路」与「左值重打类型」都不成立——
           重打后按新容器宽读内存会越过 4-tryte 槽界（(int)arr[1] 实证读 9
           tryte 带进垃圾）。显式分派：
             tint2→int   ：物化（LW4 装载已 sx20，寄存器即正确 int 值）→ 无操作；
             int→tint2   ：物化后 mod 3^20 窄化 + 20-trit 半阈值符号扩展；
             tint2↔tint2 / 无 tint2：原路径。 */
        if (((type->t & VT_TINT2) || (vtop->type.t & VT_TINT2))
            && !IS_TRITN(type->t) && !IS_TRITN(vtop->type.t)) {
            if (!(vtop->type.t & VT_TINT2) && (type->t & VT_TINT2)) {
                gv(RC_INT);
                gen_cvt_tri_narrow20();
                goto done;
            }
            if ((vtop->type.t & VT_TINT2) && !(type->t & VT_TINT2)) {
                gv(RC_INT);            /* 左值按原类型装载（LW4），寄存器已正确 */
                goto done;
            }
        }
#endif

        /* same size and no sign conversion needed */
        if (ds == ss && ds >= 4)
            goto done;
        if (dbt_bt == VT_PTR || sbt_bt == VT_PTR) {
            tcc_warning("cast between pointer and integer of different size");
            if (sbt_bt == VT_PTR) {
                /* put integer type to allow logical operations below */
                vtop->type.t = (PTR_SIZE == 8 ? VT_LLONG : VT_INT);
            }
        }

        /* processor allows { int a = 0, b = *(char*)&a; }
           That means that if we cast to less width, we can just
           change the type and read it still later. */
        #define ALLOW_SUBTYPE_ACCESS 1

        if (ALLOW_SUBTYPE_ACCESS && (vtop->r & VT_LVAL)) {
            /* value still in memory */
            if (ds <= ss)
                goto done;
            /* ss <= 4 here */
            if (ds <= 4 && !(dbt == (VT_SHORT | VT_UNSIGNED) && sbt == VT_BYTE)) {
                gv(RC_INT);
                goto done; /* no 64bit envolved */
            }
        }
        gv(RC_INT);

        trunc = 0;
#if PTR_SIZE == 4
        if (ds == 8) {
            /* generate high word */
            if (sbt & VT_UNSIGNED) {
                vpushi(0);
                gv(RC_INT);
            } else {
                gv_dup();
                vpushi(31);
                gen_op(TOK_SAR);
            }
            lbuild(dbt);
        } else if (ss == 8) {
            /* from long long: just take low order word */
            lexpand();
            vpop();
        }
        ss = 4;

#elif PTR_SIZE == 8
        if (ds == 8) {
            /* need to convert from 32bit to 64bit */
            if (sbt & VT_UNSIGNED) {
#if defined(TCC_TARGET_RISCV64)
                /* RISC-V keeps 32bit vals in registers sign-extended.
                   So here we need a zero-extension.  */
                trunc = 32;
#else
                goto done;
#endif
            } else {
                gen_cvt_sxtw();
                goto done;
            }
            ss = ds, ds = 4, dbt = sbt;
        } else if (ss == 8) {
            /* RISC-V keeps 32bit vals in registers sign-extended.
               So here we need a sign-extension for signed types and
               zero-extension. for unsigned types. */
#if !defined(TCC_TARGET_RISCV64)
            trunc = 32; /* zero upper 32 bits for non RISC-V targets */
#endif
        } else {
            ss = 4;
        }
#endif

        if (ds >= ss)
            goto done;
#if defined TCC_TARGET_I386 || defined TCC_TARGET_X86_64 || defined TCC_TARGET_ARM64 || defined TCC_TARGET_RISCV64
    if (ss == 4) {
        gen_cvt_csti(dbt);
        goto done;
    }
#endif
#if defined TCC_TARGET_TRIRV
        /* 寄存器驻留值的窄化：char→mod 243、short→mod 59049（tryte 域）。
           内存驻留值走 ALLOW_SUBTYPE_ACCESS 的 LBU/LH 读——读低 tryte 天然
           mod（拍板后的正确行为），勿扰。 */
        if (dbt_bt == VT_BYTE || dbt_bt == VT_SHORT) {
            gen_cvt_tri_narrow(dbt_bt, dbt & VT_UNSIGNED);
            goto done;
        }
        /* __tint2（VT_INT|VT_TINT2）：寄存器值窄化 mod 3^20 + 20-trit 半阈值
           符号扩展（2026-11-23 C2 方案 A）。须在下方 LLONG→INT 无操作分支之前截走。 */
        if (dbt_bt == VT_INT && (dbt & VT_TINT2)
            && !IS_TRITN(dbt) && !IS_TRITN(sbt)) {
            gen_cvt_tri_narrow20();
            goto done;
        }
#endif
#if defined TCC_TARGET_TRIRV
        if (dbt_bt == VT_INT && (ss == 8 || ss == 9)) {
            /* TriRV：int/long/long long/ptr 同宽（8 tryte = 40 trit）——
               LLONG→INT、**PTR→LONG** 窄化均无操作（类宽只是内部记账口径，
               btype_size(VT_LLONG)=8 / btype_size(VT_PTR)=PTR_SIZE=9 两种
               记账都要截走）。坑实录：上游 32 位域的 <<(ss-ds)*8 / SAR / SHR
               序列在此域 = ×2^32 后回绕毁值（字面量 >2^31 触发 LLONG 提升
               即踩：d1*10000000000000 → int prod → prod%242 全错）；
               (long)buf 指针实参走 ss=9 路径 ×3^40÷3^40 回绕毁地址
               （__tri_syscall 对接面实证——地址高位被 mod 3^40 卷走后
               ÷3^40 出垃圾，read8 静默 OOB 返 0）。char/short 的 mod
               窄化已被上方 gen_cvt_tri_narrow 分支截走。 */
            goto done;
        }
#endif
        bits = (ss - ds) * 8;
        /* for unsigned, gen_op will convert SAR to SHR */
        vtop->type.t = (ss == 8 ? VT_LLONG : VT_INT) | (dbt & VT_UNSIGNED);
        vpushi(bits);
        gen_op(TOK_SHL);
        vpushi(bits - trunc);
        gen_op(TOK_SAR);
        vpushi(trunc);
        gen_op(TOK_SHR);
    }
done:
    vtop->type = *type;
    vtop->type.t &= ~ ( VT_QUAL | VT_ARRAY | VT_TLS );
    bitint_narrow();

}

/* return type size as known at compile time. Put alignment at 'a' */
ST_FUNC int type_size(CType *type, int *a)
{
    Sym *s;
    int bt;

    if (IS_BINCHAR(type->t)) {
        *a = 1;
        return 2;
    }
    if (IS_BININT(type->t)) {
        *a = 8;
        return 8;
    }
    if (IS_TRITN(type->t)) {
        /* P5：存储统一 8 tryte；值域由 N 在 cast/赋值时窄化。 */
        *a = 8;
        return 8;
    }
    bt = type->t & VT_BTYPE;
    if (bt == VT_STRUCT) {
        /* struct/union */
        s = type->ref;
        *a = s->r;
        return s->c;
    } else if (bt == VT_PTR) {
        if (type->t & VT_ARRAY) {
            int ts;
            s = type->ref;
            ts = type_size(&s->type, a);
            if (s->c < 0)
                return s->c;
#ifdef TCC_TARGET_TRIRV
            if (s->c == 0 || ts <= 0 ||
                s->c > TRI_MAX_ARRAY_BYTES / ts)
                tcc_error("TriRV: array object size exceeds limit %d",
                          TRI_MAX_ARRAY_BYTES);
#endif
            return ts * s->c;
        } else {
            *a = PTR_SIZE;
            return PTR_SIZE;
        }
    } else if (IS_ENUM(type->t) && type->ref->c < 0) {
        *a = 0;
        return -1; /* incomplete enum */
    } else if (bt == VT_LDOUBLE) {
        *a = LDOUBLE_ALIGN;
        return LDOUBLE_SIZE;
    } else if (bt == VT_DOUBLE || bt == VT_LLONG) {
#if (defined TCC_TARGET_I386 && !defined TCC_TARGET_PE) \
 || (defined TCC_TARGET_ARM && !defined TCC_ARM_EABI)
        *a = 4;
#else
        *a = 8;
#endif
#ifdef TCC_TARGET_TRIRV
        *a = 8; return 8;                          /* double(TF40)/long long = 8 tryte，8-对齐 */
#endif
        return 8;
    } else if (bt == VT_INT || bt == VT_FLOAT) {
#ifdef TCC_TARGET_TRIRV
        if (bt == VT_INT && (type->t & VT_TINT2)) { *a = 4; return 4; }  /* __tint2 = 4 tryte（C2 方案 A），4-对齐 */
        *a = 8; return 8;    /* int/float = 40 trit = 8 tryte，8-对齐（ABI §4：
                                char 占 1，其余占 8；成员起始一律 8-对齐） */
#endif
        *a = 4;
        return 4;
    } else if (bt == VT_SHORT) {
        *a = 2;
        return 2;
    } else if (bt == VT_QLONG || bt == VT_QFLOAT) {
        *a = 8;
        return 16;
    } else {
        /* char, void, function, _Bool */
        *a = 1;
        return 1;
    }
}

/* push type size as known at runtime time on top of value stack. Put
   alignment at 'a' */
static void vpush_type_size(CType *type, int *a)
{
    if (type->t & VT_VLA) {
        type_size(&type->ref->type, a);
        vset(&int_type, VT_LOCAL|VT_LVAL, type->ref->c);
    } else {
        int size = type_size(type, a);
        if (size < 0)
            tcc_error("unknown type size");
        vpushs(size);
    }
}

/* return the pointed type of t */
static inline CType *pointed_type(CType *type)
{
    return &type->ref->type;
}

static void check_restrict_type(CType *type)
{
    while ((type->t & VT_BTYPE) == VT_PTR) {
        if ((type->t & VT_RESTRICT)
            && (pointed_type(type)->t & VT_BTYPE) == VT_FUNC)
            tcc_error("restrict-qualified type must be a pointer to object or incomplete type");
        type = pointed_type(type);
    }
    if (type->t & VT_RESTRICT)
        tcc_error("restrict-qualified type must be a pointer to object or incomplete type");
}

/* Array qualifiers are represented on the element type. */
static int type_qualifiers(CType *type)
{
    while (type->t & VT_ARRAY)
        type = pointed_type(type);
    return type->t & VT_QUAL;
}

/* modify type so that its it is a pointer to type. */
ST_FUNC void mk_pointer(CType *type)
{
    Sym *s;
    s = sym_push(SYM_FIELD, type, 0, -1);
    type->t = VT_PTR | (type->t & VT_STORAGE);
    type->ref = s;
    /* 指针 t 赋值已丢弃 tint/宽度位；pointee 的 N 在 s->type */
}

/* return true if type1 and type2 are exactly the same (including
   qualifiers). 
*/
static int is_compatible_types(CType *type1, CType *type2)
{
    return compare_types(type1,type2,0);
}

/* return true if type1 and type2 are the same (ignoring qualifiers).
*/
static int is_compatible_unqualified_types(CType *type1, CType *type2)
{
    return compare_types(type1,type2,1);
}

static void cast_error(CType *st, CType *dt)
{
    type_incompatibility_error(st, dt, "cannot convert '%s' to '%s'");
}

/* verify type compatibility to store vtop in 'dt' type */
static void verify_assign_cast(CType *dt)
{
    CType *st, *type1, *type2;
    int dbt, sbt, qualwarn, lvl;

    st = &vtop->type; /* source type */
    dbt = dt->t & VT_BTYPE;
    sbt = st->t & VT_BTYPE;
    if (dt->t & VT_CONSTANT)
        tcc_warning("assignment of read-only location");
    switch(dbt) {
    case VT_VOID:
        if (sbt != dbt)
            tcc_error("assignment to void expression");
        break;
    case VT_PTR:
        /* special cases for pointers */
        /* '0' can also be a pointer */
        if (is_null_pointer(vtop))
            break;
        /* accept implicit pointer to integer cast with warning */
        if (is_integer_btype(sbt)) {
            tcc_warning("assignment makes pointer from integer without a cast");
            break;
        }
        type1 = pointed_type(dt);
        if (sbt == VT_PTR)
            type2 = pointed_type(st);
        else if (sbt == VT_FUNC)
            type2 = st; /* a function is implicitly a function pointer */
        else
            goto error;
        if (is_compatible_types(type1, type2))
            break;
        for (qualwarn = lvl = 0;; ++lvl) {
            if ((type2->t & ~type1->t) & VT_QUAL)
                qualwarn = 1;
            dbt = type1->t & (VT_BTYPE|VT_LONG);
            sbt = type2->t & (VT_BTYPE|VT_LONG);
            if (dbt != VT_PTR || sbt != VT_PTR)
                break;
            type1 = pointed_type(type1);
            type2 = pointed_type(type2);
        }
        if (!is_compatible_unqualified_types(type1, type2)) {
            if ((dbt == VT_VOID || sbt == VT_VOID) && lvl == 0) {
                /* void * can match anything */
            } else if (dbt == sbt
                && is_integer_btype(sbt & VT_BTYPE)
                && IS_ENUM(type1->t) + IS_ENUM(type2->t)
                    + !!((type1->t ^ type2->t) & VT_UNSIGNED) < 2) {
		/* Like GCC don't warn by default for merely changes
		   in pointer target signedness.  Do warn for different
		   base types, though, in particular for unsigned enums
		   and signed int targets.  */
            } else {
                tcc_warning("assignment from incompatible pointer type");
                break;
            }
        }
        if (qualwarn)
            tcc_warning_c(warn_discarded_qualifiers)("assignment discards qualifiers from pointer target type");
        break;
    case VT_BYTE:
    case VT_SHORT:
    case VT_INT:
    case VT_LLONG:
        if (sbt == VT_PTR || sbt == VT_FUNC) {
            tcc_warning("assignment makes integer from pointer without a cast");
        } else if (sbt == VT_STRUCT) {
            goto case_VT_STRUCT;
        }
        /* XXX: more tests */
        break;
    case VT_FLOAT:
    case VT_DOUBLE:
    case VT_LDOUBLE:
        if (sbt == VT_PTR || sbt == VT_FUNC)
            goto error;
        /* XXX: more tests */
        break;
    case VT_STRUCT:
    case_VT_STRUCT:
        if (!is_compatible_unqualified_types(dt, st)) {
    error:
            cast_error(st, dt);
        }
        break;
    }
}

static void gen_assign_cast(CType *dt)
{
    verify_assign_cast(dt);
    gen_cast(dt);
}

/* store vtop in lvalue pushed on stack */
ST_FUNC void vstore(void)
{
    int sbt, dbt, ft, r, size, align, bit_size, bit_pos, delayed_cast;

    ft = vtop[-1].type.t;
    sbt = vtop->type.t & VT_BTYPE;
    dbt = ft & VT_BTYPE;
    verify_assign_cast(&vtop[-1].type);

    if (sbt == VT_STRUCT) {
        /* if structure, only generate pointer */
        /* structure assignment : generate memcpy */
        size = type_size(&vtop->type, &align);
        /* destination, keep on stack() as result */
        vpushv(vtop - 1);
#ifdef CONFIG_TCC_BCHECK
        if (vtop->r & VT_MUSTBOUND)
            gbound(); /* check would be wrong after gaddrof() */
#endif
        vtop->type.t = VT_PTR;
        gaddrof();
        /* source */
        vswap();
#ifdef CONFIG_TCC_BCHECK
        if (vtop->r & VT_MUSTBOUND)
            gbound();
#endif
        vtop->type.t = VT_PTR;
        gaddrof();

#ifdef TCC_TARGET_NATIVE_STRUCT_COPY
        if (1
#ifdef CONFIG_TCC_BCHECK
            && !tcc_state->do_bounds_check
#endif
            ) {
            gen_struct_copy(size);
        } else
#endif
        {
            /* type size */
            vpushi(size);
            /* Use memmove, rather than memcpy, as dest and src may be same: */
#ifdef TCC_ARM_EABI
            if(!(align & 7))
                vpush_helper_func(TOK_memmove8);
            else if(!(align & 3))
                vpush_helper_func(TOK_memmove4);
            else
#endif
            vpush_helper_func(TOK_memmove);
            vrott(4);
            gfunc_call(3);
        }

    } else if (ft & VT_BITFIELD) {
        /* bitfield store handling */

        /* save lvalue as expression result (example: s.b = s.a = n;) */
        vdup(), vtop[-1] = vtop[-2];

        bit_pos = BIT_POS(ft);
        bit_size = BIT_SIZE(ft);
        /* remove bit field info to avoid loops */
        vtop[-1].type.t = ft & ~VT_STRUCT_MASK;

        if (dbt == VT_BOOL) {
            gen_cast(&vtop[-1].type);
            vtop[-1].type.t = (vtop[-1].type.t & ~VT_BTYPE) | (VT_BYTE | VT_UNSIGNED);
        }
        r = adjust_bf(vtop - 1, bit_pos, bit_size);
        if (dbt != VT_BOOL) {
            gen_cast(&vtop[-1].type);
            dbt = vtop[-1].type.t & VT_BTYPE;
        }
        if (r == VT_STRUCT) {
            store_packed_bf(bit_pos, bit_size);
        } else {
            unsigned long long mask = (1ULL << bit_size) - 1;
            if (dbt != VT_BOOL) {
                /* mask source */
                if (dbt == VT_LLONG)
                    vpushll(mask);
                else
                    vpushi((unsigned)mask);
                gen_op('&');
            }
            /* shift source */
            vpushi(bit_pos);
            gen_op(TOK_SHL);
            vswap();
            /* duplicate destination */
            vdup();
            vrott(3);
            /* load destination, mask and or with source */
            if (dbt == VT_LLONG)
                vpushll(~(mask << bit_pos));
            else
                vpushi(~((unsigned)mask << bit_pos));
            gen_op('&');
            gen_op('|');
            /* store result */
            vstore();
            /* ... and discard */
            vpop();
        }
    } else if (dbt == VT_VOID) {
        --vtop;
    } else {
            /* optimize char/short casts */
            delayed_cast = 0;
            if ((dbt == VT_BYTE || dbt == VT_SHORT)
                && is_integer_btype(sbt)
                && !IS_BITINT(ft) /* a _BitInt needs the real gen_cast */
                ) {
                if ((vtop->r & VT_MUSTCAST)
                    && btype_size(dbt) > btype_size(sbt)
                    )
                    force_charshort_cast();
                delayed_cast = 1;
            } else {
                gen_cast(&vtop[-1].type);
            }

#ifdef CONFIG_TCC_BCHECK
            /* bound check case */
            if (vtop[-1].r & VT_MUSTBOUND) {
                vswap();
                gbound();
                vswap();
            }
#endif
            gv(RC_TYPE(dbt)); /* generate value */

            if (delayed_cast) {
                vtop->r |= BFVAL(VT_MUSTCAST, (sbt == VT_LLONG) + 1);
                //tcc_warning("deley cast %x -> %x", sbt, dbt);
                vtop->type.t = ft & VT_TYPE;
            }

            /* if lvalue was saved on stack, must read it */
            if ((vtop[-1].r & VT_VALMASK) == VT_LLOCAL) {
                SValue sv;
                r = get_reg(RC_INT);
                sv.type.t = VT_PTRDIFF_T;
                sv.r = VT_LOCAL | VT_LVAL;
                sv.c.i = vtop[-1].c.i;
		sv.sym = NULL;
                load(r, &sv);
                vtop[-1].r = r | VT_LVAL;
            }

            r = vtop->r & VT_VALMASK;
            /* two word case handling :
               store second register at word + 4 (or +8 for x86-64)  */
            if (USING_TWO_WORDS(dbt)) {
                int load_type = (dbt == VT_QFLOAT) ? VT_DOUBLE : VT_PTRDIFF_T;
                vtop[-1].type.t = load_type;
                store(r, vtop - 1);
                vswap();
                incr_offset(PTR_SIZE);
                vswap();
                /* XXX: it works because r2 is spilled last ! */
                store(vtop->r2, vtop - 1);
            } else {
                /* single word */
                store(r, vtop - 1);
            }
        vswap();
        vtop--; /* NOT vpop() because on x86 it would flush the fp stack */
    }
}

/* post defines POST/PRE add. c is the token ++ or -- */
ST_FUNC void inc(int post, int c)
{
    test_lvalue();
    vdup(); /* save lvalue */
    if (post) {
        gv_dup(); /* duplicate value */
        vrotb(3);
        vrotb(3);
    }
    /* add constant */
    vpushi(c - TOK_MID); 
    gen_op('+');
    vstore(); /* store value */
    if (post)
        vpop(); /* if post op, return saved value */
}

ST_FUNC CString* parse_mult_str (const char *msg)
{
    /* read the string */
    if (tok != TOK_STR)
        expect(msg);
    cstr_reset(&initstr);
    while (tok == TOK_STR) {
        /* XXX: add \0 handling too ? */
        cstr_cat(&initstr, tokc.str.data, -1);
        next();
    }
    cstr_ccat(&initstr, '\0');
    return &initstr;
}

/* If I is >= 1 and a power of two, returns log2(i)+1.
   If I is 0 returns 0.  */
ST_FUNC int exact_log2p1(int i)
{
  int ret;
  if (!i)
    return 0;
  for (ret = 1; i >= 1 << 8; ret += 8)
    i >>= 8;
  if (i >= 1 << 4)
    ret += 4, i >>= 4;
  if (i >= 1 << 2)
    ret += 2, i >>= 2;
  if (i >= 1 << 1)
    ret++;
  return ret;
}

/* Skip a parenthesised argument such as in deprecated("msg") or
   gnu::aligned(8) when the attribute itself does not need it. */
static void skip_attribute_args(void)
{
    int par = 0;

    if (tok != '(')
        return;
    do {
        if (tok == '(')
            ++par;
        else if (tok == ')')
            --par;
        next();
    } while (par > 0);
}

/* The GNU attributes that can be written as a scoped C23 attribute, i.e.
   [[gnu::name]].  Only names tcc actually implements are listed: quiet
   support for one it ignores would be worse than saying it is unsupported. */
static void parse_one_gnu_attribute(int t, AttributeDef *ad);
static const struct { const char *name; int tok; } gnu_attribute_names[] = {
    { "packed",        TOK_PACKED1 },
    { "aligned",       TOK_ALIGNED1 },
    { "weak",          TOK_WEAK1 },
    { "alias",         TOK_ALIAS1 },
    { "section",       TOK_SECTION1 },
    { "used",          TOK_USED1 },
    { "unused",        TOK_UNUSED1 },
    { "format",        TOK_FORMAT1 },
    { "nodebug",       TOK_NODEBUG1 },
    { "always_inline", TOK_ALWAYS_INLINE1 },
    { "noinline",      TOK_NOINLINE },
    { "pure",          TOK_PURE1 },
    { "visibility",    TOK_VISIBILITY1 },
    { "cleanup",       TOK_CLEANUP1 },
    { "constructor",   TOK_CONSTRUCTOR1 },
#ifdef TCC_TARGET_TRIRV
    { "trirv_native",  TOK_TRIRV_NATIVE },
#endif
    { "destructor",    TOK_DESTRUCTOR1 },
    { "noreturn",      TOK_NORETURN1 },
    { "mode",          TOK_MODE },
    { NULL, 0 }
};

/* Is this a GNU attribute that tcc implements?  Used by __has_c_attribute
   for the scoped form: gcc answers 1 for a vendor attribute it supports
   (the year-month value is only for standard attributes). */
ST_FUNC int tcc_gnu_attribute_known(const char *name)
{
    int i;
    for (i = 0; gnu_attribute_names[i].name; i++)
        if (0 == strcmp(name, gnu_attribute_names[i].name))
            return 1;
    return 0;
}

/* Parse the inside of a C23 [[...]] attribute specifier.  Attribute names
   are only recognised where parse_attribute() is called, which is what
   makes "[[" distinguishable from a subscript; the lexer cannot tell, as
   a[b[0]] is legal.  The standard attributes are applied, an unknown name is
   reported as a warning, and a scoped name ([[gnu::packed]]) goes through
   the same code that handles __attribute__((packed)). */
static void parse_std_attribute(AttributeDef *ad)
{
    AttributeDef ad_tmp;
    int t;

    if (NULL == ad)
        ad = &ad_tmp;
    while (tok != ']') {
        if (tok < TOK_IDENT)
            expect("attribute name");
        t = tok;
        next();
        if (tok == ':') {
            /* scoped, as in [[gnu::packed]] */
            char scope[64];
            const char *name;
            int i, applied = 0;

            pstrcpy(scope, sizeof scope, get_tok_str(t, NULL));
            next();
            if (tok != ':')
                expect("'::'");
            next();
            if (tok < TOK_IDENT)
                expect("attribute name");
            name = get_tok_str(tok, NULL);
            next();
            if (0 == strcmp(scope, "gnu")) {
                for (i = 0; gnu_attribute_names[i].name; i++) {
                    if (0 == strcmp(name, gnu_attribute_names[i].name)) {
                        parse_one_gnu_attribute(gnu_attribute_names[i].tok, ad);
                        applied = 1;
                        break;
                    }
                }
            }
            if (!applied) {
                /* gcc distinguishes the two wordings, and so do we */
                if (0 == strcmp(scope, "gnu"))
                    tcc_warning("'gnu::%s' scoped attribute directive ignored",
                                name);
                else
                    tcc_warning("'%s::%s' scoped attribute directive ignored",
                                scope, name);
                skip_attribute_args();
            }
        } else if (0 == strcmp(get_tok_str(t, NULL), "noreturn"))
            ad->f.func_noreturn = 1;
        else if (0 == strcmp(get_tok_str(t, NULL), "nodiscard"))
            ad->f.func_nodiscard = 1;
        else if (0 == strcmp(get_tok_str(t, NULL), "deprecated"))
            ad->a.deprecated = 1;
        else if (0 == strcmp(get_tok_str(t, NULL), "fallthrough")) {
            /* C23: only valid inside a switch, where it must be followed by
               a case or default label; block() checks the follow-up. */
            if (!cur_switch)
                tcc_error("invalid use of attribute 'fallthrough'");
            pending_fallthrough = file->line_num;
        }
        else if (0 == strcmp(get_tok_str(t, NULL), "maybe_unused"))
            ; /* accepted, no analysis behind it yet */
        else if (0 == strcmp(get_tok_str(t, NULL), "unsequenced")
              || 0 == strcmp(get_tok_str(t, NULL), "reproducible"))
            ; /* C23 optimization hints; tcc has no optimizer to feed */
        else {
            /* gcc warns here; erroring would reject headers that carry an
               attribute this compiler does not know */
            tcc_warning("'%s' attribute directive ignored",
                        get_tok_str(t, NULL));
            skip_attribute_args();
        }
        if (tok == '(') {
            /* skip a parenthesised argument, as in deprecated("msg") */
            skip_attribute_args();
        }
        if (tok == ',')
            next();
        else if (tok != ']')
            expect("',' or ']]'");
    }
    next();
    skip(']');
}

/* one __attribute__((...)) entry, factored out so that the gnu:: scope of
   a C23 [[gnu::name]] attribute is handled by the same code */
static void parse_one_gnu_attribute(int t, AttributeDef *ad)
{
    int n;
    char *astr;

    switch(t) {
	case TOK_CLEANUP1:
	case TOK_CLEANUP2:
	{
	    Sym *s;

	    skip('(');
	    s = sym_find(tok);
	    if (!s) {
	        tcc_warning_c(warn_implicit_function_declaration)(
                    "implicit declaration of function '%s'", get_tok_str(tok, &tokc));
	        s = external_global_sym(tok, &func_old_type);
            } else if ((s->type.t & VT_BTYPE) != VT_FUNC)
                tcc_error("'%s' is not declared as function", get_tok_str(tok, &tokc));
	    ad->cleanup_func = s;
	    next();
            skip(')');
	    break;
	}
        case TOK_CONSTRUCTOR1:
        case TOK_CONSTRUCTOR2:
            ad->f.func_ctor = 1;
            break;
#ifdef TCC_TARGET_TRIRV
        case TOK_TRIRV_NATIVE:
            ad->f.func_trirv_native = 1;
            break;
#endif
        case TOK_DESTRUCTOR1:
        case TOK_DESTRUCTOR2:
            ad->f.func_dtor = 1;
            break;
        case TOK_ALWAYS_INLINE1:
        case TOK_ALWAYS_INLINE2:
            ad->f.func_alwinl = 1;
            break;
        case TOK_SECTION1:
        case TOK_SECTION2:
            skip('(');
	    astr = parse_mult_str("section name")->data;
            n = tcc_state->nb_sections;
            ad->section = find_section(tcc_state, astr);
            ad->new_section = n < tcc_state->nb_sections;
            skip(')');
            break;
        case TOK_ALIAS1:
        case TOK_ALIAS2:
            skip('(');
	    astr = parse_mult_str("alias(\"target\")")->data;
            /* save string as token, for later */
            ad->alias_target = tok_alloc_const(astr);
            skip(')');
            break;
	case TOK_VISIBILITY1:
	case TOK_VISIBILITY2:
            skip('(');
	    astr = parse_mult_str("visibility(\"default|hidden|internal|protected\")")->data;
	    if (!strcmp (astr, "default"))
	        ad->a.visibility = STV_DEFAULT;
	    else if (!strcmp (astr, "hidden"))
	        ad->a.visibility = STV_HIDDEN;
	    else if (!strcmp (astr, "internal"))
	        ad->a.visibility = STV_INTERNAL;
	    else if (!strcmp (astr, "protected"))
	        ad->a.visibility = STV_PROTECTED;
	    else
                expect("visibility(\"default|hidden|internal|protected\")");
            skip(')');
            break;
        case TOK_ALIGNED1:
        case TOK_ALIGNED2:
            if (tok == '(') {
                next();
#if defined TCC_TARGET_TRIRV
                /* TriRV：对齐由 ABI 固定（成员起始/尺寸整除式 8-对齐），
                   aligned(N) 属性退化为 no-op——只吃掉 N 与 ')' 不写
                   a.aligned（属性编码 2^k-only，MAX_ALIGN=8 装不下）；
                   tccpp predef 里 max_align_t 的 aligned(16) 由此通过。 */
                n = expr_const();
                if (n <= 0)
                  tcc_error("alignment must be positive");
                skip(')');
                break;
#endif
                n = expr_const();
                if (n <= 0 || (n & (n - 1)) != 0)
                    tcc_error("alignment must be a positive power of two");
                skip(')');
            } else {
                n = MAX_ALIGN;
            }
            ad->a.aligned = exact_log2p1(n);
            /* __attribute__((aligned(N))) may lower the alignment, as gcc
               allows, so remember that this is not an alignas specifier */
            ad->a.alignas_spec = 0;
	    if (n != 1 << (ad->a.aligned - 1))
	      tcc_error("alignment of %d is larger than implemented", n);
            break;
        case TOK_PACKED1:
        case TOK_PACKED2:
            ad->a.packed = 1;
            break;
        case TOK_WEAK1:
        case TOK_WEAK2:
            ad->a.weak = 1;
            break;
        case TOK_NODEBUG1:
        case TOK_NODEBUG2:
            ad->a.nodebug = 1;
            break;
        case TOK_USED1:
        case TOK_USED2:
        case TOK_UNUSED1:
        case TOK_UNUSED2:
            /* currently, no need to handle it because tcc does not
               track used/unused objects */
            break;
        case TOK_CONST1:
        case TOK_CONST2:
        case TOK_CONST3:
        case TOK_PURE1:
        case TOK_PURE2:
	    /* ignored */
            break;
        case TOK_NOINLINE:
	    /* ignored */
	    break;
        case TOK_FORMAT1:
        case TOK_FORMAT2:
	    /* ignored */
            goto skip_param;
        case TOK_NORETURN1:
        case TOK_NORETURN2:
            ad->f.func_noreturn = 1;
            break;
        case TOK_CDECL1:
        case TOK_CDECL2:
        case TOK_CDECL3:
            ad->f.func_call = FUNC_CDECL;
            break;
        case TOK_STDCALL1:
        case TOK_STDCALL2:
        case TOK_STDCALL3:
            ad->f.func_call = FUNC_STDCALL;
            break;
#ifdef TCC_TARGET_I386
        case TOK_REGPARM1:
        case TOK_REGPARM2:
            skip('(');
            n = expr_const();
            if (n > 3) 
                n = 3;
            else if (n < 0)
                n = 0;
            if (n > 0)
                ad->f.func_call = FUNC_FASTCALL1 + n - 1;
            skip(')');
            break;
        case TOK_FASTCALL1:
        case TOK_FASTCALL2:
        case TOK_FASTCALL3:
            ad->f.func_call = FUNC_FASTCALLW;
            break;
        case TOK_THISCALL1:
        case TOK_THISCALL2:
        case TOK_THISCALL3:
            ad->f.func_call = FUNC_THISCALL;
            break;
#endif
        case TOK_MODE:
            skip('(');
            switch(tok) {
                case TOK_MODE_DI:
                    ad->attr_mode = VT_LLONG + 1;
                    break;
                case TOK_MODE_QI:
                    ad->attr_mode = VT_BYTE + 1;
                    break;
                case TOK_MODE_HI:
                    ad->attr_mode = VT_SHORT + 1;
                    break;
                case TOK_MODE_SI:
                case TOK_MODE_word:
                    ad->attr_mode = VT_INT + 1;
                    break;
                default:
                    tcc_warning("__mode__(%s) not supported\n", get_tok_str(tok, NULL));
                    break;
            }
            next();
            skip(')');
            break;
        case TOK_DLLEXPORT:
            ad->a.dllexport = 1;
            break;
        case TOK_NODECORATE:
            ad->a.nodecorate = 1;
            break;
        case TOK_DLLIMPORT:
            ad->a.dllimport = 1;
            break;
        default:
            tcc_warning_c(warn_unsupported)("'%s' attribute ignored", get_tok_str(t, NULL));
            /* skip parameters */
skip_param:
            if (tok == '(') {
                int parenthesis = 0;
                do {
                    if (tok == '(') 
                        parenthesis++;
                    else if (tok == ')') 
                        parenthesis--;
                    next();
                } while (parenthesis && tok != -1);
            }
            break;
        }
}

static void parse_attribute(AttributeDef *ad)
{
    int t;
    AttributeDef ad_tmp;

redo:
    if (tok == '[') {
        /* only "[[" starts an attribute; a single '[' is an array bound */
        next();
        if (tok != '[') {
            unget_tok('[');
            return;
        }
        next(); /* step past the second '[' */
        parse_std_attribute(ad);
        goto redo;
    }
    if (tok != TOK_ATTRIBUTE1 && tok != TOK_ATTRIBUTE2)
        return;
    if (NULL == ad) /* skip over / ignore attributes */
        ad = &ad_tmp;

    next();
    skip('(');
    skip('(');
    while (tok != ')') {
        if (tok < TOK_IDENT)
            expect("attribute name");
        t = tok;
        next();
        parse_one_gnu_attribute(t, ad);
        if (tok != ',')
            break;
        next();
    }
    skip(')');
    skip(')');
    goto redo;
}

static Sym * find_field (CType *type, int v, int *cumofs)
{
    Sym *s = type->ref;
    int v1 = v | SYM_FIELD;
    if (!(v & SYM_FIELD)) { /* top-level call */
        if ((type->t & VT_BTYPE) != VT_STRUCT)
            expect("struct or union");
        if (v < TOK_UIDENT)
            expect("field name");
        if (s->c < 0)
            tcc_error("dereferencing incomplete type '%s'",
                get_tok_str(s->v & ~SYM_STRUCT, 0));
    }
    while ((s = s->next) != NULL) {
        if (s->v == v1) {
            *cumofs = s->c;
            return s;
        }
        if ((s->type.t & VT_BTYPE) == VT_STRUCT
          && s->v >= (SYM_FIRST_ANOM | SYM_FIELD)) {
            /* try to find field in anonymous sub-struct/union */
            Sym *ret = find_field (&s->type, v1, cumofs);
            if (ret) {
                *cumofs += s->c;
                return ret;
            }
        }
    }
    if (!(v & SYM_FIELD))
        tcc_error("field not found: %s", get_tok_str(v, NULL));
    return s;
}

static void check_fields (CType *type, int check)
{
    Sym *s = type->ref;

    while ((s = s->next) != NULL) {
        int v = s->v & ~SYM_FIELD;
        if (v < SYM_FIRST_ANOM) {
            TokenSym *ts = table_ident[v - TOK_IDENT];
            if (check && (ts->tok & SYM_FIELD))
                tcc_error("duplicate member '%s'", get_tok_str(v, NULL));
            ts->tok ^= SYM_FIELD;
        } else if ((s->type.t & VT_BTYPE) == VT_STRUCT)
            check_fields (&s->type, check);
    }
}

static void struct_layout(CType *type, AttributeDef *ad)
{
    int size, align, maxalign, offset, c, bit_pos, bit_size;
    int packed, a, bt, prevbt, prev_bit_size;
    int pcc = !tcc_state->ms_bitfields;
    int pragma_pack = *tcc_state->pack_stack_ptr;
    int has_t2 = 0;   /* 结构体含 __tint2 成员（2026-11-23 C2 方案 A：4-对齐布局档） */
    int natural_align;
    Sym *f;

    maxalign = 1;
    offset = 0;
    c = 0;
    bit_pos = 0;
    prevbt = VT_STRUCT; /* make it never match */
    prev_bit_size = 0;

//#define BF_DEBUG

    for (f = type->ref->next; f; f = f->next) {
        if (f->type.t & VT_BITFIELD)
            bit_size = BIT_SIZE(f->type.t);
        else
            bit_size = -1;
        size = type_size(&f->type, &align);
        natural_align = align;
        a = sym_align_bytes(&f->a);
        packed = 0;
        if ((f->type.t & VT_TINT2) && !IS_TRITN(f->type.t))
            has_t2 = 1;

        /* An alignas specifier may only increase the alignment (C23 6.7.5);
           __attribute__((aligned(N))) is allowed to lower it, so only the
           specifier form is diagnosed. */
        if (a && f->a.alignas_spec && a < align)
            tcc_error("'_Alignas' specifiers cannot reduce alignment of '%s'",
                      get_tok_str(f->v, NULL));

        if (pcc && bit_size == 0) {
            /* in pcc mode, packing does not affect zero-width bitfields */

        } else {
            /* in pcc mode, attribute packed overrides if set. */
            if (pcc && (f->a.packed || ad->a.packed))
                align = packed = 1;

            /* pragma pack overrides align if lesser and packs bitfields always */
            if (pragma_pack) {
                packed = 1;
                if (pragma_pack < align)
                    align = pragma_pack;
                /* in pcc mode pragma pack also overrides individual align */
                if (pcc && pragma_pack < a)
                    a = 0;
            }
        }
        /* TriRV 默认成员起始 8 对齐（word 对齐，ADR-01 v2）；显式 alignas 用
           lcm 保留自然/ABI 对齐并满足请求（如 char _Alignas(8) -> 8）。 */
#ifdef TCC_TARGET_TRIRV
        {
            int base = ((f->type.t & VT_TINT2) && !IS_TRITN(f->type.t)) ? 4 : PTR_SIZE;
            align = a ? tri_lcm(base, a) : base;
        }
#else
        if (a)
            align = a;
#endif

        if (type->ref->type.t == VT_UNION) {
	    if (pcc && bit_size >= 0)
	        size = (bit_size + 7) >> 3;
	    offset = 0;
	    if (size > c)
	        c = size;

	} else if (bit_size < 0) {
            if (pcc)
                c += (bit_pos + 7) >> 3;
#ifdef TCC_TARGET_TRIRV
	    /* __tint2（2026-11-23 C2 方案 A）：新档 4-tryte 按自身 4-对齐布局
	       （无历史结构体包袱）；其余成员仍一律 8-对齐（ABI §6）。 */
	    c = TRI_ALIGN_UP(c, align);          /* 默认 8；alignas 时为 lcm */
#else
	    c = (c + align - 1) & -align;
#endif
	    offset = c;
	    if (size > 0)
	        c += size;
	    bit_pos = 0;
	    prevbt = VT_STRUCT;
	    prev_bit_size = 0;

	} else {
	    /* A bit-field.  Layout is more complicated.  There are two
	       options: PCC (GCC) compatible and MS compatible */
            if (pcc) {
		/* In PCC layout a bit-field is placed adjacent to the
                   preceding bit-fields, except if:
                   - it has zero-width
                   - an individual alignment was given
                   - it would overflow its base type container and
                     there is no packing */
                if (bit_size == 0) {
            new_field:
		    c = (c + ((bit_pos + 7) >> 3) + align - 1) & -align;
		    bit_pos = 0;
                } else if (f->a.aligned) {
                    goto new_field;
                } else if (!packed) {
                    int a8 = align * 8;
	            int ofs = ((c * 8 + bit_pos) % a8 + bit_size + a8 - 1) / a8;
                    if (ofs > size / align)
                        goto new_field;
                }

                /* in pcc mode, long long bitfields have type int if they fit */
                if (size == 8 && bit_size <= 32)
                    f->type.t = (f->type.t & ~VT_BTYPE) | VT_INT, size = 4;

                while (bit_pos >= align * 8)
                    c += align, bit_pos -= align * 8;
                offset = c;

		/* In PCC layout named bit-fields influence the alignment
		   of the containing struct using the base types alignment,
		   except for packed fields (which here have correct align).  */
		if (f->v & SYM_FIRST_ANOM
                    // && bit_size // ??? gcc on ARM/rpi does that
                    )
		    align = 1;

	    } else {
		bt = f->type.t & VT_BTYPE;
		if ((bit_pos + bit_size > size * 8)
                    || (bit_size > 0) == (bt != prevbt)
                    ) {
	#ifdef TCC_TARGET_TRIRV
	    c = TRI_ALIGN_UP(c, align);
#else
	    c = (c + align - 1) & -align;
#endif
		    offset = c;
		    bit_pos = 0;
		    /* In MS bitfield mode a bit-field run always uses
		       at least as many bits as the underlying type.
		       To start a new run it's also required that this
		       or the last bit-field had non-zero width.  */
		    if (bit_size || prev_bit_size)
		        c += size;
		}
		/* In MS layout the records alignment is normally
		   influenced by the field, except for a zero-width
		   field at the start of a run (but by further zero-width
		   fields it is again).  */
		if (bit_size == 0 && prevbt != bt)
		    align = 1;
		prevbt = bt;
                prev_bit_size = bit_size;
	    }

	    f->type.t = (f->type.t & ~(0x3f << VT_STRUCT_SHIFT))
		        | (bit_pos << VT_STRUCT_SHIFT);
	    bit_pos += bit_size;
	}
	{
	    /* maxalign 是结构体自然对齐贡献：普通 char 仍 1，
	       __tint2 4；alignas 用 lcm 抬高。不能用成员放置对齐 8，
	       否则 struct{char;__tint2} 的 sizeof 从 8 变 9。 */
	    int contrib = a ? tri_lcm(natural_align, a) : natural_align;
	    if (contrib > maxalign)
	        maxalign = contrib;
	}

#ifdef BF_DEBUG
	printf("set field %s offset %-2d size %-2d align %-2d",
	       get_tok_str(f->v & ~SYM_FIELD, NULL), offset, size, align);
	if (f->type.t & VT_BITFIELD) {
	    printf(" pos %-2d bits %-2d",
                    BIT_POS(f->type.t),
                    BIT_SIZE(f->type.t)
                    );
	}
	printf("\n");
#endif

        f->c = offset;
	f->r = 0;
    }

    if (pcc)
        c += (bit_pos + 7) >> 3;

    /* store size and alignment */
    a = bt = sym_align_bytes(&ad->a);
    if (a < maxalign)
        a = maxalign;
    if (!a)
        a = 1;
    type->ref->r = a;
    if (pragma_pack && pragma_pack < maxalign && 0 == pcc) {
        /* can happen if individual align for some member was given.  In
           this case MSVC ignores maxalign when aligning the size */
        a = pragma_pack;
        if (a < bt)
            a = bt;
    }
#ifdef TCC_TARGET_TRIRV
    /* 尺寸按最终对齐圆整；默认 maxalign=8，__tint2 为 4，alignas 可更高。 */
    c = TRI_ALIGN_UP(c, a);
#else
    c = (c + a - 1) & -a;
#endif
    type->ref->c = c;

#ifdef BF_DEBUG
    printf("struct size %-2d align %-2d\n\n", c, a), fflush(stdout);
#endif

    /* check whether we can access bitfields by their type */
    for (f = type->ref->next; f; f = f->next) {
        int s, px, cx, c0;
        CType t = {0};

        if (0 == (f->type.t & VT_BITFIELD))
            continue;
        f->type.ref = f;
        f->auxtype = -1;
        bit_size = BIT_SIZE(f->type.t);
        if (bit_size == 0)
            continue;
        bit_pos = BIT_POS(f->type.t);
        size = type_size(&f->type, &align);

        if (bit_pos + bit_size <= size * 8 && f->c + size <= c
#ifdef TCC_TARGET_ARM
            && !(f->c & (align - 1))
#endif
            )
            continue;

        /* try to access the field using a different type */
        c0 = -1, s = align = 1;
        t.t = VT_BYTE;
        for (;;) {
            px = f->c * 8 + bit_pos;
            cx = (px >> 3) & -align;
            px = px - (cx << 3);
            if (c0 == cx)
                break;
            s = (px + bit_size + 7) >> 3;
            if (s > 4) {
                t.t = VT_LLONG;
            } else if (s > 2) {
                t.t = VT_INT;
            } else if (s > 1) {
                t.t = VT_SHORT;
            } else {
                t.t = VT_BYTE;
            }
            s = type_size(&t, &align);
            c0 = cx;
        }

        if (px + bit_size <= s * 8 && cx + s <= c
#ifdef TCC_TARGET_ARM
            && !(cx & (align - 1))
#endif
            ) {
            /* update offset and bit position */
            f->c = cx;
            bit_pos = px;
	    f->type.t = (f->type.t & ~(0x3f << VT_STRUCT_SHIFT))
		        | (bit_pos << VT_STRUCT_SHIFT);
            if (s != size)
                f->auxtype = t.t;
#ifdef BF_DEBUG
            printf("FIX field %s offset %-2d size %-2d align %-2d "
                "pos %-2d bits %-2d\n",
                get_tok_str(f->v & ~SYM_FIELD, NULL),
                cx, s, align, px, bit_size);
#endif
        } else {
            /* fall back to load/store single-byte wise */
            f->auxtype = VT_STRUCT;
#ifdef BF_DEBUG
            printf("FIX field %s : load byte-wise\n",
                 get_tok_str(f->v & ~SYM_FIELD, NULL));
#endif
        }
    }
}

/* Does 'n' fit into integer type 't' ? */
static int in_range(long long n, int t)
{
    unsigned long long m = (1ULL << (btype_size(t & VT_BTYPE) * 8 - 1)) - 1;
    if (t & VT_UNSIGNED)
        return n <= (m << 1) + 1;
    return n >= -(long long)m - 1 && n <= (long long)m;
}

/* enum/struct/union declaration. u is VT_ENUM/VT_STRUCT/VT_UNION */
static void struct_decl(CType *type, int u)
{
    int v, c, size, align, flexible;
    int bit_size, bsize, bt, ut;
    Sym *s, *ss, **ps;
    AttributeDef ad, ad1;
    CType type1, btype;

    memset(&ad, 0, sizeof ad);
    next();
    parse_attribute(&ad);

    v = 0;
    if (tok >= TOK_IDENT) /* struct/enum tag */
        v = tok, next();

    bt = ut = 0;
    if (u == VT_ENUM) {
        ut = VT_INT;
        if (tok == ':') { /* C2x enum : <type> ... */
            next();
            if (!parse_btype(&btype, &ad1, 0)
             || !is_integer_btype(btype.t & VT_BTYPE))
                expect("enum type");
            bt = ut = btype.t & (VT_BTYPE|VT_LONG|VT_UNSIGNED|VT_DEFSIGN);
        }
    }

    if (v) {
        /* struct already defined ? return it */
        s = struct_find(v);
        if (s && (s->sym_scope == local_scope || (tok != '{' && tok != ';'))) {
            if (u == s->type.t)
                goto do_decl;
            if (u == VT_ENUM && IS_ENUM(s->type.t)) /* XXX: check integral types */
                goto do_decl;
            tcc_error("redeclaration of '%s'", get_tok_str(v, NULL));
        }
    } else {
        if (tok != '{')
            expect("struct/union/enum name");
        v = anon_sym++;
    }
    /* Record the original enum/struct/union token.  */
    type1.t = u | ut;
    type1.ref = NULL;
    /* we put an undefined size for struct/union */
    s = sym_push(v | SYM_STRUCT, &type1, 0, bt ? 0 : -1);
    s->r = 0; /* default alignment is zero as gcc */
do_decl:
    type->t = s->type.t;
    type->ref = s;

    if (tok == '{') {
        next();
        if (s->c != -1
            && !(u == VT_ENUM && s->c == 0)) /* not yet defined typed enum */
            tcc_error("struct/union/enum already defined");
        s->c = -2;
        /* cannot be empty */
        /* non empty enums are not allowed */
        ps = &s->next;
        if (u == VT_ENUM) {
            long long ll = 0, pl = 0, nl = 0;
#ifdef TCC_TARGET_TRIRV
            int anybig = 0, anyneg = 0, curbig = 0, curuns = 0, curidx = -1;
            tri_u128 curq = tri_u128_make(0, 0);
#endif
	    CType t = {0};
            t.ref = s;
            s->sym_scope = local_scope; /* anonymous symbol won't have set */
            /* enum symbols have static storage */
            t.t = VT_INT|VT_STATIC|VT_ENUM_VAL;
            if (bt)
                t.t = bt|VT_STATIC|VT_ENUM_VAL;
            for(;;) {
                v = tok;
                if (v < TOK_UIDENT)
                    expect("identifier");
                next();
                if (tok == '=') {
                    next();
#ifdef TCC_TARGET_TRIRV
                    {
                    int eneg = 0;
                    if (tok == '-') { next(); eneg = 1; }
                    expr_const1();
                    if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM|VT_NONCONST))
                        != VT_CONST)
                        expect("constant expression");
                    if (vtop->r & VT_BIGLIT) {
                        curq = tri_biglit_get((int)vtop->c.i);
                        if (eneg && !tri_u128_is_zero(curq))
                            curq = tri_u128_sub(TRI_WORD_MOD, curq);
                        curidx = tri_biglit_add(curq);
                        curbig = 1;
                        curuns = !eneg && !!(vtop->type.t & VT_UNSIGNED);
                        anybig = 1;
                        anyneg |= eneg;
                        ll = tri_u128_to_i64(curq);
                    } else {
                        uint64_t uv = vtop->c.i;
                        if (eneg || (!(vtop->type.t & VT_UNSIGNED)
                                     && (int64_t)uv < 0)) {
                            /* eneg = 源码显式负号；编译期折叠出的负值
                               （如 TNOT ~E0 的 c.i = -8）同为有符号语义，
                               必须走 ll 路径——不得当 raw 大值进 BIGLIT
                               （40-trit 后 2^64-8 > 3^40 会误报枚举超域）。 */
                            ll = eneg ? -(int64_t)uv : (int64_t)uv;
                            anyneg = 1;
                            curbig = 0;
                            curidx = -1;
                            curuns = 0;
                        } else if (uv > (uint64_t)INT64_MAX) {
                            /* 2^63..2^64-1：long long 装不下，提升 BIGLIT */
                            curq = tri_u128_from_u64(uv);
                            curidx = tri_biglit_add(curq);
                            curbig = 1;
                            curuns = 1;
                            anybig = 1;
                            ll = (int64_t)uv;
                        } else {
                            ll = (int64_t)uv;
                            curbig = 0;
                            curidx = -1;
                            curuns = 0;
                        }
                    }
                    vpop();
                    }
#else
		    ll = expr_const64();
#endif
                }
                if (bt
#ifdef TCC_TARGET_TRIRV
                    && !curbig
#endif
                    && !in_range(ll, t.t))
		    tcc_error("enumerator '%s' out of range of its type",
			get_tok_str(v, NULL));
                ss = sym_push(v, &t, VT_CONST, 0);
                ss->enum_val = ll;
                ss->enum_big = curbig ? curidx : -1;
                ss->enum_big_uns = curbig ? curuns : 0;
                *ps = ss, ps = &ss->next;
#ifdef TCC_TARGET_TRIRV
                if (!curbig) {
#endif
                if (ll < nl)
                    nl = ll;
                if (ll > pl)
                    pl = ll;
#ifdef TCC_TARGET_TRIRV
                }
#endif
                if (tok != ',')
                    break;
                next();
#ifdef TCC_TARGET_TRIRV
                if (curbig) {
                    curq = tri_u128_add(curq, tri_u128_from_u64(1));
                    if (tri_u128_cmpu(curq, TRI_WORD_MOD) >= 0)
                        tcc_error("enum value exceeds 40-trit word");
                    curidx = tri_biglit_add(curq);
                    anybig = 1;
                } else if (ll == LLONG_MAX) {
                    curq = tri_u128_from_u64(0x8000000000000000ULL);
                    curidx = tri_biglit_add(curq);
                    curbig = 1;
                    anybig = 1;
                } else
#endif
                ll++;
                /* NOTE: we accept a trailing comma */
                if (tok == '}')
                    break;
            }
            skip('}');

            if (bt) {
                t.t = bt;
                s->c = 2;
                goto enum_done;
            }

            /* set integral type of the enum */
#ifdef TCC_TARGET_TRIRV
            if (anybig) {
                /* 40-trit 域：大值统一 VT_INT（8 tryte）；无负小值时取无符号，
                   避免 3^40-1 被当作负数。 */
                t.t = VT_INT;
                if (nl >= 0 && !anyneg)
                    t.t |= VT_UNSIGNED;
            } else
#endif
            {
            t.t = VT_INT;
            if (nl >= 0) {
                if (pl != (unsigned)pl)
                    t.t = (LONG_SIZE==8 ? VT_LLONG|VT_LONG : VT_LLONG);
                t.t |= VT_UNSIGNED;
            } else if (pl != (int)pl || nl != (int)nl)
                t.t = (LONG_SIZE==8 ? VT_LLONG|VT_LONG : VT_LLONG);
            }

            /* set type for enum members */
            for (ss = s->next; ss; ss = ss->next) {
                if (ss->enum_big >= 0) {
                    ss->type.t = (ss->type.t & ~(VT_BTYPE|VT_UNSIGNED))
                        | VT_INT;
                    if (t.t & VT_UNSIGNED)
                        ss->type.t |= VT_UNSIGNED;
                    continue;
                }
                ll = ss->enum_val;
                if (ll == (int)ll) /* default is int if it fits */
                    continue;
                if (t.t & VT_UNSIGNED) {
                    ss->type.t |= VT_UNSIGNED;
                    if (ll == (unsigned)ll)
                        continue;
                }
                ss->type.t = (ss->type.t & ~VT_BTYPE)
                    | (LONG_SIZE==8 ? VT_LLONG|VT_LONG : VT_LLONG);
            }
            s->c = 1;
        enum_done:
            s->type.t = type->t = t.t | VT_ENUM;

        } else {
            c = 0;
            flexible = 0;
            while (tok != '}') {
                if (tok == '[')
                    parse_attribute(&ad1);
                if (!parse_btype(&btype, &ad1, 0)) {
                    if (tok == TOK_STATIC_ASSERT
                        || tok == TOK_STATIC_ASSERT_C23) {
                        do_Static_assert();
                        continue;
                    }
		    skip(';');
		    continue;
		}
                while (1) {
		    if (flexible)
		        tcc_error("flexible array member '%s' not at the end of struct",
                              get_tok_str(v, NULL));
                    bit_size = -1;
                    v = 0;
                    type1 = btype;
                    if (tok != ':') {
			if (tok != ';')
                            type_decl(&type1, &ad1, &v, TYPE_DIRECT);
                        if (v == 0) {
                    	    if ((type1.t & VT_BTYPE) != VT_STRUCT)
                        	expect("identifier");
                    	    else {
				int v = btype.ref->v;
				if ((v & ~SYM_STRUCT) < SYM_FIRST_ANOM) {
				    if (tcc_state->ms_extensions == 0)
                        		expect("identifier");
				}
                    	    }
                        }
                        if (type_size(&type1, &align) < 0) {
			    if ((u == VT_STRUCT) && (type1.t & VT_ARRAY) && c)
			        flexible = 1;
			    else
			        tcc_error("field '%s' has incomplete type",
                                      get_tok_str(v, NULL));
                        }
                        if ((type1.t & VT_BTYPE) == VT_FUNC ||
			    (type1.t & VT_BTYPE) == VT_VOID ||
                            (type1.t & VT_STORAGE))
                            tcc_error("invalid type for '%s'", 
                                  get_tok_str(v, NULL));
                    }
                    if (tok == ':') {
#ifdef TCC_TARGET_TRIRV
                        /* C 子集口径（对齐 trirv_cc）：位域是二进制字段语义，
                           三进制字没有无歧义映射；明确拒绝，不静默错值。 */
                        tcc_error("TriRV: bit-fields are not supported"
                                  " (use explicit int fields)");
#endif
                        next();
                        bit_size = expr_const();
                        /* XXX: handle v = 0 case for messages */
                        if (bit_size < 0)
                            tcc_error("negative width in bit-field '%s'", 
                                  get_tok_str(v, NULL));
                        if (v && bit_size == 0)
                            tcc_error("zero width for bit-field '%s'", 
                                  get_tok_str(v, NULL));
			parse_attribute(&ad1);
                    }
                    size = type_size(&type1, &align);
                    if (bit_size >= 0) {
                        bt = type1.t & VT_BTYPE;
                        if (bt != VT_INT && 
                            bt != VT_BYTE && 
                            bt != VT_SHORT &&
                            bt != VT_BOOL &&
                            bt != VT_LLONG)
                            tcc_error("bitfields must have scalar type");
                        bsize = size * 8;
                        if (bit_size > bsize) {
                            tcc_error("width of '%s' exceeds its type",
                                  get_tok_str(v, NULL));
                        } else if (bit_size == bsize
				    && !*tcc_state->pack_stack_ptr
                                    && !ad.a.packed && !ad1.a.packed) {
                            /* no need for bit fields */
                            ;
                        } else if (bit_size == 64) {
                            tcc_error("field width 64 not implemented");
                        } else {
                            type1.t = (type1.t & ~VT_STRUCT_MASK)
                                | VT_BITFIELD
                                | ((unsigned)bit_size << (VT_STRUCT_SHIFT + 6));
                        }
                    }
                    if (v != 0 || (type1.t & VT_BTYPE) == VT_STRUCT) {
                        /* Remember we've seen a real field to check
			   for placement of flexible array member. */
			c = 1;
                    }
		    /* If member is a struct or bit-field, enforce
		       placing into the struct (as anonymous).  */
                    if (v == 0 &&
			((type1.t & VT_BTYPE) == VT_STRUCT ||
			 bit_size >= 0)) {
		        v = anon_sym++;
		    }
                    if (v) {
                        ss = sym_push(v | SYM_FIELD, &type1, 0, 0);
                        ss->a = ad1.a;
                        *ps = ss;
                        ps = &ss->next;
                    }
                    if (tok == ';' || tok == TOK_EOF)
                        break;
                    skip(',');
                }
                skip(';');
            }
            skip('}');
	    parse_attribute(&ad);
            if (ad.cleanup_func) {
                tcc_warning("attribute '__cleanup__' ignored on type");
            }
	    check_fields(type, 1);
	    check_fields(type, 0);
            struct_layout(type, &ad);
        }
        if (debug_modes)
            tcc_debug_fix_forw(tcc_state, type);
    }
}

static void sym_to_attr(AttributeDef *ad, Sym *s)
{
    merge_symattr(&ad->a, &s->a);
    merge_funcattr(&ad->f, &s->f);
}

/* Add type qualifiers to a type. If the type is an array then the qualifiers
   are added to the element type, copied because it could be a typedef. */
static void parse_btype_qualify(CType *type, int qualifiers)
{
    while (type->t & VT_ARRAY) {
        type->ref = sym_push(SYM_FIELD, &type->ref->type, 0, type->ref->c);
        type = &type->ref->type;
    }
    if (qualifiers & VT_RESTRICT)
        check_restrict_type(type);
    type->t |= qualifiers;
}

/* return 0 if no type declaration. otherwise, return the basic type
   and skip it. 
 */
static int parse_btype(CType *type, AttributeDef *ad, int ignore_label)
{
    int t, u, bt, st, type_found, typespec_found, g, n, auto_seen;
    Sym *s;
    CType type1 = {0};

    memset(ad, 0, sizeof(AttributeDef));
    if (!tri_binary_int_init) {
        const char *e = getenv("TRV_BINARY_INT");
#ifdef __TRIRV_BINARY__
        /* guest tri-tcc 的内建默认：二进制整数方言（用户可用
           __TRIRV_NO_BINARY_INT__ 逐 TU opt-out）。 */
        tri_binary_int = e ? (*e && *e != '0') : 1;
#else
        tri_binary_int = e && *e && *e != '0';
#endif
        tri_binary_int_init = 1;
    }
    if (tri_binary_int
        && (define_find(tok_alloc_const("__TRIRV_NO_BINARY_INT__"))
            || tcc_state->tri_dialect_no_binint))   /* -D 形式（宏表延迟 parse，S2/B1） */
        tri_binary_int = 0;
    type_found = 0;
    typespec_found = 0;
    auto_seen = 0;
    t = VT_INT;
    bt = st = -1;
    type->ref = NULL;

    while(1) {
        switch(tok) {
        case TOK_EXTENSION:
            /* currently, we really ignore extension */
            next();
            continue;

            /* basic types */
        case TOK_CHAR:
            u = tri_binary_char ? (VT_INT | VT_BINCHAR) : VT_BYTE;
        basic_type:
            next();
        basic_type1:
            if (u == VT_SHORT || u == VT_LONG) {
                if (st != -1 || (bt != -1 && bt != VT_INT))
                    tmbt: tcc_error("too many basic types");
                st = u;
            } else {
                if (bt != -1 || (st != -1 && u != VT_INT))
                    goto tmbt;
                if ((t & VT_DEFSIGN)
                    && (u == VT_VOID || (u & ~VT_BINCHAR) > VT_LLONG))
                    goto tmbt;
                bt = u;
            }
            if (u != VT_INT)
                t = (t & ~(VT_BTYPE|VT_LONG)) | u;
            typespec_found = 1;
            break;
        case TOK_VOID:
            u = VT_VOID;
            goto basic_type;
        case TOK_SHORT:
            u = VT_SHORT;
            goto basic_type;
#ifdef TCC_TARGET_TRIRV
        case TOK_TINT:
            u = VT_INT | VT_TINT; /* long 模式同构：修饰位随 VT_INT 进 bt 槽 */
            goto basic_type;
        case TOK_TINT2:
            u = VT_INT | VT_TINT2; /* __tint2：4-tryte/20-trit 档（C2 方案 A） */
            goto basic_type;
        case TOK_TRYTE:
            /* 原始 5-trit tryte 字节（0..242），用于 guest 运行库的
               byte 级 mem*；不走 binary-char 映射。 */
            u = VT_BYTE | VT_UNSIGNED;
            goto basic_type;
        case TOK_TBOOL:
            /* __tbool：1-tryte Kleene 布尔（C2-c）——复用 VT_TINT 门语义，值域
               0/1/2。VT_DEFSIGN 必带：plain char 在本目标无符号（char_is_unsigned
               盖章 → LBU），__tbool 需有符号 LB 才能与 tint/tint2 同口径精确往返
               （~0 = −1 词经 SB/LB 往返 = −1；无符号章则读回 +242）。 */
            u = VT_BYTE | VT_DEFSIGN | VT_TINT;
            goto basic_type;
#endif
        case TOK_INT:
            u = VT_INT;
            goto basic_type;
        case TOK_ALIGNAS:
        case TOK_ALIGNAS_C23:
            { int n;
              AttributeDef ad1;
              next();
              skip('(');
              memset(&ad1, 0, sizeof(AttributeDef));
              if (parse_btype(&type1, &ad1, 0)) {
                  type_decl(&type1, &ad1, &n, TYPE_ABSTRACT);
                  if (ad1.a.aligned || ad1.a.aligned_bytes)
                    n = sym_align_bytes(&ad1.a);
                  else
                    type_size(&type1, &n);
              } else {
                  n = expr_const();
                  if (n <= 0)
                    tcc_error("alignment must be positive");
#ifndef TCC_TARGET_TRIRV
                  if ((n & (n - 1)) != 0)
                    tcc_error("alignment must be a positive power of two");
#endif
              }
              skip(')');
              ad->a.aligned_bytes = n;
              ad->a.aligned = (n & (n - 1)) == 0 ? exact_log2p1(n) : 0;
              ad->a.alignas_spec = 1;
            }
            continue;
        case TOK_LONG:
            if ((t & VT_BTYPE) == VT_DOUBLE) {
                t = (t & ~(VT_BTYPE|VT_LONG)) | VT_LDOUBLE;
            } else if ((t & (VT_BTYPE|VT_LONG)) == VT_LONG) {
                t = (t & ~(VT_BTYPE|VT_LONG)) | VT_LLONG;
            } else {
                u = VT_LONG;
                goto basic_type;
            }
            next();
            break;
        case TOK_BOOL:
        case TOK_BOOL_C23:
            u = VT_BOOL;
            goto basic_type;
        case TOK_CONSTEXPR:
            /* C23: constexpr implies const and requires an initializer; the
               initializer is turned into a constant symbol in decl() */
            constexpr_seen = 1;
            t |= VT_CONSTANT;
            next();
            break;
        case TOK_BITINT:
        {
            /* C23 _BitInt(N).  N <= 64 only: the value is represented by the
               smallest standard integer type that holds N bits, which gives
               the size C23 requires, and bitint_narrow() truncates results
               back to N bits (see C23-TASKS.md T4.2). */
            int n, uns = (t & VT_UNSIGNED) != 0;
            next(); /* past '_BitInt' */
            skip('(');
            /* Parse the width here rather than through expr_const() so that a
               floating or non-constant argument gets the message gcc gives:
               "is not an integer constant expression" is different from
               "argument '0' is not a positive ...". */
            expr_const1();
            if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM | VT_NONCONST))
                    != VT_CONST
                || is_float(vtop->type.t)
                || (vtop->type.t & VT_BTYPE) == VT_STRUCT) {
                vpop();
                tcc_error("'_BitInt' argument is not an integer constant"
                          " expression");
            }
            n = (int)vtop->c.i;
            vpop();
            skip(')');
            if (n <= 0)
                tcc_error("'_BitInt' argument '%d' is not a positive integer"
                          " constant expression", n);
            if (!uns && n < 2)
                tcc_error("'signed _BitInt' argument must be at least 2");
            if (n > 64)
                tcc_error("bit-precise integer type '_BitInt(%d)' is not"
                          " supported: the maximum width is 64", n);
            u = n <= 8 ? VT_BYTE : n <= 16 ? VT_SHORT
              : n <= 32 ? VT_INT : VT_LLONG;
            if (bt != -1 || st != -1)
                tcc_error("too many basic types");
            bt = u;
            t = (t & ~(VT_BTYPE | VT_LONG | VT_STRUCT_MASK))
                | u | VT_BINT | VT_BINT_W(n);
#ifdef TCC_TARGET_TRIRV
            /* 复用 _BinInt 运行库，保留精确 N（字段按位而非 N/8）。 */
            t = binint_make(n, uns, 1);
#endif
            typespec_found = 1;
            break;
        }
        case TOK_TRITINT:
        {
            /* P5 v2：_TritInt(N)，N∈[1,45]。值域 mod 3^N（有符号时
             * N-trit 半阈值），存储统一 8 tryte；赋值/显式 cast 窄化。
             * 字段打包到 ceil(N/5) 需新窄容器，暂不做。 */
            int n;
            next();
            skip('(');
            expr_const1();
            if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM|VT_NONCONST))
                != VT_CONST)
                tcc_error("_TritInt width is not an integer constant");
            n = (int)vtop->c.i;
            vpop();
            skip(')');
            if (n < 1 || n > 45)
                tcc_error("_TritInt(%d): width must be in [1,45]", n);
            if (bt != -1 || st != -1)
                tcc_error("too many basic types");
            u = VT_INT;
            bt = u;
            t = (t & ~(VT_BTYPE|VT_LONG)) | u
                | VT_TRITN | VT_TRITN_W(n);
            typespec_found = 1;
            break;
        }
        case TOK_BININT:
        {
            /* B1.1：_BinInt(N)，N∈{8,16,32,64}。值按二进制 raw
             * 存在 40-trit 字里；运算降级到 __bin_* 运行时。 */
            int n;
            next();
            skip('(');
            expr_const1();
            if ((vtop->r & (VT_VALMASK|VT_LVAL|VT_SYM|VT_NONCONST))
                != VT_CONST)
                tcc_error("_BinInt width is not an integer constant");
            n = (int)vtop->c.i;
            vpop();
            skip(')');
            if (n != 8 && n != 16 && n != 32 && n != 64)
                tcc_error("_BinInt(%d): width must be 8, 16, 32 or 64", n);
            if (bt != -1 || st != -1)
                tcc_error("too many basic types");
            u = VT_INT;
            bt = u;
            t = (t & ~(VT_BTYPE|VT_LONG)) | u | VT_BININT | VT_BININT_W(n);
            typespec_found = 1;
            break;
        }
        case TOK_BINCHAR:
            next();
            if (bt != -1 || st != -1)
                tcc_error("too many basic types");
            u = VT_INT;
            bt = u;
            t = (t & ~(VT_BTYPE|VT_LONG)) | u | VT_UNSIGNED | VT_BINCHAR;
            typespec_found = 1;
            break;
        case TOK_COMPLEX:
            tcc_error("_Complex is not yet supported");
        case TOK_FLOAT:
            u = VT_FLOAT;
            goto basic_type;
        case TOK_DOUBLE:
            if ((t & (VT_BTYPE|VT_LONG)) == VT_LONG) {
                t = (t & ~(VT_BTYPE|VT_LONG)) | VT_LDOUBLE;
            } else {
                u = VT_DOUBLE;
                goto basic_type;
            }
            next();
            break;
        case TOK_ENUM:
            struct_decl(&type1, VT_ENUM);
        basic_type2:
            u = type1.t;
            type->ref = type1.ref;
            goto basic_type1;
        case TOK_STRUCT:
            struct_decl(&type1, VT_STRUCT);
            goto basic_type2;
        case TOK_UNION:
            struct_decl(&type1, VT_UNION);
            goto basic_type2;

            /* type modifiers */
        case TOK__Atomic:
            next();
            type->t = t;
            parse_btype_qualify(type, VT_ATOMIC);
            t = type->t;
            if (tok == '(') {
                parse_expr_type(&type1);
                /* remove all storage modifiers except typedef */
                type1.t &= ~(VT_STORAGE&~VT_TYPEDEF);
                if (type1.ref)
                    sym_to_attr(ad, type1.ref);
                goto basic_type2;
            }
            break;
        case TOK_CONST1:
        case TOK_CONST2:
        case TOK_CONST3:
            type->t = t;
            parse_btype_qualify(type, VT_CONSTANT);
            t = type->t;
            next();
            break;
        case TOK_VOLATILE1:
        case TOK_VOLATILE2:
        case TOK_VOLATILE3:
            type->t = t;
            parse_btype_qualify(type, VT_VOLATILE);
            t = type->t;
            next();
            break;
        case TOK_SIGNED1:
        case TOK_SIGNED2:
        case TOK_SIGNED3:
            if ((t & (VT_DEFSIGN|VT_UNSIGNED)) == (VT_DEFSIGN|VT_UNSIGNED))
                tcc_error("signed and unsigned modifier");
            t |= VT_DEFSIGN;
            next();
            typespec_found = 1;
            break;
        case TOK_RESTRICT1:
        case TOK_RESTRICT2:
        case TOK_RESTRICT3:
            t |= VT_RESTRICT;
            next();
            break;
        case TOK_AUTO:
            /* C23 turns 'auto' into a type specifier that takes the type
               from the initializer.  Inferring it is not implemented, so
               reject the form rather than quietly declaring an int. */
            auto_seen = 1;
            next();
            break;
        case TOK_REGISTER:
            next();
            break;
        case TOK_UNSIGNED:
            if ((t & (VT_DEFSIGN|VT_UNSIGNED)) == VT_DEFSIGN)
                tcc_error("signed and unsigned modifier");
            t |= VT_DEFSIGN | VT_UNSIGNED;
            next();
            typespec_found = 1;
            break;

            /* storage */
        case TOK_EXTERN:
            g = VT_EXTERN;
            goto storage;
        case TOK_STATIC:
            g = VT_STATIC;
            goto storage;
        case TOK_TYPEDEF:
            g = VT_TYPEDEF;
            goto storage;
       storage:
            if (t & (VT_EXTERN|VT_STATIC|VT_TYPEDEF) & ~g)
                tcc_error("multiple storage classes");
            t |= g;
            next();
            break;
        case TOK_INLINE1:
        case TOK_INLINE2:
        case TOK_INLINE3:
            t |= VT_INLINE;
            next();
            break;
        case TOK_NORETURN3:
            next();
            ad->f.func_noreturn = 1;
            break;
            /* GNUC attribute */
        case TOK_ATTRIBUTE1:
        case TOK_ATTRIBUTE2:
            parse_attribute(ad);
            if (ad->attr_mode) {
                u = ad->attr_mode -1;
                t = (t & ~(VT_BTYPE|VT_LONG)) | u;
            }
            continue;
            /* GNUC typeof */
        case TOK_TYPEOF1:
        case TOK_TYPEOF2:
        case TOK_TYPEOF3:
        case TOK_TYPEOF_UNQUAL:
        case TOK_TYPEOF_UNQUAL2:
            n = (tok == TOK_TYPEOF_UNQUAL || tok == TOK_TYPEOF_UNQUAL2);
            next();
            parse_expr_type(&type1);
            /* remove all storage modifiers except typedef */
            type1.t &= ~(VT_STORAGE&~VT_TYPEDEF);
            /* C23 typeof_unqual drops the top level qualifiers */
            if (n)
                type1.t &= ~VT_QUAL;
            if (type1.ref) {
                sym_to_attr(ad, type1.ref);
                if (type1.t & VT_ARRAY)
                    type1.t |= VT_BT_ARRAY;
            }
            goto basic_type2;
        case TOK_THREAD_LOCAL:
        case TOK_THREAD_LOCAL_C23:
        case TOK___thread:
            if (t & VT_TLS)
                tcc_error("multiple thread-local storage specifiers");
            t |= VT_TLS;
            next();
            break;
        default:
            if (typespec_found)
                goto the_end;
            s = sym_find(tok);
            if (!s || !(s->type.t & VT_TYPEDEF))
                goto the_end;

            n = tok, next();
            if (tok == ':' && ignore_label) {
                /* ignore if it's a label */
                unget_tok(n);
                goto the_end;
            }

            t &= ~(VT_BTYPE|VT_LONG);
            u = t & ~VT_QUAL, t ^= u;
            type->t = (s->type.t & ~VT_TYPEDEF) | u;
            type->ref = s->type.ref;
            if (t)
                parse_btype_qualify(type, t);
            t = type->t;
            if (t & VT_ARRAY)
                t |= VT_BT_ARRAY;
            /* get attributes from typedef */
            sym_to_attr(ad, s);
            typespec_found = 1;
            st = bt = -2;
            break;
        }
        type_found = 1;
    }
the_end:
    if (auto_seen && !typespec_found && tcc_state->std >= TCC_STD_C23) {
        /* C23 'auto' takes its type from the initializer.  Report a type as
           found so decl() follows the normal declaration path, and let it
           replace this placeholder once the initializer is read. */
        auto_decl = 1;
        type_found = 1;
        t = VT_INT;
    }
    if (tcc_state->char_is_unsigned) {
        /* plain char is unsigned on ARM, but a _BitInt(N) with N <= 8 only
           borrows VT_BYTE as its container: its signedness is its own, and
           letting this rule touch it made `_BitInt(4) = 9` stay 9 instead of
           becoming -7 on the ARM targets. */
        if ((t & (VT_DEFSIGN|VT_BTYPE)) == VT_BYTE && !(t & VT_BINT))
            t |= VT_UNSIGNED;
    }
#ifdef TCC_TARGET_TRIRV
    /* 方言 ABI §4（trirv-unified-memory-abi.md）：char 占 1，其余占 9。
       tri-tcc 原先沿用上游 short=2 tryte（10 trit），与 trirv_cc 的
       short≡int（40 trit 单宽）分歧，是第二列最后一个数据模型缺口。
       源码级 short/short int 一律提升为 int；冲突检查（long short 等）
       在循环内已完成。_BitInt 容器不走此路径。 */
    if ((t & VT_BTYPE) == VT_SHORT && !(t & VT_BINT))
        t = (t & ~VT_BTYPE) | VT_INT;
#endif
    /* VT_LONG is used just as a modifier for VT_INT / VT_LLONG */
    bt = t & (VT_BTYPE|VT_LONG);
    if (bt == VT_LONG)
        t |= LONG_SIZE == 8 ? VT_LLONG : VT_INT;
#ifdef TCC_USING_DOUBLE_FOR_LDOUBLE
    if (bt == VT_LDOUBLE)
        t = (t & ~(VT_BTYPE|VT_LONG)) | (VT_DOUBLE|VT_LONG);
#endif
#ifdef TCC_TARGET_TRIRV
    if (tri_binary_char && (t & VT_BINCHAR) && !(t & VT_DEFSIGN))
        t |= VT_UNSIGNED;              /* plain char 默认无符号（同 char_type） */
    if (tri_binary_int && !(t & (VT_BININT|VT_TRITN|VT_BINCHAR))
        && !IS_ENUM(t)) {
        int bt2 = t & VT_BTYPE;
        if (bt2 == VT_LLONG)
            t = (t & ~(VT_BTYPE|VT_LONG))
                | VT_INT | VT_BININT | VT_BININT_W(64);
        else if (bt2 == VT_INT)
            t = (t & ~VT_LONG) | VT_BININT | VT_BININT_W(32);
        else if (bt2 == VT_SHORT)
            ; /* short 保持原生 2-tryte：TCC 内部 r/r2 等短字段；
                 标量 16-bit 二进制语义用 _BinInt(16) 显式类型。 */
    }
#endif
    type->t = t;
    check_restrict_type(type);
    return type_found;
}

/* convert a function parameter type (array to pointer and function to
   function pointer) */
static inline void convert_parameter_type(CType *pt)
{
    /* array must be transformed to pointer according to ANSI C */
    pt->t &= ~(VT_ARRAY | VT_VLA);
    if ((pt->t & VT_BTYPE) == VT_FUNC) {
        mk_pointer(pt);
    }
}

/* apply the conversions required for an expression value */
static inline void convert_expression_type(CType *pt)
{
    pt->t &= ~VT_QUAL;
    convert_parameter_type(pt);
}

ST_FUNC CString* parse_asm_str(void)
{
    skip('(');
    return parse_mult_str("string constant");
}

/* Parse an asm label and return the token */
static int asm_label_instr(void)
{
    int v;
    char *astr;

    next();
    astr = parse_asm_str()->data;
    skip(')');
#ifdef ASM_DEBUG
    printf("asm_alias: \"%s\"\n", astr);
#endif
    v = tok_alloc_const(astr);
    return v;
}

static int post_type(CType *type, AttributeDef *ad, int storage, int td)
{
    int n, l, t1, arg_size, align;
    Sym **plast, *s, *first, **ps, *sr;
    AttributeDef ad1;
    CType pt = {0};
    TokenString *vla_array_tok = NULL;
    int *vla_array_str = NULL;

    if (tok == '(') {
        /* function type, or recursive declarator (return if so) */
        next();
	if (TYPE_DIRECT == (td & (TYPE_DIRECT|TYPE_ABSTRACT)))
	  return 0;

        /* we push a anonymous symbol which will contain the function prototype */
        /* it also serves as a boundary for the function parameter scope */
        ps = local_stack ? &local_stack : &global_stack;
        ++local_scope;
        sr = sym_push2(ps, SYM_FIELD, 0, 0);

	if (tok == ')')
	  l = 0;
	else if (parse_btype(&pt, &ad1, 0))
	  l = FUNC_NEW;
	else if (td & (TYPE_DIRECT|TYPE_ABSTRACT)) {
            sym_pop(ps, sr->prev, 0);
            --local_scope;
	    merge_attr (ad, &ad1);
	    return 0;
	} else
	  l = FUNC_OLD;

        first = NULL;
        plast = &first;
        arg_size = 0;
        if (l) {
            for(;;) {
                /* read param name and compute offset */
                if (l != FUNC_OLD) {
                    if ((pt.t & VT_BTYPE) == VT_VOID && tok == ')')
                        break;
                    type_decl(&pt, &ad1, &n, TYPE_DIRECT | TYPE_ABSTRACT | TYPE_PARAM);
                    if ((pt.t & VT_BTYPE) == VT_VOID)
                        tcc_error("parameter declared as void");
                    if (n == 0 || (td & TYPE_PARAM))
                        n |= SYM_FIELD;
                } else {
                    n = tok;
                    pt.t = VT_INT | VT_EXTERN; /* default type */
                    pt.ref = NULL;
                    next();
                }
                if (n < TOK_UIDENT)
                    expect("identifier");
                convert_parameter_type(&pt);
                arg_size += (type_size(&pt, &align) + PTR_SIZE - 1) / PTR_SIZE;
                /* these symbols may be evaluated for VLArrays (see below, under
                   nocode_wanted) Example: int func(int a, int b[++a]); */
                s = sym_push(n, &pt, VT_LOCAL|VT_LVAL, 0);
                *plast = s;
                plast = &s->next;
                if (tok == ')')
                    break;
                skip(',');
                if (l == FUNC_NEW && tok == TOK_DOTS) {
                    l = FUNC_ELLIPSIS;
                    next();
                    break;
                }
		if (l == FUNC_NEW && !parse_btype(&pt, &ad1, 0))
		    tcc_error("invalid type");
            }
        } else
            /* if no parameters, then old type prototype */
            l = FUNC_OLD;
        skip(')');
        /* A function return value has the unqualified version of its
           declared type. */
        type->t &= ~VT_QUAL;
        /* some ancient pre-K&R C allows a function to return an array
           and the array brackets to be put after the arguments, such 
           that "int c()[]" means something like "int[] c()" */
        if (tok == '[') {
            next();
            skip(']'); /* only handle simple "[]" */
            mk_pointer(type);
        }
        ad->f.func_args = arg_size;
        ad->f.func_type = l;
        sr->type = *type, s = sr;
        s->a = ad->a;
        s->f = ad->f;
        s->next = first;
        type->t = VT_FUNC;
        type->ref = s;
        /* 函数类型 t 已丢弃 tint/宽度位；返回类型在 sr->type */
        /* unlink parameter symbols from the token table, keep on stack */
        sym_pop(ps, sr, 1);
        --local_scope;

    } else if (tok == '[') {
	int saved_nocode_wanted = nocode_wanted;
        int array_qualifiers = 0;
        /* array definition */
        next();
        n = -1;
        t1 = 0;
        if (td & TYPE_PARAM) while (1) {
	    /* XXX The optional type-quals and static should only be accepted
	       in parameter decls.  The '*' as well, and then even only
	       in prototypes (not function defs).  */
	    switch (tok) {
	    case TOK_CONST1: case TOK_CONST2: case TOK_CONST3:
		array_qualifiers |= VT_CONSTANT;
		next();
		continue;
	    case TOK_VOLATILE1: case TOK_VOLATILE2: case TOK_VOLATILE3:
		array_qualifiers |= VT_VOLATILE;
		next();
		continue;
	    case TOK_RESTRICT1: case TOK_RESTRICT2: case TOK_RESTRICT3:
		array_qualifiers |= VT_RESTRICT;
		next();
		continue;
	    case TOK_STATIC:
	    case '*':
		next();
		continue;
	    default:
		break;
	    }
            if (tok != ']') {
		/* Code generation is not done now but has to be done
		   at start of function. Save code here for later use. */
	        nocode_wanted = 1;
		skip_or_save_block(&vla_array_tok);
		unget_tok(0);
		vla_array_str = vla_array_tok->str;
		begin_macro(vla_array_tok, 2);
		next();
	        gexpr();
		end_macro();
		next();
		goto check;
            }
            break;

	} else if (tok != ']') {
            if (!local_stack || (storage & VT_STATIC))
                vpushi(expr_const());
            else {
		/* VLAs (which can only happen with local_stack && !VT_STATIC)
		   length must always be evaluated, even under nocode_wanted,
		   so that its size slot is initialized (e.g. under sizeof
		   or typeof).  */
		nocode_wanted = 0;
		gexpr();
	    }
check:
            if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST) {
#ifdef TCC_TARGET_TRIRV
                int64_t asz;
                if (vtop->r & VT_BIGLIT)
                    tcc_error("TriRV: array size exceeds 40-trit limit");
                asz = (int64_t)vtop->c.i;
                if (asz <= 0 || asz > TRI_MAX_ARRAY_BYTES)
                    tcc_error("TriRV: array size outside [1, %d]",
                              TRI_MAX_ARRAY_BYTES);
                n = (int)asz;
#else
                n = vtop->c.i;
                if (n < 0)
                    tcc_error("invalid array size");
#endif
            } else {
                if (!is_integer_btype(vtop->type.t & VT_BTYPE))
                    tcc_error("size of variable length array should be an integer");
                n = 0;
                t1 = VT_VLA;
            }
        }
        skip(']');
        /* parse next post type */
        post_type(type, ad, storage, (td & ~(TYPE_DIRECT|TYPE_ABSTRACT)) | TYPE_NEST);

        if ((type->t & VT_BTYPE) == VT_FUNC)
            tcc_error("declaration of an array of functions");
        if ((type->t & VT_BTYPE) == VT_VOID
            || type_size(type, &align) < 0)
            tcc_error("declaration of an array of incomplete type elements");

        t1 |= type->t & VT_VLA;

        if (t1 & VT_VLA) {
            if (n < 0) {
		if  (td & TYPE_NEST)
                    tcc_error("need explicit inner array size in VLAs");
	    }
	    else {
                loc -= type_size(&int_type, &align);
                loc &= -align;
                n = loc;

                vpush_type_size(type, &align);
                gen_op('*');
                vset(&int_type, VT_LOCAL|VT_LVAL, n);
                vswap();
                vstore();
	    }
        }
        if (n != -1)
            vpop();
	nocode_wanted = saved_nocode_wanted;
                
        /* we push an anonymous symbol which will contain the array
           element type */
        s = sym_push(SYM_FIELD, type, 0, n);
        type->t = (t1 ? VT_VLA : VT_ARRAY) | VT_PTR;
        type->ref = s;
        /* 数组类型 t 已丢弃 tint/宽度位；元素类型在 s->type */
        type->t |= array_qualifiers;

        if (vla_array_str) {
            /* for function args, the top dimension is converted to pointer */
	    if ((t1 & VT_VLA) && (td & (TYPE_NEST | TYPE_PARAM)))
	        s->vla_array_str = vla_array_str;
	    else
	        tok_str_free_str(vla_array_str);
	}
    }
    return 1;
}

/* Parse a type declarator (except basic type), and return the type
   in 'type'. 'td' is a bitmask indicating which kind of type decl is
   expected. 'type' should contain the basic type. 'ad' is the
   attribute definition of the basic type. It can be modified by
   type_decl().  If this (possibly abstract) declarator is a pointer chain
   it returns the innermost pointed to type (equals *type, but is a different
   pointer), otherwise returns type itself, that's used for recursive calls.  */
static CType *type_decl(CType *type, AttributeDef *ad, int *v, int td)
{
    CType *post, *ret;
    int qualifiers, storage;

    /* recursive type, remove storage bits first, apply them later again */
    storage = type->t & VT_STORAGE;
    type->t &= ~VT_STORAGE;
    post = ret = type;

    while (tok == '*') {
        qualifiers = 0;
    redo:
        next();
        switch(tok) {
        case TOK__Atomic:
            qualifiers |= VT_ATOMIC;
            goto redo;
        case TOK_CONST1:
        case TOK_CONST2:
        case TOK_CONST3:
            qualifiers |= VT_CONSTANT;
            goto redo;
        case TOK_VOLATILE1:
        case TOK_VOLATILE2:
        case TOK_VOLATILE3:
            qualifiers |= VT_VOLATILE;
            goto redo;
        case TOK_RESTRICT1:
        case TOK_RESTRICT2:
        case TOK_RESTRICT3:
            qualifiers |= VT_RESTRICT;
            goto redo;
	/* XXX: clarify attribute handling */
	case TOK_ATTRIBUTE1:
	case TOK_ATTRIBUTE2:
	    parse_attribute(ad);
	    break;
        }
        mk_pointer(type);
        type->t |= qualifiers;
	if (ret == type)
	    /* innermost pointed to type is the one for the first derivation */
	    ret = pointed_type(type);
    }

    if (tok == '(') {
	/* This is possibly a parameter type list for abstract declarators
	   ('int ()'), use post_type for testing this.  */
	if (!post_type(type, ad, 0, td)) {
	    /* It's not, so it's a nested declarator, and the post operations
	       apply to the innermost pointed to type (if any).  */
	    /* XXX: this is not correct to modify 'ad' at this point, but
	       the syntax is not clear */
	    parse_attribute(ad);
	    post = type_decl(type, ad, v, td);
	    skip(')');
	} else
	  goto abstract;
    } else if (tok >= TOK_IDENT && (td & TYPE_DIRECT)) {
	/* type identifier */
	*v = tok;
	next();
    } else {
  abstract:
	if (!(td & TYPE_ABSTRACT))
	  expect("identifier");
	*v = 0;
    }
    post_type(post, ad, post != ret ? 0 : storage,
              td & ~(TYPE_DIRECT|TYPE_ABSTRACT));
    check_restrict_type(type);
    parse_attribute(ad);
    type->t |= storage;
    return ret;
}

/* indirection with full error checking and bound check */
ST_FUNC void indir(void)
{
    if ((vtop->type.t & VT_BTYPE) != VT_PTR) {
        if ((vtop->type.t & VT_BTYPE) == VT_FUNC)
            return;
        expect("pointer");
    }
    if (vtop->r & VT_LVAL)
        gv(RC_INT);
    vtop->type = *pointed_type(&vtop->type);
    /* Arrays and functions are never lvalues */
    if (!(vtop->type.t & (VT_ARRAY | VT_VLA))
        && (vtop->type.t & VT_BTYPE) != VT_FUNC) {
        vtop->r |= VT_LVAL;
        /* if bound checking, the referenced pointer must be checked */
#ifdef CONFIG_TCC_BCHECK
        if (tcc_state->do_bounds_check)
            vtop->r |= VT_MUSTBOUND;
#endif
    }
}

/* pass a parameter to a function and do type checking and casting */
static void gfunc_param_typed(Sym *func, Sym *arg)
{
    int func_type;
    CType type = {0};

    func_type = func->f.func_type;
    if (func_type == FUNC_OLD ||
        (func_type == FUNC_ELLIPSIS && arg == NULL)) {
        /* default casting : only need to convert float to double */
        if ((vtop->type.t & VT_BTYPE) == VT_FLOAT) {
            gen_cast_s(VT_DOUBLE);
        } else if (vtop->type.t & VT_BITFIELD) {
            type.t = vtop->type.t & (VT_BTYPE | VT_UNSIGNED);
	    type.ref = vtop->type.ref;
            gen_cast(&type);
        } else if (vtop->r & VT_MUSTCAST) {
            force_charshort_cast();
        }
    } else if (arg == NULL) {
        tcc_error("too many arguments to function");
    } else {
        type = arg->type;
        type.t &= ~VT_CONSTANT; /* need to do that to avoid false warning */
        gen_assign_cast(&type);
    }
}

/* parse an expression and return its type without any side effect. */
static void expr_type(CType *type, void (*expr_fn)(void))
{
    nocode_wanted++;
    expr_fn();
    *type = vtop->type;
    vpop();
    nocode_wanted--;
}

/* parse an expression of the form '(type)' or '(expr)' and return its
   type */
static void parse_expr_type(CType *type)
{
    int n;
    AttributeDef ad;

    skip('(');
    if (parse_btype(type, &ad, 0)) {
        type_decl(type, &ad, &n, TYPE_ABSTRACT);
    } else {
        expr_type(type, gexpr);
    }
    skip(')');
}

static void parse_type(CType *type)
{
    AttributeDef ad;
    int n;

    if (!parse_btype(type, &ad, 0)) {
        expect("type");
    }
    type_decl(type, &ad, &n, TYPE_ABSTRACT);
}

static void parse_builtin_params(int nc, const char *args)
{
    char c, sep = '(';
    CType type = {0};
    if (nc)
        nocode_wanted++;
    next();
    if (*args == 0)
	skip(sep);
    while ((c = *args++)) {
	skip(sep);
	sep = ',';
        if (c == 't') {
            parse_type(&type);
	    vpush(&type);
	    continue;
        }
        expr_eq();
        type.ref = NULL;
        type.t = 0;
	switch (c) {
	    case 'e':
		continue;
	    case 'V':
                type.t = VT_CONSTANT;
	    case 'v':
                type.t |= VT_VOID;
                mk_pointer (&type);
                break;
	    case 'S':
                type.t = VT_CONSTANT;
	    case 's':
                type.t |= char_type.t;
                mk_pointer (&type);
                break;
	    case 'i':
                type.t = VT_INT;
                break;
	    case 'l':
                type.t = VT_SIZE_T;
                break;
	    default:
                break;
	}
        gen_assign_cast(&type);
    }
    skip(')');
    if (nc)
        nocode_wanted--;
}

static void parse_atomic(int atok)
{
    int size, align, arg, t, save = 0;
    CType *atom, *atom_ptr, ct = {0};
    SValue store;
    char buf[40];
    static const char *const templates[] = {
        /*
         * Each entry consists of callback and function template.
         * The template represents argument types and return type.
         *
         * ? void (return-only)
         * b bool
         * a atomic
         * A read-only atomic
         * p pointer to memory
         * v value
         * l load pointer
         * s save pointer
         * m memory model
         */

        /* keep in order of appearance in tcctok.h: */
        /* __atomic_store */            "alm.?",
        /* __atomic_load */             "Asm.v",
        /* __atomic_exchange */         "alsm.v",
        /* __atomic_compare_exchange */ "aplbmm.b",
        /* __atomic_fetch_add */        "avm.v",
        /* __atomic_fetch_sub */        "avm.v",
        /* __atomic_fetch_or */         "avm.v",
        /* __atomic_fetch_xor */        "avm.v",
        /* __atomic_fetch_and */        "avm.v",
        /* __atomic_fetch_nand */       "avm.v",
        /* __atomic_and_fetch */        "avm.v",
        /* __atomic_sub_fetch */        "avm.v",
        /* __atomic_or_fetch */         "avm.v",
        /* __atomic_xor_fetch */        "avm.v",
        /* __atomic_and_fetch */        "avm.v",
        /* __atomic_nand_fetch */       "avm.v"
    };
    const char *template = templates[(atok - TOK___atomic_store)];

    atom = atom_ptr = NULL;
    size = 0; /* pacify compiler */
    next();
    skip('(');
    for (arg = 0;;) {
        expr_eq();
        switch (template[arg]) {
        case 'a':
        case 'A':
            atom_ptr = &vtop->type;
            if ((atom_ptr->t & VT_BTYPE) != VT_PTR)
                expect("pointer");
            atom = pointed_type(atom_ptr);
            size = type_size(atom, &align);
            if (size > 8
                || (size & (size - 1))
                || (atok > TOK___atomic_compare_exchange
                    && (0 == btype_size(atom->t & VT_BTYPE)
                        || (atom->t & VT_BTYPE) == VT_PTR)))
                expect("integral or integer-sized pointer target type");
            /* GCC does not care either: */
            /* if (!(atom->t & VT_ATOMIC))
                tcc_warning("pointer target declaration is missing '_Atomic'"); */
            break;

        case 'p':
            if ((vtop->type.t & VT_BTYPE) != VT_PTR
             || type_size(pointed_type(&vtop->type), &align) != size)
                tcc_error("pointer target type mismatch in argument %d", arg + 1);
            gen_assign_cast(atom_ptr);
            break;
        case 'v':
            gen_assign_cast(atom);
            break;
        case 'l':
            indir();
            gen_assign_cast(atom);
            break;
        case 's':
            save = 1;
            indir();
            store = *vtop;
            vpop();
            break;
        case 'm':
            gen_assign_cast(&int_type);
            break;
        case 'b':
            ct.t = VT_BOOL;
            gen_assign_cast(&ct);
            break;
        }
        if ('.' == template[++arg])
            break;
        skip(',');
    }
    skip(')');

    ct.t = VT_VOID;
    switch (template[arg + 1]) {
    case 'b':
        ct.t = VT_BOOL;
        break;
    case 'v':
        ct = *atom;
        break;
    }

    sprintf(buf, "%s_%d", get_tok_str(atok, 0), size);
    vpush_helper_func(tok_alloc_const(buf));
    vrott(arg - save + 1);
    gfunc_call(arg - save);

    vpush(&ct);
    PUT_R_RET(vtop, ct.t);
    t = ct.t & VT_BTYPE;
    if (t == VT_BYTE || t == VT_SHORT || t == VT_BOOL) {
#ifdef PROMOTE_RET
        vtop->r |= BFVAL(VT_MUSTCAST, 1);
#else
        vtop->type.t = VT_INT;
#endif
    }
    gen_cast(&ct);
    if (save) {
        vpush(&ct);
        *vtop = store;
        vswap();
        vstore();
    }
}

/* Width in bits and signedness of an integer type, for the overflow
   builtins.  Anything that is not a plain integer is rejected, which is
   also what gcc does with a _Bool or a floating destination. */
static int ovf_type_width(CType *type, int *sgn, const char *name)
{
    int u = (type->t & VT_UNSIGNED) != 0;
    *sgn = !u;
    switch (type->t & VT_BTYPE) {
    case VT_BYTE:  return 8;
    case VT_SHORT: return 16;
    case VT_INT:   return 32;
    case VT_LLONG: return 64;
    }
    tcc_error("'%s' requires an integer type", name);
    return 0;
}

/* Constant folding for the bit builtins (popcount and friends).  They are
   ordinary functions in libtcc1, so a constant argument would otherwise stay
   a call and could not appear in a constant expression.  The undefined cases
   (clz/ctz/clrsb of zero) are not folded, so they keep taking the runtime
   path and behave exactly as before. */
enum {
    BITB_POPCOUNT, BITB_CLZ, BITB_CTZ, BITB_FFS, BITB_PARITY, BITB_CLRSB
};

static int bitb_popcnt(unsigned long long v)
{
    int n = 0;
    while (v) {
        n += (int)(v & 1);
        v >>= 1;
    }
    return n;
}

/* returns -1 when the answer is undefined, so that the caller keeps the call */
static int bitb_fold(int kind, unsigned long long v, int bits)
{
    unsigned long long mask = bits == 64 ? ~0ULL : ((1ULL << bits) - 1);
    int i;

    v &= mask;
    switch (kind) {
    case BITB_POPCOUNT:
        return bitb_popcnt(v);
    case BITB_PARITY:
        return bitb_popcnt(v) & 1;
    case BITB_FFS:
        if (!v)
            return 0;           /* ffs(0) is defined as 0 */
        for (i = 0; !(v & 1); i++)
            v >>= 1;
        return i + 1;
    case BITB_CTZ:
        if (!v)
            return -1;
        for (i = 0; !(v & 1); i++)
            v >>= 1;
        return i;
    case BITB_CLZ:
        if (!v)
            return -1;
        for (i = 0; !(v & (1ULL << (bits - 1))); i++)
            v <<= 1;
        return i;
    case BITB_CLRSB:
    {
        /* number of bits after the top bit that match it */
        int sign = (v >> (bits - 1)) & 1;
        if (sign)
            v = ~v & mask;
        for (i = 0; i < bits - 1 && !(v & (1ULL << (bits - 2 - i))); i++)
            ;
        return i;
    }
    }
    return -1;
}

ST_FUNC void unary(void)
{
    int n, t, align, size, r;
    CType type = {0};
    Sym *s;
    AttributeDef ad;

    /* generate line number info */
    if (debug_modes)
        tcc_debug_line(tcc_state), tcc_tcov_check_line (tcc_state, 1);

    type.ref = NULL;
    /* XXX: GCC 2.95.3 does not generate a table although it should be
       better here */
 tok_next:
    switch(tok) {
    case TOK_EXTENSION:
        next();
        goto tok_next;
    case TOK_LCHAR:
#ifdef TCC_TARGET_PE
        t = VT_SHORT|VT_UNSIGNED;
        goto push_tokc;
#endif
    case TOK_CCHAR8:
        /* C23: a UTF-8 character constant has type unsigned char */
        t = VT_BYTE | VT_UNSIGNED;
        goto push_tokc;
    case TOK_CINT:
    case TOK_CCHAR:
	t = VT_INT;
 push_tokc:
#ifdef TCC_TARGET_TRIRV
	type.t = t;
	if (tri_binary_int && !pp_expr
	    && !(t & (VT_BININT|VT_TRITN|VT_BINCHAR))) {
	    if ((t & VT_BTYPE) == VT_LLONG)
		type.t = (t & ~(VT_BTYPE|VT_LONG))
		    | VT_INT | VT_BININT | VT_BININT_W(64);
	    else if ((t & VT_BTYPE) == VT_INT)
		type.t = (t & ~VT_LONG) | VT_BININT | VT_BININT_W(32);
	}
#else
	type.t = t;
#endif
	vsetc(&type, VT_CONST, &tokc);
        next();
        break;
    case TOK_TRUE:
    case TOK_FALSE:
        /* C23: true/false are keywords of type bool */
        type.t = VT_BOOL;
        vpushi(tok == TOK_TRUE);
        vtop->type = type;
        next();
        break;
    case TOK_NULLPTR:
        /* C23: nullptr has type nullptr_t, which gcc models as void *.
           A real pointer value is used rather than the integer constant 0 so
           that sizeof(nullptr) is the pointer size and pointer comparisons
           pick the pointer path; mk_pointer() gives the pointed-to type its
           Sym, which is what made an earlier attempt at a bare VT_PTR crash. */
        vpushi(0);
        {
            CType np = {0};
            np.ref = NULL;
            np.t = 0;
            mk_pointer(&np);
            gen_cast(&np);
        }
        next();
        break;
    case TOK___HAS_C_ATTRIBUTE:
        /* C23 defines __has_c_attribute for #if only, but gcc answers it in
           ordinary expressions too, and headers rely on that. */
        next();
        skip('(');
        t = tok;
        next();
        if (tok == ':') {
            /* scoped name: answer 1 for a vendor attribute this compiler
               implements, 0 otherwise.  gcc reserves the year-month value
               for the standard attributes. */
            const char *name;
            next();             /* the second ':' */
            skip(':');          /* now tok is the attribute name */
            name = get_tok_str(tok, NULL);
            next();
            vpushi(tcc_gnu_attribute_known(name) ? 1 : 0);
        } else {
            vpushi(tcc_c_attribute_value(t));
        }
        skip(')');
        break;
    case TOK_builtin_popcount:
    case TOK_builtin_popcountl:
    case TOK_builtin_popcountll:
    case TOK_builtin_clz:
    case TOK_builtin_clzl:
    case TOK_builtin_clzll:
    case TOK_builtin_ctz:
    case TOK_builtin_ctzl:
    case TOK_builtin_ctzll:
    case TOK_builtin_ffs:
    case TOK_builtin_ffsl:
    case TOK_builtin_ffsll:
    case TOK_builtin_parity:
    case TOK_builtin_parityl:
    case TOK_builtin_parityll:
    case TOK_builtin_clrsb:
    case TOK_builtin_clrsbl:
    case TOK_builtin_clrsbll:
    {
        /* These are ordinary functions in libtcc1 (see lib/builtin.c).  The
           argument is evaluated once either way: a constant is folded here
           so that it works in a constant expression, and anything else turns
           into a call with the value already on the stack. */
        int t0 = tok, kind, bits, helper = tok, folded = -1;
        CType at = {0};

        if (t0 >= TOK_builtin_popcount && t0 <= TOK_builtin_popcountll)
            kind = BITB_POPCOUNT;
        else if (t0 >= TOK_builtin_clz && t0 <= TOK_builtin_clzll)
            kind = BITB_CLZ;
        else if (t0 >= TOK_builtin_ctz && t0 <= TOK_builtin_ctzll)
            kind = BITB_CTZ;
        else if (t0 >= TOK_builtin_ffs && t0 <= TOK_builtin_ffsll)
            kind = BITB_FFS;
        else if (t0 >= TOK_builtin_parity && t0 <= TOK_builtin_parityll)
            kind = BITB_PARITY;
        else
            kind = BITB_CLRSB;
        /* the 'l' variant follows the target's long, the others are fixed */
        if (t0 == TOK_builtin_popcountl || t0 == TOK_builtin_clzl
            || t0 == TOK_builtin_ctzl || t0 == TOK_builtin_ffsl
            || t0 == TOK_builtin_parityl || t0 == TOK_builtin_clrsbl)
            bits = LONG_SIZE * 8;
        else if (t0 == TOK_builtin_popcountll || t0 == TOK_builtin_clzll
              || t0 == TOK_builtin_ctzll || t0 == TOK_builtin_ffsll
              || t0 == TOK_builtin_parityll || t0 == TOK_builtin_clrsbll)
            bits = 64;
        else
            bits = 32;

        next();
        skip('(');
        expr_eq();
        /* the parameter type is unsigned, and a narrow argument has to be
           converted before folding: popcount((unsigned char)0xff) is 8 */
        at.ref = NULL;
        at.t = (bits == 64 ? VT_LLONG : VT_INT) | VT_UNSIGNED;
        gen_cast(&at);
        if ((vtop->r & (VT_VALMASK | VT_LVAL)) == VT_CONST) {
            unsigned long long v = vtop->c.i;
            folded = bitb_fold(kind, v, bits);
        }
        if (folded >= 0) {
            vpop();
            vpushi(folded);
        } else {
            CType rt = {0};
            vpush_helper_func(helper);
            vrott(2);
            gfunc_call(1);
            rt.ref = NULL;
            rt.t = VT_INT;
            vpush(&rt);
            PUT_R_RET(vtop, rt.t);
        }
        skip(')');
        break;
    }
#ifdef TCC_TARGET_TRIRV
    case TOK_CBIG:
        /* 40-trit 字面量侧表索引；低 2 位带 u 后缀。raw 值由后端物化。 */
        /* 方言 int/long/long long 同为 8 tryte；用 VT_INT 让 usual
           arithmetic conversions 与同宽模型一致（否则 VT_LLONG 的
           伪 rank 会把 unsigned int 比较/除法拖成有符号）。 */
        t = VT_INT | ((tokc.i & 1) ? VT_UNSIGNED : 0);
        type.t = t;
        vsetc(&type, VT_CONST | VT_BIGLIT, &tokc);
        vtop->c.i = (int64_t)(tokc.i >> 2);
        next();
        break;
#endif
    case TOK_CUINT:
        t = VT_INT | VT_UNSIGNED;
        goto push_tokc;
    case TOK_CLLONG:
        t = VT_LLONG;
	goto push_tokc;
    case TOK_CULLONG:
        t = VT_LLONG | VT_UNSIGNED;
	goto push_tokc;
    case TOK_CFLOAT:
        t = VT_FLOAT;
	goto push_tokc;
    case TOK_CDOUBLE:
        t = VT_DOUBLE;
	goto push_tokc;
    case TOK_CLDOUBLE:
#ifdef TCC_USING_DOUBLE_FOR_LDOUBLE
        t = VT_DOUBLE | VT_LONG;
        tokc.d = tokc.ld;
#else
        t = VT_LDOUBLE;
#endif
	goto push_tokc;
    case TOK_CLONG:
        t = (LONG_SIZE == 8 ? VT_LLONG : VT_INT) | VT_LONG;
	goto push_tokc;
    case TOK_CULONG:
        t = (LONG_SIZE == 8 ? VT_LLONG : VT_INT) | VT_LONG | VT_UNSIGNED;
	goto push_tokc;
    case TOK___FUNCTION__:
        if (!gnu_ext)
            goto tok_identifier;
        /* fall thru */
    case TOK___FUNC__:
        tok = TOK_STR;
        cstr_reset(&tokcstr);
        cstr_cat(&tokcstr, funcname, 0);
        tokc.str.size = tokcstr.size;
        tokc.str.data = tokcstr.data;
        goto case_TOK_STR;
    case TOK_LSTR:
#ifdef TCC_TARGET_PE
        t = VT_SHORT | VT_UNSIGNED;
#else
        t = VT_INT;
#endif
        goto str_init;
    case TOK_STR:
    case_TOK_STR:
        /* string parsing */
        t = char_type.t;
    str_init:
        if (tcc_state->warn_write_strings & WARN_ON)
            t |= VT_CONSTANT;
        type.t = t;
        mk_pointer(&type);
        type.t |= VT_ARRAY;
        memset(&ad, 0, sizeof(AttributeDef));
        ad.section = rodata_section;
        decl_initializer_alloc(&type, &ad, VT_CONST, 2, 0, 0);
        break;
    case TOK_SOTYPE:
    case '(':
        t = tok;
        next();
        /* cast ? */
        if (parse_btype(&type, &ad, 0)) {
            type_decl(&type, &ad, &n, TYPE_ABSTRACT);
            skip(')');
            /* check ISOC99 compound literal */
            if (tok == '{') {
                    /* data is allocated locally by default */
                if (global_expr)
                    r = VT_CONST;
                else
                    r = VT_LOCAL;
                /* all except arrays are lvalues */
                if (!(type.t & VT_ARRAY))
                    r |= VT_LVAL;
                memset(&ad, 0, sizeof(AttributeDef));
                decl_initializer_alloc(&type, &ad, r, 1, 0, 0);
            } else if (t == TOK_SOTYPE) { /* from sizeof/alignof (...) */
                vpush(&type);
                return;
            } else {
                unary();
                gen_cast(&type);
            }
        } else if (tok == '{') {
	    int saved_nocode_wanted = nocode_wanted;
            if (CONST_WANTED && !NOEVAL_WANTED)
                expect("constant");
            if (0 == local_scope)
                tcc_error("statement expression outside of function");
            /* save all registers */
            save_regs(0);
            /* statement expression : we do not accept break/continue
               inside as GCC does.  We do retain the nocode_wanted state,
	       as statement expressions can't ever be entered from the
	       outside, so any reactivation of code emission (from labels
	       or loop heads) can be disabled again after the end of it. */
            /* default return value is (void) */
            vpushi(0), vtop->type.t = VT_VOID;
            block(STMT_EXPR);
            /* If the statement expr can be entered, then we retain the current
               nocode_wanted state (from e.g. a 'return 0;' in the stmt-expr).
               If it can't be entered then the state is that from before the
               statement expression.  */
            if (saved_nocode_wanted)
              nocode_wanted = saved_nocode_wanted;
            skip(')');
        } else {
            gexpr();
            skip(')');
        }
        break;
    case '*':
        next();
        unary();
        indir();
        break;
    case '&':
        next();
        unary();
        /* functions names must be treated as function pointers,
           except for unary '&' and sizeof. Since we consider that
           functions are not lvalues, we only have to handle it
           there and in function calls. */
        /* arrays can also be used although they are not lvalues */
        if ((vtop->type.t & VT_BTYPE) != VT_FUNC &&
            !(vtop->type.t & (VT_ARRAY | VT_VLA)))
            test_lvalue();
        if (vtop->sym)
          vtop->sym->a.addrtaken = 1;
        mk_pointer(&vtop->type);
        gaddrof();
        break;
    case '!':
        next();
        unary();
        gen_test_zero(TOK_EQ);
        break;
    case '~':
        next();
        unary();
#ifdef TCC_TARGET_TRIRV
        if (IS_BININT(vtop->type.t)) {
            CType rt = vtop->type;
            int n = binint_width(rt.t);
            vpushi(n);
            vpush_helper_name("__bin_not");
            vrott(3);
            gfunc_call(2);
            vpushi(0);
            vtop->r = REG_IRET;
            vtop->type = rt;
            break;
        }
        /* 三值本征（2026-11-22 方言拍板）：一元非 = TNOT 直发（0<->2、1->1，
           ~0 = -1），覆盖全部整型（int/long long/short/char 及 __tint）。
           TNOT ≡ -1-x（全字精确），常量直接折叠；方案 A 的 vpushi(-1)^x
           二进制折叠退役。 */
        {
            int tbt = vtop->type.t & VT_BTYPE;
            if ((vtop->type.t & VT_TINT) || tbt == VT_INT || tbt == VT_LLONG
                || tbt == VT_SHORT || tbt == VT_BYTE) {
                if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST)
                    vtop->c.i = (uint64_t)(-1 - (int64_t)vtop->c.i);
                else
                    gen_tnot();
                break;
            }
        }
#endif
        vpushi(-1);
        gen_op('^');
        break;
    case '+':
        next();
        unary();
        if ((vtop->type.t & VT_BTYPE) == VT_PTR)
            tcc_error("pointer not accepted for unary plus");
        /* In order to force cast, we add zero, except for floating point
	   where we really need an noop (otherwise -0.0 will be transformed
	   into +0.0).  */
	if (!is_float(vtop->type.t)) {
	    vpushi(0);
	    gen_op('+');
	}
        break;
    case TOK_SIZEOF:
    case TOK_ALIGNOF1:
    case TOK_ALIGNOF2:
    case TOK_ALIGNOF3:
    case TOK_ALIGNOF_C23:
        t = tok;
        next();
        if (tok == '(')
            tok = TOK_SOTYPE;
        expr_type(&type, unary);
        if (t == TOK_SIZEOF) {
            vpush_type_size(&type, &align);
            gen_cast_s(VT_SIZE_T);
        } else {
            type_size(&type, &align);
            s = NULL;
            if (vtop[1].r & VT_SYM)
                s = vtop[1].sym; /* hack: accessing previous vtop */
            if (s && (s->a.aligned || s->a.aligned_bytes))
                align = sym_align_bytes(&s->a);
            vpushs(align);
        }
        break;

    case TOK_builtin_bswap16:
    case TOK_builtin_bswap32:
    case TOK_builtin_bswap64:
    {
        /* Byte swap built as mask/shift/or on the value already on the
           stack: one evaluation of the argument, and no backend changes
           (each backend would otherwise need its own instruction). */
        int size = tok == TOK_builtin_bswap16 ? 2
                 : tok == TOK_builtin_bswap32 ? 4 : 8;
        CType bt = {0};
        int i;
        parse_builtin_params(0, "e");
        bt.t = size == 2 ? (VT_SHORT | VT_UNSIGNED)
             : size == 4 ? (VT_INT | VT_UNSIGNED)
                         : (VT_LLONG | VT_UNSIGNED);
        bt.ref = NULL;
        /* a real cast: on the 32-bit targets a VT_LLONG needs a register
           pair, which assigning type.t by hand would not allocate */
        gen_cast(&bt);
        /* x86 and ARM have a byte swap instruction (rolw for 16 bits on x86,
           rev/rev16 on ARM).  Two cases keep the mask/shift/or path: a 64-bit
           value on i386, where it lives in a register pair the backend has no
           sequence for, and riscv64, which has no byte swap without the Zbb
           extension. */
        {
#if defined(TCC_TARGET_X86_64) || defined(TCC_TARGET_ARM64) \
    || defined(TCC_TARGET_ARM)
            gen_bswap(size);
            gen_cast(&bt);  /* sizeof must match gcc */
            break;
#elif defined(TCC_TARGET_I386)
            if (size != 8) {
                gen_bswap(size);
                gen_cast(&bt);
                break;
            }
#endif
        }
        /* a comparison leaves VT_CMP on the stack; every copy below has to
           read a value that is already materialized */
        vcheck_cmp();
        /* vdup() would give all copies the same register and they would
           clobber each other, so duplicate into distinct registers */
        for (i = 1; i < size; i++)
            gv_dup();
        for (i = 0; i < size; i++) {
            unsigned long long mask = 0xffULL << (i * 8);
            /* byte i sits at bit i*8 and has to move to (size-1-i)*8 */
            int delta = ((size - 1 - i) - i) * 8;
            if (i)
                vswap(); /* bring the next copy of the value to the top */
            if (size == 8)
                vpushll(mask);
            else
                vpushi((unsigned)mask);
            gen_op('&');
            if (delta > 0) {
                vpushi(delta);
                gen_op(TOK_SHL);
            } else if (delta < 0) {
                vpushi(-delta);
                gen_op(TOK_SHR);
            }
            if (i)
                gen_op('|');
        }
        gen_cast(&bt); /* back to the narrow type: sizeof must match gcc */
        break;
    }
    case TOK_builtin_prefetch:
        /* no-op: evaluate and drop the address, then the optional rw and
           locality arguments, and yield a void expression */
        next();
        skip('(');
        if (tok == ')')
            tcc_error("too few arguments to function '%s'",
                      get_tok_str(TOK_builtin_prefetch, NULL));
        while (1) {
            expr_eq();
            vpop();
            if (tok != ',')
                break;
            next();
        }
        skip(')');
        type.t = VT_VOID;
        vpush(&type);
        break;
    case TOK_builtin_object_size:
    {
        /* Compile-time query: the pointer is parsed but never evaluated
           (gcc does the same), and the second argument has to be a
           constant between 0 and 3 selecting the maximum (0, 1) or minimum
           (2, 3) variant.  A whole array named directly is answered
           exactly; everything else (arithmetic, element addresses, casts,
           struct members -- gcc reports the bytes to the end of the
           enclosing object there) would need a real object-size analysis
           and gets the conservative answer gcc uses for an unknown object:
           (size_t)-1 for the maximum variants and 0 for the minimum ones. */
        int64_t kind;
        long long size = -1;
        int al;
        next();
        skip('(');
        nocode_wanted++;
        expr_eq();
        /* the symbol's own type matches only when the argument names the
           object itself, not a field of one (a field leaves the symbol
           pointing at the enclosing object) */
        if (vtop->sym && vtop->sym->type.t == vtop->type.t
            && vtop->sym->type.ref == vtop->type.ref
            && (vtop->type.t & VT_ARRAY)
            && vtop->type.ref && vtop->type.ref->c >= 0)
            size = type_size(&vtop->type, &al);
        vpop();
        nocode_wanted--;
        skip(',');
        kind = expr_const64();
        skip(')');
        if (kind < 0 || kind > 3)
            tcc_error("last argument of '%s' is not integer constant "
                      "between 0 and 3",
                      get_tok_str(TOK_builtin_object_size, NULL));
        if (size < 0)
            size = kind < 2 ? -1 : 0;
        vpushll(size);
        gen_cast_s(VT_SIZE_T);
        break;
    }
    case TOK_builtin_assume_aligned:
        /* the pointer is the result; the alignment and optional offset are
           hints for an optimizer, and tcc has none */
        next();
        skip('(');
        expr_eq();
        if (tok != ',')
            tcc_error("too few arguments to function '%s'",
                      get_tok_str(TOK_builtin_assume_aligned, NULL));
        next();
        expr_eq();
        vpop();
        if (tok == ',') {
            next();
            expr_eq();
            vpop();
        }
        skip(')');
        type.ref = NULL;
        type.t = 0;
        mk_pointer(&type);
        gen_assign_cast(&type);
        break;
    case TOK_builtin_add_overflow:
    case TOK_builtin_sub_overflow:
    case TOK_builtin_mul_overflow:
    case TOK_builtin_add_overflow_p:
    case TOK_builtin_sub_overflow_p:
    case TOK_builtin_mul_overflow_p:
    {
        /* Doing the operation in infinite precision and testing it against
           the destination range needs 65-bit (add, sub) and 128-bit (mul)
           intermediates, which tcc has no type for, so the test lives in a
           libtcc1 helper -- the same arrangement as popcount/clz/ctz.  This
           side only evaluates the operands, extends them to 64 bits with
           their own signedness, and passes the types packed in 'meta'. */
        const char *name = get_tok_str(tok, NULL);
        int is_p = tok == TOK_builtin_add_overflow_p
                || tok == TOK_builtin_sub_overflow_p
                || tok == TOK_builtin_mul_overflow_p;
        int helper = tok == TOK_builtin_add_overflow
                       || tok == TOK_builtin_add_overflow_p
                   ? TOK___tcc_add_overflow
                   : tok == TOK_builtin_sub_overflow
                       || tok == TOK_builtin_sub_overflow_p
                   ? TOK___tcc_sub_overflow : TOK___tcc_mul_overflow;
        int wt, st, sa, sb, meta;
        CType ct = {0};

        next();
        skip('(');
        expr_eq();
        ovf_type_width(&vtop->type, &sa, name);
        ct.ref = NULL;
        ct.t = VT_LLONG | (sa ? 0 : VT_UNSIGNED);
        gen_cast(&ct);
        skip(',');
        expr_eq();
        ovf_type_width(&vtop->type, &sb, name);
        ct.t = VT_LLONG | (sb ? 0 : VT_UNSIGNED);
        gen_cast(&ct);
        skip(',');
        expr_eq();
        if (is_p) {
            /* the third argument supplies the destination type only */
            wt = ovf_type_width(&vtop->type, &st, name);
            vpop();
            /* and res is NULL: no store happens */
            ct.ref = NULL;
            ct.t = 0;
            mk_pointer(&ct);
            vpushi(0);
            gen_cast(&ct);
        } else {
            if ((vtop->type.t & VT_BTYPE) != VT_PTR)
                tcc_error("argument 3 of '%s' must be a pointer to an "
                          "integer type", name);
            wt = ovf_type_width(pointed_type(&vtop->type), &st, name);
            ct.ref = NULL;
            ct.t = 0;
            mk_pointer(&ct);
            gen_assign_cast(&ct);
        }
        skip(')');
        meta = sa | (sb << 1) | (wt << 8) | (st << 15);
        vpushi(meta);
        vpush_helper_func(helper);
        vrott(5);
        gfunc_call(4);
        /* a helper call leaves nothing on the stack: the int it returns lives
           in the return register and has to be declared here */
        ct.ref = NULL;
        ct.t = VT_INT;
        vpush(&ct);
        PUT_R_RET(vtop, ct.t);
        gen_cast_s(VT_BOOL);  /* gcc returns bool: sizeof 1 */
        break;
    }
    case TOK_builtin_expect:
	/* __builtin_expect is a no-op for now */
	parse_builtin_params(0, "ee");
	vpop();
        break;
    case TOK_builtin_types_compatible_p:
	parse_builtin_params(0, "tt");
	n = compare_types(&vtop[-1].type, &vtop[0].type, 1);
	vtop -= 2;
	vpushi(n);
        break;
    case TOK_builtin_choose_expr:
	{
	    int64_t c;
	    next();
	    skip('(');
	    c = expr_const64();
	    skip(',');
	    if (!c) {
		nocode_wanted++;
	    }
	    expr_eq();
	    if (!c) {
		vpop();
		nocode_wanted--;
	    }
	    skip(',');
	    if (c) {
		nocode_wanted++;
	    }
	    expr_eq();
	    if (c) {
		vpop();
		nocode_wanted--;
	    }
	    skip(')');
	}
        break;
    case TOK_builtin_constant_p:
	parse_builtin_params(1, "e");
	n = 1;
	if ((vtop->r & (VT_VALMASK | VT_LVAL)) != VT_CONST
	    || ((vtop->r & VT_SYM) && vtop->sym->a.addrtaken)
	    )
	    n = 0;
	vtop--;
	vpushi(n);
        break;
    case TOK_builtin_unreachable:
	parse_builtin_params(0, ""); /* just skip '()' */
        type.t = VT_VOID;
        vpush(&type);
        CODE_OFF();
        break;
    case TOK_builtin_frame_address:
    case TOK_builtin_return_address:
        {
            int tok1 = tok;
            int level;
            next();
            skip('(');
            level = expr_const();
            if (level < 0)
                tcc_error("%s only takes positive integers", get_tok_str(tok1, 0));
            skip(')');
            type.t = VT_VOID;
            mk_pointer(&type);
            vset(&type, VT_LOCAL, 0);       /* local frame */
            while (level--) {
#ifdef TCC_TARGET_RISCV64
                vpushi(2*PTR_SIZE);
                gen_op('-');
#endif
                mk_pointer(&vtop->type);
                indir();                    /* -> parent frame */
            }
            if (tok1 == TOK_builtin_return_address) {
                // assume return address is just above frame pointer on stack
#ifdef TCC_TARGET_ARM
                vpushi(2*PTR_SIZE);
                gen_op('+');
#elif defined TCC_TARGET_RISCV64
                vpushi(PTR_SIZE);
                gen_op('-');
#else
                vpushi(PTR_SIZE);
                gen_op('+');
#endif
                mk_pointer(&vtop->type);
                indir();
            }
        }
        break;
#ifdef TCC_TARGET_TRIRV
    case TOK_builtin_tri_lit:
        /* __builtin_tri_lit(x, a)：Post 文字运算 x^a（§6.1）。a 编译期常量
           0..2，直发 LIT0/1/2；非常量/超界诚实报错。结果类型同 x。 */
        next();
        skip('(');
        expr_eq();          /* 单表达式（gexpr 含逗号层级，会吞掉 `, a`——实证） */
        skip(',');
        gen_builtin_tri_lit(expr_const());
        skip(')');
        break;
    case TOK_builtin_va_start:
        /* TriRV：参数槽 8 tryte、向下排；gen_va_start 把首变参槽地址
           （序言 spill 区）写入 va_list。 */
        parse_builtin_params(0, "ee");
        r = vtop->r & VT_VALMASK;
        if (r == VT_LLOCAL) r = VT_LOCAL;
        if (r != VT_LOCAL)
            tcc_error("__builtin_va_start expects a local variable");
        gen_va_start();
        vstore();
        break;
    case TOK_builtin_va_arg: {
        /* 取一个变参：ap 指向首个未取槽（8 tryte），取后 ap 下移 8。
           后端口 gen_va_arg 生成 LW/SW/ADDI，语义不依赖源码宏。 */
        parse_builtin_params(0, "et");
        type = vtop->type;
        vpop();
        gen_va_arg(&type);
        vtop->type = type;
        break;
    }
#endif
#ifdef TCC_TARGET_RISCV64
    case TOK_builtin_va_start:
        parse_builtin_params(0, "ee");
        r = vtop->r & VT_VALMASK;
        if (r == VT_LLOCAL)
            r = VT_LOCAL;
        if (r != VT_LOCAL)
            tcc_error("__builtin_va_start expects a local variable");
        gen_va_start();
	vstore();
        break;
#endif
#ifdef TCC_TARGET_X86_64
#ifdef TCC_TARGET_PE
    case TOK_builtin_va_start:
	parse_builtin_params(0, "ee");
        r = vtop->r & VT_VALMASK;
        if (r == VT_LLOCAL)
            r = VT_LOCAL;
        if (r != VT_LOCAL)
            tcc_error("__builtin_va_start expects a local variable");
        vtop->r = r;
	vtop->type = char_pointer_type;
	vtop->c.i += 8;
	vstore();
        break;
#else
    case TOK_builtin_va_arg_types:
	parse_builtin_params(0, "t");
	vpushi(classify_x86_64_va_arg(&vtop->type));
	vswap();
	vpop();
	break;
#endif
#endif

#ifdef TCC_TARGET_ARM64
    case TOK_builtin_va_start: {
	parse_builtin_params(0, "ee");
        //xx check types
        gen_va_start();
        vpushi(0);
        vtop->type.t = VT_VOID;
        break;
    }
    case TOK_builtin_va_arg: {
	parse_builtin_params(0, "et");
	type = vtop->type;
	vpop();
        //xx check types
        gen_va_arg(&type);
        vtop->type = type;
        break;
    }
#endif
#ifdef TCC_TARGET_ARM64
    case TOK___arm64_clear_cache: {
	parse_builtin_params(0, "ee");
        gen_clear_cache();
        vpushi(0);
        vtop->type.t = VT_VOID;
        break;
    }
#endif
#ifdef TCC_TARGET_RISCV64
    case TOK___riscv64_clear_cache: {
	parse_builtin_params(0, "ee");
	vpop();
	vpop();
        gen_clear_cache();
        vpushi(0);
        vtop->type.t = VT_VOID;
        break;
    }
#endif

    /* atomic operations */
    case TOK___atomic_store:
    case TOK___atomic_load:
    case TOK___atomic_exchange:
    case TOK___atomic_compare_exchange:
    case TOK___atomic_fetch_add:
    case TOK___atomic_fetch_sub:
    case TOK___atomic_fetch_or:
    case TOK___atomic_fetch_xor:
    case TOK___atomic_fetch_and:
    case TOK___atomic_fetch_nand:
    case TOK___atomic_add_fetch:
    case TOK___atomic_sub_fetch:
    case TOK___atomic_or_fetch:
    case TOK___atomic_xor_fetch:
    case TOK___atomic_and_fetch:
    case TOK___atomic_nand_fetch:
        parse_atomic(tok);
        break;

    /* pre operations */
    case TOK_INC:
    case TOK_DEC:
        t = tok;
        next();
        unary();
        inc(0, t);
        break;
    case '-':
        next();
        unary();
	if (is_float(vtop->type.t)) {
            gen_opif(TOK_NEG);
	} else {
            vpushi(0);
            vswap();
            gen_op('-');
        }
        break;
    case TOK_LAND:
        if (!gnu_ext)
            goto tok_identifier;
        next();
        /* allow to take the address of a label */
        if (tok < TOK_UIDENT)
            expect("label identifier");
        s = label_find(tok);
        if (!s) {
            s = label_push(&global_label_stack, tok, LABEL_FORWARD);
        } else {
            if (s->r == LABEL_DECLARED)
                s->r = LABEL_FORWARD;
        }
        if ((s->type.t & VT_BTYPE) != VT_PTR) {
            s->type.t = VT_VOID;
            mk_pointer(&s->type);
            s->type.t |= VT_STATIC;
        }
        vpushsym(&s->type, s);
        next();
        break;

    case TOK_GENERIC:
    {
	CType controlling_type = {0};
	int has_default = 0;
	int has_match = 0;
	int learn = 0;
	TokenString *str = NULL;
	int saved_nocode_wanted = nocode_wanted;
        nocode_wanted &= ~CONST_WANTED_MASK;

        next();
	skip('(');
	expr_type(&controlling_type, expr_eq);
	convert_expression_type(&controlling_type);

        nocode_wanted = saved_nocode_wanted;

        for (;;) {
	    learn = 0;
	    skip(',');
	    if (tok == TOK_DEFAULT) {
		if (has_default)
		    tcc_error("too many 'default'");
		has_default = 1;
		if (!has_match)
		    learn = 1;
		next();
	    } else {
		int v;
		parse_btype(&type, &ad, 0);
		type_decl(&type, &ad, &v, TYPE_ABSTRACT);
		if (compare_types(&controlling_type, &type, 0)) {
		    if (has_match) {
		      tcc_error("type match twice");
		    }
		    has_match = 1;
		    learn = 1;
		}
	    }
	    skip(':');
	    if (learn) {
		if (str)
		    tok_str_free(str);
		skip_or_save_block(&str);
	    } else {
		skip_or_save_block(NULL);
	    }
	    if (tok == ')')
		break;
	}
	if (!str) {
	    char buf[60];
	    type_to_str(buf, sizeof buf, &controlling_type, NULL);
	    tcc_error("type '%s' does not match any association", buf);
	}
	begin_macro(str, 1);
	next();
	expr_eq();
	if (tok != TOK_EOF)
	    expect(",");
	end_macro();
        next();
	break;
    }
    // special qnan , snan and infinity values
    case TOK___NAN__:
        n = 0x7fc00000;
special_math_val:
	vpushi(n);
	vtop->type.t = VT_FLOAT;
        next();
        break;
    case TOK___SNAN__:
	n = 0x7f800001;
	goto special_math_val;
    case TOK___INF__:
	n = 0x7f800000;
	goto special_math_val;

    default:
    tok_identifier:
        if (tok < TOK_UIDENT)
            tcc_error("expression expected before '%s'", get_tok_str(tok, &tokc));
        t = tok;
        next();
        s = sym_find(t);
        if (!s || IS_ASM_SYM(s)) {
            const char *name = get_tok_str(t, NULL);
            if (tok != '(')
                tcc_error("'%s' undeclared", name);
            /* for simple function calls, we tolerate undeclared
               external reference to int() function */
            if (!func_old)
            tcc_warning_c(warn_implicit_function_declaration)(
                "implicit declaration of function '%s'", name);
            s = external_global_sym(t, &func_old_type);
        }

        r = s->r;
        /* A symbol that has a register is a local register variable,
           which starts out as VT_LOCAL value.  */
        if ((r & VT_VALMASK) < VT_CONST)
            r = (r & ~VT_VALMASK) | VT_LOCAL;

        vset(&s->type, r, s->c);
        /* Point to s as backpointer (even without r&VT_SYM).
	   Will be used by at least the x86 inline asm parser for
	   regvars.  */
	vtop->sym = s;
        /* C23 [[deprecated]] / attribute((deprecated)) */
        if (s->a.deprecated)
            tcc_warning("'%s' is deprecated", get_tok_str(t, NULL));

        if (r & VT_SYM) {
            vtop->c.i = 0;
#ifdef TCC_TARGET_PE
            if (s->a.dllimport) {
                mk_pointer(&vtop->type);
                vtop->r |= VT_LVAL;
                indir();
            }
#endif
        } else if (r == VT_CONST && IS_ENUM_VAL(s->type.t)) {
#ifdef TCC_TARGET_TRIRV
            if (s->enum_big >= 0) {
                vtop->r |= VT_BIGLIT;
                vtop->c.i = (uint64_t)s->enum_big;
                if (s->enum_big_uns)
                    vtop->type.t |= VT_UNSIGNED;
            } else
#endif
            vtop->c.i = s->enum_val;
        }
        break;
    }
    
    /* post operations */
    while (1) {
        if (tok == TOK_INC || tok == TOK_DEC) {
            inc(1, tok);
            next();
        } else if (tok == '.' || tok == TOK_ARROW) {
            int qualifiers, cumofs;
            /* field */ 
            if (tok == TOK_ARROW) 
                indir();
            qualifiers = vtop->type.t & VT_QUAL;
            test_lvalue();
            /* expect pointer on structure */
            next();
	    s = find_field(&vtop->type, tok, &cumofs);
            /* add field offset to pointer */
            gaddrof();
            vtop->type = byte_pointer_type; /* 1-tryte 指针：偏移不缩放 */
            vpushi(cumofs);
            gen_op('+');
            /* change type to field type, and set to lvalue */
            vtop->type = s->type;
            if (qualifiers)
                parse_btype_qualify(&vtop->type, qualifiers);
            /* an array is never an lvalue */
            if (!(vtop->type.t & VT_ARRAY)) {
                vtop->r |= VT_LVAL;
#ifdef CONFIG_TCC_BCHECK
                /* if bound checking, the referenced pointer must be checked */
                if (tcc_state->do_bounds_check)
                    vtop->r |= VT_MUSTBOUND;
#endif
            }
            next();
        } else if (tok == '[') {
            next();
            gexpr();
            gen_op('+');
            indir();
            skip(']');
        } else if (tok == '(') {
            SValue ret;
            Sym *sa;
            int nb_args, ret_nregs, ret_align, regsize, variadic;
            const char *callee_name = NULL;
            int callee_nodiscard = 0;
            TokenString *p, *p2;

            /* function call  */
            /* the callee symbol is vtop->sym here (identifier backpointer);
               keep its name for the nodiscard diagnostic, because
               vtop->type.ref is only the anonymous parameter list */
            {
                Sym *callee = vtop->sym;
                /* A function's own symbol keeps sym_scope in that union
                   member, so FuncAttr lives on the parameter list instead,
                   i.e. callee->type.ref.  Only functions have one. */
                if (callee && (callee->type.t & VT_BTYPE) == VT_FUNC
                    && callee->v) {
                    callee_name = get_tok_str(callee->v & ~SYM_FIELD, NULL);
                    if (callee->type.ref)
                        callee_nodiscard =
                            callee->type.ref->f.func_nodiscard;
                }
            }
            if ((vtop->type.t & VT_BTYPE) != VT_FUNC) {
                /* pointer test (no array accepted) */
                if ((vtop->type.t & (VT_BTYPE | VT_ARRAY)) == VT_PTR) {
                    vtop->type = *pointed_type(&vtop->type);
                    if ((vtop->type.t & VT_BTYPE) != VT_FUNC)
                        goto error_func;
                } else {
                error_func:
                    expect("function pointer");
                }
            } else {
                vtop->r &= ~VT_LVAL; /* no lvalue */
            }
            /* get return type */
            s = vtop->type.ref;
            next();
            sa = s->next; /* first parameter */
            nb_args = regsize = 0;
            ret.r2 = VT_CONST;
            /* compute first implicit argument if a structure is returned */
            if ((s->type.t & VT_BTYPE) == VT_STRUCT) {
                variadic = (s->f.func_type == FUNC_ELLIPSIS);
                ret_nregs = gfunc_sret(&s->type, variadic, &ret.type,
                                       &ret_align, &regsize);
                if (ret_nregs <= 0) {
                    /* get some space for the returned structure */
                    size = type_size(&s->type, &align);
#ifdef TCC_TARGET_ARM64
                /* On arm64, a small struct is return in registers.
                   It is much easier to write it to memory if we know
                   that we are allowed to write some extra bytes, so
                   round the allocated space up to a power of 2: */
                if (size < 16)
                    while (size & (size - 1))
                        size = (size | (size - 1)) + 1;
#endif
#ifdef TCC_TARGET_TRIRV
                    loc = TRI_ALIGN_DOWN(loc - size, align);
#else
                    loc = (loc - size) & -align;
#endif
                    ret.type = s->type;
                    ret.r = VT_LOCAL | VT_LVAL;
                    /* pass it as 'int' to avoid structure arg passing
                       problems */
                    vseti(VT_LOCAL, loc);
#ifdef CONFIG_TCC_BCHECK
                    if (tcc_state->do_bounds_check)
                        --loc;
#endif
                    ret.c = vtop->c;
                    if (ret_nregs < 0)
                      vtop--;
                    else
                      nb_args++;
                }
            } else {
                ret_nregs = 1;
                ret.type = s->type;
            }

            if (ret_nregs > 0) {
                /* return in register */
                ret.c.i = 0;
                PUT_R_RET(&ret, ret.type.t);
            }

            p = NULL;
            if (tok != ')') {
                r = tcc_state->reverse_funcargs;
                for(;;) {
                    if (r) {
                        skip_or_save_block(&p2);
                        p2->prev = p, p = p2;
                    } else {
                        expr_eq();
                        gfunc_param_typed(s, sa);
                    }
                    nb_args++;
                    if (sa)
                        sa = sa->next;
                    if (tok == ')')
                        break;
                    skip(',');
                }
            }
            if (sa)
                tcc_error("too few arguments to function");

            if (p) { /* with reverse_funcargs */
                for (n = 0; p; p = p2, ++n) {
                    p2 = p, sa = s;
                    do {
                        sa = sa->next, p2 = p2->prev;
                    } while (p2 && sa);
                    p2 = p->prev;
                    begin_macro(p, 1), next();
                    expr_eq();
                    gfunc_param_typed(s, sa);
                    end_macro();
                }
                vrev(n);
            }

            next();
            vcheck_cmp(); /* the generators don't like VT_CMP on vtop */
            gfunc_call(nb_args);

            if (ret_nregs < 0) {
                vsetc(&ret.type, ret.r, &ret.c);
#ifdef TCC_TARGET_RISCV64
                arch_transfer_ret_regs(1);
#endif
            } else {
                /* return value */
                n = ret_nregs;
                while (n > 1) {
                    int rc = reg_classes[ret.r] & ~(RC_INT | RC_FLOAT);
                    /* We assume that when a structure is returned in multiple
                       registers, their classes are consecutive values of the
                       suite s(n) = 2^n */
                    rc <<= --n;
                    for (r = 0; r < NB_REGS; ++r)
                        if (reg_classes[r] & rc)
                            break;
                    vsetc(&ret.type, r, &ret.c);
                }
                vsetc(&ret.type, ret.r, &ret.c);
                vtop->r2 = ret.r2;
                /* A nodiscard call whose result ends the statement is the
                   case C23 wants diagnosed; '(void)' suppression happens at
                   the discard site, where the cast has been applied. */
                if (stmt_discard && tok == ';' && callee_nodiscard) {
                    pending_nodiscard = 1;
                    /* resolve the name now: the token id is not necessarily
                       printable by the time the value is discarded */
                    pending_nodiscard_name = tcc_strdup(callee_name);
                }

                /* handle packed struct return */
                if (((s->type.t & VT_BTYPE) == VT_STRUCT) && ret_nregs) {
                    int addr, offset;

                    size = type_size(&s->type, &align);
                    /* We're writing whole regs often, make sure there's enough
                       space.  Assume register size is power of 2.  */
                    size = (size + regsize - 1) & -regsize;
                    if (ret_align > align)
                        align = ret_align;
#ifdef TCC_TARGET_TRIRV
                    loc = TRI_ALIGN_DOWN(loc - size, align);
#else
                    loc = (loc - size) & -align;
#endif
                    addr = loc;
                    offset = 0;
                    for (;;) {
                        vset(&ret.type, VT_LOCAL | VT_LVAL, addr + offset);
                        vswap();
                        vstore();
                        vtop--;
                        if (--ret_nregs == 0)
                          break;
                        offset += regsize;
                    }
                    vset(&s->type, VT_LOCAL | VT_LVAL, addr);
                }

                /* Promote char/short return values. This is matters only
                   for calling function that were not compiled by TCC and
                   only on some architectures.  For those where it doesn't
                   matter we expect things to be already promoted to int,
                   but not larger.  */
                t = s->type.t & VT_BTYPE;
                if (t == VT_BYTE || t == VT_SHORT || t == VT_BOOL) {
#ifdef PROMOTE_RET
                    vtop->r |= BFVAL(VT_MUSTCAST, 1);
#else
                    vtop->type.t = VT_INT;
#endif
                }
            }
            if (s->f.func_noreturn) {
                if (debug_modes)
	            tcc_tcov_block_end(tcc_state, -1);
                CODE_OFF();
	    }
        } else {
            break;
        }
    }
}

#ifndef precedence_parser /* original top-down parser */

static void expr_prod(void)
{
    int t;

    unary();
    while ((t = tok) == '*' || t == '/' || t == '%') {
        next();
        unary();
        gen_op(t);
    }
}

static void expr_sum(void)
{
    int t;

    expr_prod();
    while ((t = tok) == '+' || t == '-') {
        next();
        expr_prod();
        gen_op(t);
    }
}

static void expr_shift(void)
{
    int t;

    expr_sum();
    while ((t = tok) == TOK_SHL || t == TOK_SAR) {
        next();
        expr_sum();
        gen_op(t);
    }
}

static void expr_cmp(void)
{
    int t;

    expr_shift();
    while (((t = tok) >= TOK_ULE && t <= TOK_GT) ||
           t == TOK_ULT || t == TOK_UGE) {
        next();
        expr_shift();
        gen_op(t);
    }
}

static void expr_cmpeq(void)
{
    int t;

    expr_cmp();
    while ((t = tok) == TOK_EQ || t == TOK_NE) {
        next();
        expr_cmp();
        gen_op(t);
    }
}

static void expr_and(void)
{
    expr_cmpeq();
    while (tok == '&') {
        next();
        expr_cmpeq();
        gen_op('&');
    }
}

static void expr_xor(void)
{
    expr_and();
    while (tok == '^') {
        next();
        expr_and();
        gen_op('^');
    }
}

static void expr_or(void)
{
    expr_xor();
    while (tok == '|') {
        next();
        expr_xor();
        gen_op('|');
    }
}

static void expr_landor(int op);

static void expr_land(void)
{
    expr_or();
    if (tok == TOK_LAND)
        expr_landor(tok);
}

static void expr_lor(void)
{
    expr_land();
    if (tok == TOK_LOR)
        expr_landor(tok);
}

# define expr_landor_next(op) op == TOK_LAND ? expr_or() : expr_land()
#else /* defined precedence_parser */
# define expr_landor_next(op) unary(), expr_infix(precedence(op) + 1)
# define expr_lor() unary(), expr_infix(1)

static int precedence(int tok)
{
    switch (tok) {
        case TOK_LOR: return 1;
        case TOK_LAND: return 2;
	case '|': return 3;
	case '^': return 4;
	case '&': return 5;
	case TOK_EQ: case TOK_NE: return 6;
 relat: case TOK_ULT: case TOK_UGE: return 7;
	case TOK_SHL: case TOK_SAR: return 8;
	case '+': case '-': return 9;
	case '*': case '/': case '%': return 10;
	default:
	    if (tok >= TOK_ULE && tok <= TOK_GT)
	        goto relat;
	    return 0;
    }
}
static unsigned char prec[256];
static void init_prec(void)
{
    int i;
    for (i = 0; i < 256; i++)
	prec[i] = precedence(i);
}
#define precedence(i) ((unsigned)i < 256 ? prec[i] : 0)

static void expr_landor(int op);

static void expr_infix(int p)
{
    int t = tok, p2;
    while ((p2 = precedence(t)) >= p) {
        if (t == TOK_LOR || t == TOK_LAND) {
            expr_landor(t);
        } else {
            next();
            unary();
            if (precedence(tok) > p2)
              expr_infix(p2 + 1);
            gen_op(t);
        }
        t = tok;
    }
}
#endif

/* Assuming vtop is a value used in a conditional context
   (i.e. compared with zero) return 0 if it's false, 1 if
   true and -1 if it can't be statically determined.  */
static int condition_3way(void)
{
    int c = -1;
    if ((vtop->r & (VT_VALMASK | VT_LVAL)) == VT_CONST &&
	(!(vtop->r & VT_SYM) || !vtop->sym->a.weak)) {
	vdup();
        gen_cast_s(VT_BOOL);
	c = vtop->c.i;
	vpop();
    }
    return c;
}

static void expr_landor(int op)
{
    int t = 0, cc = 1, f = 0, i = op == TOK_LAND, c;
    for(;;) {
        c = f ? i : condition_3way();
        if (c < 0)
            save_regs(1), cc = 0;
        else if (c != i)
            nocode_wanted++, f = 1;
        if (tok != op)
            break;
        if (c < 0)
            t = gvtst(i, t);
        else
            vpop();
        next();
        expr_landor_next(op);
    }
    if (cc || f) {
        vpop();
        vpushi(i ^ f);
        gsym(t);
        nocode_wanted -= f;
    } else {
        gvtst_set(i, t);
    }
}

static int is_cond_bool(SValue *sv)
{
    if ((sv->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST
        && (sv->type.t & VT_BTYPE) == VT_INT)
        return (unsigned)sv->c.i < 2;
    if (sv->r == VT_CMP)
        return 1;
    return 0;
}

static void expr_cond(void)
{
    int tt, u, r1, r2, rc, t1, t2, islv, c, g;
    SValue sv;
    CType type = {0};

    expr_lor();
    if (tok == '?') {
        next();
	c = condition_3way();
        g = (tok == ':' && gnu_ext);
        tt = 0;
        if (!g) {
            if (c < 0) {
                save_regs(1);
                tt = gvtst(1, 0);
            } else {
                vpop();
            }
        } else if (c < 0) {
            /* needed to avoid having different registers saved in
               each branch */
            save_regs(1);
            gv_dup();
            tt = gvtst(0, 0);
        }

        if (c == 0)
          nocode_wanted++;
        if (!g)
          gexpr();

        if ((vtop->type.t & VT_BTYPE) == VT_FUNC)
          mk_pointer(&vtop->type);
        sv = *vtop; /* save value to handle it later */
        vtop--; /* no vpop so that FP stack is not flushed */

        if (g) {
            u = tt;
        } else if (c < 0) {
            u = gjmp(0);
            gsym(tt);
        } else
          u = 0;

        if (c == 0)
          nocode_wanted--;
        if (c == 1)
          nocode_wanted++;
        skip(':');
        expr_cond();

        if ((vtop->type.t & VT_BTYPE) == VT_FUNC)
          mk_pointer(&vtop->type);

        /* cast operands to correct type according to ISOC rules */
        if (!combine_types(&type, &sv, vtop, '?'))
          type_incompatibility_error(&sv.type, &vtop->type,
            "type mismatch in conditional expression (have '%s' and '%s')");

        if (c < 0 && is_cond_bool(vtop) && is_cond_bool(&sv)) {
            /* optimize "if (f ? a > b : c || d) ..." for example, where normally
               "a < b" and "c || d" would be forced to "(int)0/1" first, whereas
               this code jumps directly to the if's then/else branches. */
            t1 = gvtst(0, 0);
            t2 = gjmp(0);
            gsym(u);
            vpushv(&sv);
            /* combine jump targets of 2nd op with VT_CMP of 1st op */
            gvtst_set(0, t1);
            gvtst_set(1, t2);
            gen_cast(&type);
            //  tcc_warning("two conditions expr_cond");
            return;
        }

        /* keep structs lvalue by transforming `(expr ? a : b)` to `*(expr ? &a : &b)` so
           that `(expr ? a : b).mem` does not error  with "lvalue expected" */
        islv = VT_STRUCT == (type.t & VT_BTYPE);

        /* now we convert second operand */
        if (c != 1) {
            gen_cast(&type);
            if (islv) {
                mk_pointer(&vtop->type);
                gaddrof();
            }
        }

        rc = RC_TYPE(type.t);
        /* for long longs, we use fixed registers to avoid having
           to handle a complicated move */
        if (USING_TWO_WORDS(type.t))
          rc = RC_RET(type.t);

        tt = r2 = 0;
        if (c < 0) {
            if (type.t != VT_VOID)
                r2 = gv(rc);
            tt = gjmp(0);
        }
        gsym(u);
        if (c == 1)
          nocode_wanted--;

        /* this is horrible, but we must also convert first
           operand */
        if (c != 0) {
            *vtop = sv;
            gen_cast(&type);
            if (islv) {
                mk_pointer(&vtop->type);
                gaddrof();
            }
        }

        if (c < 0) {
            if (type.t != VT_VOID) {
                r1 = gv(rc);
                move_reg(r2, r1, islv ? VT_PTR : type.t);
                vtop->r = r2;
            }
            gsym(tt);
        }

        if (islv)
          indir();
    }
}

static void expr_eq(void)
{
    int t;
    
    expr_cond();
    if ((t = tok) == '=' || TOK_ASSIGN(t)) {
        test_lvalue();
        next();
        if (t == '=') {
            expr_eq();
        } else {
            vdup();
            expr_eq();
            gen_op(TOK_ASSIGN_OP(t));
        }
        vstore();
    }
}

ST_FUNC void gexpr(void)
{
    expr_eq();
    if (tok == ',') {
        do {
            vpop();
            next();
            expr_eq();
        } while (tok == ',');

        /* convert array & function to pointer */
        convert_expression_type(&vtop->type);

        /* make builtin_constant_p((1,2)) return 0 (like on gcc) */
        if ((vtop->r & VT_VALMASK) == VT_CONST && nocode_wanted && !CONST_WANTED)
            if (vtop->type.t != VT_VOID && (vtop->type.t & VT_BTYPE) != VT_STRUCT)
                gv(RC_TYPE(vtop->type.t));
    }
}

/* parse a constant expression and return value in vtop.  */
static void expr_const1(void)
{
    nocode_wanted += CONST_WANTED_BIT;
    expr_cond();
    nocode_wanted -= CONST_WANTED_BIT;
}

/* parse an integer constant and return its value. */
static inline int64_t expr_const64(void)
{
    int64_t c;
    expr_const1();
#ifdef TCC_TARGET_TRIRV
    if ((vtop->r & VT_BIGLIT) && (vtop->r & VT_VALMASK) == VT_CONST)
        tcc_error("40-trit literal in integer constant expression unsupported"
                  " (array size / case / enum)");
#endif
    if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM | VT_NONCONST)) != VT_CONST)
        expect("constant expression");
    c = vtop->c.i;
    vpop();
    return c;
}

/* parse an integer constant and return its value.
   Complain if it doesn't fit 32bit (signed or unsigned).  */
ST_FUNC int expr_const(void)
{
    int c;
    int64_t wc = expr_const64();
    c = wc;
    if (c != wc && (unsigned)c != wc)
        { char db[160]; snprintf(db,sizeof(db),"constant exceeds 32 bit (val=%lld hex=0x%llx at %s:%d)",(long long)wc,(unsigned long long)wc,file?file->filename:"?",file?file->line_num:-1); tcc_error("%s",db); }
    return c;
}

/* ------------------------------------------------------------------------- */
/* return from function */

#ifndef TCC_TARGET_ARM64
static void gfunc_return(CType *func_type)
{
    if ((func_type->t & VT_BTYPE) == VT_STRUCT) {
        CType type, ret_type;
        int ret_align, ret_nregs, regsize;
        ret_nregs = gfunc_sret(func_type, func_var, &ret_type,
                               &ret_align, &regsize);
        if (ret_nregs < 0) {
#ifdef TCC_TARGET_RISCV64
            arch_transfer_ret_regs(0);
#endif
        } else if (0 == ret_nregs) {
            /* if returning structure, must copy it to implicit
               first pointer arg location */
            type = *func_type;
            mk_pointer(&type);
            vset(&type, VT_LOCAL | VT_LVAL, func_vc);
            indir();
            vswap();
            /* copy structure value to pointer */
            vstore();
        } else {
            /* returning structure packed into registers */
            int size, addr, align, rc, n;
            size = type_size(func_type,&align);
            if (ret_nregs * regsize > size ||
		((align & (ret_align - 1))
                 && ((vtop->r & VT_VALMASK) < VT_CONST /* pointer to struct */
                     || (vtop->c.i & (ret_align - 1))
                     ))) {
		if (ret_nregs * regsize > size)
		    size = ret_nregs * regsize;
		if (ret_align > align)
		    align = ret_align;
#ifdef TCC_TARGET_TRIRV
                loc = TRI_ALIGN_DOWN(loc - size, align);
#else
                loc = (loc - size) & -align;
#endif
                addr = loc;
                type = *func_type;
                vset(&type, VT_LOCAL | VT_LVAL, addr);
                vswap();
                vstore();
                vpop();
                vset(&ret_type, VT_LOCAL | VT_LVAL, addr);
            }
            vtop->type = ret_type;
            rc = RC_RET(ret_type.t);
            //printf("struct return: n:%d t:%02x rc:%02x\n", ret_nregs, ret_type.t, rc);
            for (n = ret_nregs; --n > 0;) {
                vdup();
                gv(rc);
                vswap();
                incr_offset(regsize);
                /* We assume that when a structure is returned in multiple
                   registers, their classes are consecutive values of the
                   suite s(n) = 2^n */
                rc <<= 1;
            }
            gv(rc);
            vtop -= ret_nregs - 1;
        }
    } else {
        gv(RC_RET(func_type->t));
    }
    vtop--; /* NOT vpop() because on x86 it would flush the fp stack */
}
#endif

static void check_func_return(void)
{
    if ((func_vt.t & VT_BTYPE) == VT_VOID)
        return;
    if ((!strcmp(funcname, "main") || func_old)
        && (func_vt.t & VT_BTYPE) == VT_INT) {
        /* main returns 0 by default */
        vpushi(0);
        gfunc_return(&func_vt);
    } else {
        tcc_warning("function might return no value: '%s'", funcname);
    }
}

/* ------------------------------------------------------------------------- */
/* switch/case */

#ifdef TCC_TARGET_TRIRV
/* P2a：case 值统一到 40-trit raw 域。小常量走 value64 后规范成
 * raw（负值 = 3^40+v）；BIGLIT 直接取侧表 raw。比较按 switch 类型
 * 做 40-trit 有/无符号解释，range 合并用模 3^40 的 next。 */
static tri_i128 tri_case_signed(tri_u128 q);
static tri_u128 tri_case_raw_from_u64(uint64_t v, int t)
{
    if (!(t & VT_UNSIGNED) && (int64_t)v < 0)
        return tri_u128_add(TRI_WORD_MOD,
                            tri_u128_from_i64((int64_t)v));
    return tri_u128_from_u64(v);
}

static tri_u128 tri_case_expr(int t, int *bigp, int64_t *v64p)
{
    tri_u128 q;
    expr_const1();
    if ((vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM | VT_NONCONST)) != VT_CONST)
        expect("constant expression");
    *bigp = (vtop->r & VT_BIGLIT) != 0;
    if (*bigp) {
        q = tri_biglit_get((int)vtop->c.i);
        *v64p = tri_u128_to_i64(q);     /* big 路径只用于 q；v 不参与 */
    } else {
        uint64_t v = value64(vtop->c.i, t);
        /* raw 按操作数自身符号性解释：u64 大常量（2^63..3^40，CULLONG）
           的 c.i 位模式即 raw；有符号常量 c.i 是原生值 → MOD+v 映回 raw。
           按 switch 类型解释会把 ULL 大常量误当巨大负数（实证 q=5.87e18）。 */
        if (vtop->type.t & VT_UNSIGNED)
            q = tri_u128_from_u64(v);
        else
            q = tri_case_raw_from_u64(v, t);
        /* v64p 给 legacy gcase 的 vpush64：必须是 switch 类型下的原生值。
           u64 大常量（2^63..3^40，操作数无符号）按 word 语义取原生
           w-3^40；否则按操作数符号映射（tri_fold_raw + tri_case_signed）。 */
        if (t & VT_UNSIGNED)
            *v64p = (int64_t)v;
        else {
            tri_u128 nn = (vtop->type.t & VT_UNSIGNED)
                ? tri_u128_from_u64(v)
                : tri_fold_raw((int64_t)v);
            *v64p = tri_u128_to_i64(tri_case_signed(nn));
        }
    }
    vpop();
    return q;
}

static void tri_vpush_case_raw(tri_u128 q, int t)
{
    CType ty = {0};
    CValue c;
    ty.ref = NULL;
    ty.t = t;
    c.i = tri_biglit_add(q);
    vsetc(&ty, VT_CONST | VT_BIGLIT, &c);
}

static tri_i128 tri_case_signed(tri_u128 q)
{
    return tri_u128_cmpu(q, TRI_HALF_X) > 0
         ? tri_u128_sub(q, TRI_WORD_MOD) : q;
}

static int tri_case_cmpq(tri_u128 a, tri_u128 b)
{
    if (cur_switch->sv.type.t & VT_UNSIGNED)
        return tri_u128_cmpu(a, b);
    return tri_u128_cmps(tri_case_signed(a), tri_case_signed(b));
}

static tri_u128 tri_case_next(tri_u128 q)
{
    tri_u128 n = tri_u128_add(q, tri_u128_from_u64(1));
    return tri_u128_eq(n, TRI_WORD_MOD) ? tri_u128_make(0, 0) : n;
}

static int case_cmp_qs(const void *pa, const void *pb)
{
    return tri_case_cmpq((*(struct case_t**)pa)->q1,
                         (*(struct case_t**)pb)->q1);
}

static void case_sort(struct switch_t *sw)
{
    struct case_t **p;
    if (sw->n < 2)
        return;
    /* 插入排序：guest 运行时 qsort 在 binary_c profile 下不稳定，
       且 case 数量小。 */
    {
        int i, j;
        for (i = 1; i < sw->n; i++) {
            struct case_t *tmp = sw->p[i];
            j = i;
            while (j > 0 && tri_case_cmpq(sw->p[j - 1]->q1, tmp->q1) > 0) {
                sw->p[j] = sw->p[j - 1];
                j--;
            }
            sw->p[j] = tmp;
        }
    }
    p = sw->p;
    while (p < sw->p + sw->n - 1) {
        if (tri_case_cmpq(p[0]->q2, p[1]->q1) >= 0) {
            int l1 = p[0]->line, l2 = p[1]->line;
            /* using special format "%i:..." to show specific line */
            tcc_error("%i:duplicate case value", l1 > l2 ? l1 : l2);
        } else if (tri_u128_eq(tri_case_next(p[0]->q2), p[1]->q1) &&
                   p[0]->ind == p[1]->ind) {
            /* treat "case 1: case 2: case 3:" like "case 1 ... 3:" */
            p[1]->q1 = p[0]->q1;
            p[1]->b1 = p[0]->b1;
            p[1]->v1 = p[0]->v1;
            tcc_free(p[0]);
            memmove(p, p + 1, (--sw->n - (p - sw->p)) * sizeof *p);
        } else
            ++p;
    }
}
#else
static int case_cmp(uint64_t a, uint64_t b)
{
    if (cur_switch->sv.type.t & VT_UNSIGNED)
        return a < b ? -1 : a > b;
    else
        return (int64_t)a < (int64_t)b ? -1 : (int64_t)a > (int64_t)b;
}

static int case_cmp_qs(const void *pa, const void *pb)
{
    return case_cmp((*(struct case_t**)pa)->v1, (*(struct case_t**)pb)->v1);
}

static void case_sort(struct switch_t *sw)
{
    struct case_t **p;
    if (sw->n < 2)
        return;
    qsort(sw->p, sw->n, sizeof *sw->p, case_cmp_qs);
    p = sw->p;
    while (p < sw->p + sw->n - 1) {
        if (case_cmp(p[0]->v2, p[1]->v1) >= 0) {
            int l1 = p[0]->line, l2 = p[1]->line;
            /* using special format "%i:..." to show specific line */
            tcc_error("%i:duplicate case value", l1 > l2 ? l1 : l2);
        } else if (p[0]->v2 + 1 == p[1]->v1 && p[0]->ind == p[1]->ind) {
            /* treat "case 1: case 2: case 3:" like "case 1 ... 3:" */
            p[1]->v1 = p[0]->v1;
            tcc_free(p[0]);
            memmove(p, p + 1, (--sw->n - (p - sw->p)) * sizeof *p);
        } else
            ++p;
    }
}
#endif

static int gcase(struct case_t **base, int len, int dsym)
{
    struct case_t *p;
    int t, l2, e;

    t = vtop->type.t & VT_BTYPE;
    if (t != VT_LLONG)
        t = VT_INT;
    while (len) {
        /* binary search while len > 8, else linear */
        l2 = len > 8 ? len/2 : 0;
        p = base[l2];
#ifdef TCC_TARGET_TRIRV
        vdup();
        if (p->b2)
            tri_vpush_case_raw(p->q2, t);
        else
            vpush64(t, p->v2);
        if (l2 == 0 && (p->b1 || p->b2 ? tri_u128_eq(p->q1, p->q2) : p->v1 == p->v2)) {
            gen_op(TOK_EQ); /* jmp to case when equal */
            gsym_addr(gvtst(0, 0), p->ind);
        } else {
            /* case v1 ... v2 */
            gen_op(TOK_GT); /* jmp over when > V2 */
            if (len == 1) /* last case test jumps to default when false */
                dsym = gvtst(0, dsym), e = 0;
            else
                e = gvtst(0, 0);
            vdup();
            if (p->b1)
                tri_vpush_case_raw(p->q1, t);
            else
                vpush64(t, p->v1);
            gen_op(TOK_GE); /* jmp to case when >= V1 */
            gsym_addr(gvtst(0, 0), p->ind);
            dsym = gcase(base, l2, dsym);
            gsym(e);
        }
#else
        vdup(), vpush64(t, p->v2);
        if (l2 == 0 && p->v1 == p->v2) {
            gen_op(TOK_EQ); /* jmp to case when equal */
            gsym_addr(gvtst(0, 0), p->ind);
        } else {
            /* case v1 ... v2 */
            gen_op(TOK_GT); /* jmp over when > V2 */
            if (len == 1) /* last case test jumps to default when false */
                dsym = gvtst(0, dsym), e = 0;
            else
                e = gvtst(0, 0);
            vdup(), vpush64(t, p->v1);
            gen_op(TOK_GE); /* jmp to case when >= V1 */
            gsym_addr(gvtst(0, 0), p->ind);
            dsym = gcase(base, l2, dsym);
            gsym(e);
        }
#endif
        ++l2, base += l2, len -= l2;
    }
    /* jump automagically will suppress more jumps */
    return gjmp(dsym);
}

static void end_switch(void)
{
    struct switch_t *sw = cur_switch;
    dynarray_reset(&sw->p, &sw->n);
    cur_switch = sw->prev;
    tcc_free(sw);
}

/* ------------------------------------------------------------------------- */
/* __attribute__((cleanup(fn))) */

/* protect symbol lvalues from further modification  */
static void save_lvalues(void)
{
    SValue *sv = vtop;
    while (sv >= vstack) {
        if (sv->sym && (sv->r & VT_LVAL)) {
            int align, size = type_size(&sv->type, &align);
            int r2, l = get_temp_local_var(size, align, &r2);
            vset(&sv->type, VT_LOCAL | VT_LVAL, l), vtop->r2 = r2;
            vpushv(sv), *sv = vtop[-1], vstore(), --vtop;
        }
        --sv;
    }
}

static void try_call_scope_cleanup(Sym *stop)
{
    Sym *cls = cur_scope->cl.s;
    for (; cls != stop; cls = cls->next) {
	Sym *fs = cls->cleanup_func;
	Sym *vs = cls->cleanup_sym;
	save_lvalues();
	vpushsym(&fs->type, fs);
	vset(&vs->type, vs->r, vs->c);
	vtop->sym = vs;
        mk_pointer(&vtop->type);
	gaddrof();
	gfunc_call(1);
    }
}


static void try_call_cleanup_goto(Sym *cleanupstate)
{
    Sym *oc, *cc;
    int ocd, ccd;

    if (!cur_scope->cl.s)
	return;

    /* search NCA of both cleanup chains given parents and initial depth */
    ocd = cleanupstate ? cleanupstate->v & ~SYM_FIELD : 0;
    for (ccd = cur_scope->cl.n, oc = cleanupstate; ocd > ccd; --ocd, oc = oc->next)
      ;
    for (cc = cur_scope->cl.s; ccd > ocd; --ccd, cc = cc->next)
      ;
    for (; cc != oc; cc = cc->next, oc = oc->next, --ccd)
      ;

    try_call_scope_cleanup(cc);
}

/* call 'func' for each __attribute__((cleanup(func))) */
static void block_cleanup(struct scope *o)
{
    int jmp = 0;
    Sym *g, **pg;
    for (pg = &pending_gotos; (g = *pg) && g->c > o->cl.n;) {
        if (g->cleanup_label->r & LABEL_FORWARD) {
            Sym *pcl = g->next;
            if (!jmp)
                jmp = gjmp(0);
            gsym(pcl->jnext);
            try_call_scope_cleanup(o->cl.s);
            pcl->jnext = gjmp(0);
            if (!o->cl.n)
                goto remove_pending;
            g->c = o->cl.n;
            pg = &g->prev;
        } else {
    remove_pending:
            *pg = g->prev;
            sym_free(g);
        }
    }
    gsym(jmp);
    try_call_scope_cleanup(o->cl.s);
}

/* ------------------------------------------------------------------------- */
/* VLA */

static void vla_restore(int loc)
{
    if (loc)
        gen_vla_sp_restore(loc);
}

static void vla_leave(struct scope *o)
{
    struct scope *c = cur_scope, *v = NULL;
    for (; c != o && c; c = c->prev)
      if (c->vla.num)
        v = c;
    if (v)
      vla_restore(v->vla.locorig);
}

/* ------------------------------------------------------------------------- */
/* local scopes */

static void new_scope(struct scope *o)
{
    /* copy and link previous scope */
    *o = *cur_scope;
    o->prev = cur_scope;
    cur_scope = o;
    cur_scope->vla.num = 0;
    cur_scope->vla.topslot = 0;

    /* record local declaration stack position */
    o->lstk = local_stack;
    o->llstk = local_label_stack;
    ++local_scope;
}

static void prev_scope(struct scope *o, int is_expr)
{
    vla_leave(o->prev);

    if (o->cl.s != o->prev->cl.s)
        block_cleanup(o->prev);

    if (debug_modes)
        tcc_debug_end_scope(o->lstk, !is_expr);

    /* pop locally defined labels */
    label_pop(&local_label_stack, o->llstk, is_expr);

    /* In the is_expr case (a statement expression is finished here),
       vtop might refer to symbols on the local_stack.  Either via the
       type or via vtop->sym.  We can't pop those nor any that in turn
       might be referred to.  To make it easier we don't roll back
       any symbols in that case; some upper level call to block() will
       do that.  We do have to remove such symbols from the lookup
       tables, though.  sym_pop will do that.  */

    /* pop locally defined symbols */
    sym_pop(&local_stack, o->lstk, is_expr);
    cur_scope = o->prev;
    --local_scope;
}

/* leave a scope via break/continue(/goto) */
static void leave_scope(struct scope *o)
{
    if (!o)
        return;
    try_call_scope_cleanup(o->cl.s);
    vla_leave(o);
}

/* short versiona for scopes with 'if/do/while/switch' which can
   declare only types (of struct/union/enum) */
static void new_scope_s(struct scope *o)
{
    o->lstk = local_stack;
    ++local_scope;
}

static void prev_scope_s(struct scope *o)
{
    sym_pop(&local_stack, o->lstk, 0);
    --local_scope;
}

/* ------------------------------------------------------------------------- */
/* call block from 'for do while' loops */

static void lblock(int *bsym, int *csym)
{
    struct scope *lo = loop_scope, *co = cur_scope;
    int *b = co->bsym, *c = co->csym;
    if (csym) {
        co->csym = csym;
        loop_scope = co;
    }
    co->bsym = bsym;
    block(0);
    co->bsym = b;
    if (csym) {
        co->csym = c;
        loop_scope = lo;
    }
}

/* c2y if/switch declaration */
static void gexpr_decl(void)
{
    int v = decl(VT_JMP);
    if (v > 1 && tok != ';') {
        Sym *s = sym_find(v);
        vset(&s->type, s->r, (s->r & VT_SYM) ? 0 : s->c);
        vtop->sym = s;
    } else {
        if (v)
            skip(';');
        gexpr();
    }
}

static void block(int flags)
{
    int a, b, c, d, e, t;
    struct scope o;
    Sym *s;

again:
    if (pending_fallthrough) {
        if (tok != TOK_CASE && tok != TOK_DEFAULT)
            tcc_warning("attribute 'fallthrough' not preceding a case label"
                        " or default label");
        pending_fallthrough = 0;
    }
    t = tok;
    /* If the token carries a value, next() might destroy it. Only with
       invalid code such as f(){"123"4;} */
    if (TOK_HAS_VALUE(t))
        goto expr;
    next();

    if (debug_modes)
        tcc_tcov_check_line (tcc_state, 0), tcc_tcov_block_begin (tcc_state);

    if (t == TOK_IF) {
        new_scope_s(&o);
        skip('(');
        gexpr_decl();
        a = gvtst(1, 0);
        skip(')');
        block(0);
        if (tok == TOK_ELSE) {
            d = gjmp(0);
            gsym(a);
            next();
            block(0);
            gsym(d); /* patch else jmp */
        } else {
            gsym(a);
        }
        prev_scope_s(&o);

    } else if (t == TOK_WHILE) {
        new_scope_s(&o);
        d = gind();
        skip('(');
        gexpr();
        a = gvtst(1, 0);
        skip(')');
        b = 0;
        lblock(&a, &b);
        gjmp_addr(d);
        gsym_addr(b, d);
        gsym(a);
        prev_scope_s(&o);

    } else if (t == '{') {
        if (debug_modes)
            tcc_debug_stabn(tcc_state, N_LBRAC, ind - func_ind);
        new_scope(&o);

        /* handle local labels declarations */
        while (tok == TOK_LABEL) {
            do {
                next();
                if (tok < TOK_UIDENT)
                    expect("label identifier");
                label_push(&local_label_stack, tok, LABEL_DECLARED);
                next();
            } while (tok == ',');
            skip(';');
        }

        while (tok != '}') {
	    decl(VT_LOCAL);
            if (tok != '}') {
                block(flags | STMT_COMPOUND);
            }
        }

        prev_scope(&o, flags & STMT_EXPR);
        if (debug_modes)
            tcc_debug_stabn(tcc_state, N_RBRAC, ind - func_ind);
        if (local_scope)
            next();
        else if (!nocode_wanted)
            check_func_return();

    } else if (t == TOK_RETURN) {
        b = (func_vt.t & VT_BTYPE) != VT_VOID;
        if (tok != ';') {
            gexpr();
            if (b) {
                gen_assign_cast(&func_vt);
            } else {
                if (vtop->type.t != VT_VOID)
                    tcc_warning("void function returns a value");
                vtop--;
            }
        } else if (b && func_old && (func_vt.t & VT_BTYPE) == VT_INT) {
            vpushi(0);
        } else if (b) {
            tcc_warning("'return' with no value");
            b = 0;
        }
        leave_scope(root_scope);
        if (b)
            gfunc_return(&func_vt);
        skip(';');
        /* jump unless last stmt in top-level block */
        if (tok != '}' || local_scope != 1)
            rsym = gjmp(rsym);
        if (debug_modes)
	    tcc_tcov_block_end (tcc_state, -1);
        CODE_OFF();

    } else if (t == TOK_BREAK) {
        /* compute jump */
        if (!cur_scope->bsym)
            tcc_error("cannot break");
        if (cur_switch && cur_scope->bsym == cur_switch->bsym)
            leave_scope(cur_switch->scope);
        else
            leave_scope(loop_scope);
        *cur_scope->bsym = gjmp(*cur_scope->bsym);
        skip(';');

    } else if (t == TOK_CONTINUE) {
        /* compute jump */
        if (!cur_scope->csym)
            tcc_error("cannot continue");
        leave_scope(loop_scope);
        *cur_scope->csym = gjmp(*cur_scope->csym);
        skip(';');

    } else if (t == TOK_FOR) {
        new_scope(&o);

        skip('(');
        if (tok != ';') {
            /* c99 for-loop init decl? */
            if (!decl(VT_JMP)) {
                /* no, regular for-loop init expr */
                gexpr();
                vpop();
            }
        }
        skip(';');
        a = b = 0;
        c = d = gind();
        if (tok != ';') {
            gexpr();
            a = gvtst(1, 0);
        }
        skip(';');
        if (tok != ')') {
            e = gjmp(0);
            d = gind();
            gexpr();
            vpop();
            gjmp_addr(c);
            gsym(e);
        }
        skip(')');
        lblock(&a, &b);
        gjmp_addr(d);
        gsym_addr(b, d);
        gsym(a);
        prev_scope(&o, 0);

    } else if (t == TOK_DO) {
        new_scope_s(&o);
        a = b = 0;
        d = gind();
        lblock(&a, &b);
        gsym(b);
        skip(TOK_WHILE);
        skip('(');
	gexpr();
        c = gvtst(0, 0);
        skip(')');
        skip(';');
	gsym_addr(c, d);
        gsym(a);
        prev_scope_s(&o);

    } else if (t == TOK_SWITCH) {
        struct switch_t *sw;

        sw = tcc_mallocz(sizeof *sw);
        sw->bsym = &a;
        sw->scope = cur_scope;
        sw->prev = cur_switch;
        sw->nocode_wanted = nocode_wanted;
        cur_switch = sw;

        new_scope_s(&o);
        skip('(');
        gexpr_decl();
        if (!is_integer_btype(vtop->type.t & VT_BTYPE))
            tcc_error("switch value not an integer");
        skip(')');
        sw->sv = *vtop--; /* save switch value */
        a = 0;
        b = gjmp(0); /* jump to first case */
        lblock(&a, NULL);
        a = gjmp(a); /* add implicit break */
        /* case lookup */
        gsym(b);
        prev_scope_s(&o);
        if (sw->nocode_wanted)
            goto skip_switch;
        case_sort(sw);
        sw->bsym = NULL; /* marker for 32bit:gen_opl() */
        vpushv(&sw->sv);
        gv(RC_INT);
        d = gcase(sw->p, sw->n, 0);
        vpop();
        if (sw->def_sym)
            gsym_addr(d, sw->def_sym);
        else
            gsym(d);
    skip_switch:
        /* break label */
        gsym(a);
        end_switch();

    } else if (t == TOK_CASE) {
        struct case_t *cr;
        if (!cur_switch)
            expect("switch");
        cr = tcc_malloc(sizeof(struct case_t));
        dynarray_add(&cur_switch->p, &cur_switch->n, cr);
        t = cur_switch->sv.type.t;
#ifdef TCC_TARGET_TRIRV
        {
            int bb;
            int64_t vv;
            cr->q1 = cr->q2 = tri_case_expr(t, &bb, &vv);
            cr->b1 = cr->b2 = bb;
            cr->v1 = cr->v2 = vv;
        }
        if (tok == TOK_DOTS && gnu_ext) {
            int bb;
            int64_t vv;
            next();
            cr->q2 = tri_case_expr(t, &bb, &vv);
            cr->b2 = bb;
            cr->v2 = vv;
            if (tri_case_cmpq(cr->q2, cr->q1) < 0)
                tcc_warning("empty case range");
        }
#else
        cr->v1 = cr->v2 = value64(expr_const64(), t);
        if (tok == TOK_DOTS && gnu_ext) {
            next();
            cr->v2 = value64(expr_const64(), t);
            if (case_cmp(cr->v2, cr->v1) < 0)
                tcc_warning("empty case range");
        }
#endif
        /* case and default are unreachable from a switch under nocode_wanted */
        if (!cur_switch->nocode_wanted)
            cr->ind = gind();
        cr->line = file->line_num;
        skip(':');
        goto block_after_label;

    } else if (t == TOK_DEFAULT) {
        if (!cur_switch)
            expect("switch");
        if (cur_switch->def_sym)
            tcc_error("too many 'default'");
        cur_switch->def_sym = cur_switch->nocode_wanted ? -1 : gind();
        skip(':');
        goto block_after_label;

    } else if (t == TOK_GOTO) {
        vla_restore(cur_scope->vla.locorig);
        if (tok == '*' && gnu_ext) {
            /* computed goto */
            next();
            gexpr();
            if ((vtop->type.t & VT_BTYPE) != VT_PTR)
                expect("pointer");
            ggoto();

        } else if (tok >= TOK_UIDENT) {
	    s = label_find(tok);
	    /* put forward definition if needed */
            if (!s)
              s = label_push(&global_label_stack, tok, LABEL_FORWARD);
            else if (s->r == LABEL_DECLARED)
              s->r = LABEL_FORWARD;

	    if (s->r & LABEL_FORWARD) {
		/* start new goto chain for cleanups, linked via label->next */
		if (cur_scope->cl.s && !nocode_wanted) {
                    sym_push2(&pending_gotos, SYM_FIELD, 0, cur_scope->cl.n);
                    pending_gotos->cleanup_label = s;
                    s = sym_push2(&s->next, SYM_FIELD, 0, 0);
                    pending_gotos->next = s;
                }
		s->jnext = gjmp(s->jnext);
	    } else {
		try_call_cleanup_goto(s->cleanupstate);
		gjmp_addr(s->jind);
	    }
	    next();

        } else {
            expect("label identifier");
        }
        skip(';');

    } else if (t == TOK_ASM1 || t == TOK_ASM2 || t == TOK_ASM3) {
        asm_instr();

    } else {
        if (tok == ':' && t >= TOK_UIDENT) {
            /* label case */
	    next();
            s = label_find(t);
            if (s) {
                if (s->r == LABEL_DEFINED)
                    tcc_error("duplicate label '%s'", get_tok_str(s->v, NULL));
                s->r = LABEL_DEFINED;
		if (s->next) {
		    Sym *pcl; /* pending cleanup goto */
		    for (pcl = s->next; pcl; pcl = pcl->prev)
		      gsym(pcl->jnext);
		    sym_pop(&s->next, NULL, 0);
		} else
		  gsym(s->jnext);
            } else {
                s = label_push(&global_label_stack, t, LABEL_DEFINED);
            }
            s->jind = gind();
            s->cleanupstate = cur_scope->cl.s;

    block_after_label:
            /* Accept attributes after labels (e.g. 'unused') */
            parse_attribute(NULL);

            if (debug_modes)
                tcc_tcov_reset_ind(tcc_state);
            vla_restore(cur_scope->vla.loc);

            if (tok != '}') {
                if (0 == (flags & STMT_COMPOUND))
                    goto again;
                /* C23: insert implicit null-statement whithin compound statement */
            } else {
                /* we accept this, but it is a mistake */
                tcc_warning_c(warn_all)("deprecated use of label at end of compound statement");
            }
        } else {
            /* expression case */
            if (t != ';') {
                unget_tok(t);
    expr:
                if (flags & STMT_EXPR) {
                    vpop();
                    gexpr();
                } else {
                    int saved_discard = stmt_discard;
                    stmt_discard = 1;
                    pending_nodiscard = 0;
                    gexpr();
                    stmt_discard = saved_discard;
                    /* '(void)call()' is the idiom for discarding on purpose:
                       the cast leaves a void value, so it is not reported */
                    if (pending_nodiscard
                        && (vtop->type.t & VT_BTYPE) != VT_VOID)
                        tcc_warning("ignoring return value of '%s' declared"
                                    " with attribute 'nodiscard'",
                                    pending_nodiscard_name);
                    pending_nodiscard = 0;
                    pending_nodiscard_name = NULL;
                    vpop();
                }
                skip(';');
            }
        }
    }

    if (debug_modes)
        tcc_tcov_check_line (tcc_state, 0), tcc_tcov_block_end (tcc_state, 0);
}

/* This skips over a stream of tokens containing balanced {} and ()
   pairs, stopping at outer ',' ';' and '}' (or matching '}' if we started
   with a '{').  If STR then allocates and stores the skipped tokens
   in *STR.  This doesn't check if () and {} are nested correctly,
   i.e. "({)}" is accepted.  */
static void skip_or_save_block(TokenString **str)
{
    int braces = tok == '{';
    int level = 0;
    if (str)
      *str = tok_str_alloc();

    while (1) {
	int t = tok;
        if (level == 0
            && (t == ','
             || t == ';'
             || t == '}'
             || t == ')'
             || t == ']'))
             break;
	if (t == TOK_EOF) {
	     if (str || level > 0)
	       tcc_error("unexpected end of file");
	     else
	       break;
	}
	if (str)
	  tok_str_add_tok(*str);
	next();
	if (t == '{' || t == '(' || t == '[') {
	    level++;
	} else if (t == '}' || t == ')' || t == ']') {
	    level--;
	    if (level == 0 && braces && t == '}')
	      break;
	}
    }
    if (str)
	tok_str_add(*str, TOK_EOF);
}

#define EXPR_CONST 1
#define EXPR_ANY   2

static void parse_init_elem(int expr_type)
{
    int saved_global_expr;
    switch(expr_type) {
    case EXPR_CONST:
        /* compound literals must be allocated globally in this case */
        saved_global_expr = global_expr;
        global_expr = 1;
        expr_const1();
        global_expr = saved_global_expr;
        /* NOTE: symbols are accepted, as well as lvalue for anon symbols
	   (compound literals).  */
        if (((vtop->r & (VT_VALMASK | VT_LVAL)) != VT_CONST
             && ((vtop->r & (VT_SYM|VT_LVAL)) != (VT_SYM|VT_LVAL)
                 || vtop->sym->v < SYM_FIRST_ANOM))
#ifdef TCC_TARGET_PE
                 || ((vtop->r & VT_SYM) && vtop->sym->a.dllimport)
#endif
           )
            tcc_error("initializer element is not constant");
        break;
    case EXPR_ANY:
        expr_eq();
        break;
    }
}

#if 1
static void init_assert(init_params *p, int offset)
{
    if (p->sec ? !NODATA_WANTED && offset > p->sec->data_offset
               : !nocode_wanted && offset > p->local_offset)
        tcc_internal_error("initializer overflow");
}
#else
#define init_assert(sec, offset)
#endif

/* put zeros for variable based init */
static void init_putz(init_params *p, unsigned long c, int size)
{
    init_assert(p, c + size);
    if (p->sec) {
        /* nothing to do because globals are already set to zero */
    } else {
        vpush_helper_func(TOK_memset);
        vseti(VT_LOCAL, c);
        vpushi(0);
        vpushs(size);
#if defined TCC_TARGET_ARM && defined TCC_ARM_EABI
        vswap();  /* using __aeabi_memset(void*, size_t, int) */
#endif
        gfunc_call(3);
    }
}

#define DIF_FIRST     1
#define DIF_SIZE_ONLY 2
#define DIF_HAVE_ELEM 4
#define DIF_CLEAR     8
#define DIF_DIRTY     16

/* delete relocations for specified range c ... c + size. Unfortunatly
   in very special cases, relocations may occur unordered */
static void decl_design_delrels(Section *sec, int c, int size)
{
    ElfW_Rel *rel, *rel2, *rel_end;
    if (!sec || !sec->reloc)
        return;
    rel = rel2 = (ElfW_Rel*)sec->reloc->data;
    rel_end = (ElfW_Rel*)(sec->reloc->data + sec->reloc->data_offset);
    while (rel < rel_end) {
        if (rel->r_offset >= c && rel->r_offset < c + size) {
            sec->reloc->data_offset -= sizeof *rel;
        } else {
            if (rel2 != rel)
                memcpy(rel2, rel, sizeof *rel);
            ++rel2;
        }
        ++rel;
    }
}

static void decl_design_flex(init_params *p, Sym *ref, int index)
{
    if (ref == p->flex_array_ref) {
        if (index >= ref->c)
            ref->c = index + 1;
    } else if (ref->c < 0 && index >= 0)
        tcc_error("flexible array has zero size in this context");
}

/* t is the array or struct type. c is the array or struct
   address. cur_field is the pointer to the current
   field, for arrays the 'c' member contains the current start
   index.  'flags' is as in decl_initializer.
   'al' contains the already initialized length of the
   current container (starting at c).  This returns the new length of that.  */
static int decl_designator(init_params *p, CType *type, unsigned long c,
                           Sym **cur_field, int flags, int al)
{
    Sym *s, *f;
    int index, index_last, align, l, nb_elems, elem_size, chain = 0;
    unsigned long corig = c;

    elem_size = 0;
    nb_elems = 1;

    if (flags & DIF_HAVE_ELEM)
        goto no_designator;

    if (gnu_ext && tok >= TOK_UIDENT) {
        l = tok, next();
        if (tok == ':')
            goto struct_field;
        unget_tok(l);
    }

    /* NOTE: we only support ranges for last designator */
    while (nb_elems == 1 && (tok == '[' || tok == '.')) {
        if (tok == '[') {
            if (!(type->t & VT_ARRAY))
                expect("array type");
            next();
            index = index_last = expr_const();
            if (tok == TOK_DOTS && gnu_ext) {
                next();
                index_last = expr_const();
            }
            skip(']');
            s = type->ref;
            decl_design_flex(p, s, index_last);
            if (index < 0 || index_last >= s->c || index_last < index)
	        tcc_error("index exceeds array bounds or range is empty");
            if (cur_field)
		(*cur_field)->c = index_last;
            type = pointed_type(type);
            elem_size = type_size(type, &align);
            c += index * elem_size;
            nb_elems = index_last - index + 1;
        } else {
            int cumofs;
            next();
            l = tok;
        struct_field:
            next();
	    f = find_field(type, l, &cumofs);
            if (cur_field)
                *cur_field = f;
	    type = &f->type;
            c += cumofs;
        }
        cur_field = NULL;
        if (nb_elems == 1 && (tok == '[' || tok == '.')) {
            chain = 1;
            break;
        }
    }
    if (chain) {
        /* more designators follow: continue in the subobject as an
           elided list, so that following items fill it and then
           return to the next element of this container */
        elem_size = type_size(type, &align);
        if (!(flags & DIF_SIZE_ONLY) && c - corig < al)
            flags = (flags & ~DIF_CLEAR) | DIF_DIRTY;
        decl_initializer(p, type, c, flags & ~DIF_FIRST);
        c += elem_size;
        return c - corig > al ? c - corig : al;
    }
    if (!cur_field) {
        if (tok == '=') {
            next();
        } else if (!gnu_ext) {
	    expect("=");
        }
    } else {
    no_designator:
        if (type->t & VT_ARRAY) {
	    index = (*cur_field)->c;
            s = type->ref;
            decl_design_flex(p, s, index);
            if (index >= s->c)
                tcc_error("too many initializers");
            type = pointed_type(type);
            elem_size = type_size(type, &align);
            c += index * elem_size;
        } else {
            f = *cur_field;
	    /* Skip bitfield padding. Also with size 32 and 64. */
	    while (f && (f->v & SYM_FIRST_ANOM) &&
		   is_integer_btype(f->type.t & VT_BTYPE))
	        *cur_field = f = f->next;
            if (!f)
                tcc_error("too many initializers");
	    type = &f->type;
            c += f->c;
        }
    }

    if (!elem_size) /* for structs */
        elem_size = type_size(type, &align);

    /* Using designators the same element can be initialized more
       than once.  In that case we need to delete possibly already
       existing relocations. */
    if (!(flags & DIF_SIZE_ONLY) && (c - corig < al || (flags & DIF_DIRTY))) {
        decl_design_delrels(p->sec, c, elem_size * nb_elems);
        flags &= ~DIF_CLEAR; /* mark stack dirty too */
    }

    decl_initializer(p, type, c, flags & ~(DIF_FIRST | DIF_DIRTY));

    if (!(flags & DIF_SIZE_ONLY) && nb_elems > 1) {
        Sym aref = {0};
        CType t1 = {0};
        int i;
        if (p->sec || (type->t & VT_ARRAY)) {
            /* make init_putv/vstore believe it were a struct */
            aref.c = elem_size;
            t1.t = VT_STRUCT, t1.ref = &aref;
            type = &t1;
        }
        if (p->sec)
            vpush_ref(type, p->sec, c, elem_size);
        else
	    vset(type, VT_LOCAL|VT_LVAL, c);
        for (i = 1; i < nb_elems; i++) {
            vdup();
            init_putv(p, type, c + elem_size * i);
	}
        vpop();
    }

    c += nb_elems * elem_size;
    if (c - corig > al)
      al = c - corig;
    return al;
}

static void write_ldouble(unsigned char *d, void *s)
{
    //printf("long double %Lf\n", *(long double*)s);
#ifdef TCC_CROSS_TEST
    if (LDOUBLE_SIZE >= 10) {
        double b = *(long double*)s;
        s = &b;
#else
    if (sizeof (long double) == 8 && LDOUBLE_SIZE >= 10) {
#endif
        /* our 'long double' is a double really (_WIN32, __APPLE__) */
        uint64_t m = *(uint64_t*)s;
        int e = m >> 48;
        int f = e >> 4 & 0x7FF;
        m <<= 11;
        if (0 == f) {
            if (0 == m)
                goto set;
            for (f = 1; !(m & 1ULL<<63); --f)
                m <<= 1;
        }
        if (f == 0x7ff)
            f = 0x43FF;
        e = (e & 0x8000) | (f + 0x3C00);
        m |= 1ULL<<63;
    set:
    #if (defined TCC_TARGET_I386 || defined TCC_TARGET_X86_64)
        /* double -> extended */
        write64le(d, m);
        write16le(d+8, e);
    #elif LDOUBLE_SIZE == 16
        /* double -> quad */
        write64le(d+6, m << 1);
        write16le(d+14, e);
    #endif
        ;
    } else {
    #if LDOUBLE_SIZE == 8
        /* long double -> double */
        double b = *(long double*)s;
        memcpy(d, &b, 8);
    #elif (__i386__ || __x86_64__) && (defined TCC_TARGET_I386 || defined TCC_TARGET_X86_64)
        /* extended -> extended */
        memcpy(d, s, 10);
    #elif (__i386__ || __x86_64__) && (defined TCC_TARGET_ARM64 || defined TCC_TARGET_RISCV64)
        /* extended -> quad */
        uint64_t m = *(uint64_t*)s;
        int e = *(uint16_t*)((char*)s + 8);
        write64le(d+6, m << 1);
        write16le(d+14, e);
    #elif (__aarch64__ || __riscv) && (defined TCC_TARGET_I386 || defined TCC_TARGET_X86_64)
        /* quad -> extended */
        uint64_t m = read64le((char*)s + 6);
        int e = read16le((char*)s + 14);
        (e & 0x7fff) && (m & 1) && 0 == ++m && ++e;
        write64le(d, m >> 1 | ((e & 0x7fff) ? 1ULL<<63 : 0));
        write16le(d+8, e);
    #else
        /* unknown */
        if (sizeof (long double) == LDOUBLE_SIZE)
            memcpy(d, s, LDOUBLE_SIZE);
    #endif
    }
}

#if defined TCC_TARGET_TRIRV
/* TriRV 静态初值编码：40-trit 字 = 8 tryte base-243 LE（VM 字语义
   word = Σ tryte[i]·3^(5i)，raw 即位模式）。val 取 mod 3^40（负数 =
   3^40+v；3^40=12157665459056928801 < 2^64，仍走 __int128 保持统一路径）。
   坑实录：write32le/write64le 是 base-256——int g=1000 写 [232,3,0..]，
   VM 按位读出 961（exit 193≠232），只有初值 <243 时两种基数巧合一致，
   这正是旧 e2e（g=7/{10,20,30}）测不出的原因。 */
static void tri_write_word45(unsigned char *ptr, uint64_t uval, int uns)
{
    /* ADR-01 v2：3^40 < 2^64，无符号大常量（2^63..3^40）以 u64 位模式存于
       c.i；有符号常量 c.i 恒为规范有符号值。按符号选解释，raw = 值 mod 3^40。 */
    tri_u128 v;
    int k;
    if (uns)
      v = tri_u128_from_u64(uval);
    else {
      int64_t sv = (int64_t)uval;
      v = tri_u128_from_i64(sv);
      if (sv < 0)
        v = tri_u128_add(v, TRI_FOLD_MOD);
    }
    for (k = 0; k < 8; k++) {
        ptr[k] = (unsigned char)tri_u128_to_u64(
                     tri_u128_umod(v, tri_u128_from_u64(243)));
        v = tri_u128_udiv(v, tri_u128_from_u64(243));
    }
}

/* BIGLIT：值已在侧表里是 raw 40-trit 字，直接按 base-243 写 8 tryte。 */
static void tri_write_word45_u128(unsigned char *ptr, tri_u128 v)
{
    int k;
    for (k = 0; k < 8; k++) {
        ptr[k] = (unsigned char)tri_u128_to_u64(
                     tri_u128_umod(v, tri_u128_from_u64(243)));
        v = tri_u128_udiv(v, tri_u128_from_u64(243));
    }
}
/* short = 2 tryte = 10 trit，回绕在 3^10=59049（ternary-isa-design.md:430） */
static void tri_write_short10(unsigned char *ptr, int64_t val)
{
    unsigned v = (unsigned)(((val % 59049) + 59049) % 59049);
    ptr[0] = (unsigned char)(v % 243);
    ptr[1] = (unsigned char)((v / 243) % 243);
}
/* __tint2 = 4 tryte = 20 trit，回绕在 3^20=3486784401（2026-11-23 C2 方案 A） */
static void tri_write_tint2(unsigned char *ptr, int64_t val)
{
    tri_u128 v = tri_u128_from_i64(
        ((val % 3486784401LL) + 3486784401LL) % 3486784401LL);
    int k;
    for (k = 0; k < 4; k++) {
        ptr[k] = (unsigned char)tri_u128_to_u64(
                     tri_u128_umod(v, tri_u128_from_u64(243)));
        v = tri_u128_udiv(v, tri_u128_from_u64(243));
    }
}
#endif

/* store a value or an expression directly in global data or in local array */
static void init_putv(init_params *p, CType *type, unsigned long c)
{
    int bt;
    void *ptr;
    CType dtype = {0};
    int size, align;
    Section *sec = p->sec;
    uint64_t val;
#ifdef TCC_TARGET_TRIRV
    int biginit = 0;
    tri_u128 biginitv = tri_u128_make(0, 0);
#endif

    dtype = *type;
    dtype.t &= ~VT_CONSTANT; /* need to do that to avoid false warning */

    size = type_size(type, &align);
    if (type->t & VT_BITFIELD)
        size = (BIT_POS(type->t) + BIT_SIZE(type->t) + 7) / 8;
    init_assert(p, c + size);

    if (sec) {
        /* XXX: not portable */
        /* XXX: generate error if incorrect relocation */
        gen_assign_cast(&dtype);
        bt = type->t & VT_BTYPE;

        if ((vtop->r & VT_SYM)
            && bt != VT_PTR
#if PTR_SIZE == 8 || defined TCC_TARGET_TRIRV
            && (bt != VT_LLONG       /* TriRV：8-tryte 符号指针初值合法（VT_LLONG 同宽） */
#else
            && (bt != (PTR_SIZE == 8 ? VT_LLONG : VT_INT)
#endif
                || (type->t & VT_BITFIELD))
            && !((vtop->r & VT_CONST) && vtop->sym->v >= SYM_FIRST_ANOM)
            )
            tcc_error("initializer element is not computable at load time");

        if (NODATA_WANTED) {
            vtop--;
            return;
        }

        ptr = sec->data + c;
#ifdef TCC_TARGET_TRIRV
        biginit = (vtop->r & VT_BIGLIT) && (vtop->r & VT_VALMASK) == VT_CONST;
        if (biginit)
            biginitv = tri_biglit_get((int)vtop->c.i);
#endif
        val = vtop->c.i;

	if ((vtop->r & (VT_SYM|VT_CONST)) == (VT_SYM|VT_CONST)
            && vtop->sym->v >= SYM_FIRST_ANOM
            && ((vtop->r & VT_LVAL) /* compound literal */
                || bt == VT_STRUCT /* designator */
                )) {
	    /* memcpy stuff over.  */
	    Section *ssec;
	    ElfSym *esym;
	    ElfW_Rel *rel;
	    esym = elfsym(vtop->sym);
	    ssec = tcc_state->sections[esym->st_shndx];
	    memmove (ptr, ssec->data + esym->st_value + (int)vtop->c.i, size);
	    if (ssec->reloc) {
		/* We need to copy over all memory contents, and that
		   includes relocations.  Use the fact that relocs are
		   created it order, so look from the end of relocs
		   until we hit one before the copied region.  */
                unsigned long relofs = ssec->reloc->data_offset;
		while (relofs >= sizeof(*rel)) {
                    relofs -= sizeof(*rel);
                    rel = (ElfW_Rel*)(ssec->reloc->data + relofs);
		    if (rel->r_offset >= esym->st_value + size)
		      continue;
		    if (rel->r_offset < esym->st_value)
		      break;
		    put_elf_reloca(symtab_section, sec,
				   c + rel->r_offset - esym->st_value,
				   ELFW(R_TYPE)(rel->r_info),
				   ELFW(R_SYM)(rel->r_info),
#if PTR_SIZE == 8 || defined TCC_TARGET_TRIRV
				   rel->r_addend    /* TriRV 走 64-bit 类（Elf64_Rela），addend 必须保留 */
#else
				   0
#endif
				  );
		}
	    }
	} else {
            if (type->t & VT_BITFIELD) {
                int bit_pos, bit_size, bits, n;
                unsigned char *p, v, m;
                bit_pos = BIT_POS(vtop->type.t);
                bit_size = BIT_SIZE(vtop->type.t);
                p = (unsigned char*)ptr + (bit_pos >> 3);
                bit_pos &= 7, bits = 0;
                while (bit_size) {
                    n = 8 - bit_pos;
                    if (n > bit_size)
                        n = bit_size;
                    v = val >> bits << bit_pos;
                    m = ((1 << n) - 1) << bit_pos;
                    *p = (*p & ~m) | (v & m);
                    bits += n, bit_size -= n, bit_pos = 0, ++p;
                }
            } else
            switch(bt) {
	    case VT_BOOL:
#ifdef TCC_TARGET_TRIRV
                *(char *)ptr = biginit ? !tri_u128_is_zero(biginitv) : (val != 0);
#else
		*(char *)ptr = val != 0;
#endif
                break;
	    case VT_BYTE:
#if defined TCC_TARGET_TRIRV
                if (biginit)
                    *(unsigned char *)ptr = (unsigned char)tri_u128_to_u64(tri_u128_umod(biginitv, tri_u128_from_u64(243)));
                else
                    *(unsigned char *)ptr = (unsigned char)(((val % 243) + 243) % 243); /* 1 tryte，mod-243 与 LB 符号扩展兼容 */
#else
		*(char *)ptr = val;
#endif
		break;
	    case VT_SHORT:
#if defined TCC_TARGET_TRIRV
                if (biginit) {
                    tri_u128 v = tri_u128_umod(biginitv,
                                               tri_u128_from_u64(59049));
                    ((unsigned char *)ptr)[0] = (unsigned char)tri_u128_to_u64(
                        tri_u128_umod(v, tri_u128_from_u64(243)));
                    ((unsigned char *)ptr)[1] = (unsigned char)tri_u128_to_u64(
                        tri_u128_umod(tri_u128_udiv(v, tri_u128_from_u64(243)),
                                      tri_u128_from_u64(243)));
                } else
                    tri_write_short10(ptr, val);
#else
                write16le(ptr, val);
#endif
		break;
	    case VT_FLOAT:
#if defined TCC_TARGET_TRIRV
                {   /* TF40 raw base-243（8 tryte；常量池由 gv 的浮点路径分配） */
                    double dv = vtop->c.f; tri_u128 raw = tri_tf40_raw(dv); int fk;
                    for (fk = 0; fk < 8; fk++) {
                        ((unsigned char *)ptr)[fk] = (unsigned char)tri_u128_to_u64(
                            tri_u128_umod(raw, tri_u128_from_u64(243)));
                        raw = tri_u128_udiv(raw, tri_u128_from_u64(243));
                    }
                }
		break;
#endif
                write32le(ptr, val);
		break;
	    case VT_DOUBLE:
#if defined TCC_TARGET_TRIRV
                {   double dv = vtop->c.d; tri_u128 raw = tri_tf40_raw(dv); int fk;
                    for (fk = 0; fk < 8; fk++) {
                        ((unsigned char *)ptr)[fk] = (unsigned char)tri_u128_to_u64(
                            tri_u128_umod(raw, tri_u128_from_u64(243)));
                        raw = tri_u128_udiv(raw, tri_u128_from_u64(243));
                    } }
		break;
#endif
                write64le(ptr, val);
		break;
	    case VT_LDOUBLE:
#if defined TCC_TARGET_TRIRV
                {   double dv = (double)vtop->c.ld; tri_u128 raw = tri_tf40_raw(dv); int fk;
                    for (fk = 0; fk < 8; fk++) {
                        ((unsigned char *)ptr)[fk] = (unsigned char)tri_u128_to_u64(
                            tri_u128_umod(raw, tri_u128_from_u64(243)));
                        raw = tri_u128_udiv(raw, tri_u128_from_u64(243));
                    } }
		break;
#endif
                write_ldouble(ptr, &vtop->c.ld);
		break;

#if PTR_SIZE == 8 || defined TCC_TARGET_TRIRV
            /* intptr_t may need a reloc too, see tcctest.c:relocation_test() */
	    case VT_LLONG:
	    case VT_PTR:
	        if (vtop->r & VT_SYM)
	          greloca(sec, vtop->sym, c, R_DATA_PTR, val);
#if defined TCC_TARGET_TRIRV
	        else if (biginit)
	          tri_write_word45_u128(ptr, biginitv);
	        else
	          tri_write_word45(ptr, val, type->t & VT_UNSIGNED);
#else
	        else
	          write64le(ptr, val);
#endif
	        break;
            case VT_INT:
#if defined TCC_TARGET_TRIRV
                if (biginit)
                  tri_write_word45_u128(ptr, biginitv);
                else if (IS_BINCHAR(type->t)) {
                  unsigned bv = (unsigned)val & 255;
                  unsigned char *bp = (unsigned char *)ptr;
                  bp[0] = (unsigned char)(bv % 243);
                  bp[1] = (unsigned char)((bv / 243) % 243);
                }
                else if ((type->t & VT_TINT2) && !IS_TRITN(type->t))
                  tri_write_tint2(ptr, val);   /* __tint2：4 tryte，mod 3^20（C2 方案 A） */
                else
                  tri_write_word45(ptr, val, type->t & VT_UNSIGNED);
#else
                write32le(ptr, val);
#endif
                break;
#else
	    case VT_LLONG:
                write64le(ptr, val);
                break;
            case VT_PTR:
            case VT_INT:
	        if (vtop->r & VT_SYM)
	          greloc(sec, vtop->sym, c, R_DATA_PTR);
	        write32le(ptr, val);
	        break;
#endif
	    default:
                //tcc_internal_error("unexpected type");
                break;
	    }
	}
        vtop--;
    } else {
        vset(&dtype, VT_LOCAL|VT_LVAL, c);
        vswap();
        vstore();
        vpop();
    }
}

/* 't' contains the type and storage info. 'c' is the offset of the
   object in section 'sec'. If 'sec' is NULL, it means stack based
   allocation. 'flags & DIF_FIRST' is true if array '{' must be read (multi
   dimension implicit array init handling). 'flags & DIF_SIZE_ONLY' is true if
   size only evaluation is wanted (only for arrays). */
static void decl_initializer(init_params *p, CType *type, unsigned long c, int flags)
{
    int len, n, no_oblock, i;
    int size1, align1;
    Sym *s, *f;
    Sym indexsym;
    CType *t1 = NULL;   /* struct 初值走 goto do_init_list，t1 未被赋值 */

    /* generate line number info */
    if (debug_modes && !(flags & DIF_SIZE_ONLY) && !p->sec)
        tcc_debug_line(tcc_state), tcc_tcov_check_line (tcc_state, 1);

    if (!(flags & DIF_HAVE_ELEM) && tok != '{' &&
	/* In case of strings we have special handling for arrays, so
	   don't consume them as initializer value (which would commit them
	   to some anonymous symbol).  */
	tok != TOK_LSTR && tok != TOK_STR && tok != '[' && tok != '.' &&
	(!(flags & DIF_SIZE_ONLY)
            /* a struct may be initialized from a struct of same type, as in
                    struct {int x,y;} a = {1,2}, b = {3,4}, c[] = {a,b};
               In that case we need to parse the element in order to check
               it for compatibility below */
            || (type->t & VT_BTYPE) == VT_STRUCT)
        ) {
        int ncw_prev = nocode_wanted;
        if ((flags & DIF_SIZE_ONLY) && !p->sec)
            ++nocode_wanted;
	parse_init_elem(!p->sec ? EXPR_ANY : EXPR_CONST);
        nocode_wanted = ncw_prev;
        flags |= DIF_HAVE_ELEM;
    }

    if (type->t & VT_ARRAY) {
        no_oblock = 1;
        if (((flags & DIF_FIRST) && tok != TOK_LSTR && tok != TOK_STR) ||
            tok == '{') {
            skip('{');
            no_oblock = 0;
        }

        s = type->ref;
        n = s->c;
        t1 = pointed_type(type);
        size1 = type_size(t1, &align1);

        /* only parse strings here if correct type (otherwise: handle
           them as ((w)char *) expressions */
        if ((tok == TOK_LSTR && 
#ifdef TCC_TARGET_PE
             (t1->t & VT_BTYPE) == VT_SHORT && (t1->t & VT_UNSIGNED)
#else
             (t1->t & VT_BTYPE) == VT_INT
#endif
            ) || (tok == TOK_STR && ((t1->t & VT_BTYPE) == VT_BYTE
#ifdef TCC_TARGET_TRIRV
                                     || (t1 && IS_BINCHAR(t1->t))
#endif
                                     ))) {
	    len = 0;
            cstr_reset(&initstr);
            if (size1 != (tok == TOK_STR
#ifdef TCC_TARGET_TRIRV
                          ? ((t1 && IS_BINCHAR(t1->t)) ? 2 : 1)
#else
                          ? 1
#endif
                          : sizeof(nwchar_t)))
              tcc_error("unhandled string literal merging");
            while (tok == TOK_STR || tok == TOK_LSTR) {
                if (initstr.size)
                  /* CString 里每个字符占 1 个元素（host 1 字节 / bchar
                     2 tryte 但 size 计元素）；只去掉 1 个 NUL。旧代码按
                     目标 size1 减，bchar 下每段吞掉前一段末字符。 */
                  initstr.size -= (tok == TOK_STR ? 1 : sizeof(nwchar_t));
                if (tok == TOK_STR)
                  len += tokc.str.size;
                else
                  len += tokc.str.size / sizeof(nwchar_t);
                len--;
                cstr_cat(&initstr, tokc.str.data, tokc.str.size);
                next();
            }
            if (tok != ')' && tok != '}' && tok != ',' && tok != ';'
                && tok != TOK_EOF) {
                /* Not a lone literal but part of a bigger expression.  */
                unget_tok(size1 == 1 ? TOK_STR : TOK_LSTR);
                tokc.str.size = initstr.size;
                tokc.str.data = initstr.data;
                goto do_init_array;
            }

            decl_design_flex(p, s, len);
            if (!(flags & DIF_SIZE_ONLY)) {
                int nb = n, ch;
                if (len < nb)
                    nb = len;
                if (len > nb)
                  tcc_warning("initializer-string for array is too long");
                /* in order to go faster for common case (char
                   string in global variable, we handle it
                   specifically */
                if (p->sec && size1 == 1) {
                    init_assert(p, c + nb);
                    if (!NODATA_WANTED)
                      memcpy(p->sec->data + c, initstr.data, nb);
                } else {
                    for(i=0;i<n;i++) {
                        if (i >= nb) {
                          /* only add trailing zero if enough storage (no
                             warning in this case since it is standard) */
                          if (flags & DIF_CLEAR)
                            break;
                          if (n - i >= 4) {
                            init_putz(p, c + i * size1,
                                      (t1 && IS_BINCHAR(t1->t)) ? (n - i)
                                                        : (n - i) * size1);
                            break;
                          }
                          ch = 0;
                        } else if (size1 == 1
#ifdef TCC_TARGET_TRIRV
                                   || (t1 && IS_BINCHAR(t1->t))
#endif
                                   )
                          ch = ((unsigned char *)initstr.data)[i];
                        else
                          ch = ((nwchar_t *)initstr.data)[i];
                        vpushi(ch);
                        init_putv(p, t1, c + i * size1);
                    }
                }
            }
            if (tok == ',' && !no_oblock) /* static const char s[] = { "123", }; */
                next();
        } else {

          do_init_array:
	    indexsym.c = 0;
	    f = &indexsym;

          do_init_list:
            /* zero memory once in advance */
            if (!(flags & (DIF_CLEAR | DIF_SIZE_ONLY | DIF_DIRTY))) {
                init_putz(p, c, (t1 && IS_BINCHAR(t1->t)) ? n : n*size1);
                flags |= DIF_CLEAR;
            }

	    len = 0;
            /* GNU extension: if the initializer is empty for a flex array,
               it's size is zero.  We won't enter the loop, so set the size
               now.  */
            decl_design_flex(p, s, len - 1);
	    while (tok != '}' || (flags & DIF_HAVE_ELEM)) {
		len = decl_designator(p, type, c, &f, flags, len);
		flags &= ~DIF_HAVE_ELEM;
		if (type->t & VT_ARRAY) {
		    ++indexsym.c;
		    /* special test for multi dimensional arrays (may not
		       be strictly correct if designators are used at the
		       same time) */
		    if (no_oblock && len >= n*size1)
		        break;
		} else {
		    if (s->type.t == VT_UNION)
		        f = NULL;
		    else
		        f = f->next;
		    if (no_oblock && f == NULL)
		        break;
		}

		if (tok == '}')
		    break;
		skip(',');
		if (no_oblock && (tok == '[' || tok == '.')) {
		    /* designator for an enclosing container */
		    unget_tok(',');
		    break;
		}
	    }
        }
        if (!no_oblock)
            skip('}');

    } else if ((flags & DIF_HAVE_ELEM)
        /* Use i_c_parameter_t, to strip toplevel qualifiers.
           The source type might have VT_CONSTANT set, which is
           of course assignable to non-const elements.  */
            && is_compatible_unqualified_types(type, &vtop->type)) {
        goto one_elem;

    } else if ((type->t & VT_BTYPE) == VT_STRUCT) {
        no_oblock = 1;
        if ((flags & DIF_FIRST) || tok == '{') {
            skip('{');
            no_oblock = 0;
        }
        s = type->ref;
        f = s->next;
        n = s->c;
        size1 = 1;
	goto do_init_list;

    } else if (tok == '{') {
        if (flags & DIF_HAVE_ELEM)
          skip(';');
        next();
        decl_initializer(p, type, c, flags & ~DIF_HAVE_ELEM);
        skip('}');

    } else one_elem: if ((flags & DIF_SIZE_ONLY)) {
	/* If we supported only ISO C we wouldn't have to accept calling
	   this on anything than an array if DIF_SIZE_ONLY (and even then
	   only on the outermost level, so no recursion would be needed),
	   because initializing a flex array member isn't supported.
	   But GNU C supports it, so we need to recurse even into
	   subfields of structs and arrays when DIF_SIZE_ONLY is set.  */
        /* just skip expression */
        if (flags & DIF_HAVE_ELEM)
            vpop();
        else
            skip_or_save_block(NULL);

    } else {
	if (!(flags & DIF_HAVE_ELEM)) {
	    /* This should happen only when we haven't parsed
	       the init element above for fear of committing a
	       string constant to memory too early.  */
	    if (tok != TOK_STR && tok != TOK_LSTR)
	      expect("string constant");
	    parse_init_elem(!p->sec ? EXPR_ANY : EXPR_CONST);
	}
        if (!p->sec && (flags & DIF_CLEAR) /* container was already zero'd */
            && (vtop->r & (VT_VALMASK | VT_LVAL | VT_SYM)) == VT_CONST
            && vtop->c.i == 0
            && btype_size(type->t & VT_BTYPE) /* not for fp constants */
            )
            vpop();
        else
            init_putv(p, type, c);
    }
}

/* parse an initializer for type 't' if 'has_init' is non zero, and
   allocate space in local or global data space ('r' is either
   VT_LOCAL or VT_CONST). If 'v' is non zero, then an associated
   variable 'v' of scope 'scope' is declared before initializers
   are parsed. If 'v' is zero, then a reference to the new object
   is put in the value stack. If 'has_init' is 2, a special parsing
   is done to handle string constants. */
static void decl_initializer_alloc(CType *type, AttributeDef *ad, int r, 
                                   int has_init, int v, int scope)
{
    int size, align, addr;
    TokenString *init_str = NULL;

    Section *sec;
    Sym *flexible_array;
    Sym *sym = NULL;
    int saved_nocode_wanted = nocode_wanted;
#ifdef CONFIG_TCC_BCHECK
    int bcheck = tcc_state->do_bounds_check && !NODATA_WANTED;
#endif
    init_params p = {0};

    if (scope == VT_CONST) {
        /* see if a global symbol was already defined */
        sym = sym_find(v);
        if (sym) {
            patch_storage(sym, ad, type);
            /* we accept several definitions of the same global variable. */
            if (!has_init && sym->c && elfsym(sym)->st_shndx != SHN_UNDEF)
                return;
            type = &sym->type;
        }
    }

    /* Always allocate static or global variables */
    if (v && (r & VT_VALMASK) == VT_CONST)
        nocode_wanted |= DATA_ONLY_WANTED;

    flexible_array = NULL;
    size = type_size(type, &align);

    /* exactly one flexible array may be initialized, either the
       toplevel array or the last member of the toplevel struct */

    if (size < 0) {
        // error out except for top-level incomplete arrays
        // (arrays of incomplete types are handled in array parsing)
        if (!(type->t & VT_ARRAY))
            tcc_error("initialization of incomplete type");
        /* If the base type itself was an array type of unspecified
           size (like in 'typedef int arr[]; arr x = {1};') then
           we will overwrite the unknown size by the real one for
           this decl.  We need to unshare the ref symbol holding
           that size.  */
        if (IS_BT_ARRAY(type->t))
            type->ref = sym_push(SYM_FIELD, &type->ref->type, 0, type->ref->c);
        p.flex_array_ref = type->ref;

    } else if (has_init && (type->t & VT_BTYPE) == VT_STRUCT) {
        Sym *field = type->ref->next;
        if (field) {
            while (field->next)
                field = field->next;
            if (field->type.t & VT_ARRAY && field->type.ref->c < 0) {
                flexible_array = field;
                p.flex_array_ref = field->type.ref;
                size = -1;
            }
        }
    }

    if (size < 0) {
        /* If unknown size, do a dry-run 1st pass */
        if (!has_init)
            goto err_size;
        if (has_init == 2) {
            /* only get strings */
            init_str = tok_str_alloc();
            while (tok == TOK_STR || tok == TOK_LSTR) {
                tok_str_add_tok(init_str);
                next();
            }
            tok_str_add(init_str, TOK_EOF);
        } else
            skip_or_save_block(&init_str);
        unget_tok(0);

        /* compute size */
        begin_macro(init_str, 1);
        next();
        decl_initializer(&p, type, 0, DIF_FIRST | DIF_SIZE_ONLY);
        /* prepare second initializer parsing */
        macro_ptr = init_str->str;
        next();

        /* if still unknown size, error */
        size = type_size(type, &align);
        if (size < 0)
    err_size:
            tcc_error("unknown type size");

        /* If there's a flex member and it was used in the initializer
           adjust size.  */
        if (flexible_array && flexible_array->type.ref->c > 0)
            size += flexible_array->type.ref->c
                    * pointed_size(&flexible_array->type);
    }

    /* take into account specified alignment if bigger */
    if (ad->a.aligned || ad->a.aligned_bytes) {
	int speca = sym_align_bytes(&ad->a);
        /* C23 6.7.5: an alignas specifier may not weaken the alignment of the
           object.  The attribute form is exempt, as it is in gcc. */
        if (ad->a.alignas_spec && speca < align && v)
            tcc_error("'_Alignas' specifiers cannot reduce alignment of '%s'",
                      get_tok_str(v, NULL));
        if (speca > align)
            align = tri_lcm(align, speca);
    } else if (ad->a.packed) {
        align = 1;
    }

    if (!v && NODATA_WANTED)
        size = 0, align = 1;

    if ((r & VT_VALMASK) == VT_LOCAL) {
        sec = NULL;
#ifdef CONFIG_TCC_BCHECK
        if (bcheck && v) {
            /* add padding between stack variables for bound checking */
            loc -= align;
        }
#endif
#ifdef TCC_TARGET_TRIRV
        loc = TRI_ALIGN_DOWN(loc - size, align);
#else
        loc = (loc - size) & -align;
#endif
        addr = loc;
        p.local_offset = addr + size;
#ifdef CONFIG_TCC_BCHECK
        if (bcheck && v) {
            /* add padding between stack variables for bound checking */
            loc -= align;
        }
#endif
        if (v) {
            /* local variable */
#ifdef CONFIG_TCC_ASM
	    if (ad->asm_label) {
		int reg = asm_parse_regvar(ad->asm_label);
		if (reg >= 0)
		    r = (r & ~VT_VALMASK) | reg;
	    }
#endif
            sym = sym_push(v, type, r, addr);
	    if (ad->cleanup_func) {
		Sym *cls = sym_push2(&all_cleanups,
                    SYM_FIELD | ++cur_scope->cl.n, 0, 0);
		cls->cleanup_sym = sym;
		cls->cleanup_func = ad->cleanup_func;
		cls->next = cur_scope->cl.s;
		cur_scope->cl.s = cls;
	    }

            sym->a = ad->a;
        } else {
            /* push local reference */
            vset(type, r, addr);
        }
    } else {
        CType *tp = type;
        int is_const;

        while ((tp->t & (VT_BTYPE|VT_ARRAY)) == (VT_PTR|VT_ARRAY))
            tp = &tp->ref->type;
        is_const = tp->t & VT_CONSTANT;

        /* allocate symbol in corresponding section */
        sec = ad->section;
        if (!sec) {
            if (type->t & VT_TLS) {
                sec = find_section(tcc_state, has_init ? ".tdata" : ".tbss");
                sec->sh_flags = SHF_ALLOC | SHF_WRITE | SHF_TLS;
                sec->sh_type = has_init ? SHT_PROGBITS : SHT_NOBITS;
            } else if (is_const) {
		sec = rodata_section;
            } else if (has_init) {
		sec = data_section;
                /*if (g_debug & 4)
                    tcc_warning("rw data: %s", get_tok_str(v, 0));*/
            } else if (tcc_state->nocommon)
                sec = bss_section;
        } else if (ad->new_section) {
            /* XXX: DWIM logic: set section flags according to first usage */
            if (!is_const) {
                sec->sh_flags |= SHF_WRITE;
                if (!has_init)
                    sec->sh_type = SHT_NOBITS;
            }
        }

#ifdef CONFIG_TCC_BCHECK
        if (bcheck)
            size = size + 1; /* add padding */
#endif
        if (sec) {
	    addr = section_add(sec, size, align);
        } else {
            addr = align; /* SHN_COMMON is special, symbol value is align */
	    sec = common_section;
        }

        if (v) {
            if (!sym) {
                sym = sym_push(v, type, r | VT_SYM, 0);
                patch_storage(sym, ad, NULL);
            }
            /* update symbol definition */
	    put_extern_sym(sym, sec, addr, size);
        } else {
            /* push global reference */
            vpush_ref(type, sec, addr, size);
            sym = vtop->sym;
	    vtop->r |= r;
        }

#ifdef CONFIG_TCC_BCHECK
        /* handles bounds now because the symbol must be defined
           before for the relocation */
        if (bcheck) {
            addr_t *bounds_ptr;

            greloca(bounds_section, sym, bounds_section->data_offset, R_DATA_PTR, 0);
            /* then add global bound info */
            bounds_ptr = section_ptr_add(bounds_section, 2 * sizeof(addr_t));
            bounds_ptr[0] = 0; /* relocated */
            bounds_ptr[1] = size - 1;
        }
#endif
    }

    if (type->t & VT_VLA) {
        int a;

        if (has_init)
            tcc_error("variable length array cannot be initialized");

        if (NODATA_WANTED)
            goto no_alloc;

        /* save before-VLA stack pointer if needed */
        if (cur_scope->vla.num == 0) {
            if (cur_scope->prev && cur_scope->prev->vla.num) {
#ifdef TCC_TARGET_TRIRV
                /* TriRV 栈向上生长：内层恢复点是外层 VLA 的栈顶，
                   不是外层数组基址（基址存在 vla.loc）。 */
                cur_scope->vla.locorig = cur_scope->prev->vla.topslot;
#else
                cur_scope->vla.locorig = cur_scope->prev->vla.loc;
#endif
            } else {
                gen_vla_sp_save(loc -= PTR_SIZE);
                cur_scope->vla.locorig = loc;
            }
        }

        vpush_type_size(type, &a);
        gen_vla_alloc(type, a);
#if defined TCC_TARGET_PE && defined TCC_TARGET_X86_64
        /* on _WIN64, because of the function args scratch area, the
           result of alloca differs from RSP and is returned in RAX.  */
        gen_vla_result(addr), addr = (loc -= PTR_SIZE);
#endif
#ifdef TCC_TARGET_TRIRV
        {
            /* 向上栈：addr 槽存数组基址（旧 SP），topslot 存分配后的
               栈顶；两者分离，嵌套 VLA 恢复才不会丢掉外层数组。 */
            int topslot = loc -= PTR_SIZE;
            gen_vla_sp_save_base(addr);
            gen_vla_sp_save(topslot);
            cur_scope->vla.topslot = topslot;
        }
#else
        gen_vla_sp_save(addr);
#endif
        cur_scope->vla.loc = addr;
        cur_scope->vla.num++;
    } else if (has_init) {
        p.sec = sec;
        decl_initializer(&p, type, addr, DIF_FIRST);
        /* patch flexible array member size back to -1, */
        /* for possible subsequent similar declarations */
        if (flexible_array)
            flexible_array->type.ref->c = -1;
    }

 no_alloc:
    /* restore parse state if needed */
    if (init_str) {
        end_macro();
        next();
    }

    nocode_wanted = saved_nocode_wanted;
}

/* generate vla code saved in post_type() */
static void func_vla_arg_code(Sym *arg)
{
    int align;
    TokenString *vla_array_tok = NULL;

    if (arg->type.ref)
        func_vla_arg_code(arg->type.ref);

    if ((arg->type.t & VT_VLA) && arg->type.ref->vla_array_str) {
	loc -= type_size(&int_type, &align);
	loc &= -align;
	arg->type.ref->c = loc;

	unget_tok(0);
	vla_array_tok = tok_str_alloc();
	vla_array_tok->str = arg->type.ref->vla_array_str;
	begin_macro(vla_array_tok, 1);
	next();
	gexpr();
	end_macro();
	next();
	vpush_type_size(&arg->type.ref->type, &align);
	gen_op('*');
	vset(&int_type, VT_LOCAL|VT_LVAL, arg->type.ref->c);
	vswap();
	vstore();
	vpop();
    }
}

static int type_has_vla_ref(CType *t)
{
    if (t->t & VT_VLA)
        return 1;
    if ((t->t & VT_BTYPE) == VT_PTR && t->ref)
        return type_has_vla_ref(&t->ref->type);
    return 0;
}

static void func_vla_arg(Sym *sym)
{
    Sym *arg;

    for (arg = sym->type.ref->next; arg; arg = arg->next) {
        /* 指针到 VLA（int (*p)[m]）的 VT_VLA 在声明符内层 ref 链上；
           旧判定只看 arg->type.ref->type 顶层，漏掉这种 VMT 形参，
           stride 槽因此从未初始化。 */
        if ((arg->type.t & VT_BTYPE) == VT_PTR && type_has_vla_ref(&arg->type))
            func_vla_arg_code(arg->type.ref);
    }
}

/* set the local stack address for function parameter from gfunc_prolog() */
ST_FUNC Sym *gfunc_set_param(Sym *s, int c, int byref)
{
    s = sym_find(s->v);
    if (!s) /* unnamed parameters, not enabled */
        return NULL;
    s->c = c;
    if (byref)
        s->r = VT_LLOCAL | VT_LVAL; /* otherwise VT_LOCAL */
    return s;
}

/* push parameters (and their types), last first */
static void sym_push_params(Sym *ref)
{
    Sym *s = ref;
    while (s->next)
        s = s->next;
    while (s != ref) {
        if ((s->v & ~SYM_STRUCT) < SYM_FIRST_ANOM)
            sym_copy(s, &local_stack);
        s = s->prev;
    }
}

/* parse a function defined by symbol 'sym' and generate its code in
   'cur_text_section' */
static void gen_function(Sym *sym)
{
    struct scope f = { 0 };
    int saved_tri_binary_int = tri_binary_int;

    /* 函数级方言：trirv_native 让本函数体内新声明的 int 按原生
       40-trit 语义解析/生成，不污染调用者或后续函数。 */
    if ((sym->type.ref && sym->type.ref->f.func_trirv_native)
        || sym->f.func_trirv_native)
        tri_binary_int = 0;

    cur_scope = root_scope = &f;
    nocode_wanted = 0;

    ind = cur_text_section->data_offset;
    if (sym->a.aligned) {
	size_t newoff = section_add(cur_text_section, 0,
				    1 << (sym->a.aligned - 1));
	gen_fill_nops(newoff - ind);
    }

    funcname = get_tok_str(sym->v, NULL);
    func_ind = ind;
    func_vt = sym->type.ref->type;
    func_var = sym->type.ref->f.func_type == FUNC_ELLIPSIS;
    func_old = sym->type.ref->f.func_type == FUNC_OLD;

    /* NOTE: we patch the symbol size later */
    put_extern_sym(sym, cur_text_section, ind, 0);

    if (sym->type.ref->f.func_ctor)
        add_array (tcc_state, ".init_array", sym->c);
    if (sym->type.ref->f.func_dtor)
        add_array (tcc_state, ".fini_array", sym->c);

    /* put debug symbol */
    tcc_debug_funcstart(tcc_state, sym);

    /* push a dummy symbol to enable local sym storage */
    sym_push2(&local_stack, SYM_FIELD, 0, 0);
    /* push parameters */
    local_scope = 1;
    sym_push_params(sym->type.ref);

    local_scope = 0;
    rsym = 0;
    nb_temp_local_vars = 0;

    gfunc_prolog(sym);
    tcc_debug_prolog_epilog(tcc_state, 0);
    func_vla_arg(sym);
    block(0);
    gsym(rsym);
    nocode_wanted = 0;
    tcc_debug_end_scope(NULL, !func_var);
    tcc_debug_prolog_epilog(tcc_state, 1);
    gfunc_epilog();

    /* end of function */
    tcc_debug_funcend(tcc_state, ind - func_ind);

    /* patch symbol size */
    elfsym(sym)->st_size = ind - func_ind;
    cur_text_section->data_offset = ind;

    sym_pop(&local_stack, NULL, 0);
    label_pop(&global_label_stack, NULL, 0);
    sym_pop(&all_cleanups, NULL, 0);
    local_scope = 0;

    /* It's better to crash than to generate wrong code */
    cur_text_section = NULL;
    funcname = ""; /* for safety */
    func_vt.t = VT_VOID; /* for safety */
    func_var = 0; /* for safety */
    ind = 0; /* for safety */
    func_ind = -1;
    nocode_wanted = DATA_ONLY_WANTED;
    check_vstack();
    tri_binary_int = saved_tri_binary_int;

    /* do this after funcend debug info */
    next();
}

static void gen_inline_functions(TCCState *s)
{
    Sym *sym;
    int inline_generated, i;
    struct InlineFunc *fn;

    tcc_open_bf(s, ":inline:", 0);
    /* iterate while inline function are referenced */
    do {
        inline_generated = 0;
        for (i = 0; i < s->nb_inline_fns; ++i) {
            fn = s->inline_fns[i];
            sym = fn->sym;
            if (sym && (sym->c || !(sym->type.t & VT_INLINE))) {
                /* the function was used or forced (and then not internal):
                   generate its code and convert it to a normal function */
                fn->sym = NULL;
                tccpp_putfile(fn->filename);
                begin_macro(fn->func_str, 1);
                next();
                cur_text_section = text_section;
                gen_function(sym);
                end_macro();

                inline_generated = 1;
            }
        }
    } while (inline_generated);
    tcc_close();
}

static void free_inline_functions(TCCState *s)
{
    int i;
    /* free tokens of unused inline functions */
    for (i = 0; i < s->nb_inline_fns; ++i) {
        struct InlineFunc *fn = s->inline_fns[i];
        if (fn->sym)
            tok_str_free(fn->func_str);
    }
    dynarray_reset(&s->inline_fns, &s->nb_inline_fns);
}

/* gcc repeats the message of a failed static assertion in its original
   spelling: in double quotes, with '\\"' and '\\\\' escaped and every other
   non-printable character as a three digit octal escape. */
static void static_assert_failed(const char *msg)
{
    size_t i, n = strlen(msg);
    char *buf = tcc_malloc(n * 4 + 3), *o = buf;

    *o++ = '"';
    for (i = 0; i < n; i++) {
        unsigned char c = msg[i];
        if (c == '"' || c == '\\') {
            *o++ = '\\';
            *o++ = c;
        } else if (c >= 0x20 && c < 0x7f) {
            *o++ = c;
        } else {
            sprintf(o, "\\%03o", c);
            o += 4;
        }
    }
    *o++ = '"';
    *o = 0;
    tcc_error("static assertion failed: %s", buf);
}

static void do_Static_assert(void)
{
    int c;
    const char *msg;

    next();
    skip('(');
    c = expr_const();
    msg = NULL;
    if (tok == ',') {
        next();
        msg = parse_mult_str("string constant")->data;
    }
    skip(')');
    if (c == 0) {
        if (msg)
            static_assert_failed(msg);
        tcc_error("static assertion failed");
    }
    skip(';');
}

#ifdef TCC_TARGET_PE
static void pe_check_linkage(CType *type, AttributeDef *ad)
{
    if (!ad->a.dllimport && !ad->a.dllexport)
        return;
    if (type->t & VT_STATIC)
        tcc_error("cannot have dll linkage with static");
    if (type->t & VT_TYPEDEF) {
        const char *m = ad->a.dllimport ? "im" : "ex";
        tcc_warning("'dll%sport' attribute ignored for typedef", m);
        ad->a.dllimport = 0;
        ad->a.dllexport = 0;
    } else if (ad->a.dllimport) {
        if ((type->t & VT_BTYPE) == VT_FUNC)
            ad->a.dllimport = 0;
        else
            type->t |= VT_EXTERN;
    }
}
#endif

/* 'l' is VT_LOCAL or VT_CONST to define default storage type
   or VT_CMP if parsing old style parameter list
   or VT_JMP if parsing c99 for decl: for (int i = 0, ...) */
static int decl(int l)
{
    int v, has_init, r, oldint;
    CType type, btype;
    Sym *sym, *sa;
    AttributeDef ad, adbase;
    /* attributes that precede the declaration specifiers are collected
       here: parse_btype() clears the AttributeDef it is given, so they
       cannot be stored in adbase directly */
    AttributeDef adpre;
    ElfSym *esym;

    while (1) {

        oldint = 0;
        memset(&adpre, 0, sizeof adpre);
        /* A C23 attribute specifier may introduce a declaration.  It has to
           be consumed before parse_btype(), which would otherwise see '['. */
        if (tok == '[')
            parse_attribute(&adpre);
        if (!parse_btype(&btype, &adbase, l == VT_LOCAL)) {
            if (l == VT_JMP)
                return 0;
            /* skip redundant ';' if not in old parameter decl scope */
            if (tok == ';' && l != VT_CMP) {
                next();
                continue;
            }
            if (tok == TOK_STATIC_ASSERT || tok == TOK_STATIC_ASSERT_C23) {
                do_Static_assert();
                continue;
            }
            if (l != VT_CONST)
                break;
            if (tok == TOK_ASM1 || tok == TOK_ASM2 || tok == TOK_ASM3) {
                /* global asm block */
                asm_global_instr();
                continue;
            }
            if (tok >= TOK_UIDENT) {
               /* special test for old K&R protos without explicit int
                  type. Only accepted when defining global data */
                btype.t = VT_INT;
                oldint = 1;
            } else {
                if (tok != TOK_EOF)
                    expect("declaration");
                break;
            }
        }

        if (tok == ';') {
            if ((btype.t & VT_BTYPE) == VT_STRUCT
                && (btype.ref->v & ~SYM_STRUCT) < SYM_FIRST_ANOM)
                ; /* struct decl with named tag */
            else if (IS_ENUM(btype.t))
                ; /* enum decl */
            else
                tcc_warning("useless type defines no instances");
            if (l == VT_JMP)
                return 1;
            next();
            continue;
        }

        while (1) { /* iterate thru each declaration */
            type = btype;
	    ad = adbase;
            merge_attr(&ad, &adpre);
            type_decl(&type, &ad, &v, l == VT_CMP ? TYPE_DIRECT | TYPE_PARAM : TYPE_DIRECT);
            /*ptype("decl", &type, v);*/
            if ((type.t & VT_BTYPE) == VT_FUNC) {
                if ((type.t & VT_STATIC) && (l != VT_CONST))
                    tcc_error("function without file scope cannot be static");
                /* if old style function prototype, we accept a
                   declaration list */
                sym = type.ref;
                if (sym->f.func_type == FUNC_OLD && l == VT_CONST) {
                    func_vt = type;
		    ++local_scope;
                    decl(VT_CMP);
		    --local_scope;
                }
                if ((type.t & (VT_EXTERN|VT_INLINE)) == (VT_EXTERN|VT_INLINE)) {
                    /* always_inline functions must be handled as if they
                       don't generate multiple global defs, even if extern
                       inline, i.e. GNU inline semantics for those.  Rewrite
                       them into static inline.  */
                    if (tcc_state->gnu89_inline || sym->f.func_alwinl)
                        type.t = (type.t & ~VT_EXTERN) | VT_STATIC;
                    else
                        type.t &= ~VT_INLINE; /* always compile otherwise */
                }

            } else if (oldint) {
                tcc_warning("type defaults to int");
            }

            if (gnu_ext && (tok == TOK_ASM1 || tok == TOK_ASM2 || tok == TOK_ASM3)) {
                ad.asm_label = asm_label_instr();
                /* parse one last attribute list, after asm label */
                parse_attribute(&ad);
            #if 0
                /* gcc does not allow __asm__("label") with function definition,
                   but why not ... */
                if (tok == '{')
                    expect(";");
            #endif
            }

#ifdef TCC_TARGET_PE
            pe_check_linkage(&type, &ad);
#endif
            if (tok == '{') {
                if (l != VT_CONST)
                    tcc_error("cannot use local functions");
                if ((type.t & VT_BTYPE) != VT_FUNC)
                    expect("function definition");

                /* apply post-declaraton attributes */
                merge_funcattr(&type.ref->f, &ad.f);
                /* put function symbol */
                type.t &= ~VT_EXTERN;
                sym = external_sym(v, &type, 0, &ad);

                /* reject abstract declarators in function definition
                   make old-style float params double */
                for (sa = sym->type.ref; (sa = sa->next) != NULL;) {
                    if (!(sa->v & ~SYM_FIELD))
                        expect("identifier");
                    if (sa->type.t == VT_FLOAT
                        && sym->type.ref->f.func_type == FUNC_OLD) {
                        sa->type.t = VT_DOUBLE;
                    }
                }

                /* static inline functions are just recorded as a kind
                   of macro. Their code will be emitted at the end of
                   the compilation unit only if they are used */
                if (sym->type.t & VT_INLINE) {
                    struct InlineFunc *fn;
                    fn = tcc_malloc(sizeof *fn + strlen(file->filename) * sizeof(char));
                    strcpy(fn->filename, file->filename);
                    fn->sym = sym;
                    dynarray_add(&tcc_state->inline_fns,
				 &tcc_state->nb_inline_fns, fn);
                    skip_or_save_block(&fn->func_str);
                } else {
                    /* compute text section */
                    cur_text_section = text_section;
                    if (ad.section) {
                        cur_text_section = ad.section;
                        if (ad.new_section)
                            ad.section->sh_flags = text_section->sh_flags;
                    }
                    gen_function(sym);
                }
                break;
            } else {
                has_init = 0;
		if (l == VT_CMP) {
		    /* find parameter in function parameter list */
		    for (sym = func_vt.ref->next; sym; sym = sym->next)
			if ((sym->v & ~SYM_FIELD) == v)
			    goto found;
		    tcc_error("declaration for parameter '%s' but no such parameter",
			      get_tok_str(v, NULL));
                found:
		    if (type.t & VT_STORAGE) /* 'register' is okay */
		        tcc_error("storage class specified for '%s'",
				  get_tok_str(v, NULL));
		    if (!(sym->type.t & VT_EXTERN))
		        tcc_error("redefinition of parameter '%s'",
				  get_tok_str(v, NULL));
		    convert_parameter_type(&type);
		    sym->type = type;
		} else if (type.t & VT_TYPEDEF) {
                    /* save typedefed type  */
                    /* XXX: test storage specifiers ? */
                    sym = sym_find(v);
                    if (sym && sym->sym_scope == local_scope) {
                        if (!is_compatible_types(&sym->type, &type)
                            || !(sym->type.t & VT_TYPEDEF))
                            tcc_error("incompatible redefinition of '%s'",
                                get_tok_str(v, NULL));
                        sym->type = type;
                    } else {
                        sym = sym_push(v, &type, 0, 0);
                    }
                    sym->a = ad.a;
                    if ((type.t & VT_BTYPE) == VT_FUNC)
                      merge_funcattr(&sym->type.ref->f, &ad.f);
                    if (debug_modes)
                        tcc_debug_typedef (tcc_state, sym);
		} else if ((type.t & VT_BTYPE) == VT_VOID
			   && !(type.t & VT_EXTERN)) {
		    tcc_error("declaration of void object");
                } else {
                    r = 0;
                    if ((type.t & VT_BTYPE) == VT_FUNC) {
                        /* external function definition */
                        /* specific case for func_call attribute */
                        merge_funcattr(&type.ref->f, &ad.f);
                    } else if (!(type.t & VT_ARRAY)) {
                        /* not lvalue if array */
                        r |= VT_LVAL;
                    }

                    if (tok == '=')
                        has_init = 1;

                    if (auto_decl) {
                        /* C23 auto.  The initializer is evaluated once: its
                           value stays on the stack and its type becomes the
                           declared type, then the object is allocated and the
                           value stored into it.  */
                        CType atype = {0};
                        Sym *asym;
                        int ar;
                        auto_decl = 0;
                        if (l == VT_CONST)
                            tcc_error("file-scope declaration of '%s'"
                                      " specifies 'auto'",
                                      get_tok_str(v & ~SYM_FIELD, NULL));
                        if (!has_init)
                            tcc_error("'auto' requires an initializer");
                        if (!v || ((type.t & VT_BTYPE) == VT_PTR)
                            || (type.t & VT_ARRAY) || type.ref)
                            tcc_error("'auto' requires a plain identifier"
                                      " declarator");
                        next(); /* '=' */
                        expr_eq();
                        /* lvalue conversion: drop qualifiers and arrays */
                        atype = vtop->type;
                        atype.t &= ~VT_QUAL;
                        if (atype.t & VT_ARRAY) {
                            /* an array initializer decays to a pointer; retype
                               the value first so the cast below is a no-op
                               instead of an array-to-pointer assignment */
                            mk_pointer(&atype);
                            vtop->type = atype;
                        }
                        gen_assign_cast(&atype);
                        if (tok == ',')
                            tcc_error("'auto' may only be used with a single"
                                      " declarator");
                        ar = VT_LOCAL;
                        if (!(atype.t & VT_ARRAY))
                            ar |= VT_LVAL;
                        decl_initializer_alloc(&atype, &ad, ar, 0, v, l);
                        asym = sym_find(v);
                        vset(&asym->type, asym->r | VT_LVAL, asym->c);
                        vtop->sym = asym;
                        vswap();
                        vstore(); /* leaves the stored value on the stack */
                        vpop();
                        goto constexpr_done;
                    }
                    if (constexpr_seen && (type.t & VT_BTYPE) == VT_FUNC) {
                        constexpr_seen = 0;
                        tcc_error("invalid type for 'constexpr'");
                    }
                    if (constexpr_seen && (type.t & VT_ARRAY
                            || (type.t & VT_BTYPE) == VT_STRUCT)) {
                        /* C23 constexpr on an aggregate: gcc makes it a
                           read-only object that still needs an initializer,
                           but does not treat it as a constant expression
                           (static_assert(tab[1] == 2) and array bounds are
                           both rejected there), so it only has to fall
                           through to the ordinary object path with const. */
                        constexpr_seen = 0;
                        if (!has_init)
                            tcc_error("'constexpr' requires an initialized"
                                      " data declaration");
                    }
                    if (constexpr_seen) {
                        /* C23 constexpr object: it must be initialised, and
                           its value has to be usable in constant expressions
                           such as array bounds.  Represent it the way enum
                           constants are represented: a symbol whose type is
                           VT_ENUM_VAL and whose value lives in enum_val.
                           The object itself is not addressable this way. */
                        long long cv;
                        constexpr_seen = 0;
                        if (!has_init)
                            tcc_error("'constexpr' requires an initialized"
                                      " data declaration");
                        if (type.t & VT_ARRAY)
                            tcc_error("invalid type for 'constexpr'");
                        next();
                        cv = expr_const();
                        type.t = (type.t & ~(VT_CONSTANT|VT_EXTERN|VT_STATIC))
                            | VT_ENUM_VAL;
                        sym = sym_push(v, &type, VT_CONST, 0);
                        sym->enum_val = cv;
                        sym->enum_big = -1;
                        sym->enum_big_uns = 0;
                        goto constexpr_done;
                    }

                    if (((type.t & VT_EXTERN) && (!has_init || l != VT_CONST))
		        || (type.t & VT_BTYPE) == VT_FUNC
                        /* as with GCC, uninitialized global arrays with no size
                           are considered extern: */
                        || ((type.t & VT_ARRAY) && !has_init
                            && l == VT_CONST && type.ref->c < 0)
                        ) {
                        /* external variable or function */
                        type.t |= VT_EXTERN;
                        external_sym(v, &type, r, &ad);
                    } else {
                        if (l == VT_CONST || (type.t & VT_STATIC))
                            r |= VT_CONST;
                        else
                            r |= VT_LOCAL;
                        type.t &= ~VT_EXTERN;
                        if (has_init)
                            next();
                        else if (l == VT_CONST)
                            /* uninitialized global variables may be overridden */
                            type.t |= VT_EXTERN;
                        decl_initializer_alloc(&type, &ad, r, has_init, v, l);
                    }

                    if (ad.alias_target && l == VT_CONST) {
                        /* Aliases need to be emitted when their target symbol
                           is emitted, even if perhaps unreferenced.
                           We only support the case where the base is already
                           defined, otherwise we would need deferring to emit
                           the aliases until the end of the compile unit.  */
                        esym = elfsym(sym_find(ad.alias_target));
                        if (!esym)
                            tcc_error("unsupported forward __alias__ attribute");
                        put_extern_sym2(sym_find(v), esym->st_shndx,
                                        esym->st_value, esym->st_size, 1);
                    }
                }
            constexpr_done:
                if (tok != ',') {
                    if (l == VT_JMP)
                        return has_init ? v : 1;
                    skip(';');
                    break;
                }
                next();
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
#undef gjmp_addr
#undef gjmp
/* ------------------------------------------------------------------------- */
