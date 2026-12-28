/*
 * ps3recomp - SPU instruction semantics helpers
 *
 * Instruction value implementation of the per-instruction semantics used
 * by lifter-generated code. Extracted from spu_lifter.py so the helpers
 * have one source of truth and can be unit-tested directly (see
 * runtime/spu/tests/test_spu_helpers.c).
 *
 * Each helper is `static inline u128 spu_<mnemonic>(...)`. Naming, lane
 * widths and big-endian conventions match runtime/spu/spu_context.h.
 */

#ifndef SPU_HELPERS_H
#define SPU_HELPERS_H

#include "spu_context.h"
#include <string.h>
#include <math.h>
#include "spu_float.h"
#include "spu_float_simd.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _MSC_VER
#include <intrin.h>
static inline int spu_clz32(uint32_t x) {
    unsigned long idx;
    if (!x) return 32;
    _BitScanReverse(&idx, x);
    return 31 - (int)idx;
}
#else
static inline int spu_clz32(uint32_t x) { return x ? __builtin_clz(x) : 32; }
#endif

/* Architectural SPU barrier -- the lifted `sync`/`dsync`/`syncc` emission.
 * SPU ISA v1.2 §13 (+ the per-instruction pages): order all earlier LS and
 * channel accesses before later ones; LS must be consistent "if it were\n * observed by another entity" (Table 13-6 is exactly this runtime's
 * host-thread producer -> SPU consumer handoff). A no-op is neither a
 * compiler nor a CPU barrier -- MSVC at /O2 may reorder plain LS accesses
 * across an empty statement (the PPU twin of this bug is LESSONS #11d). A
 * full fence: the locked exchange forces total order and is opaque to the
 * optimizer. */
#ifdef _MSC_VER
static inline void spu_arch_fence(void) { long spu_fence_tmp = 0; _InterlockedExchange(&spu_fence_tmp, 1); }
#else
static inline void spu_arch_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

/* SPU byte position -> our _u8 index.
 * Our u128 is HOST-NATIVE little-endian (_u32[i]=SPU word i as a value via
 * spu_ls_read128's big-endian load), so within each 4-byte word the _u8[]
 * bytes are reversed vs SPU big-endian byte order. Any op defined in terms of
 * SPU *byte positions* (quadword byte rotates/shifts, gen-controls, shuffle
 * insertion) must map SPU byte P to our index W(P). Word-aligned operations
 * are unaffected (W is identity modulo the within-word reversal). */
#define SPU_W(P) (((P) & ~3) | (3 - ((P) & 3)))

/* ---- constructors ---- */
static inline u128 spu_splat_u32(uint32_t v) {
    u128 r; r._u32[0]=v; r._u32[1]=v; r._u32[2]=v; r._u32[3]=v; return r;
}
/* Link register value for brsl/bisl/bisled: the SPU writes the return address
 * into the PREFERRED word (word 0) and ZEROS the other three slots (matches
 * RPCS3 v128::from32r, SPUInterpreter.cpp BRSL). Splatting it (the old bug)
 * corrupts any code that saves/reloads/operates on the full 128-bit link. */
/* An SPU instruction the lifter could not translate. It emits a bare comment,
 * so an unsupported opcode on a live path silently does NOTHING and the guest
 * computes garbage from there on -- which surfaces much later as a wild DMA or
 * atomic address with no hint of where it came from. Most of these are data
 * embedded in .text that never executes; this fires only if one actually runs.
 * One line per site. */
static inline void spu_unsupported(uint32_t pc, const char* mnemonic)
{
    static int warned;
    if (warned < 64) {
        warned++;
        fprintf(stderr, "[spu] UNSUPPORTED %s at LS 0x%05X -- executed, "
                        "result is wrong from here\n", mnemonic, pc);
        fflush(stderr);
    }
}

static inline u128 spu_link(uint32_t addr) {
    u128 r; r._u32[0]=addr; r._u32[1]=0; r._u32[2]=0; r._u32[3]=0; return r;
}
/* Preferred-slot scalar: value in word 0, remaining slots ZERO. CBEA's scalar
 * channel convention -- rchcnt returns the count this way (RPCS3 measured
 * {1,0,0,0} where the old splat gave {1,1,1,1}). Same bug class as spu_link. */
static inline u128 spu_pref_u32(uint32_t v) {
    u128 r; r._u32[0]=v; r._u32[1]=0; r._u32[2]=0; r._u32[3]=0; return r;
}
static inline u128 spu_splat_u16(uint16_t v) {
    u128 r; for (int i=0;i<8;i++) r._u16[i]=v; return r;
}
static inline u128 spu_splat_u8(uint8_t v) {
    u128 r; for (int i=0;i<16;i++) r._u8[i]=v; return r;
}
static inline u128 spu_zero(void) { u128 r; memset(&r,0,sizeof r); return r; }

/* ---- integer arithmetic (SIMD) ---- */
static inline u128 spu_a(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+b._u32[i]; return r; }
static inline u128 spu_sf(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=b._u32[i]-a._u32[i]; return r; }
static inline u128 spu_ah(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]+b._u16[i]; return r; }
static inline u128 spu_sfh(u128 a, u128 b){ u128 r; for(int i=0;i<8;i++) r._u16[i]=b._u16[i]-a._u16[i]; return r; }
static inline u128 spu_ai(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+(uint32_t)imm; return r; }
static inline u128 spu_ahi(u128 a, int32_t imm){ u128 r; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]+(uint16_t)imm; return r; }
static inline u128 spu_sfi(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)imm-a._u32[i]; return r; }
static inline u128 spu_sfhi(u128 a, int32_t imm){ u128 r; for(int i=0;i<8;i++) r._u16[i]=(uint16_t)imm-a._u16[i]; return r; }

/* ---- multiply (low halfword of each word × ... -> 32-bit, per SPU mpy) ----
 * Sub-lane indexing assumes a little-endian host (matches the recompiler's
 * target). The "low halfword of word i" in SPU BE semantics is _s16[2i] on
 * an LE host (NOT _s16[2i+1], which would be correct on a BE host). */
static inline u128 spu_mpy(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int32_t)b._s16[i*2]; return r; }
/* mpya: 16x16 signed multiply of low halves + add rc (per word, RRR form). */
static inline u128 spu_mpya(u128 a, u128 b, u128 c) { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int32_t)b._s16[i*2]+c._s32[i]; return r; }
/* sfx: extended subtract rb-ra-1+carry; carry-in = low bit of old rt (RT is 3rd src). */
static inline u128 spu_sfx(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=b._u32[i]+~a._u32[i]+(t._u32[i]&1u); return r; }
static inline u128 spu_mpyu(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[i*2]*(uint32_t)b._u16[i*2]; return r; }
static inline u128 spu_mpyi(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int16_t)imm; return r; }

/* ---- bitwise logic (whole 128 bits) ---- */
static inline u128 spu_and(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]&b._u64[0]; r._u64[1]=a._u64[1]&b._u64[1]; return r; }
static inline u128 spu_or(u128 a, u128 b)  { u128 r; r._u64[0]=a._u64[0]|b._u64[0]; r._u64[1]=a._u64[1]|b._u64[1]; return r; }
static inline u128 spu_xor(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]^b._u64[0]; r._u64[1]=a._u64[1]^b._u64[1]; return r; }
static inline u128 spu_nand(u128 a, u128 b){ u128 r; r._u64[0]=~(a._u64[0]&b._u64[0]); r._u64[1]=~(a._u64[1]&b._u64[1]); return r; }
static inline u128 spu_nor(u128 a, u128 b) { u128 r; r._u64[0]=~(a._u64[0]|b._u64[0]); r._u64[1]=~(a._u64[1]|b._u64[1]); return r; }
static inline u128 spu_andc(u128 a, u128 b){ u128 r; r._u64[0]=a._u64[0]&~b._u64[0]; r._u64[1]=a._u64[1]&~b._u64[1]; return r; }
static inline u128 spu_orc(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]|~b._u64[0]; r._u64[1]=a._u64[1]|~b._u64[1]; return r; }
static inline u128 spu_andi(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]&(uint32_t)imm; return r; }
static inline u128 spu_ori(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]|(uint32_t)imm; return r; }
static inline u128 spu_xori(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]^(uint32_t)imm; return r; }

/* ---- count leading zeros / population count per byte ---- */
static inline u128 spu_clz(u128 a)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)spu_clz32(a._u32[i]); return r; }
static inline u128 spu_cntb(u128 a) { u128 r; for(int i=0;i<16;i++){ uint8_t v=a._u8[i],c=0; while(v){c+=v&1;v>>=1;} r._u8[i]=c; } return r; }

/* ---- compares: all-ones / all-zeros per lane ---- */
static inline u128 spu_ceq(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]==b._u32[i])?0xFFFFFFFFu:0; return r; }
static inline u128 spu_ceqh(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]==b._u16[i])?0xFFFFu:0; return r; }
static inline u128 spu_ceqb(u128 a, u128 b) { u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]==b._u8[i])?0xFFu:0; return r; }
static inline u128 spu_cgt(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]>b._s32[i])?0xFFFFFFFFu:0; return r; }
static inline u128 spu_cgth(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]>b._s16[i])?0xFFFFu:0; return r; }
static inline u128 spu_cgtb(u128 a, u128 b) { u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._s8[i]>b._s8[i])?0xFFu:0; return r; }
static inline u128 spu_clgt(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]>b._u32[i])?0xFFFFFFFFu:0; return r; }
static inline u128 spu_clgth(u128 a, u128 b){ u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]>b._u16[i])?0xFFFFu:0; return r; }
static inline u128 spu_clgtb(u128 a, u128 b){ u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]>b._u8[i])?0xFFu:0; return r; }
static inline u128 spu_ceqi(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]==imm)?0xFFFFFFFFu:0; return r; }
static inline u128 spu_cgti(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]>imm)?0xFFFFFFFFu:0; return r; }
static inline u128 spu_clgti(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]>(uint32_t)imm)?0xFFFFFFFFu:0; return r; }

/* ---- select / shuffle ---- */
static inline u128 spu_selb(u128 a, u128 b, u128 c) {
    u128 r;
    r._u64[0]=(a._u64[0]&~c._u64[0])|(b._u64[0]&c._u64[0]);
    r._u64[1]=(a._u64[1]&~c._u64[1])|(b._u64[1]&c._u64[1]);
    return r;
}
/* Byte shuffle semantics and checked host admission have one owner. */
#include "spu_shuffle.h"

/* x86 SIMD forms of the hot helpers (this file: rotqby, rotqbyi, cwd, cwx, fm; the local store
 * swap is in spu_context.h; shufb is in spu_shuffle.h). SSE2 and SSSE3 only.
 * Build switch: SPU_SIMD=1 selects the forms, undefined or 0 keeps the scalar
 * bodies. Each form is bit-exact to the scalar body next to it. The forms need
 * no CPUID test and no target attribute. An SSSE3 form exists only in a unit
 * that the compiler builds with SSSE3 enabled. */
#if defined(SPU_SIMD) && SPU_SIMD && (defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#include <emmintrin.h>
#define SPU_SIMD_X86 1
#else
#define SPU_SIMD_X86 0
#endif
#if SPU_SIMD_X86 && defined(__SSSE3__)
#include <tmmintrin.h>
#define SPU_SIMD_SSSE3 1
#else
#define SPU_SIMD_SSSE3 0
#endif
#if SPU_SIMD_X86
static inline __m128i spu__x86_ld(u128 a) { __m128i v; memcpy(&v, &a, 16); return v; }
static inline u128 spu__x86_st(__m128i v) { u128 r; memcpy(&r, &v, 16); return r; }
#endif
#if SPU_SIMD_X86
/* The four values of spu_cwd_pos(pos) as host dwords. Word w of the table
 * holds the value for (pos >> 2) & 3 == w: 0x10 + t at SPU byte t, and
 * 0..3 at SPU bytes 4*w .. 4*w+3. SPU byte t is host byte t ^ 3. */
