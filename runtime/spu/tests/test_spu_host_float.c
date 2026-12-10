/* Unit test for SPU_HOST_FLOAT=0 (bit-exact) and SPU_HOST_FLOAT=1 (host SIMD). */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "spu_helpers.h"

static unsigned g_checks;
static unsigned g_failures;

static void check(int ok, const char *name) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        fprintf(stderr, "FAIL %s\n", name);
    }
}

static uint32_t f32_bits(float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof u);
    return u;
}

static float bits_f32(uint32_t u) {
    float v;
    memcpy(&v, &u, sizeof v);
    return v;
}

static u128 make_f4(float x0, float x1, float x2, float x3) {
    u128 v;
    v._u32[0] = f32_bits(x0);
    v._u32[1] = f32_bits(x1);
    v._u32[2] = f32_bits(x2);
    v._u32[3] = f32_bits(x3);
    return v;
}


static void check_recip_and_rsqrt(void) {
    const u128 x = make_f4(1.0f, 2.5f, 16.0f, 0.25f);
    const u128 re = spu_frest(x);
    const u128 ri = spu_fi(x, re);
    const u128 rse = spu_frsqest(x);
    const u128 rsi = spu_fi(x, rse);
    for (int i = 0; i < 4; ++i) {
        const float v = bits_f32(x._u32[i]);
        const float inv = bits_f32(ri._u32[i]);
        const float rsq = bits_f32(rsi._u32[i]);
        const float inv_err = fabsf(inv - 1.0f / v) / fabsf(1.0f / v);
        const float rsq_err = fabsf(rsq - 1.0f / sqrtf(v)) / fabsf(1.0f / sqrtf(v));
        check(inv_err < 1.0e-3f, "frest+fi accuracy");
        check(rsq_err < 1.0e-3f, "frsqest+fi accuracy");
    }
}

