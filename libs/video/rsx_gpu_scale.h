/* Completion-time model of a slower GPU (RSX_GPU_SCALE=<float>).
 *
 * A user session cannot slow the host GPU. The backend measures each command
 * list and lets the RSX thread wait, where a slower GPU would block it, until
 * the modeled completion of the work that wait covers. A batch is ready at
 * submit + GPU ms * scale: first from the mean of the last four measured
 * batches, then from its own measurement. A ready time never moves earlier,
 * so a wait that already passed stays passed. Each swap chain buffer keeps
 * the ready time of its last batch, and a chain of N buffers holds the N-th
 * present until the batch presented N-1 presents ago is done.
 *
 * Pure arithmetic on the ticks of one clock. The backend owns the queries,
 * the fence and the timer; it reads a pair only after its fence target
 * completes, so a slot frees at collect and never before. No D3D12, no
 * Win32, no clock: a plain C check drives every function. */
#ifndef RSX_GPU_SCALE_H
#define RSX_GPU_SCALE_H
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RSX_GPU_SCALE_SLOTS 4u      /* measured batches before the first pair is read */
#define RSX_GPU_SCALE_FRAMES 8u     /* one ready time per swap chain buffer, at most this many */
#define RSX_GPU_SCALE_NONE 0xFFu    /* no slot: the ring is full, or the model is off */

typedef struct {
    uint64_t seq;       /* take order */
    uint64_t target;    /* fence value once submitted; 0 while the list is still recorded */
    uint64_t submit;    /* tick after ExecuteCommandLists */
    double ms;          /* measured host GPU time, set by collect */
    unsigned frame;     /* swap chain buffer the batch targets */
} rsx_gpu_scale_batch;

typedef struct {
    double scale;                   /* host GPU time multiplier, greater than 1 */
    uint64_t ticks;                 /* clock ticks per second */
    unsigned frames;                /* buffer count of the swap chain */
    unsigned history;               /* presents that block one present: frames - 1 */
    rsx_gpu_scale_batch batch[RSX_GPU_SCALE_SLOTS];
    uint64_t next_seq;
    uint64_t ready[RSX_GPU_SCALE_FRAMES];     /* completion tick of each buffer's last batch */
    double recent[4];                          /* last four measured GPU ms */
    unsigned recent_n, recent_i;
    unsigned presented[RSX_GPU_SCALE_FRAMES];  /* buffer of each present, oldest first */
    uint64_t presents;
    uint64_t batches;               /* per-second report */
    double measured_ms, waited_ms;
} rsx_gpu_scale;

/* 1 on, 0 off (unset, empty, 1, 1.0), -1 refused: no decimal float > 1 in the
 * text. Surrounding blanks and an exponent are part of the number. A hex
 * float is not a decimal one. */
static int rsx_gpu_scale_parse(const char* text, double* scale)
{
    char* end;
    double v;
    *scale = 1.0;
    if (!text) return 0;
    if (!*text) return 0;
    while (*text == ' ' || *text == '\t') text++;   /* strtod would also take a hex float */
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) return -1;
    v = strtod(text, &end);
    while (*end == ' ' || *end == '\t') end++;
    if (end == text || *end || !isfinite(v) || v < 1.0) return -1;
    if (v == 1.0) return 0;
    *scale = v;
    return 1;
}

static void rsx_gpu_scale_init(rsx_gpu_scale* g, double scale, uint64_t ticks, unsigned frames)
{
    memset(g, 0, sizeof *g);
    g->scale = scale > 1.0 ? scale : 1.0;
    g->ticks = ticks ? ticks : 1;
    g->frames = frames >= 1u && frames <= RSX_GPU_SCALE_FRAMES ? frames : 1u;
    g->history = g->frames - 1u;
    g->next_seq = 1;
}

/* Host GPU ms as ticks of modeled time. Clamped so submit + delay never wraps. */
static uint64_t rsx_gpu_scale_delay(const rsx_gpu_scale* g, double ms)
{
    double t = ms * g->scale * (double)g->ticks / 1000.0;
    if (!(t > 0.0)) return 0;       /* NaN, negative or zero */
    if (t >= 9.0e18) t = 9.0e18;
    return (uint64_t)(t + 0.5);
}

/* Mean of the last four measured batches; 0 before the first measurement. */
static double rsx_gpu_scale_estimate(const rsx_gpu_scale* g)
{
    double sum = 0.0;
    for (unsigned i = 0; i < g->recent_n; i++) sum += g->recent[i];
    return g->recent_n ? sum / (double)g->recent_n : 0.0;
}

