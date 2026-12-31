/* tri-wide.h —— 可移植 128-bit 二进制整数（TCC 自身源码用）。
 *
 * 动机：tri-tcc 自编译不能依赖宿主 __int128（TriRV 方言无此类型）。
 * 用两个 64-bit 二进制 limb 表达 mod 2^128 语义；宿主与 guest 同源码。
 * guest 的 uint64_t 在 binary_c profile 下是 _BinInt(64)（真 64-bit 环绕）。
 *
 * 只实现 TCC 源码实际需要的操作；除法/乘法走逐位算法，编译期使用足够。 */
#ifndef TRI_WIDE_H
#define TRI_WIDE_H

/* guest tri-tcc 的 TRI_WIDE_FN 会留下外部引用；改普通 static。 */
#ifdef __TRIRV__
#define TRI_WIDE_FN static
#else
#define TRI_WIDE_FN static inline
#endif

#ifdef __TRIRV__
typedef struct tri_u128 { uint64_t hi, lo; } tri_u128;
typedef tri_u128 tri_i128;

TRI_WIDE_FN tri_u128 tri_u128_make(uint64_t hi, uint64_t lo)
{
    tri_u128 r;
    r.hi = hi;
    r.lo = lo;
    return r;
}

TRI_WIDE_FN tri_u128 tri_u128_from_u64(uint64_t v)
{
    return tri_u128_make(0, v);
}

TRI_WIDE_FN tri_u128 tri_u128_from_i64(int64_t v)
{
    tri_u128 r;
    r.lo = (uint64_t)v;
    r.hi = v < 0 ? ~(uint64_t)0 : 0;
    return r;
}

TRI_WIDE_FN uint64_t tri_u128_to_u64(tri_u128 a) { return a.lo; }
TRI_WIDE_FN int64_t tri_u128_to_i64(tri_u128 a) { return (int64_t)a.lo; }
TRI_WIDE_FN int tri_u128_is_zero(tri_u128 a) { return (a.hi | a.lo) == 0; }
TRI_WIDE_FN int tri_u128_is_neg(tri_u128 a) { return (int64_t)a.hi < 0; }

TRI_WIDE_FN int tri_u128_bit(tri_u128 a, int i)
{
    if (i < 0 || i >= 128)
        return 0;
    if (i < 64)
        return (int)((a.lo >> i) & 1);
    return (int)((a.hi >> (i - 64)) & 1);
}

TRI_WIDE_FN tri_u128 tri_u128_add(tri_u128 a, tri_u128 b)
{
    tri_u128 r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo ? 1 : 0);
    return r;
}

TRI_WIDE_FN tri_u128 tri_u128_sub(tri_u128 a, tri_u128 b)
{
    tri_u128 r;
    r.lo = a.lo - b.lo;
    r.hi = a.hi - b.hi - (a.lo < b.lo ? 1 : 0);
    return r;
}

TRI_WIDE_FN tri_u128 tri_u128_neg(tri_u128 a)
{
    return tri_u128_sub(tri_u128_make(0, 0), a);
}

TRI_WIDE_FN tri_u128 tri_u128_and(tri_u128 a, tri_u128 b)
{
    return tri_u128_make(a.hi & b.hi, a.lo & b.lo);
}

TRI_WIDE_FN tri_u128 tri_u128_or(tri_u128 a, tri_u128 b)
{
    return tri_u128_make(a.hi | b.hi, a.lo | b.lo);
}

TRI_WIDE_FN tri_u128 tri_u128_xor(tri_u128 a, tri_u128 b)
{
    return tri_u128_make(a.hi ^ b.hi, a.lo ^ b.lo);
}

TRI_WIDE_FN tri_u128 tri_u128_not(tri_u128 a)
{
    return tri_u128_make(~a.hi, ~a.lo);
}

TRI_WIDE_FN tri_u128 tri_u128_shl(tri_u128 a, int k)
{
    tri_u128 r;
    if (k <= 0)
        return a;
    if (k >= 128)
        return tri_u128_make(0, 0);
    if (k >= 64) {
        r.lo = 0;
        r.hi = a.lo << (k - 64);
    } else {
        r.lo = a.lo << k;
        r.hi = (a.hi << k) | (a.lo >> (64 - k));
    }
    return r;
}

TRI_WIDE_FN tri_u128 tri_u128_shr(tri_u128 a, int k)
{
    tri_u128 r;
    if (k <= 0)
        return a;
    if (k >= 128)
        return tri_u128_make(0, 0);
    if (k >= 64) {
        r.hi = 0;
        r.lo = a.hi >> (k - 64);
    } else {
        r.hi = a.hi >> k;
        r.lo = (a.lo >> k) | (a.hi << (64 - k));
    }
    return r;
}

