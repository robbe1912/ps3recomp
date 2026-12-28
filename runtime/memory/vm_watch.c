/* Ported from sp00nznet/ps3recomp runtime/memory (PRs #727, #728; MIT), master e85647a3. */
/*
 * ps3recomp - guest write watch. See vm_watch.h.
 *
 * Per host page of the 4 GB guest space: a state byte and the epoch of its
 * last recorded write. The state is WATCHED (write-protected by us), BUSY
 * (a thread is releasing it), EVER (watched at least once; now writable),
 * PINNED (the runtime made it non-writable: never watched). One global epoch
 * counter orders watches and writes. COMPARED pages are the exception: they
 * stay writable and are held against a copy (the note at s_cmp_after).
 *
 * The fault handler only touches atomics, the protection of the faulting
 * page and (for a preserved page) a copy into a preallocated slot, so it is
 * safe on a thread that holds runtime locks and needs no allocation. A thread whose
 * fault lands just after another thread released the same page finds it no
 * longer watched but EVER; it retries the write (at most a few times for the
 * same address, so a page protected for another reason still reaches the
 * previous handler).
 */
#include "vm_watch.h"
#include "vm_watch_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <sched.h>
  #include <signal.h>
  #include <sys/mman.h>
  #include <time.h>
  #include <unistd.h>
#endif

extern uint8_t* vm_base;

enum { WATCHED = 1, BUSY = 2, EVER = 4, PINNED = 8, PRESERVE = 16, KERNEL_WRITER = 32, COMPARED = 64 };
#define SPACE UINT64_C(0x100000000)

static int s_active;
static unsigned s_shift;          /* log2(host page size) */
static uint64_t s_page;
static size_t s_pages;
static uint8_t* s_state;
static uint64_t* s_epoch;
static uint64_t s_global = 1;
static vm_watch_stats_t s_stats;
static int s_strict;
/* Epoch at which each page last became WATCHED. */
static uint64_t* s_arm;

/* Preservation (vm_preserve_*): a pool of one-page slots, allocated by the
 * first vm_preserve_begin. A slot holds a page's bytes from before the first
 * write after its arming; it is reachable from the page's chain (newest
 * first) and reusable once no sealed session needs it. */
#define SESSIONS 4
#define SESSION_OPEN UINT64_C(1)
#define SESSION_SEALING UINT64_MAX
typedef struct {
    uint32_t gen;   /* seqlock: odd while being written */
    uint8_t taken;  /* a writer owns the slot */
    uint32_t next;  /* older slot of the same page + 1, or 0 */
    uint64_t page;
    uint64_t arm;   /* the page's arming epoch */
    uint64_t write; /* epoch of the write that preserved it */
} slot_t;
static uint64_t s_sessions[SESSIONS]; /* 0 free, OPEN, SEALING, or the epoch */
static uint32_t* s_head;              /* per page: newest slot + 1, or 0 */
static slot_t* s_slots;
static uint8_t* s_pool;
static uint32_t s_slot_count;
static uint32_t s_cursor;
static vm_preserve_stats_t s_pstats;
#define PCOUNT(f, n) __atomic_add_fetch(&s_pstats.f, (n), __ATOMIC_RELAXED)

#define LOAD8(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE8(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define CAS8(p, e, d) __atomic_compare_exchange_n((p), (e), (d), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
/* Compared pages (PS3RECOMP_VM_WATCH_COMPARE=<n>, 0 or unset: off).
 *
 * A guest allocation seldom ends on a host page. When static data shares its
 * first or last page with a value the title writes every frame, every frame
 * costs a fault, two protection changes and a full read of the static data,
 * and the answer is always "unchanged".
 *
 * A page that faults `n` times inside CMP_WINDOW_MS stops being protected.
 * The watch keeps a copy of its bytes and one epoch per CMP_BLOCK bytes.
 * vm_watch() stores the bytes of its span that differ from the copy and gives
 * their blocks a new epoch. vm_clean_since() then holds when the bytes of the
 * span still equal the copy and no block of the span has a later epoch: the
 * content is the content of that watch. The neighbour's writes do not matter.
 *
 * One case is not seen: a write inside the span that is undone again before
 * the next vm_clean_since(). The content is right at that moment, but a
 * consumer that read between the two writes holds the other bytes. vm_watch()
 * callers read right after the watch, so this needs two writes of the span
 * itself inside that read.
 *
 * After CMP_KEEP_MS a page goes back to the normal watch, so one that is no
 * longer written stops costing a comparison.
 *
 * [VMWATCH] compared=<n> full=<n> counts the compared pages for the log of a
 * run (see cmp_line). */
#define CMP_PAGES 1024u
#define CMP_BLOCK 128u
#define CMP_WINDOW_MS 2048u
#ifndef CMP_KEEP_MS   /* the check makes it short */
#define CMP_KEEP_MS 16384u
#endif
static unsigned s_cmp_after;   /* faults inside the window; 0: off */
static uint16_t* s_cmp_at;     /* per page: slot + 1, or 0; under s_cmp_lock */
static uint8_t* s_cmp_bytes;   /* slot -> one page of bytes */
static uint64_t* s_cmp_epoch;  /* slot -> one epoch per block */
static uint32_t* s_cmp_born;   /* slot -> when the page was taken */
static uint16_t s_cmp_free[CMP_PAGES];
static unsigned s_cmp_free_n;
static uint32_t* s_heat;       /* per page: window << 8 | faults in it */
static int s_cmp_lock;
static int s_cmp_full_said;    /* the full table is said once */

