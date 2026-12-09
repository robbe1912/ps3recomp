/* Bit-exactness of the fast float forms under SPU_FLOAT_TRUST_SCOPE.
 *
 * With SPU_FLOAT_TRUST_SCOPE=1 the fast forms (spu_sf_fast_binary,
 * spu_sf_fast_fused, spu_sf_in_held_spu_mode) read g_spu_sf_simd_scope alone:
 * they do not re-run spu_sf_probe(). Every value of every helper must stay bit
 * identical to the exact integer path (spu_sf_add, spu_sf_mul, spu_sf_madd),
 * because the switch removes a test of the host mode, not a step of the
 * arithmetic: the result test of spu_sf_fast_bad and the "+ (+0)" behind every
 * operation are what hold the SPU values, and both stay on the trust path. The
 * test also checks that the fast form flags exactly the lanes that must go back
 * to the scalar path, and no other lane.
 *
 * The switch assumes the thread holds the mode of a scope for every float call
 * inside one: the test sets MXCSR to masks + FTZ + DAZ + toward zero before it
 * enters, the way an SPU thread holds it. The refusal of a foreign host mode is
 * a property of the probe, so the test checks it only in a build without the
 * switch; in a build with the switch the same vectors run under the held mode.
 *
 * The test runs in both builds. Compile it with and without
 * -DSPU_FLOAT_TRUST_SCOPE=1: the same assertions hold either way.
 *   cc -O2 -Wall -Wextra -Werror -msse4.1 -mfma -DSPU_SIMD=1 \
 *      -DSPU_FLOAT_FAST=1 [-DSPU_FLOAT_TRUST_SCOPE=1] \
 *      -I runtime -I include -I runtime/spu \
 *      runtime/spu/tests/test_spu_float_trust_scope.c \
 *      runtime/spu/spu_float_simd.c runtime/spu/tests/spu_ls_watch_state.c -lm */
/* gcc -O2 reports spu__fma_lane of spu_helpers.h as using mx and ex
 * uninitialized. Both come from the two spu__sf_split calls that the file
 * combines with &, and the values are set on every path that reads them. The
 * report is a pre-existing property of that header, not of this test: the
 * sibling test_spu_float_simd.c gets the same report from the same gcc. The
 * library builds with -Wall -Wextra and no -Werror, so nothing in the tree
 * turns it into an error. This unit asks for -Werror, so it drops that one
 * false positive for itself. */
#if defined(__GNUC__) && !defined(__clang__) && defined(__OPTIMIZE__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#include "spu_float_simd.h"
#include "spu_helpers.h"
#include <stdio.h>
#include <stdint.h>

static unsigned failures, checks;
static void check(int ok, const char *what) {
    ++checks;
    if (!ok) { ++failures; fprintf(stderr, "FAIL %s\n", what); }
}

#if SPU_SF_X86_SIMD && SPU_SF_FAST

/* Masks on all six SSE exceptions, FTZ, DAZ, toward zero: the mode of a scope. */
#define SPU_TEST_MODE (0x1f80u | 0x8040u | 0x6000u)

static uint32_t s_state = 0x2545f491u;
static uint32_t xorshift32(void) {
    uint32_t x = s_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return s_state = x;
}

/* The exact integer path, one lane. op: 0 add, 1 subtract, 2 multiply,
 * 3 fma, 4 fms, 5 fnms. */
static uint32_t ref_lane(int op, uint32_t a, uint32_t b, uint32_t c) {
    switch (op) {
    case 0: return spu_sf_add(a, b);
    case 1: return spu_sf_add(a, b ^ 0x80000000u);
    case 2: return spu_sf_mul(a, b);
    case 3: return spu_sf_madd(a, b, c, 0);
    case 4: return spu_sf_madd(a, b, c ^ 0x80000000u, 0);
    default: return spu_sf_madd(a, b, c, 0x80000000u);
    }
}

static u128 exec_op(int op, u128 a, u128 b, u128 c) {
    switch (op) {
    case 0: return spu_fa(a, b);
    case 1: return spu_fs(a, b);
    case 2: return spu_fm(a, b);
    case 3: return spu_fma(a, b, c);
    case 4: return spu_fms(a, b, c);
    default: return spu_fnms(a, b, c);
    }
}

