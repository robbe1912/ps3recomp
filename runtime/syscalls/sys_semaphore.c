/*
 * ps3recomp - Semaphore syscalls (implementation)
 */

#include "sys_semaphore.h"
#include "ppu_wait_profile.h"
#include "../ps3_log.h"
#include "../spu/spu_context.h"   /* spu_lane_trace: the [WAIT] line */
#include "sys_timer.h"   /* lv2_usec_deadline: sub-ms timed waits */
#include "sys_ppu_thread.h"   /* PPU_THREAD_MAX: the rows of the wait trace */
#include "../memory/vm.h"
#include <string.h>
#include <stdlib.h>      /* getenv (else the pointer return is truncated to int) */
/* RD_PROBE_THREADSTATES: blocked-on tagging (sys_ppu_thread.c) */
extern void ppu_thread_wait_begin(ppu_context* ctx, const char* kind, uint64_t a, uint64_t b);
extern void ppu_thread_wait_end(ppu_context* ctx);
/* sys_ppu_thread.c: the guest thread name of a slot (SEMAPHORE_WAIT_TRACE) */
extern int ppu_prof_snapshot(int idx, unsigned* tid, unsigned* cia, const char** name);

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_semaphore_info g_sys_semaphores[SYS_SEMAPHORE_MAX];

#ifdef _WIN32
static CRITICAL_SECTION s_sem_table_lock;
static int              s_sem_table_lock_init = 0;
#else
static pthread_mutex_t  s_sem_table_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static void sem_table_lock(void)
{
#ifdef _WIN32
    if (!s_sem_table_lock_init) {
        InitializeCriticalSection(&s_sem_table_lock);
        s_sem_table_lock_init = 1;
    }
    EnterCriticalSection(&s_sem_table_lock);
#else
    pthread_mutex_lock(&s_sem_table_lock);
#endif
}

static void sem_table_unlock(void)
{
#ifdef _WIN32
    LeaveCriticalSection(&s_sem_table_lock);
#else
    pthread_mutex_unlock(&s_sem_table_lock);
#endif
}

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

static uint32_t read_be32(uint32_t addr)
{
    uint32_t v; uint32_t* p = (uint32_t*)vm_to_host(addr);
    v = *p;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    v = ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) |
        ((v <<  8) & 0xFF0000) | ((v << 24) & 0xFF000000u);
#endif
    return v;
}

/* ---------------------------------------------------------------------------
 * lbp_hang_census (diagnostic; called from the hang watchdog)
 *
 * Reads the LBP resource-manager's three work-queue depths straight out of
 * guest memory and cross-references each queue's semaphore runtime value. The
 * manager pointer lives at guest [TOC(0x93BCC0)-25864] = 0x009357B8; each queue
 * struct has +0=base, +4=count, +8=capacity, +0x30=sem_id, +0x34=done flag.
 *
 * Reading:  count>0 with sem.value==0  => item enqueued but no post reached the
 *           consumer (lost wakeup / producer bug), OR the consumer left (done!=0)
 *           without draining. count>0 with sem.value>0 => a post is pending and
 *           unconsumed (the consumer has exited). all counts 0 => queues drained,
 *           the stall is in completion signalling, not the pump.
 * -----------------------------------------------------------------------*/
