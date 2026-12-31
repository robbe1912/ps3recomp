/*
 * Unit tests for PPU <-> SPU lock-line coherence (runtime/spu/spu_coherency.c).
 *
 * The mechanism only pays off when three things line up: an SPU marks the line
 * it reserved, a PPU store notices the mark, and the reserving SPU gets
 * SPU_EVENT_LR and loses its reservation. Any one of them silently missing
 * leaves the SPU parked forever, and nothing else in the tree fails, so this
 * asserts all three -- through the REAL PPU store path (ppu_memory.h's
 * vm_write* and ppu_stwcx), not a copy of it, since the whole bug class here is
 * a hook that is not where the stores actually go.
 *
 * The two paths that must NOT fire are tested as carefully as the one that
 * must: a store to a line nobody reserved, and a store to a line other than the
 * reserved one, both have to leave the SPU's event bit alone. A notify that
 * fires too eagerly is a livelock (the SPURS kernel re-enters selection on
 * every unrelated PPU store), not a safe over-approximation.
 *
 * Build:
 *   clang -std=gnu17 -I include -I runtime/spu \
 *         -o /tmp/test_spu_coherency runtime/spu/tests/test_spu_coherency.c
 *
 * Exit code: 0 if all passed, 1 if any failed. Final line prints summary.
 */

/* The units under test, compiled straight in: spu_coherency.c plus cellSync.c.
 * Only spu_ch_wake is stubbed below. */
#include "../spu_coherency.c"

/* The real PPU store and store-conditional path the hook lives in. */
#include "../../ppu/ppu_memory.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

#ifdef SPU_COH_TEST_HOOK_PAUSE
static atomic_uint g_sync_pauses;
static inline void test_sync_pause_hook(void)
{
    atomic_fetch_add_explicit(&g_sync_pauses, 1u, memory_order_relaxed);
#if defined(_WIN32)
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}
#define SYNC_PAUSE() test_sync_pause_hook()
#endif

#include "../../../libs/sync/cellSync.c"
/* ---------------------------------------------------------------------------
 * The runtime pieces a real build supplies, stubbed.
 * -----------------------------------------------------------------------*/
static uint8_t g_guest_mem[1u << 20];
uint8_t* vm_base = g_guest_mem;

/* ppu_memory.h's inline stores reference these. Nothing here watches writes,
 * and PPU-vs-PPU reservation breaking is a different mechanism. */
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width)
{
    (void)addr; (void)val; (void)width;
}

/* spu_channels.c's channel-stall wake. Counted, because "the event bit is set"
 * and "the parked host thread was told" are separate failures: the bit alone
 * wakes the SPU only on its next 10 ms re-poll. */
static int g_wakes;
void spu_ch_wake(spu_context* ctx) { (void)ctx; g_wakes++; }

/* ---------------------------------------------------------------------------
 * Harness
 * -----------------------------------------------------------------------*/
static int g_pass = 0;
static int g_fail = 0;
static const char* g_current = "(none)";

#define TEST(name) g_current = (name)

#define CHECK(cond) do {                                          \
    if (cond) { g_pass++; }                                       \
    else {                                                        \
        g_fail++;                                                 \
        fprintf(stderr, "FAIL: %s\n  at %s:%d: %s\n",             \
                g_current, __FILE__, __LINE__, #cond);            \
    }                                                             \
} while (0)

#define CHECK_EQ_U32(actual, expected) do {                       \
    uint32_t _a = (uint32_t)(actual), _e = (uint32_t)(expected);  \
    if (_a == _e) { g_pass++; }                                   \
    else {                                                        \
        g_fail++;                                                 \
        fprintf(stderr, "FAIL: %s\n  at %s:%d: %s\n"              \
                        "  actual   0x%08X\n  expected 0x%08X\n", \
                g_current, __FILE__, __LINE__, #actual, _a, _e);  \
    }                                                             \
} while (0)

/* Two 128-byte lines well apart, plus an address inside each. */
#define LINE_A   0x00040000u
#define LINE_B   0x00040180u
#define LINE_C   0x00040300u

static spu_context g_spu_a;   /* 256 KB of local store each: not on the stack */
static spu_context g_spu_b;