static const char *const OP_NAME[6] = {"fa", "fs", "fm", "fma", "fms", "fnms"};
static unsigned long lanes_checked, lanes_mismatch, fast_vectors, bad_lanes;
static int path_reports;

/* The lanes that must go back to the scalar path. The two rules of the header,
 * written here a second time: the exact SPU result of the lane has exponent
 * field 254 or 255 (2^127 and above, where the host overflow value lies), or an
 * operand of the lane has exponent field 255 -- finite on the SPU, infinity or
 * NaN on the host, so the host result of that lane is above the limit as well.
 * Each operand is tested on its own: an or of two exponent fields would invent
 * a 255 out of a 254 and a 1. */
static int operand_is_extended(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u; }
static int expected_bad_mask(int op, u128 a, u128 b, u128 c) {
    int mask = 0;
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t want = ref_lane(op, a._u32[lane], b._u32[lane], c._u32[lane]);
        const int extended = operand_is_extended(a._u32[lane]) || operand_is_extended(b._u32[lane]) ||
                             (op >= 3 && operand_is_extended(c._u32[lane]));
        if ((want & 0x7fffffffu) >= 0x7f000000u || extended) mask |= 1 << lane;
    }
    return mask;
}

/* One vector of one helper: the helper's result, the direct call of the fast
 * form and the exact integer path must agree lane for lane, and the fast form
 * must flag exactly the lanes of expected_bad_mask. */
static void one(int op, u128 a, u128 b, u128 c, int count_fast) {
    const u128 got = exec_op(op, a, b, c);
    if (count_fast) {
        uint32_t out[4];
        const int st = op < 3 ? spu_sf_fast_binary(out, a._u32, b._u32, op)
                              : spu_sf_fast_fused(out, a._u32, b._u32, c._u32, op == 5 ? 0x80000000u : 0u,
                                                  op == 4 ? 0x80000000u : 0u);
        const int bad = expected_bad_mask(op, a, b, c);
        const int admitted = op < 3 || g_spu_sf_simd_scope == 2;
        if (st == 1) {
            ++fast_vectors;
            if (bad) {
                ++lanes_mismatch;
                fprintf(stderr, "FAIL path %s flags no lane, mask %d wanted\n", OP_NAME[op], bad);
            }
        } else if (st < 0) {
            bad_lanes += (unsigned long)__builtin_popcount((unsigned)-st);
            if (!admitted || -st != bad) {
                ++lanes_mismatch;
                if (++path_reports < 12)
                    fprintf(stderr, "FAIL path %s a=%08x,%08x,%08x,%08x b=%08x,%08x,%08x,%08x "
                                    "c=%08x,%08x,%08x,%08x returned %d, wanted -%d\n",
                            OP_NAME[op], a._u32[0], a._u32[1], a._u32[2], a._u32[3], b._u32[0], b._u32[1], b._u32[2],
                            b._u32[3], c._u32[0], c._u32[1], c._u32[2], c._u32[3], st, bad);
            }
        } else if (admitted && !bad) {
            ++lanes_mismatch;
            fprintf(stderr, "FAIL path %s refused a vector the rules admit (scope=%d)\n", OP_NAME[op],
                    g_spu_sf_simd_scope);
        }
        if (st == 1) {   /* the helper took the same fast form for the same vector */
            for (int lane = 0; lane < 4; ++lane) {
                ++lanes_checked;
                if (out[lane] != got._u32[lane]) {
                    ++lanes_mismatch;
                    fprintf(stderr, "FAIL store %s lane %d fast=%08x helper=%08x\n", OP_NAME[op], lane, out[lane],
                            got._u32[lane]);
                }
            }
        }
    }
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t want = ref_lane(op, a._u32[lane], b._u32[lane], c._u32[lane]);
        ++lanes_checked;
        if (got._u32[lane] != want) {
            ++lanes_mismatch;
            if (lanes_mismatch < 20)
                fprintf(stderr, "FAIL value %s a=%08x b=%08x c=%08x lane %d got=%08x want=%08x scope=%d\n", OP_NAME[op],
                        a._u32[lane], b._u32[lane], c._u32[lane], lane, got._u32[lane], want, g_spu_sf_simd_scope);
        }
    }
}