void lbp_hang_census(void)
{
    uint32_t mgr = read_be32(0x009357B8);
    fprintf(stderr, "\n[HANGCENSUS] resource-manager mgr=0x%08X\n", mgr);
    const uint32_t qoff[3] = { 0x3C, 0x40, 0x44 };
    int poke = getenv("POKESEM") ? 1 : 0;
    for (int i = 0; i < 3; i++) {
        uint32_t q    = read_be32(mgr + qoff[i]);
        uint32_t base = read_be32(q + 0x00);
        uint32_t cnt  = read_be32(q + 0x04);
        uint32_t cap  = read_be32(q + 0x08);
        uint32_t sem  = read_be32(q + 0x30);
        /* the guest done flag is the BYTE at address q+0x34 = big-endian high byte */
        uint32_t done = (read_be32(q + 0x34) >> 24) & 0xFF;
        fprintf(stderr, "[HANGCENSUS] q[%d]@mgr+0x%02X ptr=0x%08X count=%u cap=%u sem=%u done=%u base=0x%08X\n",
                i, qoff[i], q, cnt, cap, sem, done, base);
        fprintf(stderr, "[HANGCENSUS]   raw:");
        for (uint32_t o = 0; o <= 0x34; o += 4) fprintf(stderr, " +%02X=%08X", o, read_be32(q + o));
        fprintf(stderr, "\n");
        if (sem >= 1 && sem <= SYS_SEMAPHORE_MAX) {
            sys_semaphore_info* qs = &g_sys_semaphores[sem - 1];
            fprintf(stderr, "[HANGCENSUS]   sem=%u runtime: active=%d value=%d max=%d\n",
                    sem, qs->active, qs->value, qs->max_value);
#ifdef _WIN32
            /* POKESEM experiment: if the guest queue holds more items than the
             * semaphore has been posted for, the wakeup was lost -- post the
             * deficit and see whether the consumer drains it and the load proceeds. */
            if (poke && qs->active && (int)cnt > qs->value) {
                int deficit = (int)cnt - qs->value;
                EnterCriticalSection(&qs->value_lock);
                qs->value += deficit;
                LeaveCriticalSection(&qs->value_lock);
                ReleaseSemaphore(qs->sem_handle, deficit, NULL);
                fprintf(stderr, "[HANGCENSUS]   *** POKED sem=%u by %d (count=%u > value) ***\n",
                        sem, deficit, cnt);
            }
#endif
        }
    }
#ifdef _WIN32
    /* POKE7=<id>: one-shot force-post of an arbitrary semaphore, to test whether a
     * starved gate (e.g. the completion sem tid0 polls) is merely a lost wakeup --
     * if the load then proceeds, the state was ready and only the signal was lost. */
    { const char* pk = getenv("POKE7");
      if (pk && *pk) {
        static int done_pk = 0;
        if (!done_pk) { done_pk = 1;
          int id = atoi(pk);
          if (id >= 1 && id <= SYS_SEMAPHORE_MAX && g_sys_semaphores[id-1].active) {
            sys_semaphore_info* ps = &g_sys_semaphores[id-1];
            EnterCriticalSection(&ps->value_lock); ps->value += 1; LeaveCriticalSection(&ps->value_lock);
            ReleaseSemaphore(ps->sem_handle, 1, NULL);
            fprintf(stderr, "[HANGCENSUS] *** FORCE-POSTED sem=%d by 1 (POKE7 test) ***\n", id);
          }
        }
      }
    }
#endif
    fflush(stderr);
}

/* ---------------------------------------------------------------------------
 * lbp_unstick_once (diagnostic; called on a timer when UNSTICK is set)
 *
 * Tests the lost-wakeup hypothesis: the loader is a producer/consumer pipeline
 * whose "an item is ready / work is done" nudge posts are intermittently lost
 * (the hang is nondeterministic). Each tick:
 *   - for each of the 3 resource-manager queues, if the guest item count exceeds
 *     the semaphore value, post the deficit (a lost enqueue-post) so the consumer
 *     drains it and advances the resource one load-step;
 *   - nudge the top-level completion sem (id 7) so tid0 re-checks its predicate.
 * If the title then reaches the loading screen, the deadlock IS lost wakeups and
 * the real fix is to make the guest producer/consumer handshake race-free.
 * -----------------------------------------------------------------------*/
void lbp_unstick_once(void)
{
#ifdef _WIN32
    uint32_t mgr = read_be32(0x009357B8);
    if (!mgr) return;
    const uint32_t qoff[3] = { 0x3C, 0x40, 0x44 };
    for (int i = 0; i < 3; i++) {
        uint32_t q   = read_be32(mgr + qoff[i]);
        uint32_t cnt = read_be32(q + 0x04);
        uint32_t sem = read_be32(q + 0x30);
        if (sem >= 1 && sem <= SYS_SEMAPHORE_MAX && g_sys_semaphores[sem-1].active) {
            sys_semaphore_info* ps = &g_sys_semaphores[sem-1];
            if ((int)cnt > ps->value) {
                int d = (int)cnt - ps->value;
                EnterCriticalSection(&ps->value_lock); ps->value += d; LeaveCriticalSection(&ps->value_lock);
                ReleaseSemaphore(ps->sem_handle, d, NULL);
            }
        }
    }
    /* nudge the completion sem (id 7) so tid0 re-evaluates the load predicate */
    if (g_sys_semaphores[7-1].active) {
        sys_semaphore_info* ps = &g_sys_semaphores[7-1];
        if (ps->value < 2) {
            EnterCriticalSection(&ps->value_lock); ps->value += 1; LeaveCriticalSection(&ps->value_lock);
            ReleaseSemaphore(ps->sem_handle, 1, NULL);
        }
    }
#endif
}

/* ---------------------------------------------------------------------------
 * sys_semaphore_create
 *
 * r3 = pointer to receive semaphore ID (u32*)
 * r4 = pointer to attribute struct
 * r5 = initial value
 * r6 = max value
 * -----------------------------------------------------------------------*/
/* Diagnostic for an operation on a semaphore id that was never created. The id
 * itself says nothing; what matters is where the guest READ it from, so dump the
 * caller and every register that looks like a guest pointer. Deduped by (id, lr)
 * because such a caller is invariably spinning. */