static uint32_t now_ms(void)
{
#ifdef _WIN32
    return (uint32_t)GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u);
#endif
}

#define BUMP() __atomic_add_fetch(&s_global, 1, __ATOMIC_ACQ_REL)
#define COUNT(f, n) __atomic_add_fetch(&s_stats.f, (n), __ATOMIC_RELAXED)

static uintptr_t host_of(uint64_t ea) { return (uintptr_t)vm_base + (uintptr_t)ea; }

static int protect(size_t first, size_t count, int writable)
{
    void* at = (void*)host_of((uint64_t)first << s_shift);
    size_t bytes = count << s_shift;
#ifdef _WIN32
    DWORD old;
    return VirtualProtect(at, bytes, writable ? PAGE_READWRITE : PAGE_READONLY, &old) ? 0 : -1;
#else
    return mprotect(at, bytes, writable ? (PROT_READ | PROT_WRITE) : PROT_READ);
#endif
}

/* ---- compared pages ---- */

static void cmp_lock(void)
{
    while (__atomic_exchange_n(&s_cmp_lock, 1, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        YieldProcessor();
#else
        sched_yield();
#endif
    }
}
static void cmp_unlock(void) { __atomic_store_n(&s_cmp_lock, 0, __ATOMIC_RELEASE); }

/* Counts one fault of page `p`. Called from the fault handler. */
static void heat(size_t p)
{
    if (!s_cmp_after) return;
    const uint32_t window = (now_ms() / CMP_WINDOW_MS) & 0xFFFFFFu;
    const uint32_t old = __atomic_load_n(&s_heat[p], __ATOMIC_RELAXED);
    const uint32_t n = (old >> 8) == window ? old & 255u : 0;
    __atomic_store_n(&s_heat[p], window << 8 | (n < 255u ? n + 1u : 255u), __ATOMIC_RELAXED);
}

static int hot(size_t p)
{
    const uint32_t v = __atomic_load_n(&s_heat[p], __ATOMIC_RELAXED);
    return (v & 255u) >= s_cmp_after && ((now_ms() / CMP_WINDOW_MS - (v >> 8)) & 0xFFFFFFu) <= 1u;
}

/* Gives the slot of page `p` back. Under s_cmp_lock. */
static void cmp_release(size_t p)
{
    if (!s_cmp_at[p]) return;
    s_cmp_free[s_cmp_free_n++] = (uint16_t)(s_cmp_at[p] - 1u);
    s_cmp_at[p] = 0;
}

/* Page `p` goes back to the normal watch. Under s_cmp_lock. Writes were not
 * recorded meanwhile, so the page counts as written now: a reader that watched
 * it during the comparison must not turn clean when another one protects it. */
static void cmp_end(size_t p)
{
    if (s_cmp_at[p]) __atomic_store_n(&s_epoch[p], BUMP(), __ATOMIC_RELEASE);
    __atomic_and_fetch(&s_state[p], (uint8_t)~COMPARED, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_heat[p], 0, __ATOMIC_RELAXED);
    cmp_release(p);
}

/* The count line of the compared pages for the log of a run. A ride that is
 * measured ends with a terminate, so a line at the end of the process alone
 * does not prove that the compared pages ran. The line prints at the first
 * compared page, then at each CMP_LINE_PAGES compared pages, and at the end
 * of a process that compared at least one page. compared counts the pages
 * that moved to the comparison; full is 1 when the copy table was full once. */
#define CMP_LINE_PAGES 1024u
static void cmp_line(uint64_t compared)
{
    fprintf(stderr, "[VMWATCH] compared=%llu full=%u\n",
            (unsigned long long)compared, s_cmp_full_said ? 1u : 0u);
}

/* The last line, from the exit handler of the process. */
static void cmp_line_end(void)
{
    cmp_line((uint64_t)__atomic_load_n(&s_stats.compared, __ATOMIC_RELAXED));
}

/* The page leaves the comparison: before its protection or commit changes, or
 * for a preserving watch. No comparison reads it after this returns. */
static void cmp_retire(size_t p)
{
    cmp_lock();
    cmp_end(p);
    cmp_unlock();
}

/* Records bytes [lo, hi) of page `p` for the watch that is starting, and takes
 * the page first when it is hot. */
static void cmp_arm(size_t p, size_t lo, size_t hi)
{
    int full = 0, line = 0;
    uint64_t count = 0;
    uint8_t st = LOAD8(&s_state[p]);
    if (!(st & COMPARED) && !hot(p)) return;
    cmp_lock();
    if (!s_cmp_at[p]) {
        if (!s_cmp_free_n) { cmp_unlock(); return; }
        s_cmp_at[p] = (uint16_t)(s_cmp_free[--s_cmp_free_n] + 1u);
        if (!s_cmp_free_n && !s_cmp_full_said) { full = 1; s_cmp_full_said = 1; }
        int taken = 0;
        st = LOAD8(&s_state[p]);
        while (!(st & (WATCHED | BUSY | PINNED | KERNEL_WRITER)) && !taken)
            taken = CAS8(&s_state[p], &st, (uint8_t)(st | COMPARED | EVER));
        if (!taken) { cmp_release(p); cmp_unlock(); return; }
        const size_t slot = s_cmp_at[p] - 1u;
        memcpy(s_cmp_bytes + (slot << s_shift), (const void*)host_of((uint64_t)p << s_shift), (size_t)s_page);
        const uint64_t e = BUMP();
        for (size_t b = 0; b < s_page / CMP_BLOCK; ++b) s_cmp_epoch[slot * (s_page / CMP_BLOCK) + b] = e;
        s_cmp_born[slot] = now_ms();
        count = COUNT(compared, 1);   /* the relaxed count; the line prints outside the lock */
        if (count == 1) atexit(cmp_line_end);
        line = count == 1 || !(count % CMP_LINE_PAGES);
    } else {
        const size_t slot = s_cmp_at[p] - 1u;
        uint8_t* copy = s_cmp_bytes + (slot << s_shift);
        const uint8_t* live = (const uint8_t*)host_of((uint64_t)p << s_shift);
        for (size_t at = lo; at < hi;) {
            const size_t next = (at / CMP_BLOCK + 1u) * CMP_BLOCK, end = next < hi ? next : hi;
            if (memcmp(copy + at, live + at, end - at)) {
                memcpy(copy + at, live + at, end - at);
                s_cmp_epoch[slot * (s_page / CMP_BLOCK) + at / CMP_BLOCK] = BUMP();
            }
            at = end;
        }
    }
    cmp_unlock();
    /* At most CMP_PAGES pages hold a copy. A hot page without one keeps the
     * normal watch: correct, with a fault for each write of its neighbour. */
    if (full) fprintf(stderr, "[vm-watch] compared page table full: %u pages; other hot pages keep the normal watch\n", CMP_PAGES);
    if (line) cmp_line(count);   /* the count line during the run, outside the lock */
}

/* Whether bytes [lo, hi) of compared page `p` are those of the watch `epoch`. */
static int cmp_clean(size_t p, size_t lo, size_t hi, uint64_t epoch)
{
    int same = 0;
    cmp_lock();
    if (s_cmp_at[p]) {
        const size_t slot = s_cmp_at[p] - 1u;
        if (now_ms() - s_cmp_born[slot] > CMP_KEEP_MS) {
            cmp_end(p);
        } else {
            same = 1;
            for (size_t b = lo / CMP_BLOCK; same && b <= (hi - 1u) / CMP_BLOCK; ++b)
                same = s_cmp_epoch[slot * (s_page / CMP_BLOCK) + b] <= epoch;
            same = same && !memcmp(s_cmp_bytes + (slot << s_shift) + lo,
                                   (const void*)(host_of((uint64_t)p << s_shift) + lo), hi - lo);
        }
    }
    cmp_unlock();
    return same;
}

/* The bytes of [ea, ea+len) that lie in page `p`. */
static void piece(uint32_t ea, uint32_t len, size_t p, size_t* lo, size_t* hi)
{
    const uint64_t start = (uint64_t)p << s_shift, end = (uint64_t)ea + len;
    *lo = ea > start ? (size_t)(ea - start) : 0;
    *hi = end - start < s_page ? (size_t)(end - start) : (size_t)s_page;
}

static int cmp_enable(void)
{
    const char* v = getenv("PS3RECOMP_VM_WATCH_COMPARE");
    const long n = v ? strtol(v, NULL, 10) : 0;
    if (n < 1) return 0;
    s_cmp_at = (uint16_t*)calloc(s_pages, sizeof *s_cmp_at);
    s_heat = (uint32_t*)calloc(s_pages, sizeof *s_heat);
    s_cmp_bytes = (uint8_t*)malloc((size_t)CMP_PAGES << s_shift);
    s_cmp_epoch = (uint64_t*)calloc((size_t)CMP_PAGES * (s_page / CMP_BLOCK), sizeof *s_cmp_epoch);
    s_cmp_born = (uint32_t*)calloc(CMP_PAGES, sizeof *s_cmp_born);
    if (!s_cmp_at || !s_heat || !s_cmp_bytes || !s_cmp_epoch || !s_cmp_born) {
        free(s_cmp_at); free(s_heat); free(s_cmp_bytes); free(s_cmp_epoch); free(s_cmp_born);
        return 0;
    }
    for (unsigned i = 0; i < CMP_PAGES; ++i) s_cmp_free[i] = (uint16_t)(CMP_PAGES - 1u - i);
    s_cmp_free_n = CMP_PAGES;
    s_cmp_after = n > 250 ? 250u : (unsigned)n;
    return 1;
}

/* Whether a sealed (or sealing) session needs a copy of page content armed at
 * `arm` and overwritten at `write`: one with arm <= E < write. */
static int needed(uint64_t arm, uint64_t write)
{
    for (int i = 0; i < SESSIONS; ++i) {
        const uint64_t e = __atomic_load_n(&s_sessions[i], __ATOMIC_ACQUIRE);
        if (e == SESSION_SEALING) return 1;
        if (e > SESSION_OPEN && arm <= e && e < write) return 1;
    }
    return 0;
}

/* Copies page `p` (still read-only, BUSY) into a free slot and links it.
 * Called from the fault handler: atomics and memcpy into preallocated memory
 * only. A full pool loses the page (readers then report it unpreserved). */
static void preserve(size_t p)
{
    uint32_t* head = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
    if (!head) return;
    const uint64_t arm = __atomic_load_n(&s_arm[p], __ATOMIC_ACQUIRE);
    const uint64_t write = BUMP();
    if (!needed(arm, write)) return;
    for (uint32_t tries = 0; tries < s_slot_count; ++tries) {
        const uint32_t i = __atomic_fetch_add(&s_cursor, 1, __ATOMIC_RELAXED) % s_slot_count;
        slot_t* sl = &s_slots[i];
        uint8_t free_ = 0;
        if (!__atomic_compare_exchange_n(&sl->taken, &free_, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        const uint32_t g = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
        if (g && needed(__atomic_load_n(&sl->arm, __ATOMIC_RELAXED),
                        __atomic_load_n(&sl->write, __ATOMIC_RELAXED))) {
            __atomic_store_n(&sl->taken, 0, __ATOMIC_RELEASE);
            continue;
        }
        __atomic_store_n(&sl->gen, g + 1, __ATOMIC_RELEASE); /* odd: writing */
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&sl->page, (uint64_t)p, __ATOMIC_RELAXED);
        __atomic_store_n(&sl->arm, arm, __ATOMIC_RELAXED);
        __atomic_store_n(&sl->write, write, __ATOMIC_RELAXED);
        memcpy(s_pool + ((size_t)i << s_shift), (const void*)host_of((uint64_t)p << s_shift),
               (size_t)s_page);
        uint32_t old = __atomic_load_n(&head[p], __ATOMIC_ACQUIRE);
        __atomic_store_n(&sl->next, old, __ATOMIC_RELAXED);
        __atomic_store_n(&sl->gen, g + 2, __ATOMIC_RELEASE); /* even: complete */
        /* Only this thread releases page p (it holds BUSY): a plain store. */
        __atomic_store_n(&head[p], i + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&sl->taken, 0, __ATOMIC_RELEASE);
        PCOUNT(preserved_pages, 1);
        return;
    }
    PCOUNT(lost_pages, 1);
}

/* Releases watched page `p`: writable, a new write epoch, no longer watched.
 * A page armed for preservation is copied first, while still read-only.
 * Returns 1 when this thread released it. */
static int release(size_t p)
{
    uint8_t st = LOAD8(&s_state[p]);
    while (st & WATCHED) {
        if (CAS8(&s_state[p], &st, (uint8_t)((st & ~(WATCHED | PRESERVE)) | BUSY | EVER))) {
            if (st & PRESERVE) preserve(p);
            protect(p, 1, 1);
            __atomic_store_n(&s_epoch[p], BUMP(), __ATOMIC_RELEASE);
            STORE8(&s_state[p], (uint8_t)((st & ~(WATCHED | BUSY | PRESERVE)) | EVER));
            return 1;
        }
    }
    return 0;
}

static void wait_not_busy(size_t p)
{
    while (LOAD8(&s_state[p]) & BUSY) {
#ifdef _WIN32
        YieldProcessor();
#else
        sched_yield();
#endif
    }
}

#ifdef _WIN32
static __declspec(thread) uintptr_t t_last_fault;
static __declspec(thread) unsigned t_retries;
#else
static __thread uintptr_t t_last_fault;
static __thread unsigned t_retries;
#endif

/* Whether a write fault at host address `at` was ours (the write may retry). */
static int claim(uintptr_t at)
{
    if (!s_active) return 0;
    uintptr_t base = (uintptr_t)vm_base;
    if (at < base || (uint64_t)(at - base) >= SPACE) return 0;
    size_t p = (size_t)((uint64_t)(at - base) >> s_shift);
    if (release(p)) {
        COUNT(faults, 1);
        heat(p);
        t_last_fault = 0;
        return 1;
    }
    wait_not_busy(p);
    uint8_t st = LOAD8(&s_state[p]);
    if (st & WATCHED) {
        /* Watched again meanwhile: this write is still a write. */
        release(p);
        return 1;
    }
    if (!(st & EVER) || (st & PINNED)) return 0;
    /* Released by another thread after this fault: retry, but only a few
     * times for one address. */
    if (t_last_fault != at) {
        t_last_fault = at;
        t_retries = 0;
    }
    return ++t_retries <= 4;
}

#ifdef _WIN32
static LONG CALLBACK veh(PEXCEPTION_POINTERS ep)
{
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 &&
        er->ExceptionInformation[0] == 1 && claim((uintptr_t)er->ExceptionInformation[1]))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
static struct sigaction s_prev[2];
static int s_prev_valid[2];
static void fault(int sig, siginfo_t* si, void* uctx)
{
    if (si && claim((uintptr_t)si->si_addr)) return;
    const int slot = sig == SIGBUS;
    if (s_prev_valid[slot]) {
        const struct sigaction* prev = &s_prev[slot];
        if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, uctx);
            return;
        }
        if (prev->sa_handler && prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
            prev->sa_handler(sig);
            return;
        }
    }
    /* Default action: the faulting instruction re-runs and ends the process. */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
}
#endif

