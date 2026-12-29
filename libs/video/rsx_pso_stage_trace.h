/* Opt-in bounded PSO stage counters (RSX_PSO_STAGE_TRACE=1).
 *
 * One vp_get_fp_pso lookup splits the caller's time into stages: key lookup,
 * source translation, disk lookup, FXC on the caller, worker wait, graphics
 * pipeline creation and publication. Every stage keeps count, total ns and
 * max ns per window. A window holds the lookups of one frame and closes at
 * the first lookup of the next frame: the frame column changes, or a
 * speculative lookup follows a final lookup. The trace writes to stderr: one "rec" line per cold lookup, one "win" line per
 * window and one "total" line at exit. All storage is fixed and static.
 * When the record capacity of a window is full, the extra records are
 * counted in "dropped".
 *
 * No double charge. Worker wait is the time the caller waits for a worker
 * (rsx_pso_trace_mark/add around the pool claim). Work that a worker does is
 * charged by the worker thread to RSX_PSO_STAGE_WORKER, once. It is never
 * charged to the caller and never to the caller's FXC stage. The seven caller
 * stages sum to the caller's time of the window.
 *
 * Record schema. A record holds anonymized IDs and durations only: a
 * sequential PSO key index, a window index, a pass, a hit status, the frame
 * column of the [RSXPHASE] row and the stage durations. It never holds a
 * guest address, shader source, bytecode or a payload.
 *
 * Off path. rsx_pso_trace_init reads the switch once, at backend init. With
 * the switch off each hook compares that one static and returns: no clock
 * call, no store, no I/O and no allocation.
 *
 * RSX_PSO_TRACE_NOW_NS() is the clock (ns, monotonic). The backend binds the
 * perf clock of the [RSXPHASE] rows; tests inject an authored clock.
 * RSX_PSO_TRACE_FRAME() is the frame column of frames.csv. */
#ifndef RSX_PSO_STAGE_TRACE_H
#define RSX_PSO_STAGE_TRACE_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_env_once.h"

#ifndef RSX_PSO_TRACE_RECORDS
#define RSX_PSO_TRACE_RECORDS 1024u    /* cold lookups kept per window */
#endif
#define RSX_PSO_TRACE_KEYS 1024u       /* distinct key indexes remembered */
#define RSX_PSO_TRACE_WORKERS 16u      /* per-thread worker max slots */

/* Caller stages. Their sum is the caller's time of the lookup. */
#define RSX_PSO_STAGE_KEY       0u   /* key lookup: entry to the cache answer */
#define RSX_PSO_STAGE_TRANSLATE 1u   /* source translation: decompile and patches */
#define RSX_PSO_STAGE_DISK      2u   /* disk lookup: shader_disk_load */
#define RSX_PSO_STAGE_FXC       3u   /* FXC on the caller thread */
#define RSX_PSO_STAGE_WAIT      4u   /* worker wait: the caller waits for a pool job */
#define RSX_PSO_STAGE_CREATE    5u   /* CreateGraphicsPipelineState */
#define RSX_PSO_STAGE_PUBLISH   6u   /* publication: disk store, bytecode cache, PSO cache */
/* Worker stage. Not caller time; never part of the caller's sum. */
#define RSX_PSO_STAGE_WORKER    7u   /* FXC on a worker thread */
#define RSX_PSO_STAGE_COUNT     8u

/* Hit status of one lookup. */
#define RSX_PSO_HIT_WARM    0u   /* PSO cache hit with a PSO */
#define RSX_PSO_HIT_NEG     1u   /* PSO cache hit of a negative entry: no PSO */
#define RSX_PSO_HIT_BCACHE  2u   /* bytecode from the memory cache: a new PSO, no FXC */
#define RSX_PSO_HIT_DISK    3u   /* bytecode came from the disk cache */
#define RSX_PSO_HIT_WORKER  4u   /* bytecode claimed from the FXC pool */
#define RSX_PSO_HIT_COMPILE 5u   /* bytecode compiled on the caller thread */
#define RSX_PSO_HIT_FAIL    6u   /* no PSO: refusal, compile or creation failure */
#define RSX_PSO_HIT_DUP     7u   /* speculative request suppressed as a duplicate */
#define RSX_PSO_HIT_SPEC    8u   /* speculative request: loaded or enqueued, no PSO */
#define RSX_PSO_HIT_COUNT   9u

