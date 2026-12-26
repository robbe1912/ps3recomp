/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store.
 */

#include <stdlib.h>
#include "spu_coherency.h"

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * spinlock, same semantics, now shared. _InterlockedExchange is a clang-cl/MSVC
 * intrinsic (no runtime library symbol needed); elsewhere use the C11
 * equivalent, which lowers to the same LL/SC or lock-xchg on every target.
 * ===========================================================================*/
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
#define SPU_COH_ALIGN64 __declspec(align(64))
static SPU_COH_ALIGN64 volatile long g_lockline = 0;
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. */
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (_InterlockedExchange(&g_lockline, 1)) {
        do {
            _mm_pause();
            if (++spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (g_lockline);
    }
}
void spu_lockline_unlock(void)
{
#if defined(_M_IX86) || defined(_M_X64)
    _ReadWriteBarrier();
    g_lockline = 0;
#else
    _InterlockedExchange(&g_lockline, 0);
#endif
}
#else
#include <sched.h>
#include <stdatomic.h>
#define SPU_COH_ALIGN64 _Alignas(64)
static SPU_COH_ALIGN64 atomic_int g_lockline = 0;
static inline void spu_lockline_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (atomic_exchange_explicit(&g_lockline, 1, memory_order_acquire)) {
        do {
            spu_lockline_pause();
            if (++spins >= 4096) { spins = 0; sched_yield(); }
        } while (atomic_load_explicit(&g_lockline, memory_order_relaxed));
    }
}
void spu_lockline_unlock(void)
{
    atomic_store_explicit(&g_lockline, 0, memory_order_release);
}
#endif

static inline unsigned coh_ctz32(uint32_t m)
{
#if defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanForward(&idx, m);
    return (unsigned)idx;
#else
    return (unsigned)__builtin_ctz(m);
#endif
}

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run. */
static SPU_COH_ALIGN64 int s_coh_armed;

/* Flat 32-slot reservation directory with local cached 128-byte line addresses
 * and an active bitmask. Notify checks `s_coh_resv_line[i]` before loading
 * `s_coh_ctxs[i]`, so unrelated contexts on remote cores are not dereferenced.
 * Contexts beyond 32 spill into `s_coh_overflow`. All access holds the
 * lock-line lock. */
#define SPU_COH_MAX_CTX 32
static SPU_COH_ALIGN64 uint32_t s_coh_active_mask = 0;
typedef struct coh_overflow {
    spu_context* ctx;
    struct coh_overflow* next;
} coh_overflow;
static coh_overflow* s_coh_overflow = NULL;
static uint32_t s_coh_resv_line[SPU_COH_MAX_CTX];
static spu_context* s_coh_ctxs[SPU_COH_MAX_CTX];

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    s_coh_bitmap[line >> 3] |= (unsigned char)(1u << (line & 7));
    s_coh_armed = 1;

    if (!ctx) return;
    uint32_t aligned = ea & ~127u;
    int free_slot = -1;
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        if (s_coh_ctxs[i] == ctx) {
            s_coh_resv_line[i] = aligned;
            s_coh_active_mask |= (1u << i);
            return;
        }
        if (free_slot < 0 && s_coh_ctxs[i] == NULL)
            free_slot = i;
    }
    for (coh_overflow* n = s_coh_overflow; n; n = n->next) {
        if (n->ctx == ctx) return;
    }
    if (free_slot >= 0) {
        s_coh_ctxs[free_slot] = ctx;
        s_coh_resv_line[free_slot] = aligned;
        s_coh_active_mask |= (1u << free_slot);
        return;
    }
    coh_overflow* n = (coh_overflow*)malloc(sizeof(*n));
    if (!n) {
        fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* A missed holder loses invalidation events, including ABA. */
    }
    n->ctx = ctx;
    n->next = s_coh_overflow;
    s_coh_overflow = n;
}

void spu_coh_clear_resv(spu_context* ctx)
{
    if (!ctx) return;
    uint32_t m = s_coh_active_mask;
    while (m) {
        unsigned i = coh_ctz32(m);
        m &= m - 1u;
        if (s_coh_ctxs[i] == ctx) {
            s_coh_active_mask &= ~(1u << i);
            return;
        }
    }
}

/* Drop a context from the reserving set before its lifetime ends. */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        if (s_coh_ctxs[i] == ctx) {
            s_coh_ctxs[i] = NULL;
            s_coh_resv_line[i] = 0;
            s_coh_active_mask &= ~(1u << i);
            spu_lockline_unlock();
            return;
        }
    }
    for (coh_overflow** link = &s_coh_overflow; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        coh_overflow* n = *link;
        *link = n->next;
        free(n);
        break;
    }
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) at host thread exit. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        uintptr_t c = (uintptr_t)s_coh_ctxs[i];
        if (s_coh_ctxs[i] && c >= lo && c < hi) {
            static int _n = 0;
            if (_n++ < 16)
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)s_coh_ctxs[i], s_coh_ctxs[i]->image_id);
            s_coh_ctxs[i] = NULL;
            s_coh_resv_line[i] = 0;
            s_coh_active_mask &= ~(1u << i);
        }
    }
    for (coh_overflow** link = &s_coh_overflow; *link;) {
        coh_overflow* n = *link;
        uintptr_t c = (uintptr_t)n->ctx;
        if (c < lo || c >= hi) { link = &n->next; continue; }
        static int _no = 0;
        if (_no++ < 16)
            fprintf(stderr, "[spu-coh] leaked overflow ctx %p (img=%d) dropped at thread exit\n",
                    (void*)n->ctx, n->ctx->image_id);
        *link = n->next;
        free(n);
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    if (!s_coh_armed) return 0;
    uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (s_coh_bitmap[line >> 3] >> (line & 7)) & 1u;
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
static void coh_notify_overflow(uint32_t line, const void* self)
{
    for (coh_overflow* n = s_coh_overflow; n; n = n->next) {
        spu_context* c = n->ctx;
        if (!c || (const void*)c == self) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t m = s_coh_active_mask;
    if (m == 0u && s_coh_overflow == NULL) return;
    uint32_t line = ea & ~127u;
    while (m) {
        unsigned i = coh_ctz32(m);
        m &= m - 1u;
        if (s_coh_resv_line[i] != line) continue;
        spu_context* c = s_coh_ctxs[i];
        if (!c) {
            s_coh_active_mask &= ~(1u << i);
            continue;
        }
        if ((const void*)c == self) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;
            s_coh_active_mask &= ~(1u << i);
            g_spu_lr_raise++;
            spu_ch_wake(c);
        } else if (!c->resv_valid) {
            s_coh_active_mask &= ~(1u << i);
        }
    }
    if (s_coh_overflow) coh_notify_overflow(line, self);
}

void spu_coh_notify_write(uint32_t ea)
{
    uint32_t m = s_coh_active_mask;
    if (m == 0u && s_coh_overflow == NULL) return;
    uint32_t line = ea & ~127u;
    while (m) {
        unsigned i = coh_ctz32(m);
        m &= m - 1u;
        if (s_coh_resv_line[i] != line) continue;
        spu_context* c = s_coh_ctxs[i];
        if (!c) {
            s_coh_active_mask &= ~(1u << i);
            continue;
        }
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;          /* reservation lost, PUTLLC must fail */
            s_coh_active_mask &= ~(1u << i);
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            spu_ch_wake(c);
        } else if (!c->resv_valid) {
            s_coh_active_mask &= ~(1u << i);
        }
    }
    if (s_coh_overflow) coh_notify_overflow(line, NULL);
}

#ifdef __cplusplus
}
#endif
