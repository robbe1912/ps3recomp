/* Value-only SIMD under a scoped SPU rounding environment. The fast forms at
 * the end make the float helpers one x86 operation inside a scope. */
#ifndef PS3RECOMP_SPU_FLOAT_SIMD_H
#define PS3RECOMP_SPU_FLOAT_SIMD_H
#include <stdint.h>
#if !defined(__cplusplus) && (defined(__clang__) || defined(__GNUC__)) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define SPU_SF_TLS _Thread_local
#elif defined(__clang__) || defined(__GNUC__)
#define SPU_SF_TLS __thread
#elif defined(_MSC_VER)
#define SPU_SF_TLS __declspec(thread)
#else
#define SPU_SF_TLS __thread
#endif
#ifdef __cplusplus
extern "C" {
#endif
extern SPU_SF_TLS int g_spu_sf_simd_scope;
uint64_t spu_sf_simd_enter(void);
void spu_sf_simd_leave(uint64_t saved);
int spu_sf_simd_fused(uint32_t *out,const uint32_t *a,const uint32_t *b,
                      const uint32_t *c,uint32_t negate_product,uint32_t negate_c);
#ifdef __cplusplus
}
#endif
#if defined(__SSE2__) || defined(_M_X64)
#define SPU_SF_X86_SIMD 1
#include <emmintrin.h>
#if defined(SPU_HOST_FLOAT) && SPU_HOST_FLOAT
#define SPU_SF_HOST_FLOAT 1
#ifdef __FMA__
#include <immintrin.h>
#endif
#else
#define SPU_SF_HOST_FLOAT 0
#endif
static inline int spu_sf_csr_is_spu(uint32_t csr) {
    return (csr & 0xffc0u) == 0xffc0u;
}
/* Change rounding only around the optimized arithmetic itself. Other SPU
 * helpers and host services keep their existing FP environment. */
static inline uint32_t spu_sf_simd_round_begin(void) {
    uint32_t saved=_mm_getcsr();
    _mm_setcsr((saved & ~0x6000u)|0x6000u|0x8040u|0x1f80u);
    return saved;
}
static inline int spu_sf_simd_extended(__m128i a) {
    const __m128i exponent = _mm_set1_epi32(0x7f800000);
    return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(a,exponent),exponent));
}
static inline int spu_sf_simd_store(uint32_t *out,__m128 value) {
    __m128i bits=_mm_castps_si128(value);
    __m128i magnitude=_mm_and_si128(bits,_mm_set1_epi32(0x7fffffff));
    /* Host RTZ overflow yields its largest finite value. Recompute the entire
     * vector near that boundary, including valid SPU exponent-255 results. */
    if (_mm_movemask_epi8(_mm_cmpgt_epi32(magnitude,_mm_set1_epi32(0x7effffff)))) return 0;
    bits=_mm_andnot_si128(_mm_cmpeq_epi32(magnitude,_mm_setzero_si128()),bits);
    _mm_storeu_si128((__m128i *)out,bits);
    return 1;
}
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("rounding-math")))
#endif
static inline int spu_sf_simd_binary(uint32_t *out,const uint32_t *a,
                                     const uint32_t *b,int operation) {
#if defined(__clang__)
#pragma STDC FENV_ACCESS ON
#elif defined(_MSC_VER)
#pragma fenv_access(on)
#endif
    if (!g_spu_sf_simd_scope) return 0;
    __m128i av=_mm_loadu_si128((const __m128i *)a),bv=_mm_loadu_si128((const __m128i *)b);
    if (spu_sf_simd_extended(av) || spu_sf_simd_extended(bv)) return 0;
    if (operation==1) bv=_mm_xor_si128(bv,_mm_set1_epi32((int)0x80000000u));
    __m128 af=_mm_castsi128_ps(av),bf=_mm_castsi128_ps(bv);
    uint32_t saved=spu_sf_simd_round_begin();
    int result=spu_sf_simd_store(out,operation==2 ? _mm_mul_ps(af,bf) : _mm_add_ps(af,bf));
    _mm_setcsr(saved);
    return result;
}
#if SPU_SF_HOST_FLOAT
/* Opt-in host IEEE-754 SIMD arithmetic for SPU single-precision operations.
 * Not bit-identical to SPU extended-range truncation. */