static void sem_report_bad_id(ppu_context* ctx, uint32_t sem_id, const char* op)
{
    static int on = -1;
    if (on < 0) on = getenv("SEM_BADID") ? 1 : 0;
    if (!on) return;
    static uint64_t seen[32]; static int nseen = 0;
    uint64_t key = ((uint64_t)sem_id << 32) | (uint32_t)ctx->lr;
    for (int i = 0; i < nseen; i++) if (seen[i] == key) return;
    if (nseen < 32) seen[nseen++] = key;
    fprintf(stderr, "[sem-badid] %s id=%u lr=0x%08X tid=%u regs:", op, sem_id,
            (uint32_t)ctx->lr, (unsigned)ctx->thread_id);
    for (int r = 3; r < 32; r++) {
        uint32_t v = (uint32_t)ctx->gpr[r];
        if (v >= 0x10000 && v < 0x20000000u) fprintf(stderr, " r%d=0x%08X", r, v);
    }
    fprintf(stderr, "%c", 10);
    fflush(stderr);
}

int64_t sys_semaphore_create(ppu_context* ctx)
{
    uint32_t id_out_addr  = LV2_ARG_PTR(ctx, 0);
    uint32_t attr_addr    = LV2_ARG_PTR(ctx, 1);
    int32_t  initial      = LV2_ARG_S32(ctx, 2);
    int32_t  max_val      = LV2_ARG_S32(ctx, 3);

    if (max_val <= 0 || initial < 0 || initial > max_val)
        return (int64_t)(int32_t)CELL_EINVAL;

    sem_table_lock();

    int slot = -1;
    for (int i = 0; i < SYS_SEMAPHORE_MAX; i++) {
        if (!g_sys_semaphores[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        sem_table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }

    sys_semaphore_info* s = &g_sys_semaphores[slot];
    memset(s, 0, sizeof(*s));
    s->active    = 1;
    s->value     = initial;
    s->max_value = max_val;

    if (attr_addr != 0) {
        uint8_t* attr_raw = (uint8_t*)vm_to_host(attr_addr);
        uint32_t proto_be;
        memcpy(&proto_be, attr_raw, 4);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        proto_be = ((proto_be >> 24) & 0xFF) | ((proto_be >> 8) & 0xFF00) |
                   ((proto_be << 8) & 0xFF0000) | ((proto_be << 24) & 0xFF000000u);
#endif
        s->protocol = proto_be;
        /* name at offset 8 */
        memcpy(s->name, attr_raw + 8, 8);
    }

#ifdef _WIN32
    /* The kernel semaphore is a wake channel, not a second count. */
    s->sem_handle = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL);
    InitializeCriticalSection(&s->value_lock);
    if (s->sem_handle == NULL) {
        s->active = 0;
        sem_table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }
#else
    pthread_mutex_init(&s->mtx, NULL);
    pthread_cond_init(&s->cv, NULL);
#endif

    uint32_t sem_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, sem_id);
    }

    /* Identify every semaphore at birth: name + creator's guest LR. The
     * LBP movie stall was a 2369-waits/0-posts semaphore whose OWNER took
     * grep archaeology to guess -- the name would have said it instantly. */
    { static int _n = 0;
      if (_n++ < 48)
          fprintf(stderr, "[sem] create id=%u name='%.8s' init=%d max=%d id_out=0x%08X lr=0x%08X\n",
                  sem_id, s->name, initial, max_val, id_out_addr, (uint32_t)ctx->lr); }

    sem_table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_semaphore_destroy
 *
 * r3 = sem_id
 * -----------------------------------------------------------------------*/
int64_t sys_semaphore_destroy(ppu_context* ctx)
{
    uint32_t sem_id = LV2_ARG_U32(ctx, 0);

    if (sem_id == 0 || sem_id > SYS_SEMAPHORE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sem_table_lock();

    sys_semaphore_info* s = &g_sys_semaphores[sem_id - 1];
    if (!s->active) {
        sem_table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

#ifdef _WIN32
    CloseHandle(s->sem_handle);
    DeleteCriticalSection(&s->value_lock);
#else
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mtx);
#endif

    s->active = 0;
    sem_table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * SEMAPHORE_WAIT_TRACE=1: the waits and the posts of the semaphores, one line
 * per game second and per guest thread. Off by default: the wait and post
 * paths then read one static int and do nothing else.
 *
 *   [semwait] tid=<guest thread> name=<ppu:name> sem=<id> waits=<waits>
 *             long_waits=<waits of 1 ms or more> long_ms=<their sum>
 *             max_ms=<the longest> last_post_tid=<guest thread of the last post>
 *             wake_lag_ms=<sum of wake time minus post time> t=<us>
 *   [sempost] tid=<guest thread> sem=<id> posts=<posts> t=<us>
 *
 * A line holds the counts of the second that has ended, and t is the clock
 * of its end in microseconds. The first wait or post after each whole second
 * of the monotonic clock prints the second. wake_lag_ms sums, over the long
 * waits that took a token, the time from the last post to the semaphore to
 * the wake of the waiter: the time the waiter needed to run after the post.
 * A [sempost] line comes only for a semaphore that has a [semwait] line, so
 * that a reader can match a waiter with the threads that post to it. No
 * heap: the rows are arrays by guest thread and semaphore id, and each line
 * is built on the stack.
 * -----------------------------------------------------------------------*/
typedef struct sem_trace_row {
    unsigned long long long_waits;   /* of the waits: 1 ms or more */
    unsigned long long long_us;      /* their sum */
    unsigned long long max_us;       /* the longest */
    unsigned long long lag_us;       /* wake time minus post time */
    unsigned long long waits;        /* waits that ended; written last */
} sem_trace_row;

#define SEM_TRACE_TID_SLOTS  (PPU_THREAD_MAX + 1)   /* slot 0: a tid outside the thread table */
#define SEM_TRACE_WORDS      ((SYS_SEMAPHORE_MAX + 63) / 64)   /* one bit per semaphore */
#define SEM_TRACE_NUM        32                      /* a number in ms with three decimals */

static sem_trace_row     s_sem_trace_wait[SEM_TRACE_TID_SLOTS][SYS_SEMAPHORE_MAX];
static unsigned long long s_sem_trace_post[SEM_TRACE_TID_SLOTS][SYS_SEMAPHORE_MAX];
static unsigned long long s_sem_trace_wait_any[SEM_TRACE_WORDS];   /* semaphores with a wait */
static unsigned long long s_sem_trace_post_any[SEM_TRACE_WORDS];   /* semaphores with a post */

static int sem_trace_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* value = getenv("SEMAPHORE_WAIT_TRACE");
        on = (value && value[0] == '1' && value[1] == 0) ? 1 : 0;
    }
    return on;
}