static inline __m128i spu__x86_cwd_table(uint32_t pos) {
    static SPU_ALIGN16 const uint32_t table[4][4] = {
        {0x00010203u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu},
        {0x10111213u, 0x00010203u, 0x18191A1Bu, 0x1C1D1E1Fu},
        {0x10111213u, 0x14151617u, 0x00010203u, 0x1C1D1E1Fu},
        {0x10111213u, 0x14151617u, 0x18191A1Bu, 0x00010203u}};
    return _mm_load_si128((const __m128i*)table + ((pos >> 2) & 3));
}
#endif
#if SPU_SIMD_X86
/* Lanes 0 and 2 (even) or lanes 1 and 3 (odd): the products of ma and mb in
 * two 64-bit lanes. Returns sig in dwords 0 and 2, and biased through the
 * last argument. */
static inline __m128i spu__x86_fm_half(__m128i ma, __m128i mb, __m128i e, __m128i* biased) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i p = _mm_mul_epu32(ma, mb);
    const __m128i q = _mm_srli_epi64(p, 23);            /* 24 or 25 bits in dwords 0 and 2 */
    const __m128i t = _mm_srli_epi32(q, 24);            /* 0 or 1 */
    const __m128i tm = _mm_sub_epi32(zero, t);          /* all ones when t is 1 */
    *biased = _mm_add_epi32(_mm_sub_epi32(e, _mm_set1_epi32(127)), t);
    return _mm_and_si128(_mm_or_si128(_mm_and_si128(tm, _mm_srli_epi32(q, 1)),
                                      _mm_andnot_si128(tm, q)), _mm_set1_epi32(0x007FFFFF));
}
/* Dwords 0 and 2 of `even` and `odd` in lane order 0, 1, 2, 3. */
static inline __m128i spu__x86_fm_lanes(__m128i even, __m128i odd) {
    return _mm_unpacklo_epi32(_mm_shuffle_epi32(even, _MM_SHUFFLE(0, 0, 2, 0)),
                              _mm_shuffle_epi32(odd, _MM_SHUFFLE(0, 0, 2, 0)));
}
/* fm of the four lanes in integer SSE2: the scalar path of spu_fm, spu_sf_mul
 * (spu_float.h), with no branch. Per lane, with ea and eb the biased exponents:
 *   m      = (x & 0x7FFFFF) | 0x800000      the 24-bit significand (spu_sf_mantissa)
 *   p      = m_x * m_y, in [2^46, 2^48)
 *   t      = bit 47 of p                    the top bit of p is 46 + t
 *   sig    = (p >> (23 + t)) & 0x7FFFFF     the 23 fraction bits (truncation, spu_sf_pack)
 *   biased = ea + eb - 127 + t
 * The lane is sign | biased << 23 | sig, with sign = (x ^ y) & 0x80000000.
 * A lane with a zero operand or with biased below 1 gives +0. A lane with
 * biased above 255 gives sign | 0x7FFFFFFF (the SPU extended range). No
 * floating-point instruction and no change of MXCSR are involved. */
/* Stores the four products of a and b in out. Returns 1: the form covers
 * every operand, so a caller needs no other path. */
static inline int spu_fm_simd(uint32_t* out, const uint32_t* a, const uint32_t* b) {
    const __m128i av = _mm_loadu_si128((const __m128i*)a), bv = _mm_loadu_si128((const __m128i*)b);
    const __m128i zero = _mm_setzero_si128();
    const __m128i kfrac = _mm_set1_epi32((int)0x007FFFFFu), kexp = _mm_set1_epi32(0xFF);
    const __m128i ma = _mm_or_si128(_mm_and_si128(av, kfrac), _mm_set1_epi32(0x00800000));
    const __m128i mb = _mm_or_si128(_mm_and_si128(bv, kfrac), _mm_set1_epi32(0x00800000));
    const __m128i ea = _mm_and_si128(_mm_srli_epi32(av, 23), kexp);
    const __m128i eb = _mm_and_si128(_mm_srli_epi32(bv, 23), kexp);
    const __m128i e = _mm_add_epi32(ea, eb);
    /* _mm_shuffle_epi32 needs a constant: lanes 1 and 3 into the 64-bit lanes. */
#define SPU__X86_ODD _MM_SHUFFLE(3, 3, 1, 1)
    __m128i be, bo;
    const __m128i se = spu__x86_fm_half(ma, mb, e, &be);
    const __m128i so = spu__x86_fm_half(_mm_shuffle_epi32(ma, SPU__X86_ODD), _mm_shuffle_epi32(mb, SPU__X86_ODD),
                                        _mm_shuffle_epi32(e, SPU__X86_ODD), &bo);
#undef SPU__X86_ODD
    const __m128i sig = spu__x86_fm_lanes(se, so), biased = spu__x86_fm_lanes(be, bo);
    /* +0: a zero operand, or biased below 1. */
    const __m128i z = _mm_or_si128(_mm_cmpeq_epi32(ea, zero), _mm_cmpeq_epi32(eb, zero));
    const __m128i under = _mm_or_si128(_mm_cmplt_epi32(biased, _mm_set1_epi32(1)), z);
    /* sign | 0x7FFFFFFF: biased above 255. */
    const __m128i over = _mm_cmpgt_epi32(biased, _mm_set1_epi32(255));
    const __m128i sign = _mm_and_si128(_mm_xor_si128(av, bv), _mm_set1_epi32((int)0x80000000u));
    const __m128i value = _mm_or_si128(_mm_or_si128(_mm_slli_epi32(biased, 23), sig), sign);
    const __m128i sat = _mm_or_si128(sign, _mm_set1_epi32(0x7FFFFFFF));
    const __m128i r = _mm_or_si128(_mm_and_si128(over, sat), _mm_andnot_si128(over, value));
    _mm_storeu_si128((__m128i*)out, _mm_andnot_si128(under, r));
    return 1;
}
/* The first path of spu_fm: the integer form, or the host float multiply of
 * spu_sf_simd_binary when the build switch is off. */
#define SPU_FM_FAST(out, a, b) spu_fm_simd(out, a, b)
#else
#define SPU_FM_FAST(out, a, b) spu_sf_simd_binary(out, a, b, 2)
#endif
#if SPU_SF_FAST
/* The fast form replaces both: one x86 multiply inside a scope. */
#undef SPU_FM_FAST
#define SPU_FM_FAST(out, a, b) spu_sf_fast_binary(out, a, b, 2)
#endif
#if SPU_SF_X86_SIMD
static inline __m128i spu__sf_ld(u128 a) { __m128i v; memcpy(&v, &a, 16); return v; }
static inline u128 spu__sf_st(__m128i v) { u128 r; memcpy(&r, &v, 16); return r; }
#endif
#if SPU_SF_FAST
/* Cold per-lane fixup after spu_sf_fast_binary returned -bad: valid lanes are
 * already exact in rv; recompute only the failing lane(s). Returning __m128i
 * avoids Win64 sret stack slots and keeps the caller's hot path in registers. */
static __attribute__((noinline, cold, unused)) __m128i spu__fm_fix(__m128i rv, int bad, __m128i av, __m128i bv) {
    u128 r = spu__sf_st(rv), a = spu__sf_st(av), b = spu__sf_st(bv);
#if SPU_SIMD_X86
    if (bad == 15) { spu_fm_simd(r._u32, a._u32, b._u32); return spu__sf_ld(r); }
#endif
    for (int i = 0; i < 4; i++) if (bad & (1 << i)) r._u32[i] = spu_sf_mul(a._u32[i], b._u32[i]);
    return spu__sf_ld(r);
}
/* The earlier path of spu_fm, out of line and cold: the integer form where it
 * exists, else the scoped host form. It stays as the fallback. */
static __attribute__((noinline, cold, unused)) __m128i spu__fm_rest(__m128i av, __m128i bv) {
    u128 a = spu__sf_st(av), b = spu__sf_st(bv), r;
#if SPU_SIMD_X86
    if(spu_fm_simd(r._u32,a._u32,b._u32)) return spu__sf_ld(r);
#else
    if(spu_sf_simd_binary(r._u32,a._u32,b._u32,2)) return spu__sf_ld(r);
#endif
    for(int i=0;i<4;i++) r._u32[i]=spu_sf_mul(a._u32[i],b._u32[i]);
    return spu__sf_ld(r);
}
#define SPU_FM_CALL(r, a, b) do { int st_ = SPU_FM_FAST((r)._u32, (a)._u32, (b)._u32); if (__builtin_expect(st_ != 1, 0)) (r) = spu__sf_st(st_ < 0 ? spu__fm_fix(spu__sf_ld(r), -st_, spu__sf_ld(a), spu__sf_ld(b)) : spu__fm_rest(spu__sf_ld(a), spu__sf_ld(b))); } while (0)
#else
static inline u128 spu__fm_rest(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=spu_sf_mul(a._u32[i],b._u32[i]); return r; }
#define SPU_FM_CALL(r, a, b) do { if (!SPU_FM_FAST((r)._u32, (a)._u32, (b)._u32)) (r) = spu__fm_rest((a), (b)); } while (0)
#endif
#if SPU_SIMD_X86
/* Quadword bit shift/rotate on the big-endian 128-bit value (_u32[0] = MS word).
 * s is in 0..7; x86 psrld/pslld with count 32 yields 0, so s == 0 is branchless. */
static inline u128 spu__x86_shlqb(u128 a, int s, int rot) {
    const __m128i v = spu__x86_ld(a);
    const __m128i sc = _mm_cvtsi32_si128(s);
    const __m128i rc = _mm_cvtsi32_si128(32 - s);
    const __m128i carry = rot ? _mm_shuffle_epi32(v, _MM_SHUFFLE(0, 3, 2, 1))
                              : _mm_srli_si128(v, 4);
    return spu__x86_st(_mm_or_si128(_mm_sll_epi32(v, sc), _mm_srl_epi32(carry, rc)));
}
static inline u128 spu__x86_shrqb(u128 a, int s) {
    const __m128i v = spu__x86_ld(a);
    const __m128i sc = _mm_cvtsi32_si128(s);
    const __m128i lc = _mm_cvtsi32_si128(32 - s);
    return spu__x86_st(_mm_or_si128(_mm_srl_epi32(v, sc), _mm_sll_epi32(_mm_slli_si128(v, 4), lc)));
}
#endif
#if SPU_SIMD_SSSE3
/* Control vector of the byte rotates, in host byte order: host byte j of
 * the result is host byte SPU_W((SPU_W(j) + sh) & 15) of the operand. */
#define SPU__X86_ROT_SRC(sh, j) (((((j) ^ 3) + (sh)) & 15) ^ 3)
#define SPU__X86_ROT_ROW(sh) { \
    SPU__X86_ROT_SRC(sh,  0), SPU__X86_ROT_SRC(sh,  1), SPU__X86_ROT_SRC(sh,  2), SPU__X86_ROT_SRC(sh,  3), \
    SPU__X86_ROT_SRC(sh,  4), SPU__X86_ROT_SRC(sh,  5), SPU__X86_ROT_SRC(sh,  6), SPU__X86_ROT_SRC(sh,  7), \
    SPU__X86_ROT_SRC(sh,  8), SPU__X86_ROT_SRC(sh,  9), SPU__X86_ROT_SRC(sh, 10), SPU__X86_ROT_SRC(sh, 11), \
    SPU__X86_ROT_SRC(sh, 12), SPU__X86_ROT_SRC(sh, 13), SPU__X86_ROT_SRC(sh, 14), SPU__X86_ROT_SRC(sh, 15)}