static u128 splat(uint32_t x) {
    u128 v;
    for (int lane = 0; lane < 4; ++lane) v._u32[lane] = x;
    return v;
}
static u128 mix4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    u128 v;
    v._u32[0] = a; v._u32[1] = b; v._u32[2] = c; v._u32[3] = d;
    return v;
}

/* +0 and -0, the smallest and the largest subnormal (FTZ flushes both), the
 * smallest normal, the top of the ordinary range, the exponent-255 patterns
 * (finite on the SPU, infinity and NaN on the host), the SPU largest finite of
 * both signs, and +-1. */
static const uint32_t EDGE[] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007fffffu, 0x807fffffu, 0x00800000u, 0x80800000u,
    0x3f800000u, 0xbf800000u, 0x7effffffu, 0xfeffffffu, 0x7f000000u, 0xff000000u, 0x7f7fffffu, 0xff7fffffu,
    0x7f800000u, 0xff800000u, 0x7fffffffu, 0xffffffffu,
};
#define NEDGE ((int)(sizeof(EDGE) / sizeof(EDGE[0])))

/* Every pair of edge values, in each lane position of the binary family, and
 * with a third edge value for the fused family. */
static void edge_matrix(int count_fast) {
    for (int op = 0; op < 6; ++op)
        for (int i = 0; i < NEDGE; ++i)
            for (int j = 0; j < NEDGE; ++j) {
                const uint32_t k = EDGE[(i * 7 + j * 3) % NEDGE];
                if (op < 3) {
                    one(op, mix4(EDGE[i], 0x3f000000u, 0x3f800000u, 0x40000000u),
                       mix4(EDGE[j], 0x3f800000u, 0x40000000u, 0x3f000000u), splat(0u), count_fast);
                    one(op, mix4(0x3f000000u, EDGE[i], 0x3f800000u, 0x40000000u),
                       mix4(0x3f800000u, EDGE[j], 0x40000000u, 0x3f000000u), splat(0u), count_fast);
                    one(op, mix4(0x3f000000u, 0x3f800000u, EDGE[i], 0x40000000u),
                       mix4(0x3f800000u, 0x40000000u, EDGE[j], 0x3f000000u), splat(0u), count_fast);
                    one(op, mix4(0x3f000000u, 0x3f800000u, 0x40000000u, EDGE[i]),
                       mix4(0x3f800000u, 0x40000000u, 0x3f000000u, EDGE[j]), splat(0u), count_fast);
                    one(op, splat(EDGE[i]), splat(EDGE[j]), splat(0u), count_fast);
                    continue;
                }
                one(op, splat(EDGE[i]), splat(EDGE[j]), splat(k), count_fast);
                one(op, mix4(EDGE[i], 0x3f000000u, k, 0x40000000u), mix4(EDGE[j], 0x3f800000u, EDGE[i], 0x3f000000u),
                    mix4(k, 0x40000000u, EDGE[j], 0x3f800000u), count_fast);
                one(op, mix4(0x3f800000u, EDGE[j], 0x40000000u, k), mix4(k, 0x40000000u, EDGE[i], 0x3f800000u),
                    mix4(0x40000000u, EDGE[i], 0x3f000000u, EDGE[j]), count_fast);
            }
}

/* Half the vectors are ordinary normals near 1, so the fast form answers for
 * them; the other half are any four words, so the earlier path stays covered. */
static void random_group(unsigned per_op, int count_fast) {
    for (unsigned i = 0; i < per_op; ++i)
        for (int op = 0; op < 6; ++op) {
            u128 a, b, c;
            for (int lane = 0; lane < 4; ++lane) {
                a._u32[lane] = xorshift32();
                b._u32[lane] = xorshift32();
                c._u32[lane] = xorshift32();
                if (i & 1u) {
                    a._u32[lane] = (a._u32[lane] & 0x807fffffu) | 0x3f000000u;
                    b._u32[lane] = (b._u32[lane] & 0x807fffffu) | 0x3f800000u;
                    c._u32[lane] = (c._u32[lane] & 0x807fffffu) | 0x40000000u;
                }
            }
            one(op, a, b, c, count_fast);
        }
}

/* The return values of the fast forms, spelled out on chosen vectors: 1 when all
 * four lanes are exact, -bad_mask for a vector with a flagged lane, and the
 * exact value in the lanes a flagged call stored. */