static void forget(uint32_t addr, uint32_t size, int writable);
static void forget_host(const void* host, size_t size, int writable);
static void change_begin(const void* host, size_t size);
static void change_end(const void* host, size_t size, int writable);
static void note_write(uint32_t ea, size_t len);
static void note_host_write(const void* host, size_t len);
static void note_write_check(int failed_access, const char* site);

static int flag(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] == '1' && !v[1];
}

int vm_watch_enable(void)
{
    static int s_tried;
    if (__atomic_load_n(&s_active, __ATOMIC_ACQUIRE)) return 1;
    if (__atomic_exchange_n(&s_tried, 1, __ATOMIC_ACQ_REL)) return __atomic_load_n(&s_active, __ATOMIC_ACQUIRE);
    if (!flag("PS3RECOMP_VM_WRITE_WATCH")) return 0;
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    s_page = si.dwPageSize;
#else
    long v = sysconf(_SC_PAGESIZE);
    s_page = v > 0 ? (uint64_t)v : 4096;
#endif
    for (s_shift = 0; (UINT64_C(1) << s_shift) < s_page; ++s_shift) {}
    s_pages = (size_t)(SPACE >> s_shift);
    s_state = (uint8_t*)calloc(s_pages, 1);
    s_epoch = (uint64_t*)calloc(s_pages, sizeof *s_epoch);
    s_arm = (uint64_t*)calloc(s_pages, sizeof *s_arm);
    if (!s_state || !s_epoch || !s_arm) {
        free(s_state);
        free(s_epoch);
        free(s_arm);
        return 0;
    }
    s_strict = flag("PS3RECOMP_VM_WRITE_WATCH_STRICT");
#ifdef _WIN32
    if (!AddVectoredExceptionHandler(1, veh)) return 0;
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    /* Protection faults arrive as SIGSEGV on Linux and SIGBUS on macOS. */
    s_prev_valid[0] = sigaction(SIGSEGV, &sa, &s_prev[0]) == 0;
    s_prev_valid[1] = sigaction(SIGBUS, &sa, &s_prev[1]) == 0;
#endif
    ps3_vm_watch_hook.forget = forget;
    ps3_vm_watch_hook.forget_host = forget_host;
    ps3_vm_watch_hook.change_begin = change_begin;
    ps3_vm_watch_hook.change_end = change_end;
    ps3_vm_watch_hook.note_write = note_write;
    ps3_vm_watch_hook.note_host_write = note_host_write;
    ps3_vm_watch_hook.note_write_check = note_write_check;
    const int compare = cmp_enable();
    __atomic_store_n(&s_active, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "[vm-watch] guest write watch active (host page %llu bytes%s%s)\n",
            (unsigned long long)s_page, s_strict ? ", strict" : "", compare ? ", compared pages" : "");
    return 1;
}