static inline __m128i spu__x86_rot_mask(int sh) {
    static SPU_ALIGN16 const unsigned char mask[16][16] = {
        SPU__X86_ROT_ROW( 0), SPU__X86_ROT_ROW( 1), SPU__X86_ROT_ROW( 2), SPU__X86_ROT_ROW( 3),
        SPU__X86_ROT_ROW( 4), SPU__X86_ROT_ROW( 5), SPU__X86_ROT_ROW( 6), SPU__X86_ROT_ROW( 7),
        SPU__X86_ROT_ROW( 8), SPU__X86_ROT_ROW( 9), SPU__X86_ROT_ROW(10), SPU__X86_ROT_ROW(11),
        SPU__X86_ROT_ROW(12), SPU__X86_ROT_ROW(13), SPU__X86_ROT_ROW(14), SPU__X86_ROT_ROW(15)};
    return _mm_load_si128((const __m128i*)mask + (sh & 15));
}
#undef SPU__X86_ROT_ROW
#undef SPU__X86_ROT_SRC
/* Control vectors for left/right byte shifts (0..15, row 16 = all-zero mask 0x80).
 * Host byte j maps to SPU byte (j ^ 3); out-of-range source bytes emit 0x80. */
#define SPU__X86_SHL_SRC(sh, j) ((((j) ^ 3) + (sh)) < 16 ? ((((j) ^ 3) + (sh)) ^ 3) : 0x80)
#define SPU__X86_SHL_ROW(sh) { \
    SPU__X86_SHL_SRC(sh,  0), SPU__X86_SHL_SRC(sh,  1), SPU__X86_SHL_SRC(sh,  2), SPU__X86_SHL_SRC(sh,  3), \
    SPU__X86_SHL_SRC(sh,  4), SPU__X86_SHL_SRC(sh,  5), SPU__X86_SHL_SRC(sh,  6), SPU__X86_SHL_SRC(sh,  7), \
    SPU__X86_SHL_SRC(sh,  8), SPU__X86_SHL_SRC(sh,  9), SPU__X86_SHL_SRC(sh, 10), SPU__X86_SHL_SRC(sh, 11), \
    SPU__X86_SHL_SRC(sh, 12), SPU__X86_SHL_SRC(sh, 13), SPU__X86_SHL_SRC(sh, 14), SPU__X86_SHL_SRC(sh, 15)}
static inline __m128i spu__x86_shlby_mask(int sh) {
    static SPU_ALIGN16 const unsigned char mask[17][16] = {
        SPU__X86_SHL_ROW( 0), SPU__X86_SHL_ROW( 1), SPU__X86_SHL_ROW( 2), SPU__X86_SHL_ROW( 3),
        SPU__X86_SHL_ROW( 4), SPU__X86_SHL_ROW( 5), SPU__X86_SHL_ROW( 6), SPU__X86_SHL_ROW( 7),
        SPU__X86_SHL_ROW( 8), SPU__X86_SHL_ROW( 9), SPU__X86_SHL_ROW(10), SPU__X86_SHL_ROW(11),
        SPU__X86_SHL_ROW(12), SPU__X86_SHL_ROW(13), SPU__X86_SHL_ROW(14), SPU__X86_SHL_ROW(15),
        SPU__X86_SHL_ROW(16)};
    unsigned idx = (unsigned)sh & 31u;
    if (idx > 16u) idx = 16u;
    return _mm_load_si128((const __m128i*)mask + idx);
}
#undef SPU__X86_SHL_ROW
#undef SPU__X86_SHL_SRC
#define SPU__X86_SHR_SRC(sh, j) ((((j) ^ 3) - (sh)) >= 0 ? ((((j) ^ 3) - (sh)) ^ 3) : 0x80)
#define SPU__X86_SHR_ROW(sh) { \
    SPU__X86_SHR_SRC(sh,  0), SPU__X86_SHR_SRC(sh,  1), SPU__X86_SHR_SRC(sh,  2), SPU__X86_SHR_SRC(sh,  3), \
    SPU__X86_SHR_SRC(sh,  4), SPU__X86_SHR_SRC(sh,  5), SPU__X86_SHR_SRC(sh,  6), SPU__X86_SHR_SRC(sh,  7), \
    SPU__X86_SHR_SRC(sh,  8), SPU__X86_SHR_SRC(sh,  9), SPU__X86_SHR_SRC(sh, 10), SPU__X86_SHR_SRC(sh, 11), \
    SPU__X86_SHR_SRC(sh, 12), SPU__X86_SHR_SRC(sh, 13), SPU__X86_SHR_SRC(sh, 14), SPU__X86_SHR_SRC(sh, 15)}
static inline __m128i spu__x86_shrby_mask(int sh) {
    static SPU_ALIGN16 const unsigned char mask[17][16] = {
        SPU__X86_SHR_ROW( 0), SPU__X86_SHR_ROW( 1), SPU__X86_SHR_ROW( 2), SPU__X86_SHR_ROW( 3),
        SPU__X86_SHR_ROW( 4), SPU__X86_SHR_ROW( 5), SPU__X86_SHR_ROW( 6), SPU__X86_SHR_ROW( 7),
        SPU__X86_SHR_ROW( 8), SPU__X86_SHR_ROW( 9), SPU__X86_SHR_ROW(10), SPU__X86_SHR_ROW(11),
        SPU__X86_SHR_ROW(12), SPU__X86_SHR_ROW(13), SPU__X86_SHR_ROW(14), SPU__X86_SHR_ROW(15),
        SPU__X86_SHR_ROW(16)};
    unsigned idx = (unsigned)sh & 31u;
    if (idx > 16u) idx = 16u;
    return _mm_load_si128((const __m128i*)mask + idx);
}
#undef SPU__X86_SHR_ROW
#undef SPU__X86_SHR_SRC
#endif