#if SPU_SF_HOST_FLOAT
static uint32_t lcg_next(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static int equal_host_f32(uint32_t got_u, float expected_f) {
    const uint32_t want_u = f32_bits(expected_f);
    if (got_u == want_u) return 1;
    /* Allow +0 and -0 to match only when sign agrees; require exact IEEE bit match here. */
    return 0;
}

static void test_host_float_mode(void) {
    check(SPU_SF_X86_SIMD == 1, "host float requires x86 SIMD");
    check(SPU_SF_FAST == 0, "host float disables probe fast path");

    const float vals[] = {
        0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 2.0f, -2.0f,
        3.25f, -7.75f, 123.456f, -987.654f, 1.0e-10f, -1.0e-10f,
        1.0e10f, -1.0e10f, 0.33333334f, -0.14285715f
    };
    const unsigned n = (unsigned)(sizeof(vals) / sizeof(vals[0]));
    unsigned mismatches = 0;

    for (unsigned i = 0; i < n; ++i) {
        for (unsigned j = 0; j < n; ++j) {
            const u128 a = make_f4(vals[i], vals[(i + 1) % n], vals[(i + 2) % n], vals[(i + 3) % n]);
            const u128 b = make_f4(vals[j], vals[(j + 1) % n], vals[(j + 2) % n], vals[(j + 3) % n]);
            const u128 c = make_f4(vals[(i + j) % n], vals[(i * 3 + j) % n],
                                   vals[(i + j * 5) % n], vals[(i * 7 + j * 3) % n]);
            const u128 r_fa = spu_fa(a, b);
            const u128 r_fs = spu_fs(a, b);
            const u128 r_fm = spu_fm(a, b);
            const u128 r_fma = spu_fma(a, b, c);
            const u128 r_fms = spu_fms(a, b, c);
            const u128 r_fnms = spu_fnms(a, b, c);

            for (int lane = 0; lane < 4; ++lane) {
                const float af = bits_f32(a._u32[lane]);
                const float bf = bits_f32(b._u32[lane]);
                const float cf = bits_f32(c._u32[lane]);
                const float w_fa = af + bf;
                const float w_fs = af - bf;
                const float w_fm = af * bf;
#ifdef __FMA__
                const float w_fma = fmaf(af, bf, cf);
                const float w_fms = fmaf(af, bf, -cf);
                const float w_fnms = fmaf(-af, bf, cf);
#else
                const float prod = af * bf;
                const float w_fma = prod + cf;
                const float w_fms = prod - cf;
                const float w_fnms = cf - prod;
#endif
                if (!equal_host_f32(r_fa._u32[lane], w_fa)) ++mismatches;
                if (!equal_host_f32(r_fs._u32[lane], w_fs)) ++mismatches;
                if (!equal_host_f32(r_fm._u32[lane], w_fm)) ++mismatches;
                if (!equal_host_f32(r_fma._u32[lane], w_fma)) ++mismatches;
                if (!equal_host_f32(r_fms._u32[lane], w_fms)) ++mismatches;
                if (!equal_host_f32(r_fnms._u32[lane], w_fnms)) ++mismatches;
            }
        }
    }
    check(mismatches == 0, "host float edge matrix matches IEEE-754");

    /* Random normal float vectors. */
    uint32_t rng = 0x20261208u;
    unsigned rand_mismatches = 0;
    for (unsigned k = 0; k < 4096; ++k) {
        u128 a, b, c;
        for (int lane = 0; lane < 4; ++lane) {
            uint32_t ua = lcg_next(&rng);
            uint32_t ub = lcg_next(&rng);
            uint32_t uc = lcg_next(&rng);
            /* Exponent in [96, 159] avoids overflow/subnormal ambiguity. */
            a._u32[lane] = (ua & 0x807fffffu) | ((96u + ((ua >> 23) & 63u)) << 23);
            b._u32[lane] = (ub & 0x807fffffu) | ((96u + ((ub >> 23) & 63u)) << 23);
            c._u32[lane] = (uc & 0x807fffffu) | ((96u + ((uc >> 23) & 63u)) << 23);
        }
        const u128 r_fa = spu_fa(a, b);
        const u128 r_fs = spu_fs(a, b);
        const u128 r_fm = spu_fm(a, b);
        const u128 r_fma = spu_fma(a, b, c);
        const u128 r_fms = spu_fms(a, b, c);
        const u128 r_fnms = spu_fnms(a, b, c);
        for (int lane = 0; lane < 4; ++lane) {
            const float af = bits_f32(a._u32[lane]);
            const float bf = bits_f32(b._u32[lane]);
            const float cf = bits_f32(c._u32[lane]);
#ifdef __FMA__
            const float w_fma = fmaf(af, bf, cf);
            const float w_fms = fmaf(af, bf, -cf);
            const float w_fnms = fmaf(-af, bf, cf);
#else
            const float prod = af * bf;
            const float w_fma = prod + cf;
            const float w_fms = prod - cf;
            const float w_fnms = cf - prod;
#endif
            if (!equal_host_f32(r_fa._u32[lane], af + bf)) ++rand_mismatches;
            if (!equal_host_f32(r_fs._u32[lane], af - bf)) ++rand_mismatches;
            if (!equal_host_f32(r_fm._u32[lane], af * bf)) ++rand_mismatches;
            if (!equal_host_f32(r_fma._u32[lane], w_fma)) ++rand_mismatches;
            if (!equal_host_f32(r_fms._u32[lane], w_fms)) ++rand_mismatches;
            if (!equal_host_f32(r_fnms._u32[lane], w_fnms)) ++rand_mismatches;
        }
    }
    check(rand_mismatches == 0, "host float random normal vectors match IEEE-754");
    check_recip_and_rsqrt();
}
#else
static u128 make_u4(uint32_t x0, uint32_t x1, uint32_t x2, uint32_t x3) {
    u128 v;
    v._u32[0] = x0;
    v._u32[1] = x1;
    v._u32[2] = x2;
    v._u32[3] = x3;
    return v;
}

static void test_exact_mode(void) {
#if defined(SPU_HOST_FLOAT) && SPU_HOST_FLOAT
    check(SPU_SF_X86_SIMD == 0, "host float stays off without x86 SIMD");
#endif
    uint64_t scope = spu_sf_simd_enter();
    const uint32_t edges[] = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x007fffffu,
        0x00800000u, 0x3f800000u, 0xbf800000u, 0x33800001u,
        0x7effffffu, 0x7f000000u, 0x7f7fffffu, 0x7f800000u,
        0x7fffffffu, 0xffffffffu
    };
    const unsigned n = (unsigned)(sizeof(edges) / sizeof(edges[0]));
    unsigned mismatches = 0;

    /* Verify SPU truncation behavior: 1.0 + (2^-24 + 2^-47) truncates to 1.0. */
    const u128 one = make_u4(0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u);
    const u128 half_plus = make_u4(0x33800001u, 0x33800001u, 0x33800001u, 0x33800001u);
    const u128 sum = spu_fa(one, half_plus);
    check(sum._u32[0] == 0x3f800000u, "default mode keeps SPU truncation");

    for (unsigned i = 0; i < n; ++i) {
        for (unsigned j = 0; j < n; ++j) {
            const u128 a = make_u4(edges[i], edges[(i + 1) % n], edges[(i + 2) % n], edges[(i + 3) % n]);
            const u128 b = make_u4(edges[j], edges[(j + 1) % n], edges[(j + 2) % n], edges[(j + 3) % n]);
            const u128 c = make_u4(edges[(i + j) % n], edges[(i * 3 + j) % n],
                                   edges[(i + j * 5) % n], edges[(i * 7 + j * 3) % n]);
            const u128 g0 = spu_fa(a, b), w0 = spu_fa_ref(a, b);
            const u128 g1 = spu_fs(a, b), w1 = spu_fs_ref(a, b);
            const u128 g2 = spu_fm(a, b), w2 = spu_fm_ref(a, b);
            const u128 g3 = spu_fma(a, b, c), w3 = spu_fma_ref(a, b, c);
            const u128 g4 = spu_fms(a, b, c), w4 = spu_fms_ref(a, b, c);
            const u128 g5 = spu_fnms(a, b, c), w5 = spu_fnms_ref(a, b, c);
            if (memcmp(&g0, &w0, 16) != 0) ++mismatches;
            if (memcmp(&g1, &w1, 16) != 0) ++mismatches;
            if (memcmp(&g2, &w2, 16) != 0) ++mismatches;
            if (memcmp(&g3, &w3, 16) != 0) ++mismatches;
            if (memcmp(&g4, &w4, 16) != 0) ++mismatches;
            if (memcmp(&g5, &w5, 16) != 0) ++mismatches;
        }
    }
    spu_sf_simd_leave(scope);
    check(mismatches == 0, "default mode matches bit-exact SPU reference");
    check_recip_and_rsqrt();
}
#endif

int main(void) {
#if SPU_SF_HOST_FLOAT
    test_host_float_mode();
#else
    test_exact_mode();
#endif
    printf("host_float=%d x86=%d fast=%d checks=%u failures=%u\n",
           (int)SPU_SF_HOST_FLOAT, (int)SPU_SF_X86_SIMD, (int)SPU_SF_FAST,
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