int vm_watch_active(void) { return __atomic_load_n(&s_active, __ATOMIC_ACQUIRE); }

/* Host pages [first, last] covering [ea, ea+len). */
static int span(uint64_t ea, uint64_t len, size_t* first, size_t* last)
{
    if (!len || ea >= SPACE || len > SPACE - ea) return 0;
    *first = (size_t)(ea >> s_shift);
    *last = (size_t)((ea + len - 1) >> s_shift);
    return 1;
}

static uint64_t watch(uint32_t ea, uint32_t len, int keep);
uint64_t vm_watch(uint32_t ea, uint32_t len) { return watch(ea, len, 0); }
uint64_t vm_watch_preserve(uint32_t ea, uint32_t len) { return watch(ea, len, 1); }
static uint64_t watch(uint32_t ea, uint32_t len, int keep)
{
    size_t first, last;
    if (!vm_watch_active() || !span(ea, len, &first, &last)) return 0;
    for (size_t p = first; p <= last; ++p)
        if (LOAD8(&s_state[p]) & (PINNED | KERNEL_WRITER)) {
            COUNT(refused, 1);
            return 0;
        }
    /* Compared pages first: the epoch below is later than that of every block
     * they record, and the caller reads after it. A preserving watch needs the
     * fault: its pages are protected again. */
    if (s_cmp_after)
        for (size_t p = first; p <= last; ++p) {
            size_t lo, hi;
            if (keep) {
                if (LOAD8(&s_state[p]) & COMPARED) cmp_retire(p);
                continue;
            }
            piece(ea, len, p, &lo, &hi);
            cmp_arm(p, lo, hi);
        }
    /* The epoch precedes the protection: a write after it is a later epoch. */
    const uint64_t epoch = BUMP();
    size_t run = 0, protected_pages = 0;
    for (size_t p = first; p <= last + 1; ++p) {
        int take = 0;
        if (p <= last) {
            uint8_t st = LOAD8(&s_state[p]);
            /* Claimed BUSY until protected: WATCHED, with its arming epoch,
             * only once a write would fault. */
            while (!(st & (WATCHED | PINNED | BUSY | KERNEL_WRITER)) && !(st & COMPARED)) {
                if (CAS8(&s_state[p], &st, (uint8_t)(st | BUSY | EVER | (keep ? PRESERVE : 0)))) {
                    take = 1;
                    break;
                }
            }
            /* Already watched (unwritten since its own arming): preserve it
             * from now on too. */
            while (keep && (st & WATCHED) && !(st & (PRESERVE | BUSY))) {
                if (CAS8(&s_state[p], &st, (uint8_t)(st | PRESERVE))) break;
            }
        }
        if (take) {
            ++run;
            continue;
        }
        if (run) {
            const size_t start = p - run;
            if (protect(start, run, 0) != 0) {
                for (size_t q = start; q < p; ++q) {
                    uint8_t st = LOAD8(&s_state[q]);
                    STORE8(&s_state[q], (uint8_t)(st & ~(BUSY | PRESERVE)));
                }
                return 0;
            }
            /* After the protection: preserved content is the content of
             * every epoch from this one until the first write. */
            const uint64_t armed = BUMP();
            for (size_t q = start; q < p; ++q) {
                __atomic_store_n(&s_arm[q], armed, __ATOMIC_RELEASE);
                uint8_t st = LOAD8(&s_state[q]);
                STORE8(&s_state[q], (uint8_t)((st & ~BUSY) | WATCHED));
            }
            protected_pages += run;
            run = 0;
        }
    }
    if (protected_pages) {
        COUNT(watches, 1);
        COUNT(protected_pages, protected_pages);
    }
    for (size_t p = first; p <= last; ++p)
        if (!(LOAD8(&s_state[p]) & (WATCHED | COMPARED))) return 0;
    return epoch;
}