/* ---- shift / rotate immediate (word lanes) ---- */
static inline u128 spu_shli(u128 a, int sh)  { u128 r; sh&=0x3F; for(int i=0;i<4;i++) r._u32[i]=(sh>31)?0:(a._u32[i]<<sh); return r; }
static inline u128 spu_shlhi(u128 a, int sh) { u128 r; sh&=0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]<<sh); return r; }
static inline u128 spu_roti(u128 a, int sh)  { u128 r; sh&=31; for(int i=0;i<4;i++) r._u32[i]= sh ? ((a._u32[i]<<sh)|(a._u32[i]>>(32-sh))) : a._u32[i]; return r; }
static inline u128 spu_rothi(u128 a, int sh) { u128 r; sh&=15; for(int i=0;i<8;i++) r._u16[i]=(uint16_t)((a._u16[i]<<sh)|(a._u16[i]>>(16-sh))); return r; }
static inline u128 spu_rotmi(u128 a, int i7)  { u128 r; int sh=(0-i7)&0x3F; for(int i=0;i<4;i++) r._u32[i]=(sh>31)?0:(a._u32[i]>>sh); return r; }
static inline u128 spu_rotmai(u128 a, int i7) { u128 r; int sh=(0-i7)&0x3F; for(int i=0;i<4;i++) r._s32[i]=(sh>31)?(a._s32[i]>>31):(a._s32[i]>>sh); return r; }
static inline u128 spu_rotmhi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); return r; }
#if SPU_SIMD_SSSE3
static inline u128 spu_shlqbyi(u128 a, int sh) { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_shlby_mask(sh))); }
static inline u128 spu_rotqbyi(u128 a, int sh) { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_rot_mask(sh))); }
#else
static inline u128 spu_shlqbyi(u128 a, int sh) { u128 r=spu_zero(); sh&=0x1F; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqbyi(u128 a, int sh) { u128 r; sh&=0x0F; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#endif
/* Bit-level quadword shifts/rotates operate on the WHOLE 128-bit big-endian
 * value. Our _u64[0]/_u64[1] are word-SCRAMBLED (host-LE: _u64[0] = word0 |
 * word1<<32, but SPU's MS half is word0<<32 | word1), so native shifts on them
 * corrupt any bits crossing a 32-bit boundary. Assemble the logical hi/lo halves
 * with _u32[0] as most-significant, shift, then disassemble. */
#if SPU_SIMD_X86
static inline u128 spu_shlqbii(u128 a, int sh) { return spu__x86_shlqb(a, sh & 7, 0); }
static inline u128 spu_rotqbii(u128 a, int sh) { return spu__x86_shlqb(a, sh & 7, 1); }
#else
static inline u128 spu_shlqbii(u128 a, int sh) { sh&=7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqbii(u128 a, int sh) { sh&=7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh)|(hi>>(64-sh));
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#endif

/* Helpers that compute with ordinary host arithmetic run between
 * spu_sf_host_begin/end (spu_float_simd.h); keep the compiler from moving
 * that arithmetic across the environment switches. */
#if defined(__clang__)
#define SPU_SF_HOST_FN static inline
#define SPU_SF_HOST_COLD_FN static __attribute__((noinline, cold, unused))
#define SPU_SF_HOST_ARITHMETIC _Pragma("STDC FENV_ACCESS ON")
#elif defined(__GNUC__)
#define SPU_SF_HOST_FN __attribute__((optimize("rounding-math"))) static inline
#define SPU_SF_HOST_COLD_FN __attribute__((optimize("rounding-math"), noinline, cold, unused)) static
#define SPU_SF_HOST_ARITHMETIC
#else
#define SPU_SF_HOST_FN static inline
#define SPU_SF_HOST_COLD_FN static
#define SPU_SF_HOST_ARITHMETIC
#endif
/* ---- single-precision float (4 lanes) ---- */
#if SPU_SF_FAST
/* Cold per-lane fixup when spu_sf_fast_binary returns -bad: valid lanes are
 * already exact in rv, so recompute only the lanes marked in bad. */
static __attribute__((noinline, cold, unused)) __m128i spu__fa_fix(__m128i rv, int bad, __m128i av, __m128i bv) {
    u128 r = spu__sf_st(rv), a = spu__sf_st(av), b = spu__sf_st(bv);
    for (int i = 0; i < 4; i++) if (bad & (1 << i)) r._u32[i] = spu_sf_add(a._u32[i], b._u32[i]);
    return spu__sf_ld(r);
}
static __attribute__((noinline, cold, unused)) __m128i spu__fs_fix(__m128i rv, int bad, __m128i av, __m128i bv) {
    u128 r = spu__sf_st(rv), a = spu__sf_st(av), b = spu__sf_st(bv);
    for (int i = 0; i < 4; i++) if (bad & (1 << i)) r._u32[i] = spu_sf_add(a._u32[i], b._u32[i] ^ 0x80000000u);
    return spu__sf_ld(r);
}
/* The earlier path of a helper, out of line and cold: the compiler must not
 * inline it into the lifted code after the fast form. */
static __attribute__((noinline, cold, unused)) __m128i spu__fa_slow(__m128i av, __m128i bv) { u128 a=spu__sf_st(av), b=spu__sf_st(bv), r; if(spu_sf_simd_binary(r._u32,a._u32,b._u32,0)) return spu__sf_ld(r); for(int i=0;i<4;i++) r._u32[i]=spu_sf_add(a._u32[i],b._u32[i]); return spu__sf_ld(r); }
static __attribute__((noinline, cold, unused)) __m128i spu__fs_slow(__m128i av, __m128i bv) { u128 a=spu__sf_st(av), b=spu__sf_st(bv), r; if(spu_sf_simd_binary(r._u32,a._u32,b._u32,1)) return spu__sf_ld(r); for(int i=0;i<4;i++) r._u32[i]=spu_sf_add(a._u32[i],b._u32[i]^0x80000000u); return spu__sf_ld(r); }
static inline u128 spu_fa(u128 a, u128 b) { u128 r; int st = spu_sf_fast_binary(r._u32, a._u32, b._u32, 0); if (__builtin_expect(st == 1, 1)) return r; return spu__sf_st(st < 0 ? spu__fa_fix(spu__sf_ld(r), -st, spu__sf_ld(a), spu__sf_ld(b)) : spu__fa_slow(spu__sf_ld(a), spu__sf_ld(b))); }
static inline u128 spu_fs(u128 a, u128 b) { u128 r; int st = spu_sf_fast_binary(r._u32, a._u32, b._u32, 1); if (__builtin_expect(st == 1, 1)) return r; return spu__sf_st(st < 0 ? spu__fs_fix(spu__sf_ld(r), -st, spu__sf_ld(a), spu__sf_ld(b)) : spu__fs_slow(spu__sf_ld(a), spu__sf_ld(b))); }
#else
static inline u128 spu_fa(u128 a, u128 b) { u128 r; if(spu_sf_simd_binary(r._u32,a._u32,b._u32,0)) return r; for(int i=0;i<4;i++) r._u32[i]=spu_sf_add(a._u32[i],b._u32[i]); return r; }
static inline u128 spu_fs(u128 a, u128 b) { u128 r; if(spu_sf_simd_binary(r._u32,a._u32,b._u32,1)) return r; for(int i=0;i<4;i++) r._u32[i]=spu_sf_add(a._u32[i],b._u32[i]^0x80000000u); return r; }
#endif

/* RI8 scale: float-to-int uses 2^(173-i8), int-to-float 2^(i8-155).
 * The canonical immediates 173 and 155 are identity conversions. */
#if SPU_SF_X86_SIMD && (defined(__clang__) || defined(__GNUC__))
SPU_SF_HOST_COLD_FN __m128i spu__cflts_slow(__m128i av, int i8) { SPU_SF_HOST_ARITHMETIC u128 a=spu__sf_st(av), r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(173-i8));
    for(int i=0;i<4;i++){ double v=(double)a._f32[i]*f; if(v>2147483647.0)v=2147483647.0; if(v<-2147483648.0)v=-2147483648.0; r._s32[i]=(int32_t)v; }
    spu_sf_host_end(env); return spu__sf_ld(r); }
SPU_SF_HOST_COLD_FN __m128i spu__cfltu_slow(__m128i av, int i8) { SPU_SF_HOST_ARITHMETIC u128 a=spu__sf_st(av), r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(173-i8));
    for(int i=0;i<4;i++){ double v=(double)a._f32[i]*f; if(v<0)v=0; if(v>4294967295.0)v=4294967295.0; r._u32[i]=(uint32_t)v; }
    spu_sf_host_end(env); return spu__sf_ld(r); }
/* Exact zero-MXCSR SSE2 float-to-int conversions inside a held SPU scope.
 * Normal float * 2^k (k in -82..173) is exact in IEEE double with no rounding;
 * cvttpd2dq truncates toward zero independent of host MXCSR rounding mode.
 * NaN lanes or non-DAZ denormals with k >= 127 fall back to spu__cflt*_slow. */
static inline int spu__cflt_need_slow(__m128i raw, int k) {
    const __m128i mag = _mm_and_si128(raw, _mm_set1_epi32(0x7fffffff));
    if (_mm_movemask_epi8(_mm_cmpgt_epi32(mag, _mm_set1_epi32(0x7f800000)))) return 1;
    if (k >= 127 && !(g_spu_sf_host_csr & 0x40u)) {
        const __m128i den = _mm_and_si128(_mm_cmplt_epi32(mag, _mm_set1_epi32(0x00800000)),
                                          _mm_cmpgt_epi32(mag, _mm_setzero_si128()));
        if (_mm_movemask_epi8(den)) return 1;
    }
    return 0;
}
SPU_SF_HOST_FN u128 spu_cflts(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC
    if (spu_sf_in_held_spu_mode() && (unsigned)i8 < 256u) {
        const int k = 173 - i8;
        const __m128i raw = _mm_loadu_si128((const __m128i *)a._u32);
        if (!spu__cflt_need_slow(raw, k)) {
            const __m128 f = _mm_castsi128_ps(raw);
            const __m128i sc64 = _mm_slli_epi64(_mm_cvtsi32_si128(k + 1023), 52);
            const __m128d scale = _mm_castsi128_pd(_mm_unpacklo_epi64(sc64, sc64));
            const __m128d lo_min = _mm_set1_pd(-2147483648.0), hi_max = _mm_set1_pd(2147483647.0);
            const __m128d d0 = _mm_max_pd(lo_min, _mm_min_pd(hi_max, _mm_mul_pd(_mm_cvtps_pd(f), scale)));
            const __m128d d1 = _mm_max_pd(lo_min, _mm_min_pd(hi_max, _mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(f, f)), scale)));
            const __m128i v = _mm_unpacklo_epi64(_mm_cvttpd_epi32(d0), _mm_cvttpd_epi32(d1));
            u128 r; _mm_storeu_si128((__m128i *)r._u32, v); return r;
        }
    }
    return spu__sf_st(spu__cflts_slow(spu__sf_ld(a), i8));
}
SPU_SF_HOST_FN u128 spu_cfltu(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC
    if (spu_sf_in_held_spu_mode() && (unsigned)i8 < 256u) {
        const int k = 173 - i8;
        const __m128i raw = _mm_loadu_si128((const __m128i *)a._u32);
        if (!spu__cflt_need_slow(raw, k)) {
            const __m128 f = _mm_castsi128_ps(raw);
            const __m128i sc64 = _mm_slli_epi64(_mm_cvtsi32_si128(k + 1023), 52);
            const __m128d scale = _mm_castsi128_pd(_mm_unpacklo_epi64(sc64, sc64));
            const __m128d z = _mm_setzero_pd(), hi_max = _mm_set1_pd(4294967295.0), p31 = _mm_set1_pd(2147483648.0);
            const __m128d d0 = _mm_max_pd(z, _mm_min_pd(hi_max, _mm_mul_pd(_mm_cvtps_pd(f), scale)));
            const __m128d d1 = _mm_max_pd(z, _mm_min_pd(hi_max, _mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(f, f)), scale)));
            const __m128d m0 = _mm_cmpge_pd(d0, p31), m1 = _mm_cmpge_pd(d1, p31);
            const __m128i r0 = _mm_cvttpd_epi32(_mm_sub_pd(d0, _mm_and_pd(m0, p31)));
            const __m128i r1 = _mm_cvttpd_epi32(_mm_sub_pd(d1, _mm_and_pd(m1, p31)));
            const __m128i hi = _mm_slli_epi32(_mm_castps_si128(_mm_shuffle_ps(_mm_castpd_ps(m0), _mm_castpd_ps(m1), _MM_SHUFFLE(2, 0, 2, 0))), 31);
            const __m128i v = _mm_xor_si128(_mm_unpacklo_epi64(r0, r1), hi);
            u128 r; _mm_storeu_si128((__m128i *)r._u32, v); return r;
        }
    }
    return spu__sf_st(spu__cfltu_slow(spu__sf_ld(a), i8));
}
#else
SPU_SF_HOST_FN u128 spu_cflts(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(173-i8));
    for(int i=0;i<4;i++){ double v=(double)a._f32[i]*f; if(v>2147483647.0)v=2147483647.0; if(v<-2147483648.0)v=-2147483648.0; r._s32[i]=(int32_t)v; } spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_cfltu(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(173-i8));
    for(int i=0;i<4;i++){ double v=(double)a._f32[i]*f; if(v<0)v=0; if(v>4294967295.0)v=4294967295.0; r._u32[i]=(uint32_t)v; } spu_sf_host_end(env); return r; }
#endif
#if SPU_SF_X86_SIMD && (defined(__clang__) || defined(__GNUC__))
/* The earlier path of csflt, out of line and cold (as spu__fa_slow): the
 * product in double precision, converted by the host in the environment of
 * the caller of the scope (spu_sf_host_begin), or of the caller itself
 * outside a scope. */
SPU_SF_HOST_COLD_FN u128 spu__csflt_slow(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(i8-155));
    for(int i=0;i<4;i++) r._f32[i]=(float)((double)a._s32[i]*f);
    spu_sf_host_end(env); return r; }
/* csflt in a held scope: the product n * 2^k in integers on the four lanes
 * at once (SSE2), rounded like the host converts it (x86;
 * scripts/check_spu_csflt.py compares every bit with the earlier path).
 * csr is the MXCSR of the caller of the scope, the environment that
 * spu_sf_host_begin switches to; k is a scale of the decoders (i8 in
 * 0..255, so k is -155..100).
 *  1. A magnitude below 2^-126 rounds once, from the exact value, to the
 *     denormal grid of 2^-149. FTZ gives a signed zero, unless the magnitude
 *     rounded to 24 bits reaches 2^-126.
 *  2. Else the magnitude rounds to 24 significant bits, by the rounding mode.
 *  3. A result of 2^128 and above is an infinity with round-to-nearest and
 *     with a rounding mode away from zero in magnitude, else the largest
 *     finite single.
 * The position of the highest set bit of a magnitude is the exponent of its
 * exact double: cvtdq2pd is exact for every int32 and raises no MXCSR
 * flag. The fraction of that double holds the 23 bits of m under the
 * highest set bit, then the dropped bits, at fixed positions. So a fixed
 * shift of the bits gives the leading 24 bits and the dropped bits,
 * left-aligned, with half a unit at 0x80. */
static inline __m128i spu__csflt_lanes(__m128i x, int k, uint32_t csr) {
    const __m128i zero = _mm_setzero_si128(), one = _mm_set1_epi32(1), half = _mm_set1_epi32(0x80);
    const __m128i sign = _mm_and_si128(x, _mm_set1_epi32((int)0x80000000u));
    const __m128i mask = _mm_srai_epi32(x, 31);                        /* all ones for a negative word */
    const __m128i m = _mm_sub_epi32(_mm_xor_si128(x, mask), mask);     /* the magnitude, 2^31 for INT_MIN */
    const __m128i bits = _mm_castpd_si128(_mm_cvtepi32_pd(m)), bits_high = _mm_castpd_si128(_mm_cvtepi32_pd(_mm_unpackhi_epi64(m, m)));
    const __m128i exponent = _mm_and_si128(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(_mm_srli_epi64(bits, 52)), _mm_castsi128_ps(_mm_srli_epi64(bits_high, 52)), 0x88)),
                                            _mm_set1_epi32(0x7FF)); /* without the sign of a negative lane */
    const __m128i top = _mm_add_epi32(exponent, _mm_set1_epi32(-1023));   /* the position of the highest set bit, 0 for 0 */
    /* The fraction of the double holds 52 bits of m under the highest set
     * bit: first the 23 bits under the leading bit, then the dropped bits,
     * at fixed positions. q: the four low dwords of the bits moved by 21. */
    const __m128i q = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(_mm_srli_epi64(bits, 21)), _mm_castsi128_ps(_mm_srli_epi64(bits_high, 21)), 0x88));
    const __m128i sig = _mm_or_si128(_mm_srli_epi32(q, 8), _mm_set1_epi32(0x800000));   /* the leading 24 bits */
    const __m128i rem = _mm_and_si128(q, _mm_set1_epi32(0xFF));   /* the dropped bits, left-aligned, half a unit at 0x80 */
    /* Step 2. A compare gives a mask of all ones: a lane that rounds up
     * subtracts one. A tie rounds up with an odd value. */
    const unsigned rc = csr >> 13 & 3u;
    const __m128i away = _mm_and_si128(_mm_xor_si128(_mm_cmpeq_epi32(sign, _mm_set1_epi32((int)0x80000000u)), _mm_set1_epi32(rc == 2u ? -1 : 0)),
                                       _mm_set1_epi32(rc == 1u || rc == 2u ? -1 : 0));   /* a directed mode rounds away from zero in magnitude */
    __m128i increment;
    if (rc == 0u)
        increment = _mm_or_si128(_mm_cmpgt_epi32(rem, half), _mm_and_si128(_mm_cmpeq_epi32(rem, half), _mm_cmpeq_epi32(_mm_and_si128(sig, one), one)));
    else
        increment = _mm_and_si128(away, _mm_cmpgt_epi32(rem, zero));
    /* The single: the biased exponent less one, plus the leading 24 bits,
     * minus one for a lane that rounds up. The sum carries into the exponent. */
    const __m128i e1 = _mm_add_epi32(top, _mm_set1_epi32(k + 126));
    __m128i r = _mm_or_si128(sign, _mm_sub_epi32(_mm_add_epi32(_mm_slli_epi32(e1, 23), sig), increment));
    if (k < -126 || k > 95) {
        /* e: the biased exponent after the rounding to 24 bits. */
        const __m128i e = _mm_sub_epi32(_mm_add_epi32(top, _mm_set1_epi32(k + 127)), _mm_cmpeq_epi32(_mm_sub_epi32(sig, increment), _mm_set1_epi32(0x1000000)));
        if (k < -126) {
            /* Step 1: the lanes below 2^-126. d: bits dropped to the denormal grid. */
            const int d = -149 - k;
            __m128i q;
            if (d > 0) {
                q = _mm_sra_epi32(m, _mm_cvtsi32_si128(d));            /* the count is in the low 64 bits */
                const __m128i rest = _mm_and_si128(m, _mm_set1_epi32((1 << d) - 1)), dhalf = _mm_set1_epi32(1 << (d - 1));
                const __m128i add = rc == 0u ? _mm_or_si128(_mm_cmpgt_epi32(rest, dhalf), _mm_and_si128(_mm_cmpeq_epi32(rest, dhalf), _mm_cmpeq_epi32(_mm_and_si128(q, one), one)))
                                             : _mm_and_si128(away, _mm_cmpgt_epi32(rest, zero));
                q = _mm_sub_epi32(q, add);
            } else
                q = _mm_sll_epi32(m, _mm_cvtsi32_si128(-d));
            const __m128i under = _mm_cmpgt_epi32(one, e);             /* e <= 0: a carry to 2^-126 stays out */
            const __m128i under_value = csr & 0x8000u ? sign : _mm_or_si128(sign, q);   /* FTZ: a signed zero */
            r = _mm_or_si128(_mm_and_si128(under, under_value), _mm_andnot_si128(under, r));
        }
        if (k > 95) {
            /* Step 3. */
            const __m128i over = _mm_cmpgt_epi32(e, _mm_set1_epi32(254));
            const __m128i inf = _mm_or_si128(away, _mm_set1_epi32(rc == 0u ? -1 : 0));
            const __m128i over_value = _mm_or_si128(sign, _mm_or_si128(_mm_and_si128(inf, _mm_set1_epi32(0x7F800000)), _mm_andnot_si128(inf, _mm_set1_epi32(0x7F7FFFFF))));
            r = _mm_or_si128(_mm_and_si128(over, over_value), _mm_andnot_si128(over, r));
        }
    }
    return _mm_andnot_si128(_mm_cmpeq_epi32(x, zero), r);              /* a zero word gives +0 */
}
/* The default path of csflt is a held scope (SPU mode in the MXCSR): the
 * form above, with no MXCSR write, no exp2 and no rounding by the host.
 * The MXCSR is read first: the read is slow and serial, and it overlaps
 * the thread-local reads and the lanes. */