static inline void spu_sf_host_fa(uint32_t *out, const uint32_t *a, const uint32_t *b) {
    __m128 av = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)a));
    __m128 bv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)b));
    _mm_storeu_si128((__m128i *)out, _mm_castps_si128(_mm_add_ps(av, bv)));
}
static inline void spu_sf_host_fs(uint32_t *out, const uint32_t *a, const uint32_t *b) {
    __m128 av = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)a));
    __m128 bv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)b));
    _mm_storeu_si128((__m128i *)out, _mm_castps_si128(_mm_sub_ps(av, bv)));
}
static inline void spu_sf_host_fm(uint32_t *out, const uint32_t *a, const uint32_t *b) {
    __m128 av = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)a));
    __m128 bv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)b));
    _mm_storeu_si128((__m128i *)out, _mm_castps_si128(_mm_mul_ps(av, bv)));
}
static inline void spu_sf_host_fma(uint32_t *out, const uint32_t *a, const uint32_t *b, const uint32_t *c) {
    __m128 av = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)a));
    __m128 bv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)b));
    __m128 cv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)c));
#ifdef __FMA__
    __m128 r = _mm_fmadd_ps(av, bv, cv);
#else
    __m128 r = _mm_add_ps(_mm_mul_ps(av, bv), cv);
#endif
    _mm_storeu_si128((__m128i *)out, _mm_castps_si128(r));
}
static inline void spu_sf_host_fms(uint32_t *out, const uint32_t *a, const uint32_t *b, const uint32_t *c) {
    __m128 av = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)a));
    __m128 bv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)b));
    __m128 cv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)c));
#ifdef __FMA__
    __m128 r = _mm_fmsub_ps(av, bv, cv);
#else
    __m128 r = _mm_sub_ps(_mm_mul_ps(av, bv), cv);
#endif
    _mm_storeu_si128((__m128i *)out, _mm_castps_si128(r));
}
static inline void spu_sf_host_fnms(uint32_t *out, const uint32_t *a, const uint32_t *b, const uint32_t *c) {
    __m128 av = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)a));
    __m128 bv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)b));
    __m128 cv = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)c));
#ifdef __FMA__
    __m128 r = _mm_fnmadd_ps(av, bv, cv);
#else
    __m128 r = _mm_sub_ps(cv, _mm_mul_ps(av, bv));
#endif
    _mm_storeu_si128((__m128i *)out, _mm_castps_si128(r));
}
#endif
/* ---- Fast forms of the float helpers ----------------------------------------------
 * Inside a scope the default path is one x86 operation and no MXCSR access. It
 * applies when all of these hold:
 *  - a scope is active, so the masks are those of the scope;
 *  - a probe of the host mode proves rounding toward zero, FTZ and DAZ. The probe
 *    replaces the MXCSR read of spu_sf_simd_binary;
 *  - no result lane has exponent field 254 or 255 (2^127 and above), where the
 *    host overflow value lies. An input with exponent field 255 gives a host
 *    result with exponent field 255 (infinity or NaN), so the same test sends
 *    these calls to the earlier path.
 * The operation is followed by "+ (+0)", which makes every zero result +0. The
 * SPU has one zero; the host keeps the sign of a zero sum and of a flushed result.
 * Every other call takes the earlier path, out of line.
 * The probe raises the underflow and inexact flags in every call in the mode
 * of a scope. A call that takes the earlier path after the operation can also
 * raise the overflow or invalid flag. A scope restores the MXCSR of its caller
 * at leave. In a scope whose MXCSR was changed from outside, the probe raises
 * also the precision or denormal flag; the values stay exact there.
 * The fused family needs FMA3 in the host, admitted by CPUID and XGETBV
 * (scope == 2). The FMA3 instruction is inline assembly: a unit compiled
 * without FMA cannot inline a function with a target attribute. */
#if (defined(__clang__) || defined(__GNUC__)) && !(defined(SPU_FLOAT_FAST) && !SPU_FLOAT_FAST) && !SPU_SF_HOST_FLOAT
#define SPU_SF_FAST 1
#else
#define SPU_SF_FAST 0
#endif
#if SPU_SF_FAST
typedef union { uint32_t u[4]; __m128i v; } spu_sf_vec4;
/* Opt-in switch, off by default: SPU_FLOAT_TRUST_SCOPE=1 makes the fast forms
 * trust g_spu_sf_simd_scope as the proof of the host mode.
 * spu_sf_probe() is a live re-verification, not a cached flag: it runs addps
 * and mulps over denormal test vectors and compares the results, so it proves
 * for every call that MXCSR still holds rounding toward zero, FTZ and DAZ. A
 * scope sets that mode at enter and restores the MXCSR of its caller at leave,
 * but nothing in a scope keeps it there: a host call between two float helpers
 * can change MXCSR and the helpers would not notice. Trusting the scope is
 * therefore safe only where no host call between two operations can change
 * MXCSR -- that is, where the thread holds the mode of a scope for the whole
 * run, or where every host call inside a scope keeps MXCSR itself. The cost of
 * a wrong assumption is silent: with FTZ or DAZ off, the operation answers IEEE
 * denormals and IEEE rounding, so the float bits are wrong with no trap and no
 * diagnostic. Values that wrong are the same class of fault as the Havok
 * hk4dGskCollideCalcToi Inf/NaN hang: an arithmetic pattern the game cannot
 * produce, found only downstream.
 * The switch costs that re-verification only. The result test of
 * spu_sf_fast_bad (a host result of exponent field 254 or 255, where the host
 * overflow value lies) and the "+ (+0)" behind every operation stay in place on
 * the trust path: they hold the SPU values lane for lane and are not under the
 * switch. With the switch off or 0 the code is the code without it. */
