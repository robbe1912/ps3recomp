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
#include <string.h>

#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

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
#include <windows.h>   /* SwitchToThread, WaitOnAddress, WakeByAddress */
#pragma comment(lib, "onecore.lib")   /* WaitOnAddress and WakeByAddress: the Windows SDK ships them only here */
#define SPU_COH_ALIGN64 __declspec(align(64))
static volatile long g_lockline = 0;
/* Waiter count and holder (host thread id) of the lock-line lock, on their own cache line. */
static SPU_COH_ALIGN64 volatile long g_lockline_ctl[2];

/* ===========================================================================
 * Blocking waits (issue 333)
 *
 * A thread that waits for the lock-line lock, for a cellSync mutex ticket or
 * for a change of one guest line used to spin and yield. On a host with more
 * runnable threads than logical CPUs, each yield gave its CPU to a spinner and
 * cost it the turn of that spinner. On the Steam Deck one PPU worker of Havok
 * was runnable for 73 % of each long physics step and ran for 20 % of it.
 *
 * A waiter now spins its old budget, then parks. SPU_LOCKLINE_WAIT=0 keeps the
 * spin-and-yield loops of the lock-line lock and of the cellSync mutex;
 * SPU_GETLLAR_WAIT=0 keeps the busy loop of an SPU task that polls one line.
 * Both default to 1. WaitOnAddress compares the value under its own lock, so
 * a wake that comes before the wait is not lost when the value differs from
 * the one the waiter holds.
 * ===========================================================================*/
#ifdef SPU_COH_WAIT_TEST_HOOKS
/* scripts/check_lock_wait.py names the point where a test forces the order of
 * a wake against a wait. */
enum { SPU_COH_HOOK_LOCK_BEFORE_COUNT, SPU_COH_HOOK_LOCK_BEFORE_WAIT };
void spu_coh_wait_test_hook(int point);
#define SPU_COH_WAIT_HOOK(p) spu_coh_wait_test_hook(p)
#else
#define SPU_COH_WAIT_HOOK(p) ((void)0)
#endif
#ifdef SPU_COH_WAIT_TEST_HOOKS
unsigned long spu_coh_wait_test_ms(int kind);
#define SPU_COH_LOCK_WAIT_MS  spu_coh_wait_test_ms(0)
#define SPU_COH_WORD_WAIT_MS  spu_coh_wait_test_ms(1)
#define SPU_COH_SPIN_WAIT_MS  spu_coh_wait_test_ms(2)
#else
#define SPU_COH_LOCK_WAIT_MS  50    /* lock-line lock: the holder never sleeps, the timeout only bounds a fault */
#define SPU_COH_WORD_WAIT_MS  1     /* cellSync mutex: a release through a path without a wake costs one timeout */
#define SPU_COH_SPIN_WAIT_MS  2     /* SPU line poll: the same */
#endif
#define SPU_COH_SPIN_STREAK   1024  /* unchanged reads of one line before the first park of an SPU task */

enum { SPU_COH_ST_LOCK_WAITS, SPU_COH_ST_LOCK_TIMEOUTS, SPU_COH_ST_LOCK_YIELDS, SPU_COH_ST_LOCK_REENTRY,
       SPU_COH_ST_WORD_WAITS, SPU_COH_ST_WORD_TIMEOUTS, SPU_COH_ST_SPIN_WAITS, SPU_COH_ST_SPIN_TIMEOUTS };
static SPU_COH_ALIGN64 volatile LONG64 g_coh_st[8];
#define COH_ST(i) _InterlockedIncrement64(&g_coh_st[i])

/* SPU_LOCKLINE_WAIT=0 keeps the spin-and-yield wait of the lock-line lock and of the cellSync mutex. Default 1. */
int spu_coh_wait_on(void)
{
    static volatile long v = -1;
    long r = _InterlockedCompareExchange(&v, 0, 0);
    if (r < 0) {
        const char* e = getenv("SPU_LOCKLINE_WAIT");
        r = !(e && e[0] == '0' && !e[1]);
        _InterlockedExchange(&v, r);
    }
    return (int)r;
}