#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
SPU_SF_HOST_FN u128 spu_csflt(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r;
#if SPU_SF_TRUST_SCOPE
    if (__builtin_expect(g_spu_sf_simd_scope && (unsigned)i8 < 256u, 1)) {
#else
    uint32_t csr = _mm_getcsr();
    if (spu_sf_csr_is_spu(csr) && g_spu_sf_simd_scope && (unsigned)i8 < 256u) {
#endif
        __m128i v = spu__csflt_lanes(_mm_loadu_si128((const __m128i *)a._u32), i8 - 155, g_spu_sf_host_csr);
        r._u64[0] = (uint64_t)_mm_cvtsi128_si64(v); r._u64[1] = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(v, v)); return r;
    }
    return spu__csflt_slow(a, i8);
}
#else
SPU_SF_HOST_FN u128 spu_csflt(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(i8-155));
    for(int i=0;i<4;i++) r._f32[i]=(float)((double)a._s32[i]*f); spu_sf_host_end(env); return r; }
#endif
#if SPU_SF_X86_SIMD && (defined(__clang__) || defined(__GNUC__))
SPU_SF_HOST_COLD_FN __m128i spu__cuflt_slow(__m128i av, int i8) { SPU_SF_HOST_ARITHMETIC u128 a=spu__sf_st(av), r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(i8-155));
    for(int i=0;i<4;i++) r._f32[i]=(float)((double)a._u32[i]*f);
    spu_sf_host_end(env); return spu__sf_ld(r); }
/* cuflt in a held scope: unsigned int32 * 2^k in SSE2 without MXCSR switch or
 * exp2. Split u into (u & 0xFFFF) + (u >> 16) * 65536.0 in exact double to get
 * top bit and 31 fraction/dropped bits with zero rounding. */
static inline __m128i spu__cuflt_lanes(__m128i ux, int ku, uint32_t ucsr) {
    const __m128i uzero = _mm_setzero_si128(), uone = _mm_set1_epi32(1), uhalf = _mm_set1_epi32(128);
    const __m128i xlo = _mm_and_si128(ux, _mm_set1_epi32(0xFFFF));
    const __m128i xhi = _mm_srli_epi32(ux, 16);
    const __m128d s16 = _mm_set1_pd(65536.0);
    const __m128i ubits = _mm_castpd_si128(_mm_add_pd(_mm_cvtepi32_pd(xlo), _mm_mul_pd(_mm_cvtepi32_pd(xhi), s16)));
    const __m128i ubits_hi = _mm_castpd_si128(_mm_add_pd(_mm_cvtepi32_pd(_mm_unpackhi_epi64(xlo, xlo)),
                                                         _mm_mul_pd(_mm_cvtepi32_pd(_mm_unpackhi_epi64(xhi, xhi)), s16)));
    const __m128i uexp = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(_mm_srli_epi64(ubits, 52)),
                                                         _mm_castsi128_ps(_mm_srli_epi64(ubits_hi, 52)), 0x88));
    const __m128i utop = _mm_sub_epi32(uexp, _mm_set1_epi32(1023));
    const __m128i uq = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(_mm_srli_epi64(ubits, 21)),
                                                       _mm_castsi128_ps(_mm_srli_epi64(ubits_hi, 21)), 0x88));
    const __m128i usig = _mm_or_si128(_mm_srli_epi32(uq, 8), _mm_set1_epi32(0x800000));
    const __m128i urem = _mm_and_si128(uq, _mm_set1_epi32(255));
    const unsigned urc = (ucsr >> 13) & 3u;
    __m128i uinc;
    if (urc == 0u)
        uinc = _mm_or_si128(_mm_cmpgt_epi32(urem, uhalf), _mm_and_si128(_mm_cmpeq_epi32(urem, uhalf), _mm_cmpeq_epi32(_mm_and_si128(usig, uone), uone)));
    else if (urc == 2u)
        uinc = _mm_cmpgt_epi32(urem, uzero);
    else
        uinc = uzero;
    const __m128i ue1 = _mm_add_epi32(utop, _mm_set1_epi32(ku + 126));
    __m128i ur = _mm_sub_epi32(_mm_add_epi32(_mm_slli_epi32(ue1, 23), usig), uinc);
    if (ku <= -127 || ku >= 96) {
        const __m128i ue = _mm_sub_epi32(_mm_add_epi32(utop, _mm_set1_epi32(ku + 127)),
                                         _mm_cmpeq_epi32(_mm_sub_epi32(usig, uinc), _mm_set1_epi32(0x1000000)));
        if (ku <= -127) {
            const int ud = -149 - ku;
            __m128i udq;
            if (ud > 0) {
                udq = _mm_srl_epi32(ux, _mm_cvtsi32_si128(ud));
                const __m128i urest = _mm_and_si128(ux, _mm_set1_epi32((1 << ud) - 1)), udhalf = _mm_set1_epi32(1 << (ud - 1));
                const __m128i uadd = urc == 0u ? _mm_or_si128(_mm_cmpgt_epi32(urest, udhalf), _mm_and_si128(_mm_cmpeq_epi32(urest, udhalf), _mm_cmpeq_epi32(_mm_and_si128(udq, uone), uone)))
                                               : (urc == 2u ? _mm_cmpgt_epi32(urest, uzero) : uzero);
                udq = _mm_sub_epi32(udq, uadd);
            } else
                udq = _mm_sll_epi32(ux, _mm_cvtsi32_si128(-ud));
            const __m128i uunder = _mm_cmpgt_epi32(uone, ue);
            const __m128i uunder_val = (ucsr & 0x8000u) ? uzero : udq;
            ur = _mm_or_si128(_mm_and_si128(uunder, uunder_val), _mm_andnot_si128(uunder, ur));
        }
        if (ku >= 96) {
            const __m128i uover = _mm_cmpgt_epi32(ue, _mm_set1_epi32(254));
            const __m128i uover_val = _mm_set1_epi32((urc == 0u || urc == 2u) ? 0x7F800000 : 0x7F7FFFFF);
            ur = _mm_or_si128(_mm_and_si128(uover, uover_val), _mm_andnot_si128(uover, ur));
        }
    }
    return _mm_andnot_si128(_mm_cmpeq_epi32(ux, uzero), ur);
}
SPU_SF_HOST_FN u128 spu_cuflt(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC
    if (spu_sf_in_held_spu_mode() && (unsigned)i8 < 256u) {
        const int scale = i8 - 155;
        const __m128i v = spu__cuflt_lanes(_mm_loadu_si128((const __m128i *)a._u32), scale, g_spu_sf_host_csr);
        u128 r; _mm_storeu_si128((__m128i *)r._u32, v); return r;
    }
    return spu__sf_st(spu__cuflt_slow(spu__sf_ld(a), i8));
}
#else
SPU_SF_HOST_FN u128 spu_cuflt(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(i8-155));
    for(int i=0;i<4;i++) r._f32[i]=(float)((double)a._u32[i]*f); spu_sf_host_end(env); return r; }
#endif
static inline u128 spu_fm(u128 a, u128 b) { u128 r; SPU_FM_CALL(r, a, b); return r; }
#if SPU_SF_FAST
/* Cold per-lane fixup when spu_sf_fast_fused returns -bad: valid lanes are
 * already exact in rv, so recompute only the lanes marked in bad. */
static __attribute__((noinline, cold, unused)) __m128i spu__fma_fix(__m128i rv, int bad, __m128i av, __m128i bv, __m128i cv) {
    u128 r = spu__sf_st(rv), a = spu__sf_st(av), b = spu__sf_st(bv), c = spu__sf_st(cv);
    for (int i = 0; i < 4; i++) if (bad & (1 << i)) r._u32[i] = spu_sf_madd(a._u32[i], b._u32[i], c._u32[i], 0);
    return spu__sf_ld(r);
}
static __attribute__((noinline, cold, unused)) __m128i spu__fms_fix(__m128i rv, int bad, __m128i av, __m128i bv, __m128i cv) {
    u128 r = spu__sf_st(rv), a = spu__sf_st(av), b = spu__sf_st(bv), c = spu__sf_st(cv);
    for (int i = 0; i < 4; i++) if (bad & (1 << i)) r._u32[i] = spu_sf_madd(a._u32[i], b._u32[i], c._u32[i] ^ 0x80000000u, 0);
    return spu__sf_ld(r);
}
static __attribute__((noinline, cold, unused)) __m128i spu__fnms_fix(__m128i rv, int bad, __m128i av, __m128i bv, __m128i cv) {
    u128 r = spu__sf_st(rv), a = spu__sf_st(av), b = spu__sf_st(bv), c = spu__sf_st(cv);
    for (int i = 0; i < 4; i++) if (bad & (1 << i)) r._u32[i] = spu_sf_madd(a._u32[i], b._u32[i], c._u32[i], 0x80000000u);
    return spu__sf_ld(r);
}
/* The earlier path of the fused family, out of line and cold: the scoped host
 * form with the CPUID admission, else the exact integer helper. */