static unsigned sem_trace_slot(unsigned long long tid)
{
    return (tid == 0 || tid > PPU_THREAD_MAX) ? 0u : (unsigned)tid;
}

static unsigned long long sem_trace_us(unsigned long long ticks)
{
    unsigned long long frequency = ppu_wait_profile_frequency();
    return (ticks / frequency) * 1000000ull + (ticks % frequency) * 1000000ull / frequency;
}

static void sem_trace_ms(unsigned long long us, char* out)
{
    snprintf(out, SEM_TRACE_NUM, "%llu.%03llu", us / 1000ull, us % 1000ull);
}

/* The guest thread name in the form of the host thread name, ppu:main for
 * the main thread when its slot has no name, and ? when the runtime has no
 * name for the thread. */
static void sem_trace_name(unsigned slot, char* out, size_t size)
{
    unsigned tid = 0, cia = 0;
    const char* name = 0;
    int idx;
    if (!slot) {
        snprintf(out, size, "?");
        return;
    }
    for (idx = 0; idx < PPU_THREAD_MAX; idx++) {
        if (ppu_prof_snapshot(idx, &tid, &cia, &name) && tid == slot && name && name[0]) {
            snprintf(out, size, "ppu:%.32s", name);
            return;
        }
    }
    snprintf(out, size, slot == 1 ? "ppu:main" : "?");
}

/* The first wait or post after each whole second of the monotonic clock
 * prints the second that has ended. One thread prints; the others return. */