static void return_values(void) {
    uint32_t out[4];
    const u128 one_v = splat(0x3f800000u), half = splat(0x3f000000u), two = splat(0x40000000u);
    /* Lane 1 of the sum is 2^127, the bottom of the flagged binade. Lane 3 is an
     * exponent-255 input, whose SPU value is below 2^127: only the input test
     * sends it back. Lanes 0 and 2 stay exact. */
    const u128 top_a = mix4(0x3f800000u, 0x7f000000u, 0xbf800000u, 0xfeffffffu);
    const u128 top_b = mix4(0x3f000000u, 0x00000000u, 0xbf800000u, 0x00800000u);
    check(spu_sf_fast_binary(out, one_v._u32, half._u32, 0) == 1, "fast add of ordinary lanes returns 1");
    check(out[0] == ref_lane(0, 0x3f800000u, 0x3f000000u, 0), "fast add stores the exact value");
    check(spu_sf_fast_binary(out, two._u32, half._u32, 1) == 1, "fast subtract of ordinary lanes returns 1");
    check(out[0] == ref_lane(1, 0x40000000u, 0x3f000000u, 0), "fast subtract stores the exact value");
    check(spu_sf_fast_binary(out, two._u32, half._u32, 2) == 1, "fast multiply of ordinary lanes returns 1");
    check(out[0] == ref_lane(2, 0x40000000u, 0x3f000000u, 0), "fast multiply stores the exact value");
    const int add_bad = expected_bad_mask(0, top_a, top_b, splat(0u));
    check(add_bad != 0, "the top vector has a flagged lane");
    check(spu_sf_fast_binary(out, top_a._u32, top_b._u32, 0) == -add_bad, "fast add flags exactly its flagged lanes");
    check(out[0] == ref_lane(0, 0x3f800000u, 0x3f000000u, 0) && out[2] == ref_lane(0, 0xbf800000u, 0xbf800000u, 0),
          "fast add stores the valid lanes of a flagged vector");
    const int mul_bad = expected_bad_mask(2, top_a, two, splat(0u));
    check(mul_bad != 0 && spu_sf_fast_binary(out, top_a._u32, two._u32, 2) == -mul_bad,
          "fast multiply flags exactly its flagged lanes");
    check(spu_sf_fast_binary(out, splat(0x7f800000u)._u32, splat(0xff800000u)._u32, 0) == -15,
          "fast add flags every lane of exponent-255 inputs");
    if (g_spu_sf_simd_scope == 2) {
        check(spu_sf_fast_fused(out, one_v._u32, two._u32, half._u32, 0, 0) == 1, "fast fma of ordinary lanes returns 1");
        check(out[0] == ref_lane(3, 0x3f800000u, 0x40000000u, 0x3f000000u), "fast fma stores the exact value");
        check(spu_sf_fast_fused(out, one_v._u32, two._u32, half._u32, 0x80000000u, 0) == 1,
              "fast fnms of ordinary lanes returns 1");
        check(out[0] == ref_lane(5, 0x3f800000u, 0x40000000u, 0x3f000000u), "fast fnms stores the exact value");
        const int fms_bad = expected_bad_mask(4, top_a, top_b, top_a);
        check(spu_sf_fast_fused(out, top_a._u32, top_b._u32, top_a._u32, 0, 0x80000000u) == -fms_bad,
              "fast fms flags exactly its flagged lanes");
    }
}

/* cuflt is a scalar helper: neither the switch nor the scope may change one bit
 * of it. SPU rule (convert-to-float-fixed): a nonzero v becomes
 * v * 2^(scale-155), truncated to 24 bits of significand, saturated at the SPU
 * largest finite, and flushed to +0 below 2^-126; zero stays +0. */