/* Window counts that are not stage samples. */
#define RSX_PSO_COUNT_STORES    0u  /* disk stores, FP and VS */
#define RSX_PSO_COUNT_RETRIES   1u  /* PSO creation retries from original sources */
#define RSX_PSO_COUNT_CREATES   2u  /* CreateGraphicsPipelineState calls */
#define RSX_PSO_COUNT_SELECTS   3u  /* vp_select_draw_pso calls */
#define RSX_PSO_COUNT_FALLBACKS 4u  /* selects that found no compiled PSO */
#define RSX_PSO_COUNT_SPECDISK  5u  /* speculative lookups that loaded from disk */
#define RSX_PSO_COUNT_SPECQUEUE 6u  /* speculative lookups that enqueued a worker job */
#define RSX_PSO_COUNT_COUNT     7u

#ifndef RSX_PSO_TRACE_NOW_NS
#include <windows.h>
static uint64_t rsx_pso_trace_qpc_ns(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}
#define RSX_PSO_TRACE_NOW_NS() rsx_pso_trace_qpc_ns()
#endif
#ifndef RSX_PSO_TRACE_FRAME
#define RSX_PSO_TRACE_FRAME() 0ull   /* no frame column bound */
#endif

typedef struct { uint64_t count, ns, max; } rsx_pso_stage;

typedef struct {
    uint64_t start_ns;                 /* lookup start on the trace clock */
    uint64_t ns[RSX_PSO_STAGE_COUNT];  /* caller stages */
    uint32_t key;                      /* sequential PSO key index */
    uint32_t pass;                     /* 0 final, 1 speculative */
    uint32_t hit;                      /* RSX_PSO_HIT_* */
    uint32_t creates;                  /* CreateGraphicsPipelineState attempts */
} rsx_pso_trace_record;

typedef struct {
    rsx_pso_stage stage[RSX_PSO_STAGE_COUNT];
    uint64_t hit[RSX_PSO_HIT_COUNT];
    uint64_t count[RSX_PSO_COUNT_COUNT];
    uint64_t lookups;
    uint64_t frame;                    /* [RSXPHASE] frame column at window open */
    uint64_t start_ns, worker_ns, worker_count;
    uint32_t number, records, dropped;
    uint32_t finals;                    /* final lookups of this window */
} rsx_pso_trace_window;

/* The open lookup. Renderer thread only. */
typedef struct {
    rsx_pso_trace_record rec;
    uint64_t mark;                     /* start of the current top-level stage */
    uint64_t inner;                    /* stage time added by inner hooks since mark */
    uint32_t stage;
    uint32_t inner_stage;              /* the stage of the last inner hook that added time */
} rsx_pso_trace_lookup;

static rsx_pso_trace_window s_pso_trace_window;
static rsx_pso_trace_lookup s_pso_trace_lookup, *s_pso_trace_current;
static rsx_pso_trace_record s_pso_trace_records[RSX_PSO_TRACE_RECORDS];
typedef struct { uint64_t hash; uint32_t index; } rsx_pso_trace_key;
static rsx_pso_trace_key s_pso_trace_keys[RSX_PSO_TRACE_KEYS];
static uint32_t s_pso_trace_key_count, s_pso_trace_windows;
static int s_pso_trace_on, s_pso_trace_window_open;
static int s_pso_trace_exit_hook;
static uint64_t s_pso_trace_total_lookups, s_pso_trace_total_dropped, s_pso_trace_total_records;
/* Worker stage. Only worker threads add; only the renderer thread reads. */
static _Atomic uint64_t s_pso_trace_worker_ns, s_pso_trace_worker_count;
static _Atomic uint64_t s_pso_trace_worker_max[RSX_PSO_TRACE_WORKERS];
static _Thread_local uint32_t s_pso_trace_thread_id;   /* its address names the thread */
static void rsx_pso_trace_finish(rsx_pso_trace_lookup* t, unsigned hit);

/* Only the exact value 1 turns the trace on. The backend init calls this
 * once, before the first frame. */