/* What the SPU's GETLLAR does, minus the local-store copy: take the lock-line
 * lock, mark the line, record the reservation. Mirrors spu_channels.c's
 * MFC_GETLLAR_CMD case. */
static void spu_getllar(spu_context* ctx, uint32_t ea)
{
    ea &= ~127u;
    spu_lockline_lock();
    spu_coh_reserve(ctx, ea);
    ctx->resv_ea = ea;
    ctx->resv_valid = 1;
    spu_lockline_unlock();
}

static void spu_reset(spu_context* ctx, uint32_t spu_id)
{
    spu_context_init(ctx, 0);
    ctx->spu_id = spu_id;
}

/* ===========================================================================
 * The bitmap: what a reservation marks, and what it leaves alone
 * ===========================================================================*/
static void test_bitmap(void)
{
    spu_reset(&g_spu_a, 0);

    TEST("a line nobody reserved is not marked");
    CHECK(spu_coh_is_reserved(LINE_A) == 0);
    CHECK(spu_coh_is_reserved(LINE_A + 64) == 0);

    spu_getllar(&g_spu_a, LINE_A);

    TEST("GETLLAR marks the whole 128-byte line, not just the word");
    CHECK(spu_coh_is_reserved(LINE_A) != 0);
    CHECK(spu_coh_is_reserved(LINE_A + 4) != 0);
    CHECK(spu_coh_is_reserved(LINE_A + 127) != 0);

    TEST("the neighbouring lines stay unmarked");
    CHECK(spu_coh_is_reserved(LINE_A - 1) == 0);
    CHECK(spu_coh_is_reserved(LINE_A + 128) == 0);
    CHECK(spu_coh_is_reserved(LINE_B) == 0);
}

/* ===========================================================================
 * A PPU store into a reserved line
 * ===========================================================================*/
static void test_ppu_store_raises_lr(void)
{
    spu_reset(&g_spu_a, 0);
    g_wakes = 0;
    unsigned long raised_before = g_spu_lr_raise;

    spu_getllar(&g_spu_a, LINE_A);

    TEST("a PPU store into the reserved line raises SPU_EVENT_LR");
    vm_write32(LINE_A + 8, 0xDEADBEEFu);
    CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);

    TEST("...and drops the reservation, so the SPU's PUTLLC must fail");
    CHECK(g_spu_a.resv_valid == 0);

    TEST("...and wakes the host thread parked on the event channel");
    CHECK(g_wakes == 1);
    CHECK(g_spu_lr_raise == raised_before + 1);

    TEST("...and the store itself still lands, big-endian");
    CHECK_EQ_U32(vm_read32(LINE_A + 8), 0xDEADBEEFu);

    TEST("the line stays marked after the notify (reservations recur)");
    CHECK(spu_coh_is_reserved(LINE_A) != 0);

    TEST("a second store with no live reservation raises nothing more");
    vm_write32(LINE_A + 8, 0x11111111u);
    CHECK(g_wakes == 1);
    CHECK(g_spu_lr_raise == raised_before + 1);

    TEST("the SPU acks the event and the bit clears");
    g_spu_a.event_status &= ~SPU_EVENT_LR;
    CHECK_EQ_U32(g_spu_a.event_status, 0);

    TEST("re-reserving and storing again raises it a second time");
    spu_getllar(&g_spu_a, LINE_A);
    vm_write32(LINE_A + 8, 0x22222222u);
    CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(g_wakes == 2);
}

/* ===========================================================================
 * The two cases that must NOT raise
 * ===========================================================================*/