/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause. After 4096 pauses the waiter parks until the unlock (SPU_LOCKLINE_WAIT=1).
 * The bare exchange loop let GH3's four idle job-policy pollers saturate the line
 * and delay every other SPU atomic -- FMOD's mixer task among them, 25-40 ms at
 * a time. */
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    DWORD self = GetCurrentThreadId();
    while (_InterlockedExchange(&g_lockline, 1)) {
        do {
            _mm_pause();
            if (++spins < 4096) continue;
            spins = 0;
            if (g_lockline_ctl[1] == (LONG)self) {
                /* The holder takes the lock again: a park could never end, so the old spin stays. */
                COH_ST(SPU_COH_ST_LOCK_REENTRY);
                SwitchToThread();
            } else if (spu_coh_wait_on()) {
                /* Park until the unlock. The count is a locked operation, and the
                 * unlock reads it after its own locked store of 0, so the two come
                 * out in one order: the unlock sees the count and wakes, or the
                 * wait reads the stored 0 and returns at once. */
                long observed = 1;
                SPU_COH_WAIT_HOOK(SPU_COH_HOOK_LOCK_BEFORE_COUNT);
                _InterlockedIncrement(&g_lockline_ctl[0]);
                COH_ST(SPU_COH_ST_LOCK_WAITS);
                SPU_COH_WAIT_HOOK(SPU_COH_HOOK_LOCK_BEFORE_WAIT);
                if (!WaitOnAddress((volatile VOID*)&g_lockline, &observed, sizeof(observed), SPU_COH_LOCK_WAIT_MS))
                    COH_ST(SPU_COH_ST_LOCK_TIMEOUTS);
                _InterlockedDecrement(&g_lockline_ctl[0]);
            } else {
                COH_ST(SPU_COH_ST_LOCK_YIELDS);
                SwitchToThread();
            }
        } while (g_lockline);
    }
    g_lockline_ctl[1] = (LONG)self;
}
void spu_lockline_unlock(void)
{
    g_lockline_ctl[1] = 0;
    /* A locked store. It is a full fence, so the 0 is visible to every CPU before
     * the waiter count below is read. */
    _InterlockedExchange(&g_lockline, 0);
    if (g_lockline_ctl[0]) WakeByAddressSingle((PVOID)&g_lockline);
}

/* Per-line wait keys. A waiter reads the generation of the key of its line,
 * counts itself as a waiter, re-reads its condition, and parks on the
 * generation word. A writer of the line increments the generation with a
 * locked operation and wakes the key when the key has waiters.
 * - The waiter holds a generation from before it counted itself, so a wake
 *   that it misses changed the value it waits for, and its wait returns at once.
 * - Its re-read of the condition comes after that generation, so a write that
 *   landed between its first check and the generation is seen by the re-read.
 * - A writer writes under the lock-line lock and reads the waiter count inside
 *   it; the re-read of the waiter takes that lock. So the writer sees the
 *   waiter, or the waiter sees the write.
 * 64 keys serve 2^25 lines: a wake for another line of the same key costs one re-read. */
#define SPU_COH_WAIT_KEYS 64
typedef struct __declspec(align(64)) coh_wait_key {
    volatile LONG gen;
    volatile LONG waiters;
} coh_wait_key;
static coh_wait_key g_coh_wait_keys[SPU_COH_WAIT_KEYS];
static volatile LONG g_coh_word_waiters;   /* waiters of every key: a writer tests it, then does nothing more */

static coh_wait_key* coh_key(uint32_t ea)
{
    return &g_coh_wait_keys[((uint32_t)ea >> SPU_COH_LINE_SHIFT) & (SPU_COH_WAIT_KEYS - 1)];
}
uint32_t spu_coh_wait_gen(uint32_t ea)
{
    return (uint32_t)_InterlockedCompareExchange(&coh_key(ea)->gen, 0, 0);
}
void spu_coh_wait_enter(uint32_t ea)
{
    _InterlockedIncrement(&coh_key(ea)->waiters);
    _InterlockedIncrement(&g_coh_word_waiters);
}
void spu_coh_wait_leave(uint32_t ea)
{
    _InterlockedDecrement(&coh_key(ea)->waiters);
    _InterlockedDecrement(&g_coh_word_waiters);
}
int spu_coh_wait_key(uint32_t ea, uint32_t gen, unsigned ms, long long* timeouts)
{
    coh_wait_key* k = coh_key(ea);
    LONG observed = (LONG)gen;
    if (!WaitOnAddress((volatile VOID*)&k->gen, &observed, sizeof(observed), (DWORD)ms))
        _InterlockedIncrement64((volatile LONG64*)timeouts);
    return k->gen != observed;
}
static void spu_coh_wake_line(uint32_t ea)
{
    coh_wait_key* k = coh_key(ea);
    _InterlockedIncrement(&k->gen);
    if (k->waiters) WakeByAddressAll((PVOID)&k->gen);
}
/* Wake the parked waiters of the line of `ea`. Call after a write to the line.
 * One plain load when nobody waits. */
void spu_coh_wake_word(uint32_t ea)
{
    if (g_coh_word_waiters) spu_coh_wake_line(ea);
}

void spu_coh_wait_stat_get(spu_coh_wait_stat* out)
{
    out->lock_waits = g_coh_st[SPU_COH_ST_LOCK_WAITS];
    out->lock_timeouts = g_coh_st[SPU_COH_ST_LOCK_TIMEOUTS];
    out->lock_yields = g_coh_st[SPU_COH_ST_LOCK_YIELDS];
    out->lock_reentry = g_coh_st[SPU_COH_ST_LOCK_REENTRY];
    out->word_waits = g_coh_st[SPU_COH_ST_WORD_WAITS];
    out->word_timeouts = g_coh_st[SPU_COH_ST_WORD_TIMEOUTS];
    out->spin_waits = g_coh_st[SPU_COH_ST_SPIN_WAITS];
    out->spin_timeouts = g_coh_st[SPU_COH_ST_SPIN_TIMEOUTS];
}