static void rsx_pso_trace_init(void)
{
    const char* e = rsx_env_once("RSX_PSO_STAGE_TRACE");
    s_pso_trace_on = e && !strcmp(e, "1") ? 1 : 0;
}

static void rsx_pso_trace_stage_add(rsx_pso_stage* s, uint64_t ns)
{
    s->count++; s->ns += ns;
    if (ns > s->max) s->max = ns;
}

static void rsx_pso_trace_window_close(void)
{
    static const char* const stage[RSX_PSO_STAGE_COUNT] =
        {"key", "translate", "disk", "fxc", "wait", "create", "publish", "worker"};
    static const char* const hit[RSX_PSO_HIT_COUNT] =
        {"warm", "neg", "bcache", "disk", "worker", "compile", "fail", "dup", "spec"};
    rsx_pso_trace_window* w = &s_pso_trace_window;
    uint64_t ns, count, end, max = 0;
    unsigned i;
    if (s_pso_trace_current) rsx_pso_trace_finish(s_pso_trace_current, RSX_PSO_HIT_FAIL);
    ns = atomic_load_explicit(&s_pso_trace_worker_ns, memory_order_acquire);
    count = atomic_load_explicit(&s_pso_trace_worker_count, memory_order_acquire);
    end = (uint64_t)RSX_PSO_TRACE_NOW_NS();
    w->stage[RSX_PSO_STAGE_WORKER].ns = ns - w->worker_ns;
    w->stage[RSX_PSO_STAGE_WORKER].count = count - w->worker_count;
    for (i = 0; i < RSX_PSO_TRACE_WORKERS; i++) {
        uint64_t seen = atomic_exchange_explicit(&s_pso_trace_worker_max[i], 0, memory_order_relaxed);
        if (seen > max) max = seen;
    }
    w->stage[RSX_PSO_STAGE_WORKER].max = max;
    for (i = 0; i < w->records; i++) {
        const rsx_pso_trace_record* r = &s_pso_trace_records[i];
        fprintf(stderr, "[PSOSTAGE] rec win=%u key=%u pass=%s hit=%s frame=%llu t_ms=%.3f"
                " key_ns=%llu translate_ns=%llu disk_ns=%llu fxc_ns=%llu wait_ns=%llu"
                " create_ns=%llu publish_ns=%llu creates=%u\n",
                w->number, r->key, r->pass ? "spec" : "final", hit[r->hit],
                (unsigned long long)w->frame, (double)r->start_ns / 1e6,
                (unsigned long long)r->ns[RSX_PSO_STAGE_KEY],
                (unsigned long long)r->ns[RSX_PSO_STAGE_TRANSLATE],
                (unsigned long long)r->ns[RSX_PSO_STAGE_DISK],
                (unsigned long long)r->ns[RSX_PSO_STAGE_FXC],
                (unsigned long long)r->ns[RSX_PSO_STAGE_WAIT],
                (unsigned long long)r->ns[RSX_PSO_STAGE_CREATE],
                (unsigned long long)r->ns[RSX_PSO_STAGE_PUBLISH], r->creates);
    }
    s_pso_trace_total_records += w->records;
    fprintf(stderr, "[PSOSTAGE] win=%u frame=%llu t_ms=%.3f end_ms=%.3f lookups=%llu"
            " warm=%llu neg=%llu bcache=%llu disk=%llu worker=%llu compile=%llu fail=%llu dup=%llu"
            " spec=%llu stores=%llu retries=%llu creates=%llu selects=%llu fallback=%llu spec_disk=%llu"
            " spec_queue=%llu records=%u dropped=%u",
            w->number, (unsigned long long)w->frame, (double)w->start_ns / 1e6, (double)end / 1e6,
            (unsigned long long)w->lookups,
            (unsigned long long)w->hit[RSX_PSO_HIT_WARM], (unsigned long long)w->hit[RSX_PSO_HIT_NEG],
            (unsigned long long)w->hit[RSX_PSO_HIT_BCACHE],
            (unsigned long long)w->hit[RSX_PSO_HIT_DISK], (unsigned long long)w->hit[RSX_PSO_HIT_WORKER],
            (unsigned long long)w->hit[RSX_PSO_HIT_COMPILE], (unsigned long long)w->hit[RSX_PSO_HIT_FAIL],
            (unsigned long long)w->hit[RSX_PSO_HIT_DUP], (unsigned long long)w->hit[RSX_PSO_HIT_SPEC],
            (unsigned long long)w->count[RSX_PSO_COUNT_STORES], (unsigned long long)w->count[RSX_PSO_COUNT_RETRIES],
            (unsigned long long)w->count[RSX_PSO_COUNT_CREATES], (unsigned long long)w->count[RSX_PSO_COUNT_SELECTS],
            (unsigned long long)w->count[RSX_PSO_COUNT_FALLBACKS],
            (unsigned long long)w->count[RSX_PSO_COUNT_SPECDISK],
            (unsigned long long)w->count[RSX_PSO_COUNT_SPECQUEUE], w->records, w->dropped);
    for (i = 0; i < RSX_PSO_STAGE_COUNT; i++)
        fprintf(stderr, " %s=%llu/%llu/%llu", stage[i], (unsigned long long)w->stage[i].count,
                (unsigned long long)w->stage[i].ns, (unsigned long long)w->stage[i].max);
    fputc('\n', stderr);
    s_pso_trace_window_open = 0;
}