static void sem_trace_tick(void)
{
    static unsigned long long s_due;    /* clock tick that ends the second; 0: not started */
    unsigned char waited[(SYS_SEMAPHORE_MAX + 7) / 8] = { 0 };   /* semaphores with a wait line */
    unsigned long long any_wait[SEM_TRACE_WORDS], any_post[SEM_TRACE_WORDS], now, due, next;
    char line[384], tid[24], name[40], long_ms[SEM_TRACE_NUM], max_ms[SEM_TRACE_NUM],
         lag_ms[SEM_TRACE_NUM];
    int slot, sem_id, w;

    now = ppu_wait_profile_now();      /* every caller comes here with the switch on */
    due = __atomic_load_n(&s_due, __ATOMIC_ACQUIRE);
    if (!due) {
        /* The first call starts the first second. */
        __atomic_compare_exchange_n(&s_due, &due, now + ppu_wait_profile_frequency(), 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        return;
    }
    if (now < due)
        return;
    /* The next whole second of the same grid, also when this call is late. */
    next = due + ppu_wait_profile_frequency()
           * (1ull + (now - due) / ppu_wait_profile_frequency());
    if (!__atomic_compare_exchange_n(&s_due, &due, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    for (w = 0; w < SEM_TRACE_WORDS; w++) {
        any_wait[w] = __atomic_exchange_n(&s_sem_trace_wait_any[w], 0ull, __ATOMIC_ACQ_REL);
        any_post[w] = __atomic_exchange_n(&s_sem_trace_post_any[w], 0ull, __ATOMIC_ACQ_REL);
    }
    for (slot = 0; slot < SEM_TRACE_TID_SLOTS; slot++) {
        if (slot)
            snprintf(tid, sizeof tid, "%d", slot);
        else
            snprintf(tid, sizeof tid, "?");
        for (sem_id = 1; sem_id <= SYS_SEMAPHORE_MAX; sem_id++) {
            sem_trace_row* row = &s_sem_trace_wait[slot][sem_id - 1];
            unsigned long long long_waits, long_us, max_us, lag_us, waits;
            if (!(any_wait[(sem_id - 1) >> 6] & (1ull << ((sem_id - 1) & 63))))
                continue;
            long_waits = __atomic_exchange_n(&row->long_waits, 0ull, __ATOMIC_ACQ_REL);
            long_us    = __atomic_exchange_n(&row->long_us, 0ull, __ATOMIC_ACQ_REL);
            max_us     = __atomic_exchange_n(&row->max_us, 0ull, __ATOMIC_ACQ_REL);
            lag_us     = __atomic_exchange_n(&row->lag_us, 0ull, __ATOMIC_ACQ_REL);
            waits      = __atomic_exchange_n(&row->waits, 0ull, __ATOMIC_ACQ_REL);
            if (!waits)
                continue;
            waited[(sem_id - 1) >> 3] |= (unsigned char)(1u << ((sem_id - 1) & 7));
            sem_trace_ms(long_us, long_ms);
            sem_trace_ms(max_us, max_ms);
            sem_trace_ms(lag_us, lag_ms);
            sem_trace_name(slot, name, sizeof name);
            snprintf(line, sizeof line,
                     "[semwait] tid=%s name=%s sem=%d waits=%llu long_waits=%llu long_ms=%s "
                     "max_ms=%s last_post_tid=%llu wake_lag_ms=%s t=%lluus\n",
                     tid, name, sem_id, waits, long_waits, long_ms, max_ms,
                     __atomic_load_n(&g_sys_semaphores[sem_id - 1].last_post_tid, __ATOMIC_ACQUIRE),
                     lag_ms, sem_trace_us(now));
            fputs(line, stderr);
        }
        for (sem_id = 1; sem_id <= SYS_SEMAPHORE_MAX; sem_id++) {
            unsigned long long posts;
            if (!(any_post[(sem_id - 1) >> 6] & (1ull << ((sem_id - 1) & 63))))
                continue;
            posts = __atomic_exchange_n(&s_sem_trace_post[slot][sem_id - 1], 0ull, __ATOMIC_ACQ_REL);
            if (!posts || !(waited[(sem_id - 1) >> 3] & (1u << ((sem_id - 1) & 7))))
                continue;
            snprintf(line, sizeof line, "[sempost] tid=%s sem=%d posts=%llu t=%lluus\n",
                     tid, sem_id, posts, sem_trace_us(now));
            fputs(line, stderr);
        }
    }
}

static unsigned long long sem_trace_wait_begin(void)
{
    if (!sem_trace_on())
        return 0;
    return ppu_wait_profile_now();
}

/* A wait that ended: its row gets one wait, and the long parts when it lasted
 * 1 ms or more. A wait with a bad id has no row. */
static void sem_trace_wait_end(ppu_context* ctx, int64_t result, unsigned long long started)
{
    uint32_t sem_id;
    sem_trace_row* row;
    unsigned long long wake, us, last_post;

    if (!started)
        return;
    sem_id = LV2_ARG_U32(ctx, 0);
    if (sem_id == 0 || sem_id > SYS_SEMAPHORE_MAX)
        return;
    row = &s_sem_trace_wait[sem_trace_slot(ctx->thread_id)][sem_id - 1];
    last_post = __atomic_load_n(&g_sys_semaphores[sem_id - 1].last_post_ticks, __ATOMIC_ACQUIRE);
    wake = ppu_wait_profile_now();
    us = sem_trace_us(wake - started);
    __atomic_fetch_add(&row->waits, 1ull, __ATOMIC_RELAXED);
    if (us >= 1000ull) {
        __atomic_fetch_add(&row->long_waits, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&row->long_us, us, __ATOMIC_RELAXED);
        if (us > __atomic_load_n(&row->max_us, __ATOMIC_RELAXED))
            __atomic_store_n(&row->max_us, us, __ATOMIC_RELAXED);
        if (result == CELL_OK && last_post && wake >= last_post)
            __atomic_fetch_add(&row->lag_us, sem_trace_us(wake - last_post), __ATOMIC_RELAXED);
    }
    __atomic_fetch_or(&s_sem_trace_wait_any[(sem_id - 1) >> 6], 1ull << ((sem_id - 1) & 63),
                      __ATOMIC_RELAXED);
    sem_trace_tick();
}

/* The last post to a semaphore, under its lock. */
static void sem_trace_stamp_post(sys_semaphore_info* s, ppu_context* ctx)
{
    if (!sem_trace_on())
        return;
    __atomic_store_n(&s->last_post_ticks, ppu_wait_profile_now(), __ATOMIC_RELAXED);
    __atomic_store_n(&s->last_post_tid, (unsigned long long)ctx->thread_id, __ATOMIC_RELAXED);
}

static void sem_trace_post(ppu_context* ctx, uint32_t sem_id)
{
    if (!sem_trace_on())
        return;
    __atomic_fetch_add(&s_sem_trace_post[sem_trace_slot(ctx->thread_id)][sem_id - 1], 1ull,
                      __ATOMIC_RELAXED);
    __atomic_fetch_or(&s_sem_trace_post_any[(sem_id - 1) >> 6], 1ull << ((sem_id - 1) & 63),
                      __ATOMIC_RELAXED);
    sem_trace_tick();
}

/* ---------------------------------------------------------------------------
 * sys_semaphore_wait
 *
 * r3 = sem_id
 * r4 = timeout_usec (0 = infinite)
 * -----------------------------------------------------------------------*/
/* SEM_ERRDBG=1: report non-OK returns. PSGL's PlatformDevice asserts on one of
 * these once per frame, and naming the failing call beats inferring it. */
static int64_t sys_semaphore_wait_block(ppu_context* ctx);
static int64_t sys_semaphore_wait_impl(ppu_context* ctx);
int64_t sys_semaphore_wait(ppu_context* ctx)
{
    PPU_WAIT_PROFILE_BEGIN(ctx, "semaphore_wait", LV2_ARG_U32(ctx, 0));
    int64_t r = sys_semaphore_wait_impl(ctx);
    ppu_wait_profile_end();
    static int d = -1; if (d < 0) d = getenv("SEM_ERRDBG") ? 1 : 0;
    if (d && r) { static int n = 0; if (n++ < 12)
        fprintf(stderr, "[sem] wait(sem=%u) -> %lld%c",
                (unsigned)ctx->gpr[3], (long long)r, 10); }
    return r;
}
/* SEMAPHORE_WAIT_TRACE measures the whole body of the wait. */
static int64_t sys_semaphore_wait_impl(ppu_context* ctx)
{
    unsigned long long started = sem_trace_wait_begin();
    int64_t r = sys_semaphore_wait_block(ctx);
    sem_trace_wait_end(ctx, r, started);
    return r;
}
static int64_t sys_semaphore_wait_block(ppu_context* ctx)
{
    { static int _d = -1; if (_d < 0) _d = getenv("SEM_WAITDBG") ? 1 : 0;
      if (_d) { static int _n = 0; if (_n++ < 20)
          fprintf(stderr, "[sem] wait(id=%u) tid=%llu%c", (unsigned)ctx->gpr[3],
                  (unsigned long long)ctx->thread_id, 10); } }
    uint32_t sem_id     = LV2_ARG_U32(ctx, 0);
    uint64_t timeout_us = LV2_ARG_U64(ctx, 1);
    /* Per-port hook: an engine job manager may spin on sys_semaphore_wait /
     * trywait waiting for SPU-job completions a lifted policy module never
     * writes, so a port can satisfy them here. Defined weakly below, so this is
     * a no-op for a port that does not need it. */
    { extern void ps3_spu_job_complete_pending(void); ps3_spu_job_complete_pending(); }
    { static int s_semtid = -1;
      if (s_semtid < 0) s_semtid = getenv("SEMTID") ? 1 : 0;
      static int _n = 0;
      if (s_semtid && _n++ < 60000)
        fprintf(stderr, "[WAIT tid=%llu] semaphore_wait(sem=%u timeout=%llu cia=0x%08X lr=0x%08X)\n",
                (unsigned long long)ctx->thread_id, sem_id, (unsigned long long)timeout_us,
                (unsigned)ctx->cia, (unsigned)ctx->lr);
      else if (!s_semtid && spu_lane_trace())
        fprintf(stderr, "[WAIT] semaphore_wait(sem=%u timeout=%llu)\n", sem_id, (unsigned long long)timeout_us); }
    /* PS3_BREADCRUMB: every 500th wait, dump the per-tid indirect-call breadcrumb
     * table. Fires reliably DURING the loader hang (respump spins sem16 waits),
     * so two consecutive [BC] lines reveal which worker's count is FROZEN = the
     * job it's stuck in, and its last indirect-call target = that callback. */
    { static int bc=-2; if(bc==-2) bc=getenv("PS3_BREADCRUMB")?1:0;
      if(bc){ static long w=0; if((++w % 500)==0){ extern void lbp_breadcrumb_dump(const char*); lbp_breadcrumb_dump("semwait"); } } }
    /* SEMCHAIN: dump the guest call-chain at the main thread's sem=7 poll (the
     * "loading done" wait) to locate its loop -- is it meant to re-post sem=3? */
    { static int s_semchain = -1;
      if (s_semchain < 0) s_semchain = getenv("SEMCHAIN") ? 1 : 0;
      if (s_semchain && sem_id == 7 && ctx->thread_id == 0) {
          static int _c = 0;
          if (_c++ < 2) { extern void ppu_log_host_chain(const char*); ppu_log_host_chain("sem7-wait-tid0"); }
      } }
    if (sem_id == 0 || sem_id > SYS_SEMAPHORE_MAX) {
        /* SEM_BADID=1: a wait/post on a handle that was never created means
         * some earlier init did not run, and the useful evidence is WHICH
         * object the caller read the handle out of -- not that the call
         * failed. Report the caller and its pointer-shaped registers. */
        sem_report_bad_id(ctx, sem_id, "wait");
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    sys_semaphore_info* s = &g_sys_semaphores[sem_id - 1];
    if (!s->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    ppu_thread_wait_begin(ctx, "semaphore_wait", sem_id, timeout_us);
#ifdef _WIN32
    /* value is the only count. The kernel semaphore is only a wake channel;
     * every wake re-checks value under the lock. */
    int64_t deadline = (timeout_us > 0) ? lv2_usec_deadline(timeout_us) : 0;
    for (;;) {
        /* Take a token if available (the ONLY count, under the lock). */
        EnterCriticalSection(&s->value_lock);
        if (s->value > 0) {
            s->value--;
            LeaveCriticalSection(&s->value_lock);
            return CELL_OK;
        }
        if (timeout_us > 0 && lv2_deadline_passed(deadline)) {
            LeaveCriticalSection(&s->value_lock);
            return (int64_t)(int32_t)CELL_ETIMEDOUT;
        }
        s->waiters++;
        LeaveCriticalSection(&s->value_lock);

        /* Bounded slices keep timed waits on the QPC deadline. */
        DWORD ms = (timeout_us == 0) ? INFINITE : 1;
        WaitForSingleObject(s->sem_handle, ms);

        EnterCriticalSection(&s->value_lock);
        if (s->waiters > 0) s->waiters--;
        LeaveCriticalSection(&s->value_lock);
        /* loop: re-check value */
    }
#else
    pthread_mutex_lock(&s->mtx);

    if (timeout_us == 0) {
        while (s->value <= 0) {
            s->waiters++;
            pthread_cond_wait(&s->cv, &s->mtx);
            s->waiters--;
        }
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(timeout_us / 1000000);
        ts.tv_nsec += (long)((timeout_us % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        while (s->value <= 0) {
            s->waiters++;
            int rc = pthread_cond_timedwait(&s->cv, &s->mtx, &ts);
            s->waiters--;
            if (rc == ETIMEDOUT) {
                pthread_mutex_unlock(&s->mtx);
                return (int64_t)(int32_t)CELL_ETIMEDOUT;
            }
        }
    }

    s->value--;
    pthread_mutex_unlock(&s->mtx);
#endif
    ppu_thread_wait_end(ctx);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_semaphore_trywait
 *
 * r3 = sem_id
 * -----------------------------------------------------------------------*/
int64_t sys_semaphore_trywait(ppu_context* ctx)
{
    uint32_t sem_id = LV2_ARG_U32(ctx, 0);
    { extern void ps3_spu_job_complete_pending(void); ps3_spu_job_complete_pending(); }

    if (sem_id == 0 || sem_id > SYS_SEMAPHORE_MAX) {
        /* SEM_BADID=1: a wait/post on a handle that was never created means
         * some earlier init did not run, and the useful evidence is WHICH
         * object the caller read the handle out of -- not that the call
         * failed. Report the caller and its pointer-shaped registers. */
        sem_report_bad_id(ctx, sem_id, "trywait");
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    sys_semaphore_info* s = &g_sys_semaphores[sem_id - 1];
    if (!s->active) {
        static int _n = 0; if (_n++ < 6)
            fprintf(stderr, "[sem] post(id=%u) -> ESRCH: slot inactive"
                            " (value=%d max=%d)%c",
                    sem_id, s->value, s->max_value, 10);
        return (int64_t)(int32_t)CELL_ESRCH;
    }

#ifdef _WIN32
    EnterCriticalSection(&s->value_lock);
    if (s->value <= 0) {
        LeaveCriticalSection(&s->value_lock);
        return (int64_t)(int32_t)CELL_EBUSY;
    }
    s->value--;
    LeaveCriticalSection(&s->value_lock);
#else
    pthread_mutex_lock(&s->mtx);
    if (s->value <= 0) {
        pthread_mutex_unlock(&s->mtx);
        return (int64_t)(int32_t)CELL_EBUSY;
    }
    s->value--;
    pthread_mutex_unlock(&s->mtx);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_semaphore_post
 *
 * r3 = sem_id
 * r4 = count (number to post)
 * -----------------------------------------------------------------------*/
int64_t sys_semaphore_post(ppu_context* ctx)
{
    uint32_t sem_id = LV2_ARG_U32(ctx, 0);
    int32_t  count  = LV2_ARG_S32(ctx, 1);

    { static int _n=0; if (getenv("SEMTID") && _n < 60000)
        fprintf(stderr, "[WAKE tid=%llu] semaphore_post(sem=%u count=%d)\n",
                (unsigned long long)ctx->thread_id, sem_id, count);
      else if (!getenv("SEMTID") && _n < 40)
        fprintf(stderr, "[WAKE] semaphore_post(sem=%u count=%d)\n", sem_id, count);
      _n++; }
    /* SEMCHAIN: dump the guest call-chain at every sem=3 post (the sema the main
     * loading thread starves on) -- reveals which thread/loop produces it. */
    if (getenv("SEMCHAIN") && sem_id == 3) {
        static int _c = 0;
        if (_c++ < 3) { extern void ppu_log_host_chain(const char*);
            fprintf(stderr, "[SEMCHAIN] sem=3 post by tid=%llu\n", (unsigned long long)ctx->thread_id);
            ppu_log_host_chain("sem3-post"); }
    }

    if (sem_id == 0 || sem_id > SYS_SEMAPHORE_MAX) {
        /* SEM_BADID=1: a wait/post on a handle that was never created means
         * some earlier init did not run, and the useful evidence is WHICH
         * object the caller read the handle out of -- not that the call
         * failed. Report the caller and its pointer-shaped registers. */
        sem_report_bad_id(ctx, sem_id, "post");
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    if (count <= 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    sys_semaphore_info* s = &g_sys_semaphores[sem_id - 1];
    if (!s->active)
        return (int64_t)(int32_t)CELL_ESRCH;

#ifdef _WIN32
    EnterCriticalSection(&s->value_lock);
    if (s->value + count > s->max_value) {
        if (getenv("PS3_SEMTRACE")) { static int _n=0; if(_n++<6)
            fprintf(stderr, "[SEMTRACE] post OVERFLOW id=%u value=%d+%d > max=%d\n",
                    sem_id, s->value, count, s->max_value); }
        LeaveCriticalSection(&s->value_lock);
        return (int64_t)(int32_t)CELL_EBUSY;
    }
    s->value += count;
    /* Wake channel: release exactly enough tokens to cover the parked waiters
     * this post can satisfy (min(count, waiters)). Woken waiters re-check
     * value under the lock; an orphaned token (waiter already left) is benign.
     * This is the lost-wake fix — a post can NEVER skip the release now. */
    int wake = (count < s->waiters) ? count : s->waiters;
    sem_trace_stamp_post(s, ctx);
    LeaveCriticalSection(&s->value_lock);

    if (wake > 0)
        ReleaseSemaphore(s->sem_handle, wake, NULL);
#else
    pthread_mutex_lock(&s->mtx);
    if (s->value + count > s->max_value) {
        pthread_mutex_unlock(&s->mtx);
        return (int64_t)(int32_t)CELL_EBUSY;
    }
    s->value += count;
    /* Wake the waiters this post can satisfy (broadcast is also correct — they
     * re-check value — but min(count,waiters) signals is precise). */
    { int wake = (count < s->waiters) ? count : s->waiters;
      sem_trace_stamp_post(s, ctx);
      for (int i = 0; i < wake; i++) pthread_cond_signal(&s->cv); }
    pthread_mutex_unlock(&s->mtx);
#endif
    sem_trace_post(ctx, sem_id);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_semaphore_get_value
 *
 * r3 = sem_id
 * r4 = pointer to receive value (s32*)
 * -----------------------------------------------------------------------*/
int64_t sys_semaphore_get_value(ppu_context* ctx)
{
    uint32_t sem_id   = LV2_ARG_U32(ctx, 0);
    uint32_t out_addr = LV2_ARG_PTR(ctx, 1);

    if (sem_id == 0 || sem_id > SYS_SEMAPHORE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_semaphore_info* s = &g_sys_semaphores[sem_id - 1];
    if (!s->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    int32_t val;
#ifdef _WIN32
    EnterCriticalSection(&s->value_lock);
    val = s->value;
    LeaveCriticalSection(&s->value_lock);
#else
    pthread_mutex_lock(&s->mtx);
    val = s->value;
    pthread_mutex_unlock(&s->mtx);
#endif

    if (out_addr != 0) {
        write_be32(out_addr, (uint32_t)val);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 * -----------------------------------------------------------------------*/
void sys_semaphore_init(lv2_syscall_table* tbl)
{
    memset(g_sys_semaphores, 0, sizeof(g_sys_semaphores));

#ifdef _WIN32
    if (!s_sem_table_lock_init) {
        InitializeCriticalSection(&s_sem_table_lock);
        s_sem_table_lock_init = 1;
    }
#endif

    lv2_syscall_register(tbl, SYS_SEMAPHORE_CREATE,    sys_semaphore_create);
    lv2_syscall_register(tbl, SYS_SEMAPHORE_DESTROY,   sys_semaphore_destroy);
    lv2_syscall_register(tbl, SYS_SEMAPHORE_WAIT,      sys_semaphore_wait);
    lv2_syscall_register(tbl, SYS_SEMAPHORE_TRYWAIT,   sys_semaphore_trywait);
    lv2_syscall_register(tbl, SYS_SEMAPHORE_POST,      sys_semaphore_post);
    lv2_syscall_register(tbl, SYS_SEMAPHORE_GET_VALUE, sys_semaphore_get_value);
}