static void test_no_false_raise(void)
{
    spu_reset(&g_spu_a, 0);
    g_wakes = 0;

    spu_getllar(&g_spu_a, LINE_A);

    TEST("a store to a DIFFERENT line leaves the reservation alone");
    vm_write32(LINE_B + 8, 0x33333333u);
    CHECK_EQ_U32(g_spu_a.event_status, 0);
    CHECK(g_spu_a.resv_valid == 1);
    CHECK(g_wakes == 0);

    TEST("...even when that line is itself reserved by another SPU");
    spu_reset(&g_spu_b, 1);
    spu_getllar(&g_spu_b, LINE_B);
    vm_write32(LINE_B + 8, 0x44444444u);
    CHECK_EQ_U32(g_spu_b.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK_EQ_U32(g_spu_a.event_status, 0);
    CHECK(g_spu_a.resv_valid == 1);

    TEST("an SPU that holds NO reservation is never notified");
    spu_reset(&g_spu_b, 1);            /* registered, but resv_valid = 0 */
    g_wakes = 0;
    vm_write32(LINE_B + 8, 0x55555555u);
    CHECK_EQ_U32(g_spu_b.event_status, 0);
    CHECK(g_wakes == 0);
}

/* ===========================================================================
 * Every store width, and the store-conditional commit
 * ===========================================================================*/
static void test_all_store_widths(void)
{
    static const char* names[4] = { "vm_write8", "vm_write16",
                                    "vm_write32", "vm_write64" };
    for (int w = 0; w < 4; w++) {
        spu_reset(&g_spu_a, 0);
        spu_getllar(&g_spu_a, LINE_C);

        TEST(names[w]);
        switch (w) {
        case 0: vm_write8 (LINE_C + 16, 0xA5u);                    break;
        case 1: vm_write16(LINE_C + 16, 0xA5A5u);                  break;
        case 2: vm_write32(LINE_C + 16, 0xA5A5A5A5u);              break;
        case 3: vm_write64(LINE_C + 16, 0xA5A5A5A5A5A5A5A5ull);    break;
        }
        CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
        CHECK(g_spu_a.resv_valid == 0);
    }
}

static void test_store_conditional(void)
{
    ppu_context ppu;
    ppu_context_init(&ppu);

    /* A successful stwcx on a reserved line notifies. */
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_A);
    vm_write32(LINE_A + 32, 0x1000u);          /* seed, drops the reservation */
    spu_getllar(&g_spu_a, LINE_A);             /* reserve again */
    g_wakes = 0;

    TEST("a successful stwcx into a reserved line raises SPU_EVENT_LR");
    CHECK_EQ_U32(ppu_lwarx(&ppu, LINE_A + 32), 0x1000u);
    CHECK(ppu_stwcx(&ppu, LINE_A + 32, 0x1001u) == 1);
    CHECK_EQ_U32(vm_read32(LINE_A + 32), 0x1001u);
    CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(g_spu_a.resv_valid == 0);
    CHECK(g_wakes == 1);

    /* A stwcx that FAILS its compare stored nothing, so there is nothing to
     * report: the SPU's line is untouched and its reservation still good. */
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_A);
    g_wakes = 0;

    TEST("a failed stwcx raises nothing");
    ppu_lwarx(&ppu, LINE_A + 32);
    vm_write32(LINE_A + 64, 0x9999u);          /* elsewhere in the line */
    g_spu_a.event_status = 0;                  /* ignore that one */
    g_spu_a.resv_valid = 1;
    g_wakes = 0;
    ppu.reserve_value = 0xFFFFFFFFu;           /* now the compare cannot match */
    CHECK(ppu_stwcx(&ppu, LINE_A + 32, 0x2002u) == 0);
    CHECK_EQ_U32(g_spu_a.event_status, 0);
    CHECK(g_spu_a.resv_valid == 1);
    CHECK(g_wakes == 0);

    /* stdcx., the 8-byte commit. */
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_A);
    vm_write64(LINE_A + 40, 0x0102030405060708ull);
    spu_getllar(&g_spu_a, LINE_A);
    g_wakes = 0;

    TEST("a successful stdcx into a reserved line raises SPU_EVENT_LR");
    CHECK(ppu_ldarx(&ppu, LINE_A + 40) == 0x0102030405060708ull);
    CHECK(ppu_stdcx(&ppu, LINE_A + 40, 0x1112131415161718ull) == 1);
    CHECK(vm_read64(LINE_A + 40) == 0x1112131415161718ull);
    CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(g_wakes == 1);
}

/* ===========================================================================
 * Block stores: a memset or memcpy is a store to every line it touches
 * ===========================================================================*/