static void rsx_pso_trace_exit(void)
{
    if (s_pso_trace_window_open) rsx_pso_trace_window_close();
    if (s_pso_trace_on)
        fprintf(stderr, "[PSOSTAGE] total windows=%u lookups=%llu records=%llu dropped=%llu\n",
                s_pso_trace_windows, (unsigned long long)s_pso_trace_total_lookups,
                (unsigned long long)s_pso_trace_total_records,
                (unsigned long long)s_pso_trace_total_dropped);
}

static void rsx_pso_trace_window_start(void)
{
    rsx_pso_trace_window* w = &s_pso_trace_window;
    memset(w, 0, sizeof *w);
    w->number = ++s_pso_trace_windows;
    w->frame = (uint64_t)RSX_PSO_TRACE_FRAME();
    w->start_ns = (uint64_t)RSX_PSO_TRACE_NOW_NS();
    w->worker_ns = atomic_load_explicit(&s_pso_trace_worker_ns, memory_order_acquire);
    w->worker_count = atomic_load_explicit(&s_pso_trace_worker_count, memory_order_acquire);
    s_pso_trace_window_open = 1;
    if (!s_pso_trace_exit_hook) { s_pso_trace_exit_hook = 1; atexit(rsx_pso_trace_exit); }
}

/* Starts one lookup. Returns NULL when the trace is off. */
static rsx_pso_trace_lookup* rsx_pso_trace_begin(int speculative)
{
    rsx_pso_trace_lookup* t = &s_pso_trace_lookup;
    rsx_pso_trace_window* w = &s_pso_trace_window;
    if (!s_pso_trace_on) return NULL;
    /* A lookup that returned before its answer is closed here as a failure. */
    if (s_pso_trace_current) rsx_pso_trace_finish(s_pso_trace_current, RSX_PSO_HIT_FAIL);
    /* One window per frame. A speculative lookup follows a final lookup only
     * in the next frame: a frame runs its speculative pass before the final
     * lookups. The frame column covers the frame without a speculative pass. */
    if (s_pso_trace_window_open &&
        (w->frame != (uint64_t)RSX_PSO_TRACE_FRAME() || (speculative && w->finals)))
        rsx_pso_trace_window_close();
    if (!s_pso_trace_window_open) rsx_pso_trace_window_start();
    memset(t, 0, sizeof *t);
    t->rec.hit = speculative ? RSX_PSO_HIT_SPEC : RSX_PSO_HIT_FAIL;
    t->rec.pass = speculative != 0;
    t->rec.start_ns = t->mark = (uint64_t)RSX_PSO_TRACE_NOW_NS();
    s_pso_trace_current = t;
    return t;
}

/* Charges the current top-level stage up to now, less what inner hooks charged. */
static void rsx_pso_trace_cut(rsx_pso_trace_lookup* t)
{
    uint64_t now = (uint64_t)RSX_PSO_TRACE_NOW_NS(), ns = now - t->mark - t->inner;
    t->rec.ns[t->stage] += ns;
    rsx_pso_trace_stage_add(&s_pso_trace_window.stage[t->stage], ns);
    t->mark = now; t->inner = 0;
}

