/* Uncontended lightweight mutex fast path: the state word is the lock.
 *
 * The production code of runtime/ppu/ppu_sysprx.cpp runs here: the lines of
 * its #ifdef _WIN32 guards -- the slot table with its state word, lwm_find,
 * lwm_sem, lwm_slot, lwm_reset, the acquire and the release helper,
 * sys_lwmutex_create, sys_lwmutex_lock, sys_lwmutex_trylock,
 * sys_lwmutex_unlock and sys_lwcond_wait. tools/test_lwmutex_fast_path.py
 * writes them into LWM_EXTRACT before this file compiles. Windows compiles
 * them with clang-cl. Linux and macOS compile the same lines against
 * runtime/platform/win32_compat. The guest memory and the trace helpers are
 * stubs. WaitForSingleObject and ReleaseSemaphore are macros that count the
 * calls and then call the real functions.
 *
 * Real host threads prove the contended paths. Two scenarios need one exact
 * order of two guest threads. They run that order on one host thread: the
 * wait macro calls the production code of the second thread before the real
 * wait. Each scenario uses its own lwmutex address, so an old wake token
 * cannot reach a different scenario. No game input. No performance
 * measurement. */
#include "../../platform/win32_compat.h"   /* <windows.h> on Windows, the POSIX shims elsewhere */
#ifdef _WIN32
#include <intrin.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GUEST_SIZE 0x10000u
static uint8_t g_guest[GUEST_SIZE];

struct ppu_context { uint64_t gpr[32]; uint64_t lr; uint64_t thread_id; };

/* Guest memory: big-endian, as the vm_read32 and vm_write32 of the runtime
 * see it. One word is one access of 4 bytes, as in the runtime (a memcpy of
 * 4 bytes and a byte swap). sys_lwmutex_lock reads the owner word outside the
 * lock. Byte by byte, a reader can see the high bytes of the new owner and
 * the old low byte: that reads as the id of another guest thread. */
static uint32_t be32(uint32_t a)
{
    uint32_t v; memcpy(&v, g_guest + a, 4);
    return __builtin_bswap32(v);
}

static uint32_t vm_read32(uint32_t a) { return be32(a); }

static void vm_write32(uint32_t a, uint32_t v)
{
    v = __builtin_bswap32(v); memcpy(g_guest + a, &v, 4);
}

/* Trace helpers and profile counters of the runtime: off and zero. */
static int lwm_trace(void) { return 0; }
static int g_gcm_ref_pub_count;
static unsigned long long ppu_thread_cpu_us(unsigned) { return 0; }
static unsigned ppu_thread_prof_pc(unsigned) { return 0; }

/* Kernel calls of the production code. The two macros below route each call
 * in the extracted code through the counters to the real function. The
 * counters are per thread. t_inject runs on the calling thread before the
 * real wait: a scenario uses it to run the production code of a second
 * guest thread at that point. g_ev_parked is set when a thread of the
 * extracted code starts a real wait. */
static DWORD (WINAPI *const real_wait)(HANDLE, DWORD) = WaitForSingleObject;
static BOOL (WINAPI *const real_release)(HANDLE, LONG, LONG*) = ReleaseSemaphore;
static thread_local long t_waits, t_releases;
static thread_local DWORD t_wait_ms[8], t_wait_rc[8];
static thread_local void (*t_inject)(void);
static HANDLE g_ev_parked;

static DWORD counted_wait(HANDLE h, DWORD ms)
{
    DWORD slot = (DWORD)(t_waits & 7);
    ++t_waits;
    t_wait_ms[slot] = ms; t_wait_rc[slot] = 0xFFFFFFFFu;
    SetEvent(g_ev_parked);
    if (t_inject) { void (*inject)(void) = t_inject; t_inject = 0; inject(); }
    DWORD rc = real_wait(h, ms);
    t_wait_rc[slot] = rc;
    return rc;
}

static BOOL counted_release(HANDLE h, LONG n, LONG* prev)
{
    ++t_releases;
    return real_release(h, n, prev);
}

#define WaitForSingleObject(h, ms)  counted_wait((h), (ms))
#define ReleaseSemaphore(h, n, p)   counted_release((h), (n), (p))

/* The gate of the compare-exchange holds a locker there. When t_gate is set
 * and the call answers 2 (the waiter mark), the thread signals g_ev_at_cas
 * and waits for g_ev_go_cas. */
static HANDLE g_ev_at_cas, g_ev_go_cas;
static thread_local int t_gate;

static long gate_cas(long volatile* p, long v, long c)
{
    long old = (_InterlockedCompareExchange)(p, v, c);   /* the parentheses keep the counting macro off the real call */
    if (t_gate && old == 2) {
        SetEvent(g_ev_at_cas);
        real_wait(g_ev_go_cas, 30000);
    }
    return old;
}

/* On POSIX hosts win32_compat.h defines the name as an alias. */
#undef _InterlockedCompareExchange
#define _InterlockedCompareExchange(p, v, c)  gate_cas((p), (v), (c))

#include LWM_EXTRACT

#define CELL_OK        0
#define CELL_EBUSY     ((int)(int32_t)0x8001000Au)
#define CELL_ETIMEDOUT ((int)(int32_t)0x8001000Bu)
#define EBUSY64        0xFFFFFFFF8001000Aull
#define ETIMEDOUT64    0xFFFFFFFF8001000Bull