static void test_block_stores(void)
{
    const uint32_t LINE_D = 0x00040400u;       /* never reserved by anyone */
    uint8_t buf[512];
    memset(buf, 0x5A, sizeof(buf));

    /* One block from inside LINE_A to inside LINE_B, with a different SPU
     * holding each: both reservations go, both SPUs wake, once each. */
    spu_reset(&g_spu_a, 0);
    spu_reset(&g_spu_b, 1);
    spu_getllar(&g_spu_a, LINE_A);
    spu_getllar(&g_spu_b, LINE_B);
    g_wakes = 0;

    TEST("a memset spanning two reserved lines breaks both reservations");
    vm_memset(LINE_A + 100, 0x77, (LINE_B + 10) - (LINE_A + 100));
    CHECK(vm_read8(LINE_A + 100) == 0x77u);
    CHECK(vm_read8(LINE_B + 9) == 0x77u);
    CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK_EQ_U32(g_spu_b.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(g_spu_a.resv_valid == 0);
    CHECK(g_spu_b.resv_valid == 0);
    CHECK(g_wakes == 2);

    TEST("a memcpy into a reserved line breaks it");
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_C);
    g_wakes = 0;
    vm_memcpy_to(LINE_C + 120, buf, 16);       /* straddles into the next line */
    CHECK(vm_read8(LINE_C + 120) == 0x5Au);
    CHECK(vm_read8(LINE_C + 135) == 0x5Au);
    CHECK_EQ_U32(g_spu_a.event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(g_spu_a.resv_valid == 0);
    CHECK(g_wakes == 1);

    TEST("a block that touches no reserved line raises nothing");
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_C);
    g_wakes = 0;
    vm_memcpy_to(LINE_D, buf, sizeof(buf));
    vm_memset(LINE_D, 0, 300);
    CHECK_EQ_U32(g_spu_a.event_status, 0);
    CHECK(g_spu_a.resv_valid == 1);
    CHECK(g_wakes == 0);

    TEST("an empty block is not a store");
    vm_memset(LINE_C, 0, 0);
    vm_memcpy_to(LINE_C, buf, 0);
    CHECK_EQ_U32(g_spu_a.event_status, 0);
    CHECK(g_spu_a.resv_valid == 1);
    CHECK(g_wakes == 0);
}

/* More live virtual contexts than physical SPUs, including persistent
 * policy contexts which are idle while another workload runs. */
static void test_many_contexts(void)
{
    enum { N = 20 };
    spu_context* c[N];
    for (unsigned i = 0; i < N; ++i) {
        c[i] = calloc(1, sizeof(*c[i]));
        CHECK(c[i] != NULL);
        spu_reset(c[i], i);
        spu_getllar(c[i], LINE_A);
    }
    TEST("same-value writes invalidate every registered context, beyond eight");
    g_wakes = 0;
    vm_write32(LINE_A, vm_read32(LINE_A));
    for (unsigned i = 0; i < N; ++i) {
        CHECK(c[i]->resv_valid == 0);
        CHECK(c[i]->event_status & SPU_EVENT_LR);
    }
    CHECK(g_wakes == N);
    TEST("ABA writes also invalidate every context even though bytes match again");
    for (unsigned i = 0; i < N; ++i) {
        c[i]->event_status = 0;
        spu_getllar(c[i], LINE_B);
    }
    uint32_t old = vm_read32(LINE_B);
    g_wakes = 0;
    vm_write32(LINE_B, old ^ 1u);
    vm_write32(LINE_B, old);
    for (unsigned i = 0; i < N; ++i) {
        CHECK(c[i]->resv_valid == 0);
        CHECK(c[i]->event_status & SPU_EVENT_LR);
    }
    CHECK(g_wakes == N);
    TEST("unregister and same-address reuse preserve only current holders");
    for (unsigned i = 0; i < N; ++i) {
        c[i]->event_status = 0;
        spu_getllar(c[i], LINE_C);
        if (i & 1) spu_coh_unregister(c[i]);
    }
    g_wakes = 0;
    vm_write32(LINE_C, vm_read32(LINE_C));
    for (unsigned i = 0; i < N; ++i)
        CHECK(!!(c[i]->event_status & SPU_EVENT_LR) == !(i & 1));
    CHECK(g_wakes == N / 2);
    for (unsigned i = 0; i < N; ++i) {
        c[i]->event_status = 0;
        spu_getllar(c[i], LINE_B);
    }
    g_wakes = 0;
    vm_write32(LINE_B, vm_read32(LINE_B));
    CHECK(g_wakes == N);
    for (unsigned i = 0; i < N; ++i) {
        spu_coh_unregister(c[i]);
        spu_coh_unregister(c[i]);
        free(c[i]);
    }
    g_wakes = 0;
    vm_write32(LINE_B, vm_read32(LINE_B));
    CHECK(g_wakes == 0);
    TEST("range cleanup removes adjacent entries without dropping other holders");
    spu_context* range = calloc(3, sizeof(*range));
    CHECK(range != NULL);
    for (unsigned i = 0; i < 3; ++i) {
        spu_reset(&range[i], i);
        spu_getllar(&range[i], LINE_A);
    }
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_A);
    spu_coh_forget_range((uintptr_t)range, (uintptr_t)(range + 3));
    free(range);
    g_wakes = 0;
    vm_write32(LINE_A, vm_read32(LINE_A));
    CHECK(g_wakes == 1 && !g_spu_a.resv_valid);
    spu_coh_unregister(&g_spu_a);
}