static void rsx_pso_trace_finish(rsx_pso_trace_lookup* t, unsigned hit)
{
    rsx_pso_trace_window* w = &s_pso_trace_window;
    if (!t) return;
    rsx_pso_trace_cut(t);
    t->rec.hit = hit;
    w->lookups++; w->hit[hit]++; w->finals += !t->rec.pass;
    s_pso_trace_total_lookups++;
    /* Warm lookups are counted only. Every other lookup keeps one record. */
    if (hit != RSX_PSO_HIT_WARM && hit != RSX_PSO_HIT_NEG) {
        if (w->records < RSX_PSO_TRACE_RECORDS) s_pso_trace_records[w->records++] = t->rec;
        else { w->dropped++; s_pso_trace_total_dropped++; }
    }
    s_pso_trace_current = NULL;
}

/* A PSO cache hit ends the lookup in the key stage. */
static void rsx_pso_trace_warm(rsx_pso_trace_lookup* t, int negative)
{
    rsx_pso_trace_finish(t, negative ? RSX_PSO_HIT_NEG : RSX_PSO_HIT_WARM);
}

/* Names the open lookup by a sequential key index over the identity fields.
 * The identity itself is hashed and is never stored or printed. */
static void rsx_pso_trace_name(rsx_pso_trace_lookup* t, const uint64_t* identity, unsigned n)
{
    uint64_t h = 1469598103934665603ull;
    rsx_pso_trace_key* slot;
    unsigned i;
    if (!t) return;
    for (i = 0; i < n; i++) { h ^= identity[i]; h *= 1099511628211ull; }
    slot = &s_pso_trace_keys[h & (RSX_PSO_TRACE_KEYS - 1u)];
    if (slot->hash != h || !slot->index) { slot->hash = h; slot->index = ++s_pso_trace_key_count; }
    t->rec.key = slot->index;
}

/* A PSO cache miss: end the key stage, start the translation and name the key. */
static void rsx_pso_trace_miss(rsx_pso_trace_lookup* t, const uint64_t* identity, unsigned n)
{
    if (!t) return;
    rsx_pso_trace_cut(t);
    rsx_pso_trace_name(t, identity, n);
    t->stage = RSX_PSO_STAGE_TRANSLATE;
}

/* Ends the current top-level stage and starts the next one. */
static void rsx_pso_trace_enter(rsx_pso_trace_lookup* t, unsigned stage)
{
    if (!t) return;
    rsx_pso_trace_cut(t);
    t->stage = stage;
}

/* Ends a lookup that produced its answer (status from the provenance notes). */
static void rsx_pso_trace_end(rsx_pso_trace_lookup* t)
{
    if (!t) return;
    rsx_pso_trace_finish(t, t->rec.hit);
}

static void rsx_pso_trace_fail(rsx_pso_trace_lookup* t)
{
    rsx_pso_trace_finish(t, RSX_PSO_HIT_FAIL);
}

/* Provenance of the bytecode: sets the hit status of the open final lookup.
 * A speculative lookup keeps its SPEC status. */
static void rsx_pso_trace_note(unsigned hit)
{
    if (s_pso_trace_current && !s_pso_trace_current->rec.pass) s_pso_trace_current->rec.hit = hit;
}

/* Counts one event in the open window. */
static void rsx_pso_trace_count(unsigned counter)
{
    if (!s_pso_trace_window_open) return;
    s_pso_trace_window.count[counter]++;
    if (counter == RSX_PSO_COUNT_CREATES && s_pso_trace_current) s_pso_trace_current->rec.creates++;
}

/* Inner hooks: mark, call the slow stage, add. Only a lookup that is open is charged. */
static uint64_t rsx_pso_trace_mark(void)
{
    return s_pso_trace_current ? (uint64_t)RSX_PSO_TRACE_NOW_NS() : 0;
}