#define ATTR_EA   0x2000u   /* sys_lwmutex_attribute_t: +0x00 protocol */
#define LWCOND    0x2800u   /* sys_lwcond_t: +0x00 lwmutex EA (be32) */
#define THREAD_A  0x1111u
#define THREAD_B  0x2222u
#define THREAD_C  0x3333u
#define THREAD_D  0x4444u
#define THREAD_E  0x5555u
#define THREAD_M  0x6666u   /* the context of the main thread */

static int failures;
static int stuck;   /* a thread of a scenario did not end: start no more threads */

static void expect(const char* what, int ok)
{
    printf("%s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static long long now_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    /* Seconds and remainder apart, as the production lwm_now_us: on POSIX the
     * counter is in nanoseconds. */
    return (c.QuadPart / freq.QuadPart) * 1000000ll + (c.QuadPart % freq.QuadPart) * 1000000ll / freq.QuadPart;
}

static HANDLE new_event(void)
{
    HANDLE e = CreateEventW(0, FALSE, 0, 0);
    if (!e) { printf("no event\n"); exit(2); }
    return e;
}

static HANDLE new_thread(LPTHREAD_START_ROUTINE fn, void* arg)
{
    HANDLE t = CreateThread(0, 0, fn, arg, 0, 0);
    if (!t) { printf("no thread\n"); exit(2); }
    return t;
}

/* The threads of the fixture wait with a time limit. A broken wake then
 * shows as a failure and not as a hang. */
static int wait_event(HANDLE e, DWORD ms)
{
    int ok = real_wait(e, ms) == WAIT_OBJECT_0;
    if (!ok) stuck = 1;
    return ok;
}

static void end_thread(HANDLE t)
{
    if (!t) return;
    if (!stuck && real_wait(t, 20000) != WAIT_OBJECT_0) stuck = 1;
    CloseHandle(t);
}

static ppu_context make_ctx(uint32_t tid)
{
    ppu_context c;
    memset(&c, 0, sizeof c);
    c.thread_id = tid;
    return c;
}

static int create_call(ppu_context* c, uint32_t lwm)
{
    c->gpr[3] = lwm; c->gpr[4] = ATTR_EA;
    sys_lwmutex_create(c);
    return (int)(int32_t)(uint32_t)c->gpr[3];
}

static int lock_call(ppu_context* c, uint32_t lwm, uint64_t timeout_us)
{
    c->gpr[3] = lwm; c->gpr[4] = timeout_us;
    sys_lwmutex_lock(c);
    return (int)(int32_t)(uint32_t)c->gpr[3];
}

static int trylock_call(ppu_context* c, uint32_t lwm)
{
    c->gpr[3] = lwm;
    sys_lwmutex_trylock(c);
    return (int)(int32_t)(uint32_t)c->gpr[3];
}

static int unlock_call(ppu_context* c, uint32_t lwm)
{
    c->gpr[3] = lwm;
    sys_lwmutex_unlock(c);
    return (int)(int32_t)(uint32_t)c->gpr[3];
}

static uint32_t owner_of(uint32_t lwm) { return be32(lwm + LWM_OWNER); }
static uint32_t recur_of(uint32_t lwm) { return be32(lwm + LWM_RECUR); }
static long state_of(uint32_t lwm) { return lwm_find(lwm)->state; }

/* True when the wake semaphore of lwm holds a token. The probe consumes the
 * token. */
static int token(uint32_t lwm) { return real_wait(lwm_sem(lwm), 0) == WAIT_OBJECT_0; }

/* ---- one host thread, several guest contexts ---------------------------- */

static void scenario_uncontended(void)
{
    const uint32_t L = 0x3000u;
    ppu_context a = make_ctx(THREAD_A);
    int rc;
    expect("uncontended: sys_lwmutex_create answers CELL_OK and the lock is free",
           create_call(&a, L) == 0 && state_of(L) == LWM_FREE);
    expect("uncontended: the new semaphore is empty", !token(L));
    t_waits = 0; t_releases = 0;
    rc = lock_call(&a, L, 0);
    expect("uncontended: lock answers CELL_OK and stamps owner and count 1",
           rc == 0 && owner_of(L) == THREAD_A && recur_of(L) == 1 && state_of(L) == LWM_HELD);
    rc = trylock_call(&a, L);
    expect("uncontended: trylock of the holder answers CELL_OK and counts 2",
           rc == 0 && recur_of(L) == 2);
    rc = lock_call(&a, L, 0);
    expect("uncontended: recursive lock of the holder answers CELL_OK and counts 3",
           rc == 0 && recur_of(L) == 3);
    rc = unlock_call(&a, L);
    expect("uncontended: first unlock counts down to 2 and keeps the lock",
           rc == 0 && recur_of(L) == 2 && owner_of(L) == THREAD_A);
    rc = unlock_call(&a, L);
    expect("uncontended: second unlock counts down to 1 and keeps the lock",
           rc == 0 && recur_of(L) == 1 && owner_of(L) == THREAD_A);
    rc = unlock_call(&a, L);
    expect("uncontended: third unlock frees the lock",
           rc == 0 && recur_of(L) == 0 && owner_of(L) == 0 && state_of(L) == LWM_FREE);
    expect("uncontended: lock + trylock + recursive lock + two unlock + unlock make 0 kernel calls",
           t_waits == 0 && t_releases == 0);
}

static void scenario_over_unlock(void)
{
    const uint32_t L = 0x3040u;
    ppu_context a = make_ctx(THREAD_A), b = make_ctx(THREAD_B);
    int rc;
    create_call(&a, L);
    rc = unlock_call(&b, L);   /* nobody holds the lock */
    expect("unlock of a free lock: answers CELL_OK and the state word is free",
           rc == 0 && state_of(L) == LWM_FREE);
    rc = unlock_call(&b, L);   /* the semaphore has one token already: the over-release fails, harmless */
    expect("unlock of a free lock twice: answers CELL_OK and the state word is free",
           rc == 0 && state_of(L) == LWM_FREE);
    t_waits = 0;
    rc = lock_call(&a, L, 100000);
    expect("unlock of a free lock: the next lock succeeds at once with no kernel call",
           rc == 0 && t_waits == 0 && owner_of(L) == THREAD_A);
    unlock_call(&a, L);
}

static ppu_context g_owner, g_thief;
static uint32_t g_addr;   /* not g_lwm: that is the slot table of the production code */
static long g_state_at_inject;

/* The owner lets go. */
static void inject_owner_unlock(void)
{
    g_state_at_inject = state_of(g_addr);
    unlock_call(&g_owner, g_addr);
}

/* After 300 ms the owner lets go, and a third thread takes the lock before
 * the waiter runs. The token of the unlock stays in the semaphore: the wake
 * of the waiter is not a handover. */
static void inject_stale_wake(void)
{
    Sleep(300);
    unlock_call(&g_owner, g_addr);
    lock_call(&g_thief, g_addr, 0);
}

static void scenario_wake_before_wait(void)
{
    const uint32_t L = 0x3080u;
    ppu_context a = make_ctx(THREAD_A), b = make_ctx(THREAD_B), c = make_ctx(THREAD_C);
    int rc;
    create_call(&a, L);
    lock_call(&a, L, 0);
    /* Thread B marks the lock, then calls the wait macro. The macro lets the
     * owner go before the real wait: the wake comes before the waiter waits. */
    g_owner = a; g_addr = L;
    t_waits = 0; t_releases = 0; t_inject = inject_owner_unlock;
    rc = lock_call(&b, L, 2000000);
    expect("wake before wait: the waiter marked the lock before the owner let go",
           g_state_at_inject == LWM_HELD_WAITERS);
    expect("wake before wait: the waiter makes one wait, and it answers WAIT_OBJECT_0",
           t_waits == 1 && t_wait_rc[0] == WAIT_OBJECT_0);
    expect("wake before wait: the unlock of the owner posted one token", t_releases == 1);
    expect("wake before wait: the waiter holds the lock",
           rc == 0 && owner_of(L) == THREAD_B && recur_of(L) == 1 && state_of(L) == LWM_HELD_WAITERS);
    expect("wake before wait: another thread cannot take it (CELL_EBUSY)",
           trylock_call(&c, L) == CELL_EBUSY);
    expect("wake before wait: the waiter unlocks, and the next lock succeeds at once",
           unlock_call(&b, L) == 0 && (t_waits = 0, lock_call(&c, L, 100000) == 0) && t_waits == 0);
    unlock_call(&c, L);
}

static void scenario_stale_token(void)
{
    const uint32_t L = 0x30C0u;
    ppu_context a = make_ctx(THREAD_A), b = make_ctx(THREAD_B), c = make_ctx(THREAD_C), d = make_ctx(THREAD_D);
    int rc;
    create_call(&a, L);
    lock_call(&a, L, 0);
    rc = lock_call(&b, L, 1000);   /* a waiter that gives up leaves the waiter mark */
    expect("stale token: a lock with a 1 ms timeout on a held lock answers CELL_ETIMEDOUT",
           rc == CELL_ETIMEDOUT);
    expect("stale token: the waiter mark stays after the timeout", state_of(L) == LWM_HELD_WAITERS);
    unlock_call(&a, L);            /* the unlock posts one token; no waiter uses it */
    t_waits = 0;
    rc = lock_call(&c, L, 0);
    expect("stale token: the next locker takes the lock with one compare-exchange",
           rc == 0 && t_waits == 0);
    t_waits = 0;
    rc = lock_call(&d, L, 200000);
    expect("stale token: the next waiter wakes at once on the old token, then waits 200 ms more",
           t_waits == 2 && t_wait_rc[0] == WAIT_OBJECT_0 && t_wait_rc[1] == WAIT_TIMEOUT &&
           t_wait_ms[0] <= 200 && t_wait_ms[1] <= 200);
    expect("stale token: a wake that is not a handover does not give the lock: CELL_ETIMEDOUT",
           rc == CELL_ETIMEDOUT && d.gpr[3] == ETIMEDOUT64);
    expect("stale token: the holder does not change", owner_of(L) == THREAD_C && recur_of(L) == 1);
    unlock_call(&c, L);
}

static void scenario_deadline(void)
{
    const uint32_t L = 0x3100u;
    ppu_context a = make_ctx(THREAD_A), d = make_ctx(THREAD_D);
    long long t0, us;
    int rc;
    create_call(&a, L);
    lock_call(&a, L, 0);
    g_owner = a; g_thief = make_ctx(THREAD_E); g_addr = L;
    t_waits = 0; t_inject = inject_stale_wake;
    t0 = now_us();
    rc = lock_call(&d, L, 400000);
    us = now_us() - t0;
    expect("deadline: the waiter wakes once on a token that is not a handover, then waits again",
           t_waits == 2 && t_wait_rc[0] == WAIT_OBJECT_0 && t_wait_rc[1] == WAIT_TIMEOUT);
    expect("deadline: a wake that is not a handover does not restart the guest timeout (400 ms, less than 600 ms)",
           us >= 400000 && us < 600000);
    expect("deadline: the waiter answers CELL_ETIMEDOUT and does not acquire",
           rc == CELL_ETIMEDOUT && owner_of(L) == THREAD_E);
    unlock_call(&g_thief, L);
}

static void scenario_recreate(void)
{
    const uint32_t L = 0x3140u, P = 0x3180u;
    ppu_context a = make_ctx(THREAD_A), b = make_ctx(THREAD_B);
    int rc;
    /* The holder exited while it held the lock. */
    create_call(&a, L);
    lock_call(&a, L, 0);
    expect("recreate: the lock is held before the recreate", state_of(L) == LWM_HELD);
    rc = create_call(&a, L);
    expect("recreate: sys_lwmutex_create answers CELL_OK and the state word is free",
           rc == 0 && state_of(L) == LWM_FREE);
    t_waits = 0;
    rc = lock_call(&b, L, 100000);
    expect("recreate after a holder that did not unlock: a new lock succeeds at once",
           rc == 0 && t_waits == 0);
    unlock_call(&b, L);

    /* A waiter timed out and the holder unlocked: the waiter mark makes the
     * unlock post a token that nobody uses. Address P proves the token. */
    create_call(&a, P);
    lock_call(&a, P, 0);
    lock_call(&b, P, 1000);
    unlock_call(&a, P);
    expect("recreate: the sequence on the probe address leaves one token in the semaphore",
           state_of(P) == LWM_FREE && token(P));
    create_call(&a, L);
    lock_call(&a, L, 0);
    rc = lock_call(&b, L, 1000);
    expect("recreate: the waiter on the reused address answers CELL_ETIMEDOUT", rc == CELL_ETIMEDOUT);
    unlock_call(&a, L);
    rc = create_call(&a, L);      /* recreate at the reused address */
    expect("recreate: sys_lwmutex_create answers CELL_OK and the state word is free",
           rc == 0 && state_of(L) == LWM_FREE);
    expect("recreate: the semaphore count is 0", !token(L));
    t_waits = 0;
    rc = lock_call(&b, L, 100000);
    expect("recreate at a reused address: a new lock succeeds at once",
           rc == 0 && t_waits == 0 && owner_of(L) == THREAD_B);
    unlock_call(&b, L);
}

/* ---- real host threads --------------------------------------------------- */

/* A real host thread that holds the lock. It unlocks when go is set, or it
 * never unlocks when unlock_at_end is 0. */
struct holder { ppu_context ctx; uint32_t lwm; int rc; int unlock_at_end; HANDLE locked, go; };

static DWORD WINAPI holder_thread(void* arg)
{
    struct holder* h = (struct holder*)arg;
    h->rc = lock_call(&h->ctx, h->lwm, 3000000);
    SetEvent(h->locked);
    if (real_wait(h->go, 30000) == WAIT_OBJECT_0 && h->unlock_at_end) unlock_call(&h->ctx, h->lwm);
    return 0;
}

static void holder_init(struct holder* h, uint32_t lwm, int unlock_at_end)
{
    memset(h, 0, sizeof *h);
    h->ctx = make_ctx(THREAD_A); h->lwm = lwm; h->unlock_at_end = unlock_at_end;
    h->locked = new_event(); h->go = new_event();
}

/* One real host thread with one guest context. It runs its function when go
 * is set. */
struct guest {
    ppu_context ctx; uint32_t lwm;
    int rc; uint64_t r3; long long us;             /* result of the first call, and its time */
    uint32_t owner, recur; long state;             /* guest fields and state word after it */
    long waits, releases; DWORD wait_ms, wait_rc;  /* kernel calls of that call */
    DWORD (*run)(struct guest* g);
    HANDLE go, done, go2, done2;
};

static DWORD WINAPI guest_thread(void* arg)
{
    struct guest* g = (struct guest*)arg;
    if (real_wait(g->go, 30000) != WAIT_OBJECT_0) return 1;
    return g->run(g);
}

static void guest_record(struct guest* g)
{
    g->r3 = g->ctx.gpr[3]; g->owner = owner_of(g->lwm); g->recur = recur_of(g->lwm); g->state = state_of(g->lwm);
    g->waits = t_waits; g->releases = t_releases; g->wait_ms = t_wait_ms[0]; g->wait_rc = t_wait_rc[0];
}

static void guest_init(struct guest* g, uint32_t tid, uint32_t lwm, DWORD (*run)(struct guest* g))
{
    memset(g, 0, sizeof *g);
    g->ctx = make_ctx(tid); g->lwm = lwm; g->run = run;
    g->go = new_event(); g->done = new_event(); g->go2 = new_event(); g->done2 = new_event();
}

static DWORD run_trylock(struct guest* g)
{
    g->rc = trylock_call(&g->ctx, g->lwm);
    guest_record(g);
    SetEvent(g->done);
    return 0;
}

/* The lock with the guest timeout of 20000 us. */
static DWORD run_timed_lock(struct guest* g)
{
    long long t0 = now_us();
    g->rc = lock_call(&g->ctx, g->lwm, 20000);
    g->us = now_us() - t0;
    guest_record(g);
    SetEvent(g->done);
    return 0;
}

/* The unlock from a thread that is not the holder. */
static DWORD run_unlock(struct guest* g)
{
    g->rc = unlock_call(&g->ctx, g->lwm);
    guest_record(g);
    SetEvent(g->done);
    return 0;
}

/* A lock that must wait. When go2 is set, the thread unlocks. */
static DWORD run_waiter(struct guest* g)
{
    g->rc = lock_call(&g->ctx, g->lwm, 3000000);
    guest_record(g);
    SetEvent(g->done);
    if (real_wait(g->go2, 30000) != WAIT_OBJECT_0) return 1;
    unlock_call(&g->ctx, g->lwm);
    SetEvent(g->done2);
    return 0;
}

static void scenario_trylock_held(void)
{
    const uint32_t L = 0x3200u;
    ppu_context m = make_ctx(THREAD_M);
    struct holder h; struct guest b;
    create_call(&m, L);
    holder_init(&h, L, 1); guest_init(&b, THREAD_B, L, run_trylock);
    HANDLE th = new_thread(holder_thread, &h), tg = new_thread(guest_thread, &b);
    if (wait_event(h.locked, 5000) && h.rc == 0 && SetEvent(b.go) && wait_event(b.done, 5000)) {
        expect("trylock on a lock that another thread holds: CELL_EBUSY (0x8001000A)", b.rc == CELL_EBUSY);
        expect("trylock on a held lock: the result is the sign-extended 64-bit code", b.r3 == EBUSY64);
        expect("trylock on a held lock: owner and count do not change", b.owner == THREAD_A && b.recur == 1);
        expect("trylock on a held lock: the call makes no kernel call", b.waits == 0 && b.releases == 0);
    } else expect("trylock on a held lock: the two threads ran", 0);
    SetEvent(h.go);
    end_thread(tg); end_thread(th);
    expect("trylock on a held lock: the lock is free after the unlock of the holder", state_of(L) == LWM_FREE);
}

static void scenario_timeout(void)
{
    const uint32_t L = 0x3240u;
    ppu_context m = make_ctx(THREAD_M), c = make_ctx(THREAD_C);
    struct holder h; struct guest b;
    create_call(&m, L);
    holder_init(&h, L, 1); guest_init(&b, THREAD_B, L, run_timed_lock);
    HANDLE th = new_thread(holder_thread, &h), tg = new_thread(guest_thread, &b);
    if (wait_event(h.locked, 5000) && h.rc == 0 && SetEvent(b.go) && wait_event(b.done, 5000)) {
        expect("lock with timeout 20000 us on a held lock: CELL_ETIMEDOUT (0x8001000B)", b.rc == CELL_ETIMEDOUT);
        expect("timeout lock: the result is the sign-extended 64-bit code", b.r3 == ETIMEDOUT64);
        expect("timeout lock: the call lasts at least 15 ms", b.us >= 15000);
        expect("timeout lock: the call makes one wait, and it asks for at most 20 ms", b.waits == 1 && b.wait_ms <= 20);
        expect("timeout lock: the caller does not acquire: owner and count do not change",
               b.owner == THREAD_A && b.recur == 1);
    } else expect("timeout lock: the two threads ran", 0);
    SetEvent(h.go);
    end_thread(tg); end_thread(th);
    t_waits = 0;
    expect("timeout lock: the lock is free for the next locker",
           lock_call(&c, L, 100000) == 0 && t_waits == 0);
    unlock_call(&c, L);
}

static void scenario_unlock_other_thread(void)
{
    const uint32_t L = 0x3280u;
    ppu_context m = make_ctx(THREAD_M), c = make_ctx(THREAD_C);
    struct holder h; struct guest b;
    create_call(&m, L);
    holder_init(&h, L, 0); guest_init(&b, THREAD_B, L, run_unlock);
    HANDLE th = new_thread(holder_thread, &h), tg = new_thread(guest_thread, &b);
    if (wait_event(h.locked, 5000) && h.rc == 0 && SetEvent(b.go) && wait_event(b.done, 5000)) {
        expect("unlock from a thread that is not the holder: CELL_OK", b.rc == 0);
        expect("unlock from another thread: owner and count are 0", b.owner == 0 && b.recur == 0);
        expect("unlock from another thread: the state word is free", b.state == LWM_FREE);
        expect("unlock from another thread: no locker waits, so the call makes no kernel call",
               b.waits == 0 && b.releases == 0);
    } else expect("unlock from another thread: the two threads ran", 0);
    t_waits = 0;
    expect("unlock from another thread: the next locker takes the lock at once",
           lock_call(&c, L, 100000) == 0 && t_waits == 0);
    unlock_call(&c, L);
    SetEvent(h.go);
    end_thread(tg); end_thread(th);
}

static void scenario_waiter_holds(void)
{
    const uint32_t L = 0x32C0u;
    ppu_context m = make_ctx(THREAD_M), c = make_ctx(THREAD_C);
    struct holder h; struct guest w, b, e;
    HANDLE tw = 0, tb = 0, te = 0, th;
    create_call(&m, L);
    holder_init(&h, L, 0);
    guest_init(&w, THREAD_D, L, run_waiter);
    guest_init(&b, THREAD_B, L, run_unlock);
    guest_init(&e, THREAD_E, L, run_trylock);
    th = new_thread(holder_thread, &h);
    if (wait_event(h.locked, 5000) && h.rc == 0) {
        ResetEvent(g_ev_parked);
        SetEvent(w.go);
        tw = new_thread(guest_thread, &w);
        /* The waiter is inside its real wait now, or starts it now. */
        if (wait_event(g_ev_parked, 5000)) {
            tb = new_thread(guest_thread, &b);
            SetEvent(b.go);
            wait_event(b.done, 5000);
            if (wait_event(w.done, 5000)) {
                expect("unlock from a thread that is not the holder: the parked waiter gets the lock",
                       w.rc == 0 && w.owner == THREAD_D && w.recur == 1);
                expect("a waiter that is woken holds the lock: it made one wait, and it answered WAIT_OBJECT_0",
                       w.waits == 1 && w.wait_rc == WAIT_OBJECT_0);
                te = new_thread(guest_thread, &e);
                SetEvent(e.go);
                if (wait_event(e.done, 5000))
                    expect("a waiter that is woken holds the lock: another thread cannot take it (CELL_EBUSY)",
                           e.rc == CELL_EBUSY && e.owner == THREAD_D);
                SetEvent(w.go2);
                wait_event(w.done2, 5000);
                t_waits = 0;
                expect("a waiter that is woken holds the lock: the lock is free after the unlock of the waiter",
                       lock_call(&c, L, 100000) == 0 && t_waits == 0);
                unlock_call(&c, L);
            }
        }
    } else expect("waiter holds: the holder thread ran", 0);
    SetEvent(h.go);
    end_thread(te); end_thread(tb); end_thread(tw); end_thread(th);
}

/* A locker is parked on the address when the guest recreates the lwmutex
 * (the holder exited while it held the lock). The recreate wakes the locker:
 * it sees the free state word and holds the new lock. */
static void scenario_recreate_wakes(void)
{
    const uint32_t L = 0x3300u;
    ppu_context m = make_ctx(THREAD_M);
    struct holder h; struct guest w, e;
    HANDLE tw = 0, te = 0, th;
    long parked;
    create_call(&m, L);
    holder_init(&h, L, 0);
    guest_init(&w, THREAD_D, L, run_waiter);
    guest_init(&e, THREAD_E, L, run_trylock);
    th = new_thread(holder_thread, &h);
    if (wait_event(h.locked, 5000) && h.rc == 0) {
        ResetEvent(g_ev_parked);
        SetEvent(w.go);
        tw = new_thread(guest_thread, &w);
        if (wait_event(g_ev_parked, 5000)) {
            parked = lwm_find(L)->parked;   /* the locker counted itself before its wait */
            expect("recreate with a parked locker: the locker is parked when the recreate comes", parked == 1);
            /* The holder did not unlock: the guest recreates the lwmutex. */
            expect("recreate with a parked locker: sys_lwmutex_create answers CELL_OK", create_call(&m, L) == 0);
            if (wait_event(w.done, 5000)) {
                expect("recreate with a parked locker: the parked locker wakes and holds the new lock",
                       w.rc == 0 && w.owner == THREAD_D && w.recur == 1 && w.state != LWM_FREE);
                expect("recreate with a parked locker: the locker made one wait, and it answered WAIT_OBJECT_0",
                       w.waits == 1 && w.wait_rc == WAIT_OBJECT_0);
                expect("recreate with a parked locker: the semaphore count is 0 after the wake", !token(L));
                te = new_thread(guest_thread, &e);
                SetEvent(e.go);
                if (wait_event(e.done, 5000))
                    expect("recreate with a parked locker: another thread cannot take the lock (CELL_EBUSY)",
                           e.rc == CELL_EBUSY && e.owner == THREAD_D);
                SetEvent(w.go2);
                wait_event(w.done2, 5000);
                expect("recreate with a parked locker: the lock is free after the unlock of that thread",
                       state_of(L) == LWM_FREE);
            }
        }
    } else expect("recreate with a parked locker: the holder thread ran", 0);
    SetEvent(h.go);
    end_thread(te); end_thread(tw); end_thread(th);
}

/* A locker sees the waiter mark (2) at its compare-exchange, then loses the
 * processor (the gate). In that time the owner lets go: store 0 and one
 * token. Then the guest recreates the lwmutex, and the recreate drains that
 * token. No locker is counted at that point, so the recreate posts no
 * token. The locker must still get the lock: after its count it exchanges,
 * and the exchange hands back the free state. A locker that trusts the
 * waiter mark of its compare-exchange waits here forever. */
static DWORD run_lock_gated(struct guest* g)
{
    t_gate = 1;
    g->rc = lock_call(&g->ctx, g->lwm, 0);   /* timeout 0: no limit */
    t_gate = 0;
    guest_record(g);
    SetEvent(g->done);
    if (real_wait(g->go2, 30000) != WAIT_OBJECT_0) return 1;
    unlock_call(&g->ctx, g->lwm);
    SetEvent(g->done2);
    return 0;
}

static void scenario_pause_before_count(void)
{
    const uint32_t L = 0x3340u;
    ppu_context m = make_ctx(THREAD_M);
    struct holder h; struct guest x, g;
    HANDLE tx = 0, tg = 0, th;
    create_call(&m, L);
    holder_init(&h, L, 1);
    guest_init(&x, THREAD_D, L, run_waiter);
    guest_init(&g, THREAD_E, L, run_lock_gated);
    ResetEvent(g_ev_at_cas); ResetEvent(g_ev_go_cas);
    th = new_thread(holder_thread, &h);
    if (wait_event(h.locked, 5000) && h.rc == 0) {
        ResetEvent(g_ev_parked);
        SetEvent(x.go);
        tx = new_thread(guest_thread, &x);
        if (wait_event(g_ev_parked, 5000)) {
            SetEvent(h.go);                       /* the owner lets go: one token */
            end_thread(th); th = 0;
            if (wait_event(x.done, 5000)) {
                expect("pause before the count: the first waiter holds the lock through its exchange",
                       x.rc == 0 && x.owner == THREAD_D && x.state == LWM_HELD_WAITERS && !token(L));
                tg = new_thread(guest_thread, &g);
                SetEvent(g.go);
                if (wait_event(g_ev_at_cas, 5000)) {
                    expect("pause before the count: the second locker saw the waiter mark and is not counted",
                           state_of(L) == LWM_HELD_WAITERS && lwm_find(L)->parked == 0);
                    SetEvent(x.go2);              /* the owner lets go: store 0, one token */
                    wait_event(x.done2, 5000);
                    end_thread(tx); tx = 0;
                    expect("pause before the count: the owner let go, the state is free", state_of(L) == LWM_FREE);
                    expect("pause before the count: the guest recreates the lwmutex (CELL_OK)",
                           create_call(&m, L) == 0);
                    expect("pause before the count: the recreate drained the token and posts no token", !token(L));
                    SetEvent(g_ev_go_cas);
                    if (wait_event(g.done, 5000)) {
                        expect("pause before the count: the locker holds the lock after the recreate",
                               g.rc == 0 && g.owner == THREAD_E && g.recur == 1 && g.state != LWM_FREE);
                        expect("pause before the count: the locker makes no wait and no release",
                               g.waits == 0 && g.releases == 0);
                        SetEvent(g.go2);
                        wait_event(g.done2, 5000);
                        expect("pause before the count: the lock is free after the unlock", state_of(L) == LWM_FREE);
                    } else expect("pause before the count: the locker holds the lock after the recreate", 0);
                }
            }
        }
    } else expect("pause before the count: the holder thread ran", 0);
    SetEvent(h.go);
    end_thread(tg); end_thread(tx); end_thread(th);
}

/* sys_lwcond_wait: thread B calls it on a lock that B holds. Thread A takes
 * the lock in the sleep window of the call and lets it go. B holds the lock
 * again when the call returns. A sequence count gives the order of the two
 * threads. When A comes too late (B got the lock again first), the scenario
 * starts a new attempt. */
struct cond_waiter {
    ppu_context ctx; uint32_t lwm; int rc_lock;
    uint32_t owner, recur; long state;
    volatile LONG seq_enter, seq_leave, finish;
    HANDLE locked, returned, next, a_done;
};

struct cond_taker {
    ppu_context ctx; uint32_t lwm; int rc_lock, rc_unlock;
    volatile LONG seq_acq, seq_rel, finish;
    HANDLE go, stop, done;
};

static volatile LONG g_seq;

static DWORD WINAPI cond_waiter_thread(void* arg)
{
    struct cond_waiter* b = (struct cond_waiter*)arg;
    for (;;) {
        b->rc_lock = lock_call(&b->ctx, b->lwm, 3000000);
        b->ctx.gpr[3] = LWCOND; b->ctx.gpr[4] = 0;   /* the arguments of the condition call stay */
        InterlockedExchange(&b->seq_enter, InterlockedIncrement(&g_seq));
        SetEvent(b->locked);                          /* thread A may start */
        sys_lwcond_wait(&b->ctx);
        b->owner = owner_of(b->lwm); b->recur = recur_of(b->lwm); b->state = state_of(b->lwm);
        InterlockedExchange(&b->seq_leave, InterlockedIncrement(&g_seq));
        SetEvent(b->returned);
        if (real_wait(b->next, 30000) != WAIT_OBJECT_0) return 1;
        if (b->finish) { unlock_call(&b->ctx, b->lwm); return 0; }
        /* A came too late: B holds the lock again. Let A end its call, then
         * start a new attempt. */
        unlock_call(&b->ctx, b->lwm);
        real_wait(b->a_done, 30000);
    }
}

static DWORD WINAPI cond_taker_thread(void* arg)
{
    struct cond_taker* a = (struct cond_taker*)arg;
    HANDLE wait_for[2];
    for (;;) {
        wait_for[0] = a->go; wait_for[1] = a->stop;
        if (WaitForMultipleObjects(2, wait_for, FALSE, 30000) != WAIT_OBJECT_0) return 0;
        a->rc_lock = lock_call(&a->ctx, a->lwm, 0);   /* no limit: B lets the lock go inside the call */
        InterlockedExchange(&a->seq_acq, InterlockedIncrement(&g_seq));
        a->rc_unlock = unlock_call(&a->ctx, a->lwm);
        InterlockedExchange(&a->seq_rel, InterlockedIncrement(&g_seq));
        SetEvent(a->done);
        if (a->finish) return 0;
    }
}

static void scenario_lwcond_wait(void)
{
    const uint32_t L = 0x3400u;
    ppu_context m = make_ctx(THREAD_M), c = make_ctx(THREAD_C);
    struct cond_waiter b; struct cond_taker a;
    int attempt, ok = 0;
    create_call(&m, L);
    vm_write32(LWCOND, L);   /* sys_lwcond_t: +0x00 is the lwmutex EA */
    memset(&b, 0, sizeof b); memset(&a, 0, sizeof a);
    b.ctx = make_ctx(THREAD_B); b.lwm = L;
    a.ctx = make_ctx(THREAD_A); a.lwm = L;
    b.locked = new_event(); b.returned = new_event(); b.next = new_event(); b.a_done = new_event();
    a.go = b.locked; a.stop = new_event(); a.done = new_event();
    HANDLE tb = new_thread(cond_waiter_thread, &b), ta = new_thread(cond_taker_thread, &a);
    for (attempt = 0; attempt < 100 && !ok && !stuck; attempt++) {
        if (!wait_event(b.returned, 8000)) break;
        ok = b.seq_enter < a.seq_acq && a.seq_acq < b.seq_leave;
        if (!ok) SetEvent(b.next);   /* A came too late: start a new attempt */
    }
    expect("lwcond wait: thread A took the lock in the sleep window of thread B", ok);
    if (ok && wait_event(a.done, 5000)) {
        expect("lwcond wait: the lock and the unlock of thread A answer CELL_OK",
               a.rc_lock == 0 && a.rc_unlock == 0);
        expect("lwcond wait: thread B holds the lock again when the call returns",
               b.rc_lock == 0 && b.owner == THREAD_B && b.recur == 1 && b.state != LWM_FREE);
        expect("lwcond wait: another thread cannot take the lock from thread B",
               trylock_call(&c, L) == CELL_EBUSY);
    }
    b.finish = 1; SetEvent(b.next);
    a.finish = 1; SetEvent(a.stop);
    end_thread(ta); end_thread(tb);
}

/* Eight threads increment one counter 20000 times each under the lock. The
 * increment is a plain read-modify-write: only the lock keeps it exact. */
#define HAMMER_THREADS 8
#define HAMMER_CYCLES 20000
static volatile long g_counter;

struct hammer { ppu_context ctx; uint32_t lwm; int failed; int rc; };

static DWORD WINAPI hammer_thread(void* arg)
{
    struct hammer* h = (struct hammer*)arg;
    int i;
    for (i = 0; i < HAMMER_CYCLES; i++) {
        h->rc = lock_call(&h->ctx, h->lwm, 5000000);
        if (h->rc != 0) { h->failed = 1; break; }
        g_counter = g_counter + 1;
        if (unlock_call(&h->ctx, h->lwm) != 0) { h->failed = 2; break; }
    }
    return 0;
}

static void scenario_hammer(void)
{
    const uint32_t L = 0x3800u;
    ppu_context m = make_ctx(THREAD_M);
    struct hammer h[HAMMER_THREADS];
    HANDLE t[HAMMER_THREADS];
    int i, failed = 0;
    create_call(&m, L);
    g_counter = 0;
    for (i = 0; i < HAMMER_THREADS; i++) {
        memset(&h[i], 0, sizeof h[i]);
        h[i].ctx = make_ctx(0x4000u + (uint32_t)i); h[i].lwm = L;
        t[i] = new_thread(hammer_thread, &h[i]);
    }
    for (i = 0; i < HAMMER_THREADS; i++) end_thread(t[i]);
    for (i = 0; i < HAMMER_THREADS; i++) failed += h[i].failed != 0;
    expect("eight threads with 20000 lock and unlock cycles: no lock or unlock call fails", failed == 0);
    expect("eight threads with 20000 lock and unlock cycles: the shared counter is exact",
           g_counter == (long)HAMMER_THREADS * HAMMER_CYCLES);
    expect("eight threads with 20000 lock and unlock cycles: the lock is free", state_of(L) == LWM_FREE);
}

int main(void)
{
    memset(g_guest, 0, sizeof g_guest);
    g_ev_parked = new_event();
    g_ev_at_cas = new_event(); g_ev_go_cas = new_event();
    scenario_uncontended();
    scenario_over_unlock();
    scenario_wake_before_wait();
    scenario_stale_token();
    scenario_deadline();
    scenario_recreate();
    if (!stuck) scenario_trylock_held();
    if (!stuck) scenario_timeout();
    if (!stuck) scenario_unlock_other_thread();
    if (!stuck) scenario_waiter_holds();
    if (!stuck) scenario_recreate_wakes();
    if (!stuck) scenario_pause_before_count();
    if (!stuck) scenario_lwcond_wait();
    if (!stuck) scenario_hammer();
    if (stuck) printf("FAIL: a thread did not end\n");
    else if (failures) printf("FAIL %d\n", failures);
    else printf("PASS\n");
    return failures || stuck ? 1 : 0;
}