#if defined(SPU_FLOAT_TRUST_SCOPE) && SPU_FLOAT_TRUST_SCOPE
#define SPU_SF_TRUST_SCOPE 1
#else
#define SPU_SF_TRUST_SCOPE 0
#endif
#if !SPU_SF_TRUST_SCOPE
/* The tables of the probe are volatile: the compiler executes the probe for
 * every call and does not move a probe operation out of its branch.
 * Step A (addps): RTZ on both signs (lanes 0 and 1) and FTZ on an exact
 * subnormal result (lane 2), with no denormal operands so an unheld caller with
 * FTZ=0 does not get its denormal sticky flag raised.
 * Step B (mulps): DAZ on denormal operands (all lanes). */
static const volatile spu_sf_vec4 spu_sf_probe_input = { { 0x4e800000u, 0xce800000u, 0x00c00000u, 0x00000000u } };
static const volatile spu_sf_vec4 spu_sf_probe_add = { { 0x42800001u, 0xc2800001u, 0x80800000u, 0x00000000u } };
static const volatile spu_sf_vec4 spu_sf_probe_sum = { { 0x4e800000u, 0xce800000u, 0x00000000u, 0x00000000u } };
static const volatile spu_sf_vec4 spu_sf_probe_mul = { { 0x00000001u, 0x80000001u, 0x00000001u, 0x3f800000u } };
/* 1 when the host mode is the mode of a scope. Call it only inside a scope:
 * step B raises the denormal flag without DAZ. */
static __attribute__((always_inline)) inline int spu_sf_probe(void) {
    /* The probe and the fast forms raise SSE flags. A caller without all six
     * exception masks set would trap, so it takes the earlier path. */
    if ((_mm_getcsr() & 0x1f80u) != 0x1f80u) return 0;
    const __m128 input = _mm_castsi128_ps(spu_sf_probe_input.v);
    const __m128i sum = _mm_castps_si128(_mm_add_ps(input, _mm_castsi128_ps(spu_sf_probe_add.v)));
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(sum, spu_sf_probe_sum.v)) != 0xffff) return 0;
    const __m128i product = _mm_castps_si128(_mm_mul_ps(input, _mm_castsi128_ps(spu_sf_probe_mul.v)));
    return _mm_movemask_epi8(_mm_cmpeq_epi32(product, _mm_setzero_si128())) == 0xffff;
}
#endif /* !SPU_SF_TRUST_SCOPE: the tables and the probe of the host mode */
/* The operation, then "+ (+0)". Inline assembly: the compiler cannot fold a call
 * with constant operands, cannot move the operation across an MXCSR write, and
 * takes it as a dependence on the rounding mode it does not model. */
#define SPU_SF_FAST_OP(name, instruction) \
static __attribute__((always_inline)) inline __m128i name(__m128i a, __m128i b) { \
    __asm__ __volatile__(instruction " %[b], %[a]\n\taddps %[z], %[a]" \
                         : [a] "+x"(a) : [b] "x"(b), [z] "x"(_mm_setzero_ps())); \
    return a; \
}
SPU_SF_FAST_OP(spu_sf_fast_add, "addps")
SPU_SF_FAST_OP(spu_sf_fast_sub, "subps")
SPU_SF_FAST_OP(spu_sf_fast_mul, "mulps")
/* a*b + c with one rounding, then "+ (+0)". Same reason for inline assembly.
 * AT&T operand order: destination last. The caller admitted FMA3 (scope == 2). */
static __attribute__((always_inline)) inline __m128i spu_sf_fast_fma(__m128i a, __m128i b, __m128i c) {
    __asm__ __volatile__("vfmadd213ps %[c], %[b], %[a]\n\taddps %[z], %[a]"
                         : [a] "+x"(a) : [b] "x"(b), [c] "x"(c), [z] "x"(_mm_setzero_ps()));
    return a;
}
/* c - a*b with one rounding: the sign of the product costs no operation. */
static __attribute__((always_inline)) inline __m128i spu_sf_fast_fnma(__m128i a, __m128i b, __m128i c) {
    __asm__ __volatile__("vfnmadd213ps %[c], %[b], %[a]\n\taddps %[z], %[a]"
                         : [a] "+x"(a) : [b] "x"(b), [c] "x"(c), [z] "x"(_mm_setzero_ps()));
    return a;
}