int vm_clean_since(uint32_t ea, uint32_t len, uint64_t epoch)
{
    size_t first, last;
    if (!epoch || !vm_watch_active() || !span(ea, len, &first, &last)) return 0;
    for (size_t p = first; p <= last; ++p) {
        const uint8_t st = LOAD8(&s_state[p]);
        if (st & COMPARED) {
            size_t lo, hi;
            piece(ea, len, p, &lo, &hi);
            if (!cmp_clean(p, lo, hi, epoch)) return 0;
            continue;
        }
        if ((st & (WATCHED | BUSY)) != WATCHED) return 0;
        if (__atomic_load_n(&s_epoch[p], __ATOMIC_ACQUIRE) > epoch) return 0;
    }
    return 1;
}

/* Remove watch ownership before another writer or protection change. */
static int retire_page(size_t p, uint8_t set, uint8_t clear)
{
    uint8_t st, next;
    for (;;) {
        wait_not_busy(p);
        st = LOAD8(&s_state[p]);
        if (st & BUSY) continue;
        next = (uint8_t)((st & ~(WATCHED | PRESERVE | COMPARED | clear)) | set);
        if (CAS8(&s_state[p], &st, (uint8_t)(next | ((st & WATCHED) ? BUSY : 0)))) break;
    }
    if (st & COMPARED) cmp_retire(p);
    if (!(st & WATCHED)) return 0;
    if (st & PRESERVE) preserve(p);
    protect(p, 1, 1);
    __atomic_store_n(&s_epoch[p], BUMP(), __ATOMIC_RELEASE);
    STORE8(&s_state[p], next);
    return 1;
}