static void rsx_gpu_scale_ready(rsx_gpu_scale* g, unsigned frame, uint64_t submit, uint64_t delay)
{
    uint64_t ready = delay > UINT64_MAX - submit ? UINT64_MAX : submit + delay;
    if (ready > g->ready[frame]) g->ready[frame] = ready;   /* later only */
}

/* Reserves a slot for the command list that is about to be recorded. */
static unsigned rsx_gpu_scale_take(rsx_gpu_scale* g)
{
    for (unsigned i = 0; i < RSX_GPU_SCALE_SLOTS; i++) {
        rsx_gpu_scale_batch* b = &g->batch[i];
        if (b->seq) continue;
        b->seq = g->next_seq++; b->target = 0; b->submit = 0; b->ms = 0.0; b->frame = 0;
        return i;
    }
    return RSX_GPU_SCALE_NONE;
}

/* The submitted batch that completes first, or RSX_GPU_SCALE_NONE. A command
 * queue completes in order, so it has the oldest fence target. */
static unsigned rsx_gpu_scale_oldest(const rsx_gpu_scale* g)
{
    unsigned best = RSX_GPU_SCALE_NONE;
    for (unsigned i = 0; i < RSX_GPU_SCALE_SLOTS; i++)
        if (g->batch[i].target &&
            (best == RSX_GPU_SCALE_NONE || g->batch[i].target < g->batch[best].target)) best = i;
    return best;
}

static void rsx_gpu_scale_submit(rsx_gpu_scale* g, unsigned slot, uint64_t target,
                                 uint64_t tick, unsigned frame)
{
    rsx_gpu_scale_batch* b = &g->batch[slot];
    b->target = target; b->submit = tick;
    b->frame = frame < g->frames ? frame : 0u;
    g->batches++;
    rsx_gpu_scale_ready(g, b->frame, tick, rsx_gpu_scale_delay(g, rsx_gpu_scale_estimate(g)));
}

/* The fence target of `slot` completed and its pair was read: the measured
 * time replaces the estimate and the slot is free again. */
static void rsx_gpu_scale_collect(rsx_gpu_scale* g, unsigned slot, double ms)
{
    rsx_gpu_scale_batch* b = &g->batch[slot];
    if (!(ms > 0.0)) ms = 0.0;      /* NaN or negative */
    b->ms = ms;
    rsx_gpu_scale_ready(g, b->frame, b->submit, rsx_gpu_scale_delay(g, ms));
    g->recent[g->recent_i] = ms; g->recent_i = (g->recent_i + 1u) % 4u;
    if (g->recent_n < 4u) g->recent_n++;
    g->measured_ms += ms;
    b->seq = 0; b->target = 0;
}

/* Ticks until the last batch of buffer `frame` is ready; 0 once it is. */
static uint64_t rsx_gpu_scale_due(const rsx_gpu_scale* g, unsigned frame, uint64_t now)
{
    uint64_t ready = frame < g->frames ? g->ready[frame] : 0u;
    return ready > now ? ready - now : 0u;
}

/* Ticks until every batch is ready: the wait of a queue drain. */
static uint64_t rsx_gpu_scale_due_all(const rsx_gpu_scale* g, uint64_t now)
{
    uint64_t due = 0u;
    for (unsigned f = 0; f < g->frames; f++) {
        uint64_t d = rsx_gpu_scale_due(g, f, now);
        if (d > due) due = d;
    }
    return due;
}

/* Ticks until the batch presented N-1 presents ago is ready. The first N-1
 * presents of a chain with N buffers do not block. */
static uint64_t rsx_gpu_scale_present_due(const rsx_gpu_scale* g, uint64_t now)
{
    if (!g->history || g->presents < g->history) return 0u;
    return rsx_gpu_scale_due(g, g->presented[g->presents % g->history], now);
}

static void rsx_gpu_scale_presented(rsx_gpu_scale* g, unsigned frame)
{
    if (g->history) g->presented[g->presents % g->history] = frame < g->frames ? frame : 0u;
    g->presents++;
}

static void rsx_gpu_scale_waited(rsx_gpu_scale* g, double ms)
{
    g->waited_ms += ms;
}

/* Starts the per-second report over; the estimate and the ready times stay. */
static void rsx_gpu_scale_report_reset(rsx_gpu_scale* g)
{
    g->batches = 0; g->measured_ms = 0.0; g->waited_ms = 0.0;
}
#endif