static __attribute__((noinline, cold, unused)) __m128i spu__fma_slow(__m128i av, __m128i bv, __m128i cv) { u128 a=spu__sf_st(av), b=spu__sf_st(bv), c=spu__sf_st(cv), r; if(spu_sf_simd_fused(r._u32,a._u32,b._u32,c._u32,0,0)) return spu__sf_ld(r); for(int i=0;i<4;i++) r._u32[i]=spu_sf_madd(a._u32[i],b._u32[i],c._u32[i],0); return spu__sf_ld(r); }
static __attribute__((noinline, cold, unused)) __m128i spu__fms_slow(__m128i av, __m128i bv, __m128i cv) { u128 a=spu__sf_st(av), b=spu__sf_st(bv), c=spu__sf_st(cv), r; if(spu_sf_simd_fused(r._u32,a._u32,b._u32,c._u32,0,0x80000000u)) return spu__sf_ld(r); for(int i=0;i<4;i++) r._u32[i]=spu_sf_madd(a._u32[i],b._u32[i],c._u32[i]^0x80000000u,0); return spu__sf_ld(r); }
static __attribute__((noinline, cold, unused)) __m128i spu__fnms_slow(__m128i av, __m128i bv, __m128i cv) { u128 a=spu__sf_st(av), b=spu__sf_st(bv), c=spu__sf_st(cv), r; if(spu_sf_simd_fused(r._u32,a._u32,b._u32,c._u32,0x80000000u,0)) return spu__sf_ld(r); for(int i=0;i<4;i++) r._u32[i]=spu_sf_madd(a._u32[i],b._u32[i],c._u32[i],0x80000000u); return spu__sf_ld(r); }
static inline u128 spu_fma(u128 a, u128 b, u128 c)  { u128 r; int st = spu_sf_fast_fused(r._u32, a._u32, b._u32, c._u32, 0, 0); if (__builtin_expect(st == 1, 1)) return r; return spu__sf_st(st < 0 ? spu__fma_fix(spu__sf_ld(r), -st, spu__sf_ld(a), spu__sf_ld(b), spu__sf_ld(c)) : spu__fma_slow(spu__sf_ld(a), spu__sf_ld(b), spu__sf_ld(c))); }
static inline u128 spu_fms(u128 a, u128 b, u128 c)  { u128 r; int st = spu_sf_fast_fused(r._u32, a._u32, b._u32, c._u32, 0, 0x80000000u); if (__builtin_expect(st == 1, 1)) return r; return spu__sf_st(st < 0 ? spu__fms_fix(spu__sf_ld(r), -st, spu__sf_ld(a), spu__sf_ld(b), spu__sf_ld(c)) : spu__fms_slow(spu__sf_ld(a), spu__sf_ld(b), spu__sf_ld(c))); }
static inline u128 spu_fnms(u128 a, u128 b, u128 c) { u128 r; int st = spu_sf_fast_fused(r._u32, a._u32, b._u32, c._u32, 0x80000000u, 0); if (__builtin_expect(st == 1, 1)) return r; return spu__sf_st(st < 0 ? spu__fnms_fix(spu__sf_ld(r), -st, spu__sf_ld(a), spu__sf_ld(b), spu__sf_ld(c)) : spu__fnms_slow(spu__sf_ld(a), spu__sf_ld(b), spu__sf_ld(c))); }
#else
static inline u128 spu_fma(u128 a, u128 b, u128 c)  { u128 r; if(spu_sf_simd_fused(r._u32,a._u32,b._u32,c._u32,0,0)) return r; for(int i=0;i<4;i++) r._u32[i]=spu_sf_madd(a._u32[i],b._u32[i],c._u32[i],0); return r; }
static inline u128 spu_fms(u128 a, u128 b, u128 c)  { u128 r; if(spu_sf_simd_fused(r._u32,a._u32,b._u32,c._u32,0,0x80000000u)) return r; for(int i=0;i<4;i++) r._u32[i]=spu_sf_madd(a._u32[i],b._u32[i],c._u32[i]^0x80000000u,0); return r; }
static inline u128 spu_fnms(u128 a, u128 b, u128 c) { u128 r; if(spu_sf_simd_fused(r._u32,a._u32,b._u32,c._u32,0x80000000u,0)) return r; for(int i=0;i<4;i++) r._u32[i]=spu_sf_madd(a._u32[i],b._u32[i],c._u32[i],0x80000000u); return r; }
#endif
/* Float compares in integers: the results of host IEEE compares in an
 * ordinary environment (exponent-255 with a fraction is unordered and
 * false, +0 equals -0, denormals compare by value), but independent of the
 * MXCSR, which holds SPU mode inside a float scope. */
static inline int spu__f32_unordered(uint32_t x) { return (x & 0x7fffffffu) > 0x7f800000u; }
static inline int32_t spu__f32_order(uint32_t x) { return (x & 0x80000000u) ? -(int32_t)(x & 0x7fffffffu) : (int32_t)x; }
#if SPU_SIMD_X86
static inline __m128i spu__x86_f32_nan(__m128i aa, __m128i ab) {
    const __m128i inf = _mm_set1_epi32(0x7f800000);
    return _mm_or_si128(_mm_cmpgt_epi32(aa, inf), _mm_cmpgt_epi32(ab, inf));
}
static inline __m128i spu__x86_f32_order(__m128i v, __m128i av) {
    const __m128i sgn = _mm_srai_epi32(v, 31);
    return _mm_sub_epi32(_mm_xor_si128(av, sgn), sgn);
}
static inline u128 spu_fceq(u128 a, u128 b) {
    const __m128i va = spu__x86_ld(a), vb = spu__x86_ld(b), mask = _mm_set1_epi32(0x7fffffff);
    const __m128i aa = _mm_and_si128(va, mask), ab = _mm_and_si128(vb, mask);
    const __m128i eq = _mm_or_si128(_mm_cmpeq_epi32(va, vb),
                                    _mm_cmpeq_epi32(_mm_or_si128(aa, ab), _mm_setzero_si128()));
    return spu__x86_st(_mm_andnot_si128(spu__x86_f32_nan(aa, ab), eq));
}
static inline u128 spu_fcgt(u128 a, u128 b) {
    const __m128i va = spu__x86_ld(a), vb = spu__x86_ld(b), mask = _mm_set1_epi32(0x7fffffff);
    const __m128i aa = _mm_and_si128(va, mask), ab = _mm_and_si128(vb, mask);
    const __m128i gt = _mm_cmpgt_epi32(spu__x86_f32_order(va, aa), spu__x86_f32_order(vb, ab));
    return spu__x86_st(_mm_andnot_si128(spu__x86_f32_nan(aa, ab), gt));
}
#else
static inline u128 spu_fceq(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(!spu__f32_unordered(a._u32[i]) && !spu__f32_unordered(b._u32[i]) && spu__f32_order(a._u32[i])==spu__f32_order(b._u32[i]))?0xFFFFFFFFu:0; return r; }
static inline u128 spu_fcgt(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(!spu__f32_unordered(a._u32[i]) && !spu__f32_unordered(b._u32[i]) && spu__f32_order(a._u32[i])>spu__f32_order(b._u32[i]))?0xFFFFFFFFu:0; return r; }
#endif

/* ---- SPU double-precision (2 doubles/reg; dword i = words 2i(high),2i+1(low)).
 * Reassemble via _u32 -- our u128 is host-LE, so a naive _f64[i] would SWAP the
 * two words. Semantics from RPCS3 SPUInterpreter (DFASM / DFMA / FESD / FRDS). ---- */
static inline double spu__dget(u128 r, int i) {
    uint64_t u = ((uint64_t)r._u32[i*2] << 32) | r._u32[i*2+1];
    double d; memcpy(&d, &u, sizeof d); return d;
}
static inline void spu__dset(u128* r, int i, double d) {
    uint64_t u; memcpy(&u, &d, sizeof u);
    r->_u32[i*2] = (uint32_t)(u >> 32); r->_u32[i*2+1] = (uint32_t)u;
}
SPU_SF_HOST_FN u128 spu_dfa(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)+spu__dget(b,i)); spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfs(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)-spu__dget(b,i)); spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfm(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)*spu__dget(b,i)); spu_sf_host_end(env); return r; }
/* double FMA family: c = rt (accumulator, 3-register). */
SPU_SF_HOST_FN u128 spu_dfma(u128 a, u128 b, u128 t) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)*spu__dget(b,i)+spu__dget(t,i)); spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfms(u128 a, u128 b, u128 t) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)*spu__dget(b,i)-spu__dget(t,i)); spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfnms(u128 a, u128 b, u128 t) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(t,i)-spu__dget(a,i)*spu__dget(b,i)); spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfnma(u128 a, u128 b, u128 t) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++) spu__dset(&r,i, -(spu__dget(a,i)*spu__dget(b,i)+spu__dget(t,i))); spu_sf_host_end(env); return r; }
/* double compares -> per-lane 64-bit mask (RPCS3 stubs these; sane impl here). */
SPU_SF_HOST_FN u128 spu_dfceq(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++){ uint64_t m=(spu__dget(a,i)==spu__dget(b,i))?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfcmeq(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++){ double x=spu__dget(a,i),y=spu__dget(b,i); if(x<0)x=-x; if(y<0)y=-y; uint64_t m=(x==y)?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } spu_sf_host_end(env); return r; }
/* Singles occupy preferred words 0 and 2 when converting doubleword lanes. */
SPU_SF_HOST_FN u128 spu_fesd(u128 a) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); memset(&r,0,sizeof r); for(int i=0;i<2;i++) spu__dset(&r,i,(double)a._f32[i*2]); spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_frds(u128 a) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); memset(&r,0,sizeof r); for(int i=0;i<2;i++) r._f32[i*2]=(float)spu__dget(a,i); spu_sf_host_end(env); return r; }
/* mpyhhu: high-16 x high-16 of each word, unsigned, full 32-bit product. */
static inline u128 spu_mpyhhu(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[2*i+1]*(uint32_t)b._u16[2*i+1]; return r; }
/* cgx: extended carry-generate, carry-in = low bit of old rt (RPCS3 CGX). */
static inline u128 spu_cgx(u128 a, u128 b, u128 t){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)(t._u32[i]&1u)+a._u32[i]+b._u32[i])>>32); return r; }

/* ---- remaining SPU ISA ops (RPCS3 SPUInterpreter: EQV/ABSDB/AVGB/MPYHHA/
 * MPYHHAU/DFCGT/DFCMGT/XORBI/DFTSV). Completes the lifter's opcode coverage. ---- */
static inline u128 spu_eqv(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=~(a._u32[i]^b._u32[i]); return r; }
static inline u128 spu_xorbi(u128 a, int32_t imm){ u128 r; for(int i=0;i<16;i++) r._u8[i]=(uint8_t)(a._u8[i]^(uint8_t)imm); return r; }
static inline u128 spu_absdb(u128 a, u128 b)  { u128 r; for(int i=0;i<16;i++){ uint8_t x=a._u8[i],y=b._u8[i]; r._u8[i]=(uint8_t)(x>y?x-y:y-x); } return r; }
static inline u128 spu_avgb(u128 a, u128 b)   { u128 r; for(int i=0;i<16;i++) r._u8[i]=(uint8_t)(((uint32_t)a._u8[i]+(uint32_t)b._u8[i]+1u)>>1); return r; }
/* mpyhha/mpyhhau: high-16 x high-16, ACCUMULATE into rt (3-register). */
static inline u128 spu_mpyhha(u128 a, u128 b, u128 t)  { u128 r; for(int i=0;i<4;i++) r._s32[i]=t._s32[i]+(int32_t)a._s16[2*i+1]*(int32_t)b._s16[2*i+1]; return r; }
static inline u128 spu_mpyhhau(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=t._u32[i]+(uint32_t)a._u16[2*i+1]*(uint32_t)b._u16[2*i+1]; return r; }
/* double compare greater (RPCS3 stubs these; sane impl) -> per-lane mask. */
SPU_SF_HOST_FN u128 spu_dfcgt(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++){ uint64_t m=(spu__dget(a,i)>spu__dget(b,i))?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } spu_sf_host_end(env); return r; }
SPU_SF_HOST_FN u128 spu_dfcmgt(u128 a, u128 b) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); for(int i=0;i<2;i++){ double x=spu__dget(a,i),y=spu__dget(b,i); if(x<0)x=-x; if(y<0)y=-y; uint64_t m=(x>y)?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } spu_sf_host_end(env); return r; }
/* dftsv: double test special value -- RPCS3 stubs (fatal); 0 = no special. */
static inline u128 spu_dftsv(u128 a, int32_t imm){ (void)a; (void)imm; u128 r; memset(&r,0,sizeof r); return r; }