static void note_write(uint32_t ea, size_t len)
{
    size_t first, last;
    if (!vm_watch_active() || !span(ea, len, &first, &last)) return;
    size_t released = 0;
    /* No user-space fault tracks a kernel write. Keep these pages unwatched. */
    for (size_t p = first; p <= last; ++p)
        released += (size_t)retire_page(p, KERNEL_WRITER, 0);
    if (released) COUNT(notes, released);
}

static void note_host_write(const void* host, size_t len)
{
    if (!vm_watch_active()) return;
    const uintptr_t at = (uintptr_t)host, base = (uintptr_t)vm_base;
    if (at < base || (uint64_t)(at - base) >= SPACE) return;
    note_write((uint32_t)(at - base), len);
}

static void note_write_check(int failed_access, const char* site)
{
    if (!failed_access || !s_strict || !vm_watch_active()) return;
    fprintf(stderr,
            "[vm-watch] FATAL: an OS write into guest memory failed with an access error at %s; "
            "a kernel writer did not announce itself with vm_note_write\n",
            site ? site : "?");
    fflush(stderr);
    abort();
}

/* Pin a range owned by an external protection, such as the PPU write guard. */
static void forget(uint32_t addr, uint32_t size, int writable)
{
    size_t first, last;
    if (!span(addr, size, &first, &last)) return;
    size_t forgotten = 0;
    for (size_t p = first; p <= last; ++p)
        forgotten += (size_t)retire_page(p, writable ? 0 : PINNED, PINNED);
    if (forgotten) COUNT(forgotten, forgotten);
}

static void forget_host(const void* host, size_t size, int writable)
{
    const uintptr_t at = (uintptr_t)host, base = (uintptr_t)vm_base;
    if (!size || at < base || (uint64_t)(at - base) >= SPACE) return;
    uint64_t ea = (uint64_t)(at - base), len = size;
    if (len > SPACE - ea) len = SPACE - ea;
    /* forget() takes a 32-bit size: split a range of 4 GB. */
    while (len) {
        const uint32_t part = len > UINT32_MAX ? UINT32_MAX - 0xFFFFu : (uint32_t)len;
        forget((uint32_t)ea, part, writable);
        ea += part;
        len -= part;
    }
}