TRI_WIDE_FN int tri_u128_cmpu(tri_u128 a, tri_u128 b)
{
    if (a.hi != b.hi)
        return a.hi < b.hi ? -1 : 1;
    if (a.lo != b.lo)
        return a.lo < b.lo ? -1 : 1;
    return 0;
}

TRI_WIDE_FN int tri_u128_cmps(tri_u128 a, tri_u128 b)
{
    int64_t ah = (int64_t)a.hi, bh = (int64_t)b.hi;
    if (ah != bh)
        return ah < bh ? -1 : 1;
    if (a.lo != b.lo)
        return a.lo < b.lo ? -1 : 1;
    return 0;
}

TRI_WIDE_FN int tri_u128_eq(tri_u128 a, tri_u128 b)
{
    return a.hi == b.hi && a.lo == b.lo;
}

/* 逐位乘：128 步 shift-add，避免任何 64×64→128 中间溢出。 */
TRI_WIDE_FN tri_u128 tri_u128_mul(tri_u128 a, tri_u128 b)
{
    tri_u128 r = tri_u128_make(0, 0);
    int i;
    for (i = 0; i < 128; i++) {
        if (tri_u128_bit(b, i))
            r = tri_u128_add(r, tri_u128_shl(a, i));
    }
    return r;
}

/* 无符号除法/取余（恢复除法，128 步）。除数为 0 返回 0。 */
TRI_WIDE_FN tri_u128 tri_u128_udivmod(tri_u128 a, tri_u128 b, tri_u128 *rem)
{
    tri_u128 q = tri_u128_make(0, 0), r = tri_u128_make(0, 0);
    int i;
    if (tri_u128_is_zero(b)) {
        if (rem)
            *rem = tri_u128_make(0, 0);
        return q;
    }
    /* S2 快速路径（P0-1/B1）：a、b 均 < 2^63 ⊂ [0, 3^40−1] 时单 word
     * native DIV/MOD 精确（bin_udivmod 同口径），替代 128 步恢复除法——
     * seed 编译 2.1B 步（每次 u128 除法 ~4000 guest 步）实测的步数爆炸根因。 */
    if (a.hi == 0 && b.hi == 0 && b.lo != 0) {
        q.lo = a.lo / b.lo;
        if (rem)
            *rem = tri_u128_make(0, a.lo % b.lo); /* 修复：make(hi,lo) 参数序，旧写反致余数 lo=0 */
        return q;
    }
    for (i = 127; i >= 0; i--) {
        r = tri_u128_shl(r, 1);
        r.lo |= (uint64_t)tri_u128_bit(a, i);
        if (tri_u128_cmpu(r, b) >= 0) {
            r = tri_u128_sub(r, b);
            if (i >= 64)
                q.hi |= (uint64_t)1 << (i - 64);
            else
                q.lo |= (uint64_t)1 << i;
        }
    }
    if (rem)
        *rem = r;
    return q;
}

TRI_WIDE_FN tri_u128 tri_u128_udiv(tri_u128 a, tri_u128 b)
{
    return tri_u128_udivmod(a, b, 0);
}

TRI_WIDE_FN tri_u128 tri_u128_umod(tri_u128 a, tri_u128 b)
{
    tri_u128 r = tri_u128_make(0, 0);
    tri_u128_udivmod(a, b, &r);
    return r;
}

/* 有符号除法：C 语义向零截断，余数符号跟被除数。 */
TRI_WIDE_FN tri_u128 tri_u128_sdivmod(tri_u128 a, tri_u128 b, tri_u128 *rem)
{
    tri_u128 ua = tri_u128_is_neg(a) ? tri_u128_neg(a) : a;
    tri_u128 ub = tri_u128_is_neg(b) ? tri_u128_neg(b) : b;
    tri_u128 ur, q;
    q = tri_u128_udivmod(ua, ub, &ur);
    if (tri_u128_is_neg(a) != tri_u128_is_neg(b))
        q = tri_u128_neg(q);
    if (tri_u128_is_neg(a))
        ur = tri_u128_neg(ur);
    if (rem)
        *rem = ur;
    return q;
}

TRI_WIDE_FN tri_u128 tri_u128_sdiv(tri_u128 a, tri_u128 b)
{
    return tri_u128_sdivmod(a, b, 0);
}

TRI_WIDE_FN tri_u128 tri_u128_smod(tri_u128 a, tri_u128 b)
{
    tri_u128 r = tri_u128_make(0, 0);
    tri_u128_sdivmod(a, b, &r);
    return r;
}