/* ===========================================================================
 * Directory fast path, clear_resv, lazy clear, notify_except, and overflow
 * ===========================================================================*/
static void test_directory_and_clear(void)
{
    TEST("g_lockline is 64-byte aligned");
    CHECK((((uintptr_t)&g_lockline) & 63u) == 0u);

    TEST("0 active reservations fast exit wakes nothing");
    CHECK(s_coh_active_mask == 0u);
    CHECK(s_coh_overflow == NULL);
    g_wakes = 0;
    unsigned long raised_before = g_spu_lr_raise;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_A);
    spu_coh_notify_write_except(LINE_A, &g_spu_a);
    spu_lockline_unlock();
    CHECK(g_wakes == 0);
    CHECK(g_spu_lr_raise == raised_before);

    TEST("spu_coh_clear_resv clears active bit so notify does not touch ctx");
    spu_reset(&g_spu_a, 0);
    spu_getllar(&g_spu_a, LINE_A);
    CHECK(s_coh_active_mask != 0u);
    spu_lockline_lock();
    spu_coh_clear_resv(&g_spu_a);
    CHECK(s_coh_active_mask == 0u);
    /* Leave resv_valid=1 intentionally to verify notify skips the cleared slot. */
    g_wakes = 0;
    spu_coh_notify_write(LINE_A);
    spu_lockline_unlock();
    CHECK(g_wakes == 0);
    CHECK(g_spu_a.resv_valid == 1);
    CHECK_EQ_U32(g_spu_a.event_status, 0);

    TEST("lazy clear drops active bit when resv_valid is cleared without clear_resv");
    spu_getllar(&g_spu_a, LINE_A);
    CHECK(s_coh_active_mask != 0u);
    g_spu_a.resv_valid = 0;
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_A);
    CHECK(s_coh_active_mask == 0u);
    g_spu_a.resv_valid = 1;
    spu_coh_notify_write(LINE_A);
    spu_lockline_unlock();
    CHECK(g_wakes == 0);
    CHECK(g_spu_a.resv_valid == 1);
    CHECK_EQ_U32(g_spu_a.event_status, 0);

    TEST("lazy clear also works inside notify_write_except");
    spu_getllar(&g_spu_a, LINE_A);
    g_spu_a.resv_valid = 0;
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write_except(LINE_A, &g_spu_b);
    CHECK(s_coh_active_mask == 0u);
    spu_lockline_unlock();
    CHECK(g_wakes == 0);

    TEST("spu_coh_unregister clears the active mask bit");
    spu_getllar(&g_spu_a, LINE_A);
    CHECK(s_coh_active_mask != 0u);
    spu_coh_unregister(&g_spu_a);
    CHECK(s_coh_active_mask == 0u);
}