static int host_span(const void* host, size_t size, size_t* first, size_t* last)
{
    const uintptr_t at = (uintptr_t)host, base = (uintptr_t)vm_base;
    if (at < base || (uint64_t)(at - base) >= SPACE) return 0;
    const uint64_t ea = at - base;
    return span(ea, size > SPACE - ea ? SPACE - ea : size, first, last);
}

static void change_begin(const void* host, size_t size)
{
    size_t first, last, forgotten = 0;
    if (!host_span(host, size, &first, &last)) return;
    for (size_t p = first; p <= last; ++p)
        forgotten += (size_t)retire_page(p, BUSY, 0);
    if (forgotten) COUNT(forgotten, forgotten);
}

static void change_end(const void* host, size_t size, int writable)
{
    size_t first, last;
    if (!host_span(host, size, &first, &last)) return;
    for (size_t p = first; p <= last; ++p) {
        uint8_t st = LOAD8(&s_state[p]);
        st = (uint8_t)((st & ~(BUSY | PINNED)) | (writable ? 0 : PINNED));
        STORE8(&s_state[p], st);
    }
}

/* ---- preservation sessions ---- */

static uint64_t pool_bytes(void)
{
    const char* v = getenv("PS3RECOMP_VM_PRESERVE_POOL_MB");
    long mb = v ? strtol(v, NULL, 10) : 32;
    if (mb < 1) mb = 1;
    if (mb > 1024) mb = 1024;
    return (uint64_t)mb << 20;
}

/* Allocates the pool and chains once, outside any fault handler. */
static int preserve_ready(void)
{
    static int s_state_ready; /* 0 untried, 1 ready, 2 failed */
    int st = __atomic_load_n(&s_state_ready, __ATOMIC_ACQUIRE);
    if (st) return st == 1;
    static int s_lock;
    while (__atomic_exchange_n(&s_lock, 1, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        YieldProcessor();
#else
        sched_yield();
#endif
    }
    st = __atomic_load_n(&s_state_ready, __ATOMIC_ACQUIRE);
    if (!st) {
        const uint64_t bytes = pool_bytes();
        s_slot_count = (uint32_t)(bytes >> s_shift);
        s_slots = (slot_t*)calloc(s_slot_count, sizeof *s_slots);
        s_pool = (uint8_t*)malloc((size_t)bytes);
        uint32_t* head = (uint32_t*)calloc(s_pages, sizeof *head);
        if (s_slots && s_pool && head && s_slot_count) {
            __atomic_store_n(&s_head, head, __ATOMIC_RELEASE);
            st = 1;
        } else {
            free(s_slots);
            free(s_pool);
            free(head);
            st = 2;
        }
        __atomic_store_n(&s_state_ready, st, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s_lock, 0, __ATOMIC_RELEASE);
    return st == 1;
}

int vm_preserve_begin(void)
{
    if (!vm_watch_active() || !preserve_ready()) return 0;
    for (int i = 0; i < SESSIONS; ++i) {
        uint64_t free_ = 0;
        if (__atomic_compare_exchange_n(&s_sessions[i], &free_, SESSION_OPEN, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            PCOUNT(sessions, 1);
            return i + 1;
        }
    }
    PCOUNT(refused_sessions, 1);
    return 0;
}

uint64_t vm_preserve_seal(int session)
{
    if (session < 1 || session > SESSIONS) return 0;
    uint64_t* s = &s_sessions[session - 1];
    if (__atomic_load_n(s, __ATOMIC_ACQUIRE) != SESSION_OPEN) return 0;
    /* While the epoch is taken every release copies conservatively. */
    __atomic_store_n(s, SESSION_SEALING, __ATOMIC_SEQ_CST);
    const uint64_t e = BUMP();
    __atomic_store_n(s, e, __ATOMIC_SEQ_CST);
    return e;
}

void vm_preserve_end(int session)
{
    if (session < 1 || session > SESSIONS) return;
    __atomic_store_n(&s_sessions[session - 1], 0, __ATOMIC_RELEASE);
}

/* Copies page `p`'s preserved bytes for `e` ([offset, offset+n) of it) from
 * its chain. 1 when found. */
static int from_slot(size_t p, uint64_t e, size_t offset, size_t n, uint8_t* dst)
{
    for (int attempt = 0; attempt < 64; ++attempt) {
        uint32_t at = __atomic_load_n(&s_head[p], __ATOMIC_ACQUIRE);
        int retry = 0;
        while (at) {
            slot_t* sl = &s_slots[at - 1];
            const uint32_t g = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
            if (g & 1) {
                retry = 1;
                break;
            }
            const uint64_t page_ = __atomic_load_n(&sl->page, __ATOMIC_RELAXED);
            const uint64_t arm = __atomic_load_n(&sl->arm, __ATOMIC_RELAXED);
            const uint64_t write = __atomic_load_n(&sl->write, __ATOMIC_RELAXED);
            const uint32_t next = __atomic_load_n(&sl->next, __ATOMIC_RELAXED);
            /* Newest first: a reused slot (another page) or one written
             * before `e` ends what can matter. */
            if (page_ != (uint64_t)p || write <= e) {
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&sl->gen, __ATOMIC_RELAXED) != g) retry = 1;
                break;
            }
            if (arm <= e) {
                memcpy(dst, s_pool + ((size_t)(at - 1) << s_shift) + offset, n);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&sl->gen, __ATOMIC_RELAXED) != g) {
                    retry = 1;
                    break;
                }
                return 1;
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&sl->gen, __ATOMIC_RELAXED) != g) {
                retry = 1;
                break;
            }
            at = next;
        }
        if (!retry) return 0;
    }
    return 0;
}