#else /* !__TRIRV__：宿主编译器直接使用原生 __int128，语义逐位一致。 */

typedef unsigned __int128 tri_u128;
typedef __int128 tri_i128;

TRI_WIDE_FN tri_u128 tri_u128_make(uint64_t hi, uint64_t lo)
{
    return ((tri_u128)hi << 64) | (tri_u128)lo;
}
TRI_WIDE_FN tri_u128 tri_u128_from_u64(uint64_t v) { return (tri_u128)v; }
TRI_WIDE_FN tri_u128 tri_u128_from_i64(int64_t v) { return (tri_u128)(tri_i128)v; }
TRI_WIDE_FN uint64_t tri_u128_to_u64(tri_u128 a) { return (uint64_t)a; }
TRI_WIDE_FN int64_t tri_u128_to_i64(tri_u128 a) { return (int64_t)(tri_i128)a; }
TRI_WIDE_FN int tri_u128_is_zero(tri_u128 a) { return a == 0; }
TRI_WIDE_FN int tri_u128_is_neg(tri_u128 a) { return (tri_i128)a < 0; }
TRI_WIDE_FN int tri_u128_bit(tri_u128 a, int i)
{
    if (i < 0 || i >= 128) return 0;
    return (int)((a >> i) & 1);
}
TRI_WIDE_FN tri_u128 tri_u128_add(tri_u128 a, tri_u128 b) { return a + b; }
TRI_WIDE_FN tri_u128 tri_u128_sub(tri_u128 a, tri_u128 b) { return a - b; }
TRI_WIDE_FN tri_u128 tri_u128_neg(tri_u128 a) { return (tri_u128)0 - a; }
TRI_WIDE_FN tri_u128 tri_u128_and(tri_u128 a, tri_u128 b) { return a & b; }
TRI_WIDE_FN tri_u128 tri_u128_or(tri_u128 a, tri_u128 b) { return a | b; }
TRI_WIDE_FN tri_u128 tri_u128_xor(tri_u128 a, tri_u128 b) { return a ^ b; }
TRI_WIDE_FN tri_u128 tri_u128_not(tri_u128 a) { return ~a; }
TRI_WIDE_FN tri_u128 tri_u128_shl(tri_u128 a, int k)
{
    if (k <= 0) return a;
    if (k >= 128) return 0;
    return a << k;
}
TRI_WIDE_FN tri_u128 tri_u128_shr(tri_u128 a, int k)
{
    if (k <= 0) return a;
    if (k >= 128) return 0;
    return a >> k;
}
TRI_WIDE_FN int tri_u128_cmpu(tri_u128 a, tri_u128 b)
{
    return a < b ? -1 : a > b;
}
TRI_WIDE_FN int tri_u128_cmps(tri_u128 a, tri_u128 b)
{
    tri_i128 sa = (tri_i128)a, sb = (tri_i128)b;
    return sa < sb ? -1 : sa > sb;
}
TRI_WIDE_FN int tri_u128_eq(tri_u128 a, tri_u128 b) { return a == b; }
TRI_WIDE_FN tri_u128 tri_u128_mul(tri_u128 a, tri_u128 b) { return a * b; }
TRI_WIDE_FN tri_u128 tri_u128_udivmod(tri_u128 a, tri_u128 b, tri_u128 *rem)
{
    if (b == 0) { if (rem) *rem = 0; return 0; }
    if (rem) *rem = a % b;
    return a / b;
}
TRI_WIDE_FN tri_u128 tri_u128_udiv(tri_u128 a, tri_u128 b) { return tri_u128_udivmod(a, b, 0); }
TRI_WIDE_FN tri_u128 tri_u128_umod(tri_u128 a, tri_u128 b)
{
    tri_u128 r; tri_u128_udivmod(a, b, &r); return r;
}
TRI_WIDE_FN tri_u128 tri_u128_sdivmod(tri_u128 a, tri_u128 b, tri_u128 *rem)
{
    tri_i128 sa = (tri_i128)a, sb = (tri_i128)b;
    if (sb == 0) { if (rem) *rem = 0; return 0; }
    if (rem) *rem = (tri_u128)(sa % sb);
    return (tri_u128)(sa / sb);
}
TRI_WIDE_FN tri_u128 tri_u128_sdiv(tri_u128 a, tri_u128 b) { return tri_u128_sdivmod(a, b, 0); }
TRI_WIDE_FN tri_u128 tri_u128_smod(tri_u128 a, tri_u128 b)
{
    tri_u128 r; tri_u128_sdivmod(a, b, &r); return r;
}

#endif /* __TRIRV__ */
#endif