static void test_notify_except_and_32_slots(void)
{
    enum { N = SPU_COH_MAX_CTX };
    spu_context* c[N];
    for (unsigned i = 0; i < N; ++i) {
        c[i] = (spu_context*)calloc(1, sizeof(*c[i]));
        CHECK(c[i] != NULL);
        spu_reset(c[i], i);
    }

    TEST("notify_write_except preserves self active bit and wakes peer");
    spu_getllar(c[0], LINE_A);
    spu_getllar(c[1], LINE_A);
    spu_getllar(c[2], LINE_B);
    g_wakes = 0;
    unsigned long raised_before = g_spu_lr_raise;
    spu_lockline_lock();
    spu_coh_notify_write_except(LINE_A, c[0]);
    spu_lockline_unlock();
    CHECK(g_wakes == 1);
    CHECK(g_spu_lr_raise == raised_before + 1);
    CHECK(c[1]->resv_valid == 0);
    CHECK_EQ_U32(c[1]->event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(c[0]->resv_valid == 1);
    CHECK_EQ_U32(c[0]->event_status, 0);
    CHECK(c[2]->resv_valid == 1);
    CHECK_EQ_U32(c[2]->event_status, 0);
    /* Follow-up write by another writer must still wake self. */
    spu_lockline_lock();
    spu_coh_notify_write(LINE_A);
    spu_lockline_unlock();
    CHECK(g_wakes == 2);
    CHECK(c[0]->resv_valid == 0);
    CHECK_EQ_U32(c[0]->event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    CHECK(c[2]->resv_valid == 1);
    spu_coh_unregister(c[2]);
    spu_coh_unregister(c[1]);
    spu_coh_unregister(c[0]);
    CHECK(s_coh_active_mask == 0u);

    TEST("32 contexts on distinct lines: notify wakes only the matching slot");
    for (unsigned i = 0; i < N; ++i) {
        c[i]->event_status = 0;
        spu_getllar(c[i], 0x00050000u + i * 128u);
    }
    CHECK(s_coh_active_mask == 0xFFFFFFFFu);
    CHECK(s_coh_overflow == NULL);
    g_wakes = 0;
    raised_before = g_spu_lr_raise;
    spu_lockline_lock();
    spu_coh_notify_write(0x00050000u + 17u * 128u + 44u);
    spu_lockline_unlock();
    CHECK(g_wakes == 1);
    CHECK(g_spu_lr_raise == raised_before + 1);
    for (unsigned i = 0; i < N; ++i) {
        if (i == 17u) {
            CHECK(c[i]->resv_valid == 0);
            CHECK_EQ_U32(c[i]->event_status & SPU_EVENT_LR, SPU_EVENT_LR);
        } else {
            CHECK(c[i]->resv_valid == 1);
            CHECK_EQ_U32(c[i]->event_status, 0);
        }
    }

    TEST("32 contexts on shared lines: notify wakes only matching group");
    for (unsigned i = 0; i < N; ++i) {
        c[i]->event_status = 0;
        spu_getllar(c[i], (i & 1u) ? LINE_B : LINE_A);
    }
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_A + 64u);
    spu_lockline_unlock();
    CHECK(g_wakes == N / 2);
    for (unsigned i = 0; i < N; ++i) {
        if ((i & 1u) == 0u) {
            CHECK(c[i]->resv_valid == 0);
            CHECK_EQ_U32(c[i]->event_status & SPU_EVENT_LR, SPU_EVENT_LR);
        } else {
            CHECK(c[i]->resv_valid == 1);
            CHECK_EQ_U32(c[i]->event_status, 0);
        }
    }

    for (unsigned i = 0; i < N; ++i) {
        spu_coh_unregister(c[i]);
        free(c[i]);
    }
    CHECK(s_coh_active_mask == 0u);
}

static void test_overflow_40_contexts(void)
{
    enum { N = 40 };
    spu_context* c = (spu_context*)calloc(N, sizeof(*c));
    CHECK(c != NULL);
    for (unsigned i = 0; i < N; ++i) {
        spu_reset(&c[i], i);
        spu_getllar(&c[i], LINE_A);
    }
    CHECK(s_coh_overflow != NULL);

    TEST("notify_write_except with 40 contexts leaves overflow self intact");
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write_except(LINE_A, &c[35]);
    spu_lockline_unlock();
    CHECK(g_wakes == N - 1);
    CHECK(c[35].resv_valid == 1);
    CHECK_EQ_U32(c[35].event_status, 0);
    for (unsigned i = 0; i < N; ++i) {
        if (i != 35u) {
            CHECK(c[i].resv_valid == 0);
            CHECK_EQ_U32(c[i].event_status & SPU_EVENT_LR, SPU_EVENT_LR);
        }
    }
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_A);
    spu_lockline_unlock();
    CHECK(g_wakes == 1);
    CHECK(c[35].resv_valid == 0);

    TEST("notify_write wakes all 40 contexts including overflow list");
    for (unsigned i = 0; i < N; ++i) {
        c[i].event_status = 0;
        spu_getllar(&c[i], LINE_B);
    }
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_B + 12u);
    spu_lockline_unlock();
    CHECK(g_wakes == N);
    for (unsigned i = 0; i < N; ++i) {
        CHECK(c[i].resv_valid == 0);
        CHECK_EQ_U32(c[i].event_status & SPU_EVENT_LR, SPU_EVENT_LR);
    }

    TEST("unregister removes overflow contexts selectively");
    for (unsigned i = 0; i < N; ++i) {
        c[i].event_status = 0;
        spu_getllar(&c[i], LINE_C);
    }
    for (unsigned i = 32; i < 36; ++i)
        spu_coh_unregister(&c[i]);
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_C);
    spu_lockline_unlock();
    CHECK(g_wakes == N - 4);
    for (unsigned i = 32; i < 36; ++i)
        CHECK_EQ_U32(c[i].event_status, 0);
    for (unsigned i = 36; i < N; ++i)
        CHECK_EQ_U32(c[i].event_status & SPU_EVENT_LR, SPU_EVENT_LR);

    TEST("forget_range clears both inline slots and overflow list");
    for (unsigned i = 0; i < N; ++i) {
        c[i].event_status = 0;
        spu_getllar(&c[i], LINE_A);
    }
    spu_coh_forget_range((uintptr_t)c, (uintptr_t)(c + N));
    CHECK(s_coh_active_mask == 0u);
    CHECK(s_coh_overflow == NULL);
    free(c);
    g_wakes = 0;
    spu_lockline_lock();
    spu_coh_notify_write(LINE_A);
    spu_lockline_unlock();
    CHECK(g_wakes == 0);
}