/* SPU_GETLLAR_WAIT=0 keeps the busy loop of an SPU task that polls one line. Default 1. */
int spu_coh_spin_wait_on(void)
{
    static volatile long v = -1;
    long r = _InterlockedCompareExchange(&v, 0, 0);
    if (r < 0) {
        const char* e = getenv("SPU_GETLLAR_WAIT");
        r = !(e && e[0] == '0' && !e[1]);
        _InterlockedExchange(&v, r);
    }
    return (int)r;
}

/* An SPU task that reads one line with GETLLAR again and again without a change
 * is a guest busy-wait (Havok: the job semaphore and the job queue). After
 * SPU_COH_SPIN_STREAK unchanged reads the host thread parks on the key of the
 * line until a writer wakes it. A SPURS policy module (policy_mode), which
 * dispatches the jobs, never parks. Call after the GETLLAR copied `ls_line`
 * and the lock-line lock is free. */
void spu_coh_spin_backoff(spu_context* ctx, uint32_t ea, const uint8_t* ls_line, const uint8_t* mem_line)
{
    static SPU_THREAD_LOCAL uint32_t t_ea;
    static SPU_THREAD_LOCAL uint32_t t_w[4];
    static SPU_THREAD_LOCAL uint32_t t_n;
    uint32_t w[4];
    if (ctx->policy_mode) return;
    memcpy(w, ls_line, sizeof w);
    if (ea != t_ea || memcmp(w, t_w, sizeof w) != 0) {
        t_ea = ea;
        memcpy(t_w, w, sizeof w);
        t_n = 0;
        return;
    }
    if (t_n < SPU_COH_SPIN_STREAK) { t_n++; return; }
    t_n = SPU_COH_SPIN_STREAK / 2;      /* half a streak until the next park */
    if (!spu_coh_spin_wait_on()) return;
    {
        uint32_t gen = spu_coh_wait_gen(ea);
        spu_coh_wait_enter(ea);
        /* Re-read under the lock-line lock, after the generation. */
        spu_lockline_lock();
        int same = memcmp(w, mem_line, sizeof w) == 0;
        spu_lockline_unlock();
        if (same) {
            COH_ST(SPU_COH_ST_SPIN_WAITS);
            (void)spu_coh_wait_key(ea, gen, SPU_COH_SPIN_WAIT_MS, (long long*)&g_coh_st[SPU_COH_ST_SPIN_TIMEOUTS]);
        }
        spu_coh_wait_leave(ea);
    }
}
#else
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } }
void spu_lockline_unlock(void) { atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#endif
#if !defined(_MSC_VER)
/* Hosts without WaitOnAddress keep the spin-and-yield waits. */
int spu_coh_wait_on(void) { return 0; }
int spu_coh_spin_wait_on(void) { return 0; }
uint32_t spu_coh_wait_gen(uint32_t ea) { (void)ea; return 0; }
void spu_coh_wait_enter(uint32_t ea) { (void)ea; }
void spu_coh_wait_leave(uint32_t ea) { (void)ea; }
int spu_coh_wait_key(uint32_t ea, uint32_t gen, unsigned ms, long long* timeouts)
{
    (void)ea; (void)gen; (void)ms; (void)timeouts;
    return 0;
}
void spu_coh_wake_word(uint32_t ea) { (void)ea; }
void spu_coh_wait_stat_get(spu_coh_wait_stat* out) { memset(out, 0, sizeof *out); }
void spu_coh_spin_backoff(spu_context* ctx, uint32_t ea, const uint8_t* ls_line, const uint8_t* mem_line)
{
    (void)ctx; (void)ea; (void)ls_line; (void)mem_line;
}
#endif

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

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run. */
static int s_coh_armed;

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set. All access is under
 * the lock-line lock. Nodes are removed before their context's lifetime ends. */
typedef struct spu_coh_entry {
    spu_context* ctx;
    struct spu_coh_entry* next;
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    s_coh_bitmap[line >> 3] |= (unsigned char)(1u << (line & 7));
    s_coh_armed = 1;

    if (!ctx) return;
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next)
        if (entry->ctx == ctx) return;
    spu_coh_entry* entry = (spu_coh_entry*)malloc(sizeof(*entry));
    if (!entry) {
        fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* A missed holder loses invalidation events, including ABA. */
    }
    entry->ctx = ctx;
    entry->next = s_coh_ctxs;
    s_coh_ctxs = entry;
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_coh_entry* entry = *link;
        *link = entry->next;
        free(entry);
        break;
    }
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (_n++ < 16)
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            free(entry);
        } else {
            link = &entry->next;
        }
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
void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    spu_coh_wake_word(ea & ~127u);   /* a parked waiter of a word in this line (issue 333) */
    uint32_t line = ea & ~127u;
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        spu_context* c = entry->ctx;
        if (!c || (const void*)c == self) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

void spu_coh_notify_write(uint32_t ea)
{
    spu_coh_wake_word(ea & ~127u);   /* a parked waiter of a word in this line (issue 333) */
    uint32_t line = ea & ~127u;
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        spu_context* c = entry->ctx;
        if (!c) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;          /* reservation lost, PUTLLC must fail */
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself. */
            spu_ch_wake(c);
        }
    }
}

#ifdef __cplusplus
}
#endif