/* ---- Phase 2: register-variable shifts/rotates ---- */
static inline u128 spu_shl(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=b._u32[i]&0x3F; r._u32[i]=(sh>31)?0:(a._u32[i]<<sh); } return r; }
static inline u128 spu_shlh(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=b._u16[i]&0x1F; r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]<<sh); } return r; }
static inline u128 spu_rot(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=b._u32[i]&31; r._u32[i]= sh ? ((a._u32[i]<<sh)|(a._u32[i]>>(32-sh))) : a._u32[i]; } return r; }
static inline u128 spu_roth(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=b._u16[i]&15; r._u16[i]= sh ? (uint16_t)((a._u16[i]<<sh)|(a._u16[i]>>(16-sh))) : a._u16[i]; } return r; }
#if SPU_SIMD_X86
static inline u128 spu_shlqbi(u128 a, u128 b) { return spu__x86_shlqb(a, (int)(b._u32[0] & 7u), 0); }
static inline u128 spu_rotqbi(u128 a, u128 b) { return spu__x86_shlqb(a, (int)(b._u32[0] & 7u), 1); }
#else
static inline u128 spu_shlqbi(u128 a, u128 b){ int sh=b._u32[0]&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqbi(u128 a, u128 b){ int sh=b._u32[0]&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh)|(hi>>(64-sh));
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#endif
#if SPU_SIMD_SSSE3
static inline u128 spu_shlqby(u128 a, u128 b)   { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_shlby_mask((int)b._u32[0]))); }
static inline u128 spu_rotqby(u128 a, u128 b) { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_rot_mask((int)b._u32[0]))); }
static inline u128 spu_shlqbybi(u128 a, u128 b) { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_shlby_mask((int)(b._u32[0] >> 3)))); }
static inline u128 spu_rotqbybi(u128 a, u128 b) { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_rot_mask((int)(b._u32[0] >> 3)))); }
#else
static inline u128 spu_shlqby(u128 a, u128 b){ int sh=b._u32[0]&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqby(u128 a, u128 b){ int sh=b._u32[0]&0x0F; u128 r; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
static inline u128 spu_shlqbybi(u128 a, u128 b){ int sh=(b._u32[0]>>3)&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqbybi(u128 a, u128 b){ int sh=(b._u32[0]>>3)&0x0F; u128 r; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#endif

/* ---- Phase 2: rotmahi ---- */
static inline u128 spu_rotmahi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._s16[i]=(sh>15)?(a._s16[i]>>15):(a._s16[i]>>sh); return r; }

/* ---- Phase 2: byte/half immediate compares ---- */
static inline u128 spu_ceqbi(u128 a, int32_t imm)  { u128 r; uint8_t v=(uint8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]==v)?0xFFu:0; return r; }
static inline u128 spu_ceqhi(u128 a, int32_t imm)  { u128 r; int16_t v=(int16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]==v)?0xFFFFu:0; return r; }
static inline u128 spu_clgtbi(u128 a, int32_t imm) { u128 r; uint8_t v=(uint8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]>v)?0xFFu:0; return r; }
static inline u128 spu_clgthi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]>v)?0xFFFFu:0; return r; }
static inline u128 spu_cgthi(u128 a, int32_t imm)  { u128 r; int16_t v=(int16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]>v)?0xFFFFu:0; return r; }
static inline u128 spu_cgtbi(u128 a, int32_t imm)  { u128 r; int8_t v=(int8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._s8[i]>v)?0xFFu:0; return r; }

/* ---- Phase 2: misc one-offs ---- */
static inline u128 spu_fscrrd(u128 a) { (void)a; return spu_zero(); }
static inline u128 spu_gb(u128 a) {
    uint32_t v = ((a._u32[0]&1)<<3)|((a._u32[1]&1)<<2)|((a._u32[2]&1)<<1)|(a._u32[3]&1);
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
static inline u128 spu_gbh(u128 a) {
    /* gather LSB of each SPU halfword H into bit (7-H). SPU halfword H maps to
     * our _u16[H^1] (the within-word halfword swap of the value layout). */
    uint32_t v=0; for(int i=0;i<8;i++) v |= ((uint32_t)(a._u16[i^1]&1) << (7-i));
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
/* gather LSB of each SPU byte i into bit (15-i); exact inverse of spu_fsmb.
 * SPU byte i lives at our _u8[SPU_W(i)] (byte-reversed within each word). */
static inline u128 spu_gbb(u128 a) {
    uint32_t v=0; for(int i=0;i<16;i++) v |= ((uint32_t)(a._u8[SPU_W(i)]&1) << (15-i));
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
static inline u128 spu_cg(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)a._u32[i]+(uint64_t)b._u32[i])>>32); return r; }
/* sumb: sum the 4 bytes of each word. Per CBEA, RT halfword 2i (the HIGH half of
 * word i) = sum of RB's 4 bytes of word i; halfword 2i+1 (LOW half) = sum of RA's
 * 4 bytes of word i. Computed on word VALUES so byte order is irrelevant. */
static inline u128 spu_sumb(u128 a, u128 b) {
    u128 r;
    for(int i=0;i<4;i++) {
        uint32_t wa=a._u32[i], wb=b._u32[i];
        uint32_t sa=((wa>>24)&0xFF)+((wa>>16)&0xFF)+((wa>>8)&0xFF)+(wa&0xFF);
        uint32_t sb=((wb>>24)&0xFF)+((wb>>16)&0xFF)+((wb>>8)&0xFF)+(wb&0xFF);
        r._u32[i]=(sb<<16)|sa;
    }
    return r;
}
/* Borrow generate: carry-out of (b + ~a + 1) == (b >= a unsigned ? 1 : 0).
 * The subtract-side sibling of cg; pairs with sf/sfx for extended subtraction. */
static inline u128 spu_bg(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)b._u32[i]+(uint64_t)(~a._u32[i])+1u)>>32); return r; }
static inline u128 spu_addx(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+b._u32[i]+(t._u32[i]&1); return r; }
/* LE host: high half of word i = _s16[2i+1], low half = _s16[2i]. */
static inline u128 spu_mpyh(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._s32[i]=((int32_t)a._s16[2*i+1] * (int32_t)b._s16[2*i]) << 16; return r; }
static inline u128 spu_mpyhh(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[2*i+1] * (int32_t)b._s16[2*i+1]; return r; }
static inline u128 spu_mpys(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++){ int32_t p=(int32_t)a._s16[2*i]*(int32_t)b._s16[2*i]; r._s32[i]=(int16_t)(p>>16); } return r; }
static inline u128 spu_mpyui(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[2*i]*(uint32_t)(uint16_t)imm; return r; }
#if SPU_SIMD_X86
static inline u128 spu_fcmeq(u128 a, u128 b) {
    const __m128i mask = _mm_set1_epi32(0x7fffffff);
    const __m128i aa = _mm_and_si128(spu__x86_ld(a), mask), ab = _mm_and_si128(spu__x86_ld(b), mask);
    return spu__x86_st(_mm_andnot_si128(spu__x86_f32_nan(aa, ab), _mm_cmpeq_epi32(aa, ab)));
}
static inline u128 spu_fcmgt(u128 a, u128 b) {
    const __m128i mask = _mm_set1_epi32(0x7fffffff);
    const __m128i aa = _mm_and_si128(spu__x86_ld(a), mask), ab = _mm_and_si128(spu__x86_ld(b), mask);
    return spu__x86_st(_mm_andnot_si128(spu__x86_f32_nan(aa, ab), _mm_cmpgt_epi32(aa, ab)));
}
#else
static inline u128 spu_fcmeq(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(!spu__f32_unordered(a._u32[i]) && !spu__f32_unordered(b._u32[i]) && (a._u32[i]&0x7fffffffu)==(b._u32[i]&0x7fffffffu))?0xFFFFFFFFu:0; return r; }
static inline u128 spu_fcmgt(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(!spu__f32_unordered(a._u32[i]) && !spu__f32_unordered(b._u32[i]) && (a._u32[i]&0x7fffffffu)>(b._u32[i]&0x7fffffffu))?0xFFFFFFFFu:0; return r; }
#endif
static const uint32_t spu_frest_fraction_lut[32] = {
    0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
    0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
    0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
    0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07
};

static const uint32_t spu_frsqest_fraction_lut[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};

static inline u128 spu_frsqest(u128 a) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = a._u32[i];
        uint32_t exp  = (bits >> 23) & 0xFFu;
        uint32_t frac_idx = (bits >> 18) & 0x3Fu;
        uint32_t rexp = (exp == 0u) ? 0xFFu : (190u - (exp + 1u) / 2u);
        uint32_t fraction = spu_frsqest_fraction_lut[frac_idx];
        uint32_t out = (rexp << 23) | (fraction & 0x7FFFFFu);
        memcpy(&r._f32[i], &out, sizeof out);
    }
    return r;
}
/* frest: reciprocal estimate (refined by the following spu_fi Newton step).
 * Full-precision 1/x is exact after fi and >= HW-estimate accuracy. */
static inline u128 spu_frest(u128 a) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = a._u32[i];
        uint32_t sign = bits & 0x80000000u;
        uint32_t exp  = (bits >> 23) & 0xFFu;
        uint32_t frac_idx = (bits >> 18) & 0x1Fu;
        uint32_t out;
        if (exp == 0u) {
            /* zero or denormal operand: ISA p.215 "1/0 is defined to give the
             * maximum SPU single-precision extended-range fp number", sign of
             * the (zero) input preserved. Same bucket for true denormals
             * (their biased exponent field is also 0). */
            out = sign | 0x7FFFFFFFu;
        } else {
            /* result biased exponent = 253 - input biased exponent (253 =
             * 2*127-1, i.e. reciprocal negates the unbiased exponent),
             * clamped to 0 on underflow (ISA p.215 "Big: if |x|>=2^126,
             * 1/x underflows to zero"). Verified bit-exact against RPCS3's
             * raw 256-entry spu_frest_exponent_lut for all 256 inputs. */
            uint32_t rexp = (exp >= 253u) ? 0u : (253u - exp);
            uint32_t fraction = spu_frest_fraction_lut[frac_idx];
            out = sign | (rexp << 23) | (fraction & 0x7FFFFFu);
        }
        memcpy(&r._f32[i], &out, sizeof out);
    }
    return r;
}
/* FI decodes the base and step fields produced by the hardware estimate
 * instructions; its second operand is not an ordinary reciprocal float. */
#if SPU_SIMD_X86
static inline u128 spu_fi(u128 a, u128 b) {
    const __m128i est = spu__x86_ld(b);
    const __m128i y = _mm_and_si128(spu__x86_ld(a), _mm_set1_epi32(0x7FFFF));
    const __m128i exp = _mm_and_si128(_mm_srli_epi32(est, 23), _mm_set1_epi32(255));
    const __m128i b19 = _mm_slli_epi32(_mm_and_si128(_mm_srli_epi32(est, 10), _mm_set1_epi32(0x1FFF)), 19);
    const __m128i step = _mm_and_si128(est, _mm_set1_epi32(0x3FF));
    const __m128i y_lo = _mm_and_si128(y, _mm_set1_epi32(0x7FFF));
    const __m128i y_hi = _mm_srli_epi32(y, 15);
    const __m128i sy = _mm_add_epi32(_mm_madd_epi16(step, y_lo), _mm_slli_epi32(_mm_madd_epi16(step, y_hi), 15));
    const __m128i sgn = _mm_set1_epi32((int)0x80000000u);
    const __m128i small = _mm_cmpgt_epi32(_mm_xor_si128(sy, sgn), _mm_xor_si128(b19, sgn));
    const __m128i d = _mm_sub_epi32(b19, sy);
    const __m128i frac = _mm_and_si128(
        _mm_or_si128(_mm_and_si128(small, _mm_srli_epi32(d, 8)), _mm_andnot_si128(small, _mm_srli_epi32(d, 9))),
        _mm_set1_epi32(0x7FFFFF));
    const __m128i e2 = _mm_add_epi32(exp, small);
    const __m128i zero = _mm_cmpgt_epi32(_mm_set1_epi32(1), e2);
    const __m128i r = _mm_or_si128(_mm_or_si128(_mm_and_si128(est, sgn), _mm_slli_epi32(e2, 23)), frac);
    return spu__x86_st(_mm_andnot_si128(zero, r));
}
#else
static inline u128 spu_fi(u128 a, u128 b) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        r._u32[i] = spu_sf_interpolate(a._u32[i], b._u32[i]);
    }
    return r;
}
#endif