/* ===========================================================================
 * Multi-threaded lockline and cellSyncMutex contention tests
 * ===========================================================================*/
#define CONTEND_THREADS 4
#define CONTEND_ITERS   5000
#define SYNC_MUTEX_EA   0x00080000u

static int g_lockline_counter;
static int g_sync_mutex_counter;

#ifdef _WIN32
static DWORD WINAPI lockline_worker(LPVOID arg)
#else
static void* lockline_worker(void* arg)
#endif
{
    (void)arg;
    for (int i = 0; i < CONTEND_ITERS; ++i) {
        spu_lockline_lock();
        g_lockline_counter++;
        spu_lockline_unlock();
    }
    return 0;
}

#ifdef _WIN32
static DWORD WINAPI sync_mutex_worker(LPVOID arg)
#else
static void* sync_mutex_worker(void* arg)
#endif
{
    (void)arg;
    CellSyncMutex* m = (CellSyncMutex*)(uintptr_t)SYNC_MUTEX_EA;
    for (int i = 0; i < CONTEND_ITERS; ++i) {
        if (cellSyncMutexLock(m) == CELL_OK) {
            g_sync_mutex_counter++;
            cellSyncMutexUnlock(m);
        }
    }
    return 0;
}

#ifdef SPU_COH_TEST_HOOK_PAUSE
static atomic_int g_pause_worker_done;

#ifdef _WIN32
static DWORD WINAPI pause_hook_worker(LPVOID arg)
#else
static void* pause_hook_worker(void* arg)
#endif
{
    (void)arg;
    CellSyncMutex* m = (CellSyncMutex*)(uintptr_t)SYNC_MUTEX_EA;
    if (cellSyncMutexLock(m) == CELL_OK)
        cellSyncMutexUnlock(m);
    atomic_store(&g_pause_worker_done, 1);
    return 0;
}
#endif

static void test_sleep_1ms(void)
{
#ifdef _WIN32
    Sleep(1);
#else
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
#endif
}