static void rsx_pso_trace_add(unsigned stage, uint64_t mark)
{
    rsx_pso_trace_lookup* t = s_pso_trace_current;
    uint64_t ns;
    if (!t) return;
    ns = (uint64_t)RSX_PSO_TRACE_NOW_NS() - mark;
    t->rec.ns[stage] += ns; t->inner += ns; t->inner_stage = stage;
    rsx_pso_trace_stage_add(&s_pso_trace_window.stage[stage], ns);
}

/* vp_select_draw_pso: one select per draw; fallback when no compiled PSO exists. */
static void rsx_pso_trace_select(int fallback)
{
    if (!s_pso_trace_on || !s_pso_trace_window_open) return;
    s_pso_trace_window.count[RSX_PSO_COUNT_SELECTS]++;
    s_pso_trace_window.count[RSX_PSO_COUNT_FALLBACKS] += fallback != 0;
}

/* The PSO window state for the fault record of the FIFO walker
 * (GCM_FIFO_FAULT=1, cellGcmSys.c gcm_fifo_fault). The fields go into text
 * (terminated, at most capacity bytes) and the return value is the frame
 * column of frames.csv. stage is the top-level stage of the open lookup;
 * inner is the stage of its last inner hook, so a lookup that waits for a
 * worker prints stage=key (disk lookup, worker wait and caller FXC run
 * inside the key stage). The fields print with the trace off too: then
 * trace=0, lookup=0 and the window fields are zero. The clock is read only
 * with the trace on, once, when a window or a lookup is open. The open
 * lookup belongs to the renderer thread; another thread reads it here for
 * the record only. */
static unsigned long long rsx_pso_trace_fault_text(char* text, size_t capacity)
{
    static const char* const stage[RSX_PSO_STAGE_COUNT] =
        {"key", "translate", "disk", "fxc", "wait", "create", "publish", "worker"};
    static const char* const hit[RSX_PSO_HIT_COUNT] =
        {"warm", "neg", "bcache", "disk", "worker", "compile", "fail", "dup", "spec"};
    const rsx_pso_trace_window* w = &s_pso_trace_window;
    const rsx_pso_trace_lookup* t = s_pso_trace_current;
    uint64_t now = s_pso_trace_on && (s_pso_trace_window_open || t) ? (uint64_t)RSX_PSO_TRACE_NOW_NS() : 0;
    snprintf(text, capacity, " trace=%d win=%u win_open=%d win_age_ms=%.3f lookup=%d pass=%s key=%u"
             " hit=%s stage=%s inner=%s lookup_age_ms=%.3f lookups=%llu records=%u dropped=%u",
             s_pso_trace_on, w->number, s_pso_trace_window_open, (double)(now - w->start_ns) / 1e6,
             t != NULL, t && t->rec.pass ? "spec" : "final", t ? t->rec.key : 0u,
             hit[t ? t->rec.hit : RSX_PSO_HIT_FAIL], stage[t ? t->stage : RSX_PSO_STAGE_KEY],
             stage[t ? t->inner_stage : RSX_PSO_STAGE_KEY],
             t ? (double)(now - t->rec.start_ns) / 1e6 : 0.0,
             (unsigned long long)w->lookups, w->records, w->dropped);
    return RSX_PSO_TRACE_FRAME();
}

/* Worker hooks: run on worker threads. */
static uint64_t rsx_pso_trace_worker_mark(void)
{
    return s_pso_trace_on ? (uint64_t)RSX_PSO_TRACE_NOW_NS() : 0;
}

static void rsx_pso_trace_worker(uint64_t mark)
{
    uint64_t ns, seen;
    unsigned slot;
    if (!s_pso_trace_on) return;
    ns = (uint64_t)RSX_PSO_TRACE_NOW_NS() - mark;
    atomic_fetch_add_explicit(&s_pso_trace_worker_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&s_pso_trace_worker_count, 1, memory_order_relaxed);
    slot = (unsigned)((((uintptr_t)&s_pso_trace_thread_id >> 4) * 2654435761u) >> 28) & (RSX_PSO_TRACE_WORKERS - 1u);
    seen = atomic_load_explicit(&s_pso_trace_worker_max[slot], memory_order_relaxed);
    while (ns > seen &&
           !atomic_compare_exchange_weak_explicit(&s_pso_trace_worker_max[slot], &seen, ns,
                                                  memory_order_relaxed, memory_order_relaxed)) {}
}
#endif