/* ---- Phase 3: sign extension ----
 * LE host: low sub-lane = _u8[2i] / _s16[2i] / _s32[2i] (the byte/half/word
 * at the *lower* storage address). Same caveat as the mpy family. */
static inline u128 spu_xsbh(u128 a) { u128 r; for(int i=0;i<8;i++) r._s16[i] = (int8_t)a._u8[2*i]; return r; }
static inline u128 spu_xshw(u128 a) { u128 r; for(int i=0;i<4;i++) r._s32[i] = (int16_t)a._s16[2*i]; return r; }
/* xswd: rt.doubleword[d] = sign_extend_64(ra.word[2d+1]) -- the ODD word of
 * each doubleword, because that is the low half in big-endian order.
 *
 * This read the EVEN words (2d) and wrote the result through _s64, which is a
 * host little-endian lane: writing it puts the value in _u32[2d] (SPU word 2d,
 * the HIGH half) and the sign fill in _u32[2d+1]. Both halves were therefore
 * wrong, and the common case -- a small positive value -- came out as ZERO.
 *
 * You Don't Know Jack's FMOD mixer hit exactly that: a compiler-generated
 * 64-bit multiply helper received `1 * 0` instead of `1 * 16`, so the mixer's
 * block count was zero and it stopped on its own assert. Unlike its siblings
 * xsbh/xshw, whose source and destination swaps cancel, nothing cancels here.
 * Write the two words explicitly. */
static inline u128 spu_xswd(u128 a) {
    u128 r;
    for (int d = 0; d < 2; d++) {
        int32_t v = (int32_t)a._u32[2*d + 1];
        r._u32[2*d]     = (uint32_t)(v >> 31);   /* sign fill (high word) */
        r._u32[2*d + 1] = (uint32_t)v;           /* value      (low word) */
    }
    return r;
}

/* ---- Phase 3: OR across ---- */
static inline u128 spu_orx(u128 a) {
    u128 r = spu_zero();
    r._u32[0] = a._u32[0] | a._u32[1] | a._u32[2] | a._u32[3];
    return r;
}

/* ---- Phase 3: form-select mask from bits ---- */
static inline u128 spu_fsm(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xF;
    for(int i=0;i<4;i++) r._u32[i] = ((v>>(3-i))&1) ? 0xFFFFFFFFu : 0;
    return r;
}
/* fsmh: per-halfword mask from 8 bits. SPU halfword H <- bit (7-H); store at
 * our _u16[H^1] (within-word halfword swap of the value layout). Per-halfword
 * both bytes are identical so byte order within a halfword is irrelevant, but
 * the halfword ORDER within each word must be swapped. */
static inline u128 spu_fsmh(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xFF;
    for(int i=0;i<8;i++) r._u16[i^1] = ((v>>(7-i))&1) ? 0xFFFFu : 0;
    return r;
}
/* fsmb/fsmbi: per-byte mask from 16 bits. SPU byte position P <- bit (15-P);
 * store at our _u8[SPU_W(P)] (byte-reversed within each word). A bit set at SPU
 * byte P must land at our _u8[SPU_W(P)] so that downstream word arithmetic (e.g.
 * andbi(fsmbi(0x101),-128) building a +0x80 EA offset in the low byte of words
 * 1,3) places the value in the correct byte lane. Raw _u8[P] would put 0x80 in
 * the high byte (bit 31) instead -> wrong DMA EA. */
static inline u128 spu_fsmb(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xFFFF;
    for(int i=0;i<16;i++) r._u8[SPU_W(i)] = ((v>>(15-i))&1) ? 0xFFu : 0;
    return r;
}
static inline u128 spu_fsmbi(int32_t imm) {
    u128 r; uint32_t v = imm & 0xFFFF;
    for(int i=0;i<16;i++) r._u8[SPU_W(i)] = ((v>>(15-i))&1) ? 0xFFu : 0;
    return r;
}

/* ---- Phase 3: constant generators (insertion shuffle patterns) ---- */
/* Generate-controls (cbd/chd/cwd/cdd) — insertion selectors for the (now
 * SPU-byte-correct) shufb. Each builds a control in TRUE SPU byte order: the
 * base selects b's SPU byte t at result SPU byte t (selector 0x10+t), and the
 * insert positions select a's preferred scalar bytes -- SPU byte 3 for a byte
 * (selector 0x03), SPU bytes 2,3 for a halfword (0x02,0x03), SPU bytes 0..3 for
 * a word, 0..7 for a doubleword. Every store is mapped through SPU_W to land at
 * the right host index. Verified to compose correctly with the fixed shufb for
 * both cbd-generated and immediate/LS-constant controls. */
static inline u128 spu_cbd_pos(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    r._u8[SPU_W(pos & 0xF)] = 0x03;                 /* a's preferred byte = SPU byte 3 */
    return r;
}
static inline u128 spu_chd_pos(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    int p = (pos & 0xF) & ~1;                       /* SPU halfword byte positions p, p+1 */
    r._u8[SPU_W(p)]   = 0x02;                        /* a SPU byte 2 (hi byte of preferred hw) */
    r._u8[SPU_W(p+1)] = 0x03;                        /* a SPU byte 3 (lo byte) */
    return r;
}
static inline u128 spu_cwd_pos(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    int p = (pos & 0xF) & ~3;
    for(int k=0;k<4;k++) r._u8[SPU_W(p+k)] = (uint8_t)k;   /* a SPU bytes 0..3 (preferred word) */
    return r;
}
static inline u128 spu_cdd_pos(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    int p = (pos & 0xF) & ~7;
    for(int k=0;k<8;k++) r._u8[SPU_W(p+k)] = (uint8_t)k;   /* a SPU bytes 0..7 (preferred dword) */
    return r;
}
static inline u128 spu_cbd(u128 a, int i7){ return spu_cbd_pos((int)a._u32[0]+i7); }
static inline u128 spu_chd(u128 a, int i7){ return spu_chd_pos((int)a._u32[0]+i7); }
#if SPU_SIMD_X86
static inline u128 spu_cwd(u128 a, int i7){ return spu__x86_st(spu__x86_cwd_table(a._u32[0] + (uint32_t)i7)); }
#else
static inline u128 spu_cwd(u128 a, int i7){ return spu_cwd_pos((int)a._u32[0]+i7); }
#endif
static inline u128 spu_cdd(u128 a, int i7){ return spu_cdd_pos((int)a._u32[0]+i7); }
static inline u128 spu_cbx(u128 a, u128 b){ return spu_cbd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_chx(u128 a, u128 b){ return spu_chd_pos((int)(a._u32[0]+b._u32[0])); }
#if SPU_SIMD_X86
static inline u128 spu_cwx(u128 a, u128 b){ return spu__x86_st(spu__x86_cwd_table(a._u32[0] + b._u32[0])); }
#else
static inline u128 spu_cwx(u128 a, u128 b){ return spu_cwd_pos((int)(a._u32[0]+b._u32[0])); }
#endif
static inline u128 spu_cdx(u128 a, u128 b){ return spu_cdd_pos((int)(a._u32[0]+b._u32[0])); }

/* ---- Phase 3: rotate-and-mask family ---- */
static inline u128 spu_rotm(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=(0-b._u32[i])&0x3F; r._u32[i]=(sh>31)?0:(a._u32[i]>>sh); } return r; }
static inline u128 spu_rotma(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++){ uint32_t sh=(0-b._u32[i])&0x3F; r._s32[i]=(sh>31)?(a._s32[i]>>31):(a._s32[i]>>sh); } return r; }
static inline u128 spu_rothm(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=(0-b._u16[i])&0x1F; r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); } return r; }
static inline u128 spu_rothma(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++){ uint32_t sh=(0-b._u16[i])&0x1F; r._s16[i]=(sh>15)?(a._s16[i]>>15):(a._s16[i]>>sh); } return r; }
static inline u128 spu_rothmi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); return r; }
#if SPU_SIMD_X86
static inline u128 spu_rotqmbi(u128 a, u128 b)  { return spu__x86_shrqb(a, (int)((0u - b._u32[0]) & 7u)); }
static inline u128 spu_rotqmbii(u128 a, int i7) { return spu__x86_shrqb(a, (0 - i7) & 7); }
#else
static inline u128 spu_rotqmbi(u128 a, u128 b)   { int sh=(0-(int)b._u32[0])&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nlo=(lo>>sh)|(hi<<(64-sh)), nhi=(hi>>sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqmbii(u128 a, int i7)  { int sh=(0-i7)&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nlo=(lo>>sh)|(hi<<(64-sh)), nhi=(hi>>sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#endif
#if SPU_SIMD_SSSE3
static inline u128 spu_rotqmby(u128 a, u128 b)   { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_shrby_mask((int)(0u - b._u32[0])))); }
static inline u128 spu_rotqmbybi(u128 a, u128 b) { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_shrby_mask((int)(0u - (b._u32[0] >> 3))))); }
static inline u128 spu_rotqmbyi(u128 a, int i7)  { return spu__x86_st(_mm_shuffle_epi8(spu__x86_ld(a), spu__x86_shrby_mask(0 - i7))); }
#else
static inline u128 spu_rotqmby(u128 a, u128 b)   { int sh=(0-(int)b._u32[0])&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqmbybi(u128 a, u128 b) { int sh=(0-((int)b._u32[0]>>3))&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqmbyi(u128 a, int i7)  { int sh=(0-i7)&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#endif

/* ---- Phase 3: halfword/byte immediate logic ---- */
static inline u128 spu_andhi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]&v; return r; }
static inline u128 spu_andbi(u128 a, int32_t imm) { u128 r; uint8_t  v=(uint8_t)imm;  for(int i=0;i<16;i++) r._u8[i]=a._u8[i]&v;   return r; }
static inline u128 spu_orhi(u128 a, int32_t imm)  { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]|v; return r; }
static inline u128 spu_orbi(u128 a, int32_t imm)  { u128 r; uint8_t  v=(uint8_t)imm;  for(int i=0;i<16;i++) r._u8[i]=a._u8[i]|v;   return r; }
static inline u128 spu_xorhi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]^v; return r; }

/* ---- Phase 3: borrow-generate extended ---- */
static inline u128 spu_bgx(u128 a, u128 b, u128 t) {
    u128 r;
    for(int i=0;i<4;i++) {
        uint64_t s = (uint64_t)b._u32[i] + (uint64_t)(~a._u32[i]) + (uint64_t)(t._u32[i]&1);
        r._u32[i] = (uint32_t)(s >> 32);
    }
    return r;
}

/* ---- Phase 3: mfspr stub ---- */
static inline u128 spu_mfspr(u128 a) { (void)a; return spu_zero(); }

/* ---- immediate loaders ---- */
static inline u128 spu_il(int32_t imm)   { return spu_splat_u32((uint32_t)imm); }
static inline u128 spu_ila(uint32_t i18) { return spu_splat_u32(i18 & 0x3FFFF); }
static inline u128 spu_ilh(uint16_t imm) { return spu_splat_u16(imm); }
static inline u128 spu_ilhu(uint16_t imm){ return spu_splat_u32((uint32_t)imm << 16); }
static inline u128 spu_iohl(u128 a, uint16_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]|(uint32_t)imm; return r; }

#ifdef __cplusplus
}
#endif

#endif /* SPU_HELPERS_H */