int vm_preserve_read(int session, uint32_t ea, void* dst, uint32_t len, uint32_t* preserved_pages)
{
    size_t first, last;
    if (preserved_pages) *preserved_pages = 0;
    if (session < 1 || session > SESSIONS || !dst || !len || !vm_watch_active() ||
        !span(ea, len, &first, &last))
        return -1;
    const uint64_t e = __atomic_load_n(&s_sessions[session - 1], __ATOMIC_ACQUIRE);
    if (e <= SESSION_OPEN || e == SESSION_SEALING || !__atomic_load_n(&s_head, __ATOMIC_ACQUIRE))
        return -1;
    int result = 0;
    uint8_t* out = (uint8_t*)dst;
    uint64_t at = ea;
    const uint64_t end = (uint64_t)ea + len;
    for (size_t p = first; p <= last; ++p) {
        const uint64_t page_start = (uint64_t)p << s_shift;
        const uint64_t piece_end = page_start + s_page < end ? page_start + s_page : end;
        const size_t offset = (size_t)(at - page_start), n = (size_t)(piece_end - at);
        uint8_t* to = out + (at - ea);
        int done = 0;
        for (int attempt = 0; attempt < 64 && !done; ++attempt) {
            if (from_slot(p, e, offset, n, to)) {
                PCOUNT(read_preserved, 1);
                if (preserved_pages) ++*preserved_pages;
                done = 1;
                break;
            }
            wait_not_busy(p);
            const uint8_t st = LOAD8(&s_state[p]);
            const uint64_t arm = __atomic_load_n(&s_arm[p], __ATOMIC_ACQUIRE);
            if (!(st & WATCHED) || arm > e) {
                /* Released meanwhile: its copy was published before the
                 * release ended. None: written since e without a copy. */
                if (from_slot(p, e, offset, n, to)) {
                    PCOUNT(read_preserved, 1);
                    if (preserved_pages) ++*preserved_pages;
                    done = 1;
                }
                break;
            }
            /* Read-only now: the bytes are those of `e` unless a write
             * released the page meanwhile, which publishes its copy first. */
            memcpy(to, (const void*)host_of(at), n);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint8_t st2 = LOAD8(&s_state[p]);
            if ((st2 & (WATCHED | BUSY)) == WATCHED &&
                __atomic_load_n(&s_arm[p], __ATOMIC_ACQUIRE) == arm) {
                PCOUNT(read_live, 1);
                done = 1;
            }
        }
        if (!done) {
            /* Unpreserved: live bytes for the caller's own check. */
            memcpy(to, (const void*)host_of(at), n);
            PCOUNT(read_unpreserved, 1);
            result = -1;
        }
        at = piece_end;
    }
    return result;
}

void vm_preserve_stats(vm_preserve_stats_t* out)
{
    if (!out) return;
    out->sessions = __atomic_load_n(&s_pstats.sessions, __ATOMIC_RELAXED);
    out->refused_sessions = __atomic_load_n(&s_pstats.refused_sessions, __ATOMIC_RELAXED);
    out->preserved_pages = __atomic_load_n(&s_pstats.preserved_pages, __ATOMIC_RELAXED);
    out->lost_pages = __atomic_load_n(&s_pstats.lost_pages, __ATOMIC_RELAXED);
    out->read_preserved = __atomic_load_n(&s_pstats.read_preserved, __ATOMIC_RELAXED);
    out->read_live = __atomic_load_n(&s_pstats.read_live, __ATOMIC_RELAXED);
    out->read_unpreserved = __atomic_load_n(&s_pstats.read_unpreserved, __ATOMIC_RELAXED);
}

void vm_watch_stats(vm_watch_stats_t* out)
{
    if (!out) return;
    out->watches = __atomic_load_n(&s_stats.watches, __ATOMIC_RELAXED);
    out->protected_pages = __atomic_load_n(&s_stats.protected_pages, __ATOMIC_RELAXED);
    out->faults = __atomic_load_n(&s_stats.faults, __ATOMIC_RELAXED);
    out->notes = __atomic_load_n(&s_stats.notes, __ATOMIC_RELAXED);
    out->forgotten = __atomic_load_n(&s_stats.forgotten, __ATOMIC_RELAXED);
    out->refused = __atomic_load_n(&s_stats.refused, __ATOMIC_RELAXED);
    out->compared = __atomic_load_n(&s_stats.compared, __ATOMIC_RELAXED);
}