static void test_contention(void)
{
    TEST("spu_lockline_lock/unlock 4 threads x 5000 = 20000");
    g_lockline_counter = 0;
#ifdef _WIN32
    HANDLE th[CONTEND_THREADS];
    for (int i = 0; i < CONTEND_THREADS; ++i) {
        th[i] = CreateThread(NULL, 0, lockline_worker, NULL, 0, NULL);
        CHECK(th[i] != NULL);
    }
    WaitForMultipleObjects(CONTEND_THREADS, th, TRUE, INFINITE);
    for (int i = 0; i < CONTEND_THREADS; ++i) CloseHandle(th[i]);
#else
    pthread_t th[CONTEND_THREADS];
    for (int i = 0; i < CONTEND_THREADS; ++i)
        CHECK(pthread_create(&th[i], NULL, lockline_worker, NULL) == 0);
    for (int i = 0; i < CONTEND_THREADS; ++i)
        CHECK(pthread_join(th[i], NULL) == 0);
#endif
    CHECK(g_lockline_counter == CONTEND_THREADS * CONTEND_ITERS);

    TEST("cellSyncMutexLock/Unlock 4 threads x 5000 = 20000");
    CellSyncMutex* m = (CellSyncMutex*)(uintptr_t)SYNC_MUTEX_EA;
    CHECK(cellSyncMutexInitialize(m) == CELL_OK);
    g_sync_mutex_counter = 0;
#ifdef _WIN32
    for (int i = 0; i < CONTEND_THREADS; ++i) {
        th[i] = CreateThread(NULL, 0, sync_mutex_worker, NULL, 0, NULL);
        CHECK(th[i] != NULL);
    }
    WaitForMultipleObjects(CONTEND_THREADS, th, TRUE, INFINITE);
    for (int i = 0; i < CONTEND_THREADS; ++i) CloseHandle(th[i]);
#else
    for (int i = 0; i < CONTEND_THREADS; ++i)
        CHECK(pthread_create(&th[i], NULL, sync_mutex_worker, NULL) == 0);
    for (int i = 0; i < CONTEND_THREADS; ++i)
        CHECK(pthread_join(th[i], NULL) == 0);
#endif
    CHECK(g_sync_mutex_counter == CONTEND_THREADS * CONTEND_ITERS);

#ifdef SPU_COH_TEST_HOOK_PAUSE
    TEST("contended cellSyncMutexLock executes SYNC_PAUSE");
    CHECK(cellSyncMutexInitialize(m) == CELL_OK);
    atomic_store(&g_sync_pauses, 0u);
    atomic_store(&g_pause_worker_done, 0);
    CHECK(cellSyncMutexLock(m) == CELL_OK);
#ifdef _WIN32
    HANDLE pth = CreateThread(NULL, 0, pause_hook_worker, NULL, 0, NULL);
    CHECK(pth != NULL);
#else
    pthread_t pth;
    CHECK(pthread_create(&pth, NULL, pause_hook_worker, NULL) == 0);
#endif
    for (int ms = 0; ms < 200; ++ms) {
        if (atomic_load(&g_sync_pauses) > 0u) break;
        test_sleep_1ms();
    }
    unsigned int observed_pauses = atomic_load(&g_sync_pauses);
    CHECK(cellSyncMutexUnlock(m) == CELL_OK);
#ifdef _WIN32
    WaitForSingleObject(pth, INFINITE);
    CloseHandle(pth);
#else
    CHECK(pthread_join(pth, NULL) == 0);
#endif
    CHECK(atomic_load(&g_pause_worker_done) == 1);
    CHECK(observed_pauses > 0u);
    (void)test_sync_pause_hook;
#else
    (void)test_sleep_1ms;
#endif
}

/* ===========================================================================
 * main: run all and report
 * ===========================================================================*/
int main(void)
{
    test_bitmap();
    test_ppu_store_raises_lr();
    test_no_false_raise();
    test_all_store_widths();
    test_store_conditional();
    test_block_stores();
    spu_coh_unregister(&g_spu_a);
    spu_coh_unregister(&g_spu_b);
    test_many_contexts();
    test_directory_and_clear();
    test_notify_except_and_32_slots();
    test_overflow_40_contexts();
    test_contention();

    printf("\nSPU lock-line coherence tests: %d passed, %d failed\n",
           g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