static void check_cuflt(void) {
    static const uint32_t V[] = {0x00000000u, 0x00000001u, 0x00000002u, 0x007fffffu, 0x00800000u, 0x00ffffffu,
                                 0x01000000u, 0x01000001u, 0x40000000u, 0x7fffffffu, 0x80000000u, 0xffffffffu};
#define NV ((int)(sizeof(V) / sizeof(V[0])))
    unsigned lane_dependent = 0, signed_result = 0, nonzero_flushed = 0;
    for (int scale = -200; scale <= 200; ++scale)
        for (int base = 0; base < NV; base += 4) {
            u128 v;
            for (int lane = 0; lane < 4; ++lane) v._u32[lane] = V[(base + lane) % NV];
            const u128 r = spu_cuflt(v, scale);
            for (int lane = 0; lane < 4; ++lane) {
                u128 single;
                for (int k = 0; k < 4; ++k) single._u32[k] = k == lane ? v._u32[lane] : 0u;
                if (spu_cuflt(single, scale)._u32[lane] != r._u32[lane]) ++lane_dependent;
                if (r._u32[lane] & 0x80000000u) ++signed_result;
                if (v._u32[lane] >= 0x01000000u && r._u32[lane] == 0u && scale >= 127) ++nonzero_flushed;
            }
        }
    check(lane_dependent == 0, "cuflt inside a scope is lane-independent");
    check(signed_result == 0, "cuflt never returns a negative float");
    check(nonzero_flushed == 0, "cuflt keeps a value of 2^24 or above at a scale near 127");
    check(spu_cuflt(splat(0x00000001u), 158)._u32[0] == 0x41000000u, "cuflt of 1 at scale 158 is 8.0f");
    check(spu_cuflt(splat(0x00800000u), 6)._u32[0] == 0x00800000u, "cuflt of 2^23 at scale 6 is the SPU minimum");
    check(spu_cuflt(splat(0x00800000u), 5)._u32[0] == 0u, "cuflt one scale lower flushes to +0");
    check(spu_cuflt(splat(0xffffffffu), 255)._u32[0] == 0x7fffffffu, "cuflt saturates at the SPU largest finite");
    check(spu_cuflt(splat(0x01000001u), 33)._u32[0] == 0x0e800000u, "cuflt truncates the 25th bit");
    check(spu_cuflt(splat(0x00000000u), 129)._u32[0] == 0u, "cuflt of zero is +0");
#undef NV
}

static void exercise(const char *phase, int count_fast, unsigned per_op) {
    const unsigned long before = lanes_mismatch;
    edge_matrix(count_fast);
    random_group(per_op, count_fast);
    fprintf(stderr, "%s: lanes=%lu fast_vectors=%lu flagged_lanes=%lu\n", phase, lanes_checked, fast_vectors, bad_lanes);
    char name[96];
    snprintf(name, sizeof(name), "%s: every lane matches the exact integer path", phase);
    check(lanes_mismatch == before, name);
}