/* The lanes that must take the earlier path: a result of 2^127 and above. */
static __attribute__((always_inline)) inline __m128i spu_sf_fast_bad(__m128i result) {
    return _mm_cmpgt_epi32(_mm_and_si128(result, _mm_set1_epi32(0x7fffffff)), _mm_set1_epi32(0x7effffff));
}
/* operation: 0 add, 1 subtract, 2 multiply. Returns 1 when all four lanes are
 * exact in out, 0 when scope or host mode disallows the fast form, or -bad_mask
 * (-1..-15) when valid lanes are stored in out and set bits mark lanes that
 * need scalar SPU recomputation. */
static __attribute__((always_inline)) inline int spu_sf_fast_binary(uint32_t *out, const uint32_t *a,
                                                                   const uint32_t *b, int operation) {
#if SPU_SF_TRUST_SCOPE
    if (!g_spu_sf_simd_scope) return 0;
#else
    if (!g_spu_sf_simd_scope || !spu_sf_probe()) return 0;
#endif
    __m128i av = _mm_loadu_si128((const __m128i *)a), bv = _mm_loadu_si128((const __m128i *)b);
    av = operation == 2 ? spu_sf_fast_mul(av, bv) : operation == 1 ? spu_sf_fast_sub(av, bv) : spu_sf_fast_add(av, bv);
    _mm_storeu_si128((__m128i *)out, av);
    const int bad = _mm_movemask_ps(_mm_castsi128_ps(spu_sf_fast_bad(av)));
    if (bad) return -bad;
    return 1;
}
/* (+-a*b) + (+-c) with one rounding. Same return convention as
 * spu_sf_fast_binary. The caller admitted FMA3 (scope == 2). */
static __attribute__((always_inline)) inline int spu_sf_fast_fused(uint32_t *out, const uint32_t *a,
                                                                  const uint32_t *b, const uint32_t *c,
                                                                  uint32_t negate_product, uint32_t negate_c) {
#if SPU_SF_TRUST_SCOPE
    if (g_spu_sf_simd_scope != 2) return 0;
#else
    if (g_spu_sf_simd_scope != 2 || !spu_sf_probe()) return 0;
#endif
    __m128i av = _mm_loadu_si128((const __m128i *)a), bv = _mm_loadu_si128((const __m128i *)b),
            cv = _mm_loadu_si128((const __m128i *)c);
    if (negate_c) cv = _mm_xor_si128(cv, _mm_set1_epi32((int)0x80000000u));
    const __m128i r = negate_product ? spu_sf_fast_fnma(av, bv, cv) : spu_sf_fast_fma(av, bv, cv);
    _mm_storeu_si128((__m128i *)out, r);
    const int bad = _mm_movemask_ps(_mm_castsi128_ps(spu_sf_fast_bad(r)));
    if (bad) return -bad;
    return 1;
}
static __attribute__((always_inline)) inline int spu_sf_in_held_spu_mode(void) {
#if SPU_SF_TRUST_SCOPE
    return g_spu_sf_simd_scope != 0;
#else
    return g_spu_sf_simd_scope && spu_sf_probe();
#endif
}
#else
static inline int spu_sf_fast_binary(uint32_t *out, const uint32_t *a, const uint32_t *b, int operation) {
    (void)out; (void)a; (void)b; (void)operation; return 0;
}
static inline int spu_sf_fast_fused(uint32_t *out, const uint32_t *a, const uint32_t *b, const uint32_t *c,
                                    uint32_t negate_product, uint32_t negate_c) {
    (void)out; (void)a; (void)b; (void)c; (void)negate_product; (void)negate_c; return 0;
}
static inline int spu_sf_in_held_spu_mode(void) {
    return g_spu_sf_simd_scope && spu_sf_csr_is_spu(_mm_getcsr());
}
#endif
#else
#define SPU_SF_X86_SIMD 0
#define SPU_SF_HOST_FLOAT 0
#define SPU_SF_FAST 0
static inline int spu_sf_fast_binary(uint32_t *out,const uint32_t *a,const uint32_t *b,int operation) {
    (void)out;(void)a;(void)b;(void)operation;return 0;
}
static inline int spu_sf_fast_fused(uint32_t *out,const uint32_t *a,const uint32_t *b,
                                    const uint32_t *c,uint32_t negate_product,uint32_t negate_c) {
    (void)out;(void)a;(void)b;(void)c;(void)negate_product;(void)negate_c;return 0;
}
static inline int spu_sf_in_held_spu_mode(void) { return 0; }
static inline int spu_sf_simd_binary(uint32_t *out,const uint32_t *a,
                                     const uint32_t *b,int operation) {
    (void)out;(void)a;(void)b;(void)operation;return 0;
}
#endif
#endif
