/* Verify spu_ls_read128 and spu_ls_write128 semantics across probe and SIMD builds. */
#include "spu_context.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_watch_reads = 0;
static int g_watch_writes = 0;
static uint32_t g_last_watch_lsa = 0xFFFFFFFFu;
static uint8_t g_last_watch_bytes[4] = {0, 0, 0, 0};

int g_spu_ls_watch_n = 0;

void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p,
                       uint32_t pc, uint32_t lr)
{
    (void)pc;
    (void)lr;
    if (is_write) {
        g_watch_writes++;
    } else {
        g_watch_reads++;
    }
    g_last_watch_lsa = lsa;
    if (p) {
        memcpy(g_last_watch_bytes, p, 4);
    }
}

static int g_failures = 0;

#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr)) {                                                         \
            fprintf(stderr, "FAIL (probes=%d simd=%d) line %d: %s\n",          \
                    SPU_LS_PROBES, SPU_LS_SSSE3, __LINE__, #expr);             \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

static u128 make_u128(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    u128 v;
    v._u32[0] = w0;
    v._u32[1] = w1;
    v._u32[2] = w2;
    v._u32[3] = w3;
    return v;
}

int main(void)
{
    spu_context* ctx = (spu_context*)calloc(1, sizeof(*ctx));
    CHECK(ctx != NULL);
    if (!ctx) return 1;
    spu_context_init(ctx, 0);

    /* Keep probes disarmed for the baseline functional tests. */
    g_spu_ls_gate = 0;
    g_spu_ls_watch_n = 0;

    /* 1. Big-endian byte order on store and load. */
    {
        u128 src = make_u128(0x01020304u, 0x11223344u, 0x89ABCDEFu, 0xFEDCBA98u);
        const uint8_t expected_be[16] = {
            0x01, 0x02, 0x03, 0x04,
            0x11, 0x22, 0x33, 0x44,
            0x89, 0xAB, 0xCD, 0xEF,
            0xFE, 0xDC, 0xBA, 0x98
        };
        spu_ls_write128(ctx, 0x2000u, src);
        CHECK(memcmp(&ctx->ls[0x2000u], expected_be, 16) == 0);

        u128 got = spu_ls_read128(ctx, 0x2000u);
        CHECK(got._u32[0] == src._u32[0]);
        CHECK(got._u32[1] == src._u32[1]);
        CHECK(got._u32[2] == src._u32[2]);
        CHECK(got._u32[3] == src._u32[3]);
    }

    /* 2. 16-byte alignment mask (~0xFu) on both write and read. */
    {
        memset(&ctx->ls[0x2100u], 0xAA, 48);
        u128 val = make_u128(0xA1B2C3D4u, 0x55667788u, 0xCAFEBABEu, 0x0BADF00Du);
        spu_ls_write128(ctx, 0x2117u, val);

        /* Preceding and following quadwords must stay untouched. */
        for (unsigned i = 0; i < 16; i++) {
            CHECK(ctx->ls[0x2100u + i] == 0xAA);
            CHECK(ctx->ls[0x2120u + i] == 0xAA);
        }
        CHECK(ctx->ls[0x2110u] == 0xA1 && ctx->ls[0x2113u] == 0xD4);
        CHECK(ctx->ls[0x211Cu] == 0x0B && ctx->ls[0x211Fu] == 0x0D);

        for (uint32_t off = 0; off < 16; off++) {
            u128 got = spu_ls_read128(ctx, 0x2110u + off);
            CHECK(memcmp(&got, &val, sizeof(val)) == 0);
        }
    }

    /* 3. SPU_LS_MASK (256 KB) wrap on high addresses and top quadword. */
    {
        u128 hi = make_u128(0x13579BDFu, 0x2468ACE0u, 0x31415926u, 0x27182818u);
        spu_ls_write128(ctx, SPU_LS_SIZE + 0x23450u + 0x9u, hi);
        u128 got = spu_ls_read128(ctx, 0x23450u + 0xEu);
        CHECK(memcmp(&got, &hi, sizeof(hi)) == 0);

        u128 top = make_u128(0xDEADBEEFu, 0x01234567u, 0x89ABCDEFu, 0x76543210u);
        spu_ls_write128(ctx, 0x7FFFFu, top);
        CHECK(ctx->ls[0x3FFF0u] == 0xDE && ctx->ls[0x3FFFFu] == 0x10);
        u128 got_top = spu_ls_read128(ctx, (uint32_t)(3u * SPU_LS_SIZE + 0x3FFF4u));
        CHECK(memcmp(&got_top, &top, sizeof(top)) == 0);
    }

    /* 4. SPU_LS_PROBES=0 vs SPU_LS_PROBES=1 probe gate behavior. */
    {
        g_watch_reads = 0;
        g_watch_writes = 0;
        g_last_watch_lsa = 0xFFFFFFFFu;
        memset(g_last_watch_bytes, 0, sizeof(g_last_watch_bytes));

        /* Gate disarmed: probes must not fire in either build. */
        g_spu_ls_gate = 0;
        g_spu_ls_watch_n = 1;
        u128 quiet_v = make_u128(0x12345678u, 0x9ABCDEF0u, 0x0F1E2D3Cu, 0x4B5A6978u);
        spu_ls_write128(ctx, 0x3000u, quiet_v);
        u128 quiet_r = spu_ls_read128(ctx, 0x3000u);
        CHECK(memcmp(&quiet_r, &quiet_v, sizeof(quiet_v)) == 0);
        CHECK(g_watch_writes == 0);
        CHECK(g_watch_reads == 0);

        /* Gate armed: fires only when SPU_LS_PROBES=1. */
        g_spu_ls_gate = SPU_LS_GATE_WATCH;
        u128 armed_v = make_u128(0x55AA33CCu, 0x10203040u, 0x50607080u, 0x90A0B0C0u);
        spu_ls_write128(ctx, 0x310Cu, armed_v);
        u128 armed_r = spu_ls_read128(ctx, 0x3104u);
        CHECK(memcmp(&armed_r, &armed_v, sizeof(armed_v)) == 0);
#if SPU_LS_PROBES
        CHECK(g_watch_writes == 1);
        CHECK(g_watch_reads == 1);
        CHECK(g_last_watch_lsa == 0x3100u);
        CHECK(g_last_watch_bytes[0] == 0x55 && g_last_watch_bytes[1] == 0xAA &&
              g_last_watch_bytes[2] == 0x33 && g_last_watch_bytes[3] == 0xCC);
#else
        CHECK(g_watch_writes == 0);
        CHECK(g_watch_reads == 0);
#endif
    }

    free(ctx);
    printf("spu_ls_inline probes=%d ssse3=%d failures=%d\n",
           SPU_LS_PROBES, SPU_LS_SSSE3, g_failures);
    return g_failures == 0 ? 0 : 1;
}