int main(void) {
    if (!SPU_SF_FAST) { printf("SPU_SF_FAST=0: nothing to compare, checks=1 failures=0\n"); return 0; }
#if defined(SPU_FLOAT_TRUST_SCOPE) && SPU_FLOAT_TRUST_SCOPE
    const int expect_trust = 1;
#else
    const int expect_trust = 0;
#endif
    check(SPU_SF_TRUST_SCOPE == expect_trust, "SPU_SF_TRUST_SCOPE follows SPU_FLOAT_TRUST_SCOPE");
    const uint32_t caller = _mm_getcsr();
    check(g_spu_sf_simd_scope == 0, "no scope at entry");
    check(spu_sf_in_held_spu_mode() == 0, "outside a scope: no held SPU mode");
    {   /* No fast form answers outside a scope, whatever the host mode is. */
        uint32_t out[4];
        const u128 a = splat(0x3f800000u), b = splat(0x3f000000u), c = splat(0x40000000u);
        check(spu_sf_fast_binary(out, a._u32, b._u32, 0) == 0, "outside a scope: fast add returns 0");
        check(spu_sf_fast_binary(out, a._u32, b._u32, 1) == 0, "outside a scope: fast subtract returns 0");
        check(spu_sf_fast_binary(out, a._u32, b._u32, 2) == 0, "outside a scope: fast multiply returns 0");
        check(spu_sf_fast_fused(out, a._u32, b._u32, c._u32, 0, 0) == 0, "outside a scope: fast fma returns 0");
        check(spu_sf_fast_fused(out, a._u32, b._u32, c._u32, 0x80000000u, 0) == 0,
              "outside a scope: fast fnms returns 0");
    }
    exercise("outside-scope", 0, 20000u);

    /* The assumption of the switch: the thread holds the mode of a scope. A
     * scope of this tree sets no mode of its own: it keeps the MXCSR of its
     * thread and restores exactly that at leave. */
    _mm_setcsr(SPU_TEST_MODE);
    const uint32_t held = _mm_getcsr();
    const uint64_t token = spu_sf_simd_enter();
    check(_mm_getcsr() == SPU_TEST_MODE, "a scope keeps the mode of its thread");
    check(g_spu_sf_simd_scope >= 1, "a scope admits the fast forms");
    check(spu_sf_in_held_spu_mode() != 0, "inside a scope: the mode is held");
    return_values();
    check_cuflt();
    exercise("inside-scope", 1, 200000u);
    {   /* A nested scope keeps the admission, and leave restores it. */
        const uint64_t inner = spu_sf_simd_enter();
        check(g_spu_sf_simd_scope >= 1, "a nested scope keeps the admission");
        edge_matrix(1);
        spu_sf_simd_leave(inner);
        check(g_spu_sf_simd_scope >= 1, "leave of the inner scope keeps the admission");
    }
    check(lanes_mismatch == 0, "no lane of any helper differs from the exact path");
    check(fast_vectors > 400000, "the fast form answered for many vectors");
    check(bad_lanes > 100000, "the flagged lanes are covered too");
    spu_sf_simd_leave(token);
    check(g_spu_sf_simd_scope == 0, "leave clears the admission");
    check(_mm_getcsr() == held, "leave restores the MXCSR of the thread that held the mode");

    /* Scope value 1: a host without FMA3 admission. The binary family keeps its
     * fast form; the fused family never takes one, and its values stay exact. */
    _mm_setcsr(SPU_TEST_MODE);
    const uint64_t no_fma = spu_sf_simd_enter();
    const int capability = g_spu_sf_simd_scope;
    g_spu_sf_simd_scope = 1;
    {
        uint32_t out[4];
        const u128 a = splat(0x3f800000u), b = splat(0x40000000u), c = splat(0x3f000000u);
        check(spu_sf_fast_binary(out, a._u32, b._u32, 0) == 1, "scope 1: fast binary still answers");
        check(spu_sf_fast_fused(out, a._u32, b._u32, c._u32, 0, 0) == 0, "scope 1: fast fma refuses");
        check(spu_sf_fast_fused(out, a._u32, b._u32, c._u32, 0, 0x80000000u) == 0, "scope 1: fast fms refuses");
        check(spu_sf_fast_fused(out, a._u32, b._u32, c._u32, 0x80000000u, 0) == 0, "scope 1: fast fnms refuses");
        check(spu_sf_in_held_spu_mode() != 0, "scope 1: the mode is held");
    }
    edge_matrix(1);
    check(lanes_mismatch == 0, "scope 1: both families stay exact without FMA3");
    g_spu_sf_simd_scope = capability;
    spu_sf_simd_leave(no_fma);
    check(g_spu_sf_simd_scope == 0, "leave of the scope without FMA3 clears the admission");

#if !SPU_SF_TRUST_SCOPE
    {   /* A thread whose mode is not the mode of a scope: the probe refuses the
         * fast form, and the values stay exact on the earlier path. The trust
         * path admits the call there: that is the documented cost of the switch,
         * so the block runs only in a build without it. */
        _mm_setcsr(0x1f80u);   /* masks on, nearest rounding, no FTZ, no DAZ */
        const unsigned long before = lanes_mismatch;
        const uint64_t foreign = spu_sf_simd_enter();
        check(spu_sf_in_held_spu_mode() == 0, "a foreign mode: the probe refuses the fast form");
        edge_matrix(0);
        check(lanes_mismatch == before, "a foreign mode: the values stay exact");
        spu_sf_simd_leave(foreign);
        _mm_setcsr(caller);
    }
#endif
    _mm_setcsr(caller);
    check(_mm_getcsr() == caller, "the test hands back the MXCSR it started with");
    printf("trust=%d lanes=%lu fast_vectors=%lu flagged_lanes=%lu checks=%u failures=%u\n", (int)SPU_SF_TRUST_SCOPE,
           lanes_checked, fast_vectors, bad_lanes, checks, failures);
    return failures ? 1 : 0;
}

#else /* no x86 SIMD, or the fast forms off: nothing to compare */

int main(void) {
    printf("SPU_SF_X86_SIMD=%d SPU_SF_FAST=%d: nothing to compare, checks=1 failures=0\n", (int)SPU_SF_X86_SIMD,
           (int)SPU_SF_FAST);
    return 0;
}

#endif
