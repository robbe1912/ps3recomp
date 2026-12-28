/* Bounded record of the submission, fence and flip path of the renderer.
 *
 * RSX_CHAIN_RECORD=N (1..64) writes one row per batch to rsx_chain.csv, next
 * to the RSX_PHASE_CSV path. A row joins the batch row of rsx_phases.csv by
 * frame and t_ms. RSX_CHAIN_ARM_FILE names a marker file: the record starts
 * at the first batch after the marker exists. Without a marker it starts at
 * the first batch. The default 0 is off.
 *
 * RSX_CHAIN_FRAMES=K (1..32, default 5) selects the batches: the record
 * keeps the first K complete fresh frames after the crowded start of the arm
 * (one second). A fresh frame is the set of the batches after a presenting
 * batch up to the next presenting batch. The frame that crosses the arm is
 * not kept. Every batch of a kept frame has its row, and the ordered runs of
 * its records go to rsx_budget.csv. A frame that does not fit a table is
 * dropped whole and counted. K = 0 keeps the first N batches, as before.
 *
 * Off, a hook is one test of the state of the record. It reads no clock and
 * does no I/O. On, a hook reads the clock inside the recorded batches. The
 * rows live in a fixed array. In the mode K = 0 the batches after the bound
 * count as dropped and read no clock. The file is written when the last row
 * arrives, so a run that is stopped keeps its rows. The close site writes it
 * again when batches followed the bound. With K > 0 the chain file is
 * written at the end of every kept frame.
 *
 * A row holds times, the batch number and the thread id only: no guest
 * address, no pointer, no path. A run row holds the guest offsets of the
 * targets and of the sampled surfaces of the run.
 *
 * Two seams for the test of the fork: RSX_CHAIN_CLOCK names the clock, and
 * RSX_CHAIN_ON(c) is the switch state. The test defines the state as 0 and
 * shows that the object of a hooked function then has no clock call.
 *
 * One thread runs every hook: the command loop calls the draw callbacks and
 * the present callback, and the present callback runs the batch. The state
 * is plain. */
#ifndef RSX_CHAIN_RECORD_H
#define RSX_CHAIN_RECORD_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RSX_CHAIN_RECORD_MAX 64
#define RSX_CHAIN_PATH_MAX 512
#ifndef RSX_CHAIN_PRESENTS
#define RSX_CHAIN_PRESENTS rsx_fps_stats_presents   /* the present counter of frames.csv */
#endif
#define RSX_CHAIN_FRAMES_MAX 32
#define RSX_CHAIN_FRAMES_DEFAULT 5
#define RSX_CHAIN_CROWD_S 1.0        /* the crowded start after the arm, in seconds */
#define RSX_CHAIN_RUNS_MAX 1024      /* ordered runs of one kept frame */
#define RSX_CHAIN_SAMPLES_MAX 8      /* sampled surfaces that one run names */
#define RSX_CHAIN_RECS_MAX 8192      /* records of one window, with their times */
#define RSX_CHAIN_TARGET_SLOTS 4096  /* targets of the runs of one frame, by hash */

#ifndef RSX_CHAIN_CLOCK
#define RSX_CHAIN_CLOCK perf_now   /* seconds */
#endif

#ifndef RSX_CHAIN_ON
#define RSX_CHAIN_ON(c) ((c)->on)
#endif

/* RSX_CHAIN_STAGES=1 adds the stage record to the chain record (default 0:
 * off). The time inside each draw callback of a recorded batch then goes to
 * one of seven stages, by the hooks of the backend at the stage boundaries
 * of its draw callbacks. The stages are exclusive: their sum is the time
 * inside the callbacks of the batch (callback_ms). A conversion outside a
 * draw callback is not in the record: the join of the native shadow pass
 * uploads between two callbacks, and between_ms holds its time.
 *   head      the start of the callback: the guards, the program lookup, the
 *             vertex layout and the capacity check
 *   vertex    the lookup in the vertex cache and the ring upload of a draw
 *             that bypasses the cache
 *   fill      the conversion of a cache miss inside a callback (decode and
 *             copy of the guest vertices and indices); it is inside the
 *             vertex stage and the vertex stage does not count it
 *   record    the fields, the textures and the target of a new record
 *   capture   the CPU surface capture of the record
 *   merge     the tests that decide whether the draw joins the previous
 *             record, and the join itself
 *   slot      the constant slots of the new record
 * Three counters come with the times: draws (the callbacks of the batch),
 * records (the callbacks that add a record) and fills (the conversions
 * inside the callbacks).
 * draws minus records counts the callbacks that join a record or emit
 * nothing.
 * Off, a stage hook is one test of the state of the record: no clock call
 * and no counter. On, a stage hook reads the clock once inside a recorded
 * batch. The command decode of the FIFO walker is not a stage: it runs
 * between the callbacks, and between_ms holds it. */
#define RSX_CHAIN_STAGE_N 7
enum { RSX_CHAIN_S_HEAD, RSX_CHAIN_S_VERTEX, RSX_CHAIN_S_FILL, RSX_CHAIN_S_RECORD,
       RSX_CHAIN_S_CAPTURE, RSX_CHAIN_S_MERGE, RSX_CHAIN_S_SLOT };

#ifndef RSX_CHAIN_STAGES
#define RSX_CHAIN_STAGES(c) ((c)->stages)
#endif

/* The columns of round 1 come first. The columns of round 2 are the last
 * four. frame is the batch number, the name of round 1. win is the same
 * number: the window of the render_frame calls. presents is the present
 * counter when the batch opens: the frame column of frames.csv, the same
 * for every batch of a frame. The Present of the batch adds one to the
 * counter after the read, so the row of a presenting batch names the frame
 * it closes.
 * callback_ms is the time inside the draw callbacks of the window.
 * between_ms is the time from the end of one callback to the start of the
 * next, the end of the previous batch included. */
#define RSX_CHAIN_HEADER "frame,tid,t_ms,presented,close_ms,execute_ms,present_wait_ms," \
    "present_ms,stamp_after_present_ms,signal_ms,fence_waited,fence_wait_ms,win,presents," \
    "callback_ms,between_ms"
/* The ten cells that RSX_CHAIN_STAGES adds at the end of the header and of
 * every row: seven times in ms, then draws, records and fills. A row without
 * the callback times prints `-` in all ten. */
#define RSX_CHAIN_STAGE_HEADER "head_ms,vertex_ms,fill_ms,record_ms,capture_ms,merge_ms,slot_ms," \
    "draws,records,fills"

/* One row per ordered run of the kept frames. frame is the present counter
 * of the fresh frame. win is the batch of the run. run is the position of
 * the run in its batch. rt0..h are the key of the pass table of rsx_pass.csv.
 * draws counts the records of the run. barriers counts the transitions of
 * offscreen targets before the first record of the run. samples names the
 * sampled surfaces of the records, distinct, by raw guest offset, read of a
 * target of an earlier run of the frame first. sample_extra counts the
 * bindings that the row does not name. */
#define RSX_CHAIN_BUDGET_FILE "rsx_budget.csv"
#define RSX_CHAIN_BUDGET_HEADER "frame,win,run,rt0,rt1,rt2,rt3,zeta,w,h,draws,verts,barriers," \
    "capture_ms,prep_ms,replay_ms,samples,sample_extra"

typedef struct {
    unsigned long long frame;     /* the batch number of rsx_phases.csv */
    unsigned long tid;
    double t_ms;                  /* the batch stamp of rsx_phases.csv */
    int presented;
    double close_ms, execute_ms;
    double present_wait_ms, present_ms, stamp_after_present_ms;
    double signal_ms, fence_wait_ms;
    int fence_waited;
    unsigned long long presents;  /* the present counter when the batch opened: the frame id */
    double callback_ms, between_ms;
    int captured;                 /* 0 when the draw callbacks of the batch ran before the record collected */
    double stage_ms[RSX_CHAIN_STAGE_N];   /* RSX_CHAIN_STAGES: the time of each stage inside the callbacks */
    unsigned stage_draws, stage_records, stage_fills;
} rsx_chain_row;

typedef struct {
    unsigned int rt0, rt1, rt2, rt3, zeta, w, h;
    float capture, prep, replay;
    unsigned int draws, verts, barriers;
    unsigned short window;        /* the position of the batch of the run in the frame */
    unsigned short index;         /* the position of the run in its batch */
    unsigned short extra;
    unsigned char samples_n, reads;
    unsigned int samples[RSX_CHAIN_SAMPLES_MAX];
} rsx_chain_run;

typedef struct {
    int on;                       /* 0 off, else the number of rows */
    int armed, live, count, written;
    unsigned long long dropped, footer_dropped;
    double mark;
    rsx_chain_row row;            /* the batch in progress */
    rsx_chain_row rows[RSX_CHAIN_RECORD_MAX];
    char path[RSX_CHAIN_PATH_MAX], marker[RSX_CHAIN_PATH_MAX];
    /* The frame mode. */
    int frames;                   /* RSX_CHAIN_FRAMES: 0 keeps batches, else whole frames */
    int collect;                  /* 1 while the draw callbacks of a recorded batch run */
    int open;                     /* 1 while the batches of a frame are recorded */
    int kept, dropped_frames, stopped, footer_partial;
    int window_n, window_first, run_n, run_base, rec_high;
    double go;                    /* the clock at the arm */
    double capture_stamp;
    double callback_mark, callback_end, replay_end, replay_stamp;
    double callback_ms, between_ms;   /* the draw callbacks of the batch to come */
    /* The stage record. */
    int stages;                   /* RSX_CHAIN_STAGES: 0 off, 1 on; needs the record */
    double stage_ms[RSX_CHAIN_STAGE_N];   /* the stages of the callbacks of the batch to come */
    unsigned stage_draws, stage_records, stage_fills;
    double completed_ms[RSX_CHAIN_STAGE_N]; /* snapshot before the active draw */
    unsigned completed_fills;
    unsigned stage_count;         /* the number of records when the callback in progress began */
    int stage_cur;                /* the stage in progress */
    double stage_mark;            /* the clock at the start of the stage in progress */
    double stage_fill_mark;       /* the clock at the start of the conversion in progress */
    int stage_fill;               /* 1 while a conversion runs inside the vertex stage */
    int stage_open;               /* 1 while a draw callback runs: a conversion outside it is not in the record */
    unsigned long long presents;  /* the frame id of the closed frame: the counter when its presenting batch opened */
    rsx_chain_run run;            /* the run in progress */
    rsx_chain_run runs[RSX_CHAIN_RUNS_MAX];
    float rec_capture[RSX_CHAIN_RECS_MAX], rec_prep[RSX_CHAIN_RECS_MAX];
    unsigned int targets[RSX_CHAIN_TARGET_SLOTS];
    char budget[RSX_CHAIN_PATH_MAX];
} rsx_chain_record;

static inline void rsx_chain_write(rsx_chain_record* c)
{
    FILE* f = fopen(c->path, "w");
    if (!f) {
        fprintf(stderr, "[rsxchain] cannot open %s\n", c->path);
        return;                   /* the rows stay in memory */
    }
    fprintf(f, RSX_CHAIN_HEADER "%s\n", c->stages ? "," RSX_CHAIN_STAGE_HEADER : "");
    for (int i = 0; i < c->count; ++i) {
        const rsx_chain_row* r = &c->rows[i];
        fprintf(f, "%llu,%lu,%.3f,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%llu,%llu,",
            r->frame, r->tid, r->t_ms, r->presented, r->close_ms, r->execute_ms,
            r->present_wait_ms, r->present_ms, r->stamp_after_present_ms, r->signal_ms,
            r->fence_waited, r->fence_wait_ms, r->frame, r->presents);
        if (r->captured) {
            fprintf(f, "%.3f,%.3f", r->callback_ms, r->between_ms);
            if (c->stages) {
                for (int s = 0; s < RSX_CHAIN_STAGE_N; ++s) fprintf(f, ",%.3f", r->stage_ms[s]);
                fprintf(f, ",%u,%u,%u", r->stage_draws, r->stage_records, r->stage_fills);
            }
            fputc('\n', f);
        } else {
            /* no callback time: `-` in the two cells, and in the ten cells of the stage record */
            fprintf(f, "-,-%s\n", c->stages ? ",-,-,-,-,-,-,-,-,-,-" : "");
        }
    }
    fprintf(f, "# rows=%d dropped=%llu", c->count, c->dropped);
    if (c->frames)
        fprintf(f, " frames=%d dropped_frames=%d partial=%d", c->kept, c->dropped_frames, c->open);
    fprintf(f, "\n");
    fclose(f);
    c->written = c->count;
    c->footer_dropped = c->dropped;
    c->footer_partial = c->open;
}

/* 0 when the record is off, or when N is 1..64 with a RSX_PHASE_CSV path.
 * -1 when the value, a path or the marker name is refused. The caller stops
 * the run on -1. */
static inline int rsx_chain_configure(rsx_chain_record* c, const char* value,
                               const char* phases, const char* marker)
{
    char* end;
    long n = 0;
    memset(c, 0, sizeof *c);
    if (value && *value) {
        n = strtol(value, &end, 10);
        if (*end || n < 0 || n > RSX_CHAIN_RECORD_MAX) return -1;
    }
    c->written = -1;
    if (!n) return 0;
    if (!phases || !*phases) return -1;
    const char* slash = strrchr(phases, '/');
    const char* back = strrchr(phases, '\\');
    if (back > slash) slash = back;
    size_t dir = slash ? (size_t)(slash - phases) + 1 : 0;
    if (dir + sizeof "rsx_chain.csv" > sizeof c->path) return -1;
    memcpy(c->path, phases, dir);
    memcpy(c->path + dir, "rsx_chain.csv", sizeof "rsx_chain.csv");
    if (marker && *marker) {
        size_t size = strlen(marker) + 1;
        if (size > sizeof c->marker) return -1;
        memcpy(c->marker, marker, size);
    }
    c->on = (int)n;
    return 0;
}

/* RSX_CHAIN_STAGES: 0 or 1, off when the value is empty. -1 when the value
 * is refused, and when the stage record is on without the record. Call it
 * after rsx_chain_configure. */
static inline int rsx_chain_stages(rsx_chain_record* c, const char* value)
{
    long n = 0;
    char* end;
    if (value && *value) {
        n = strtol(value, &end, 10);
        if (*end || n < 0 || n > 1) return -1;
    }
    if (n && !RSX_CHAIN_ON(c)) return -1;
    c->stages = (int)n;
    return 0;
}

/* RSX_CHAIN_FRAMES: 0..32, the default when the value is empty. -1 when the
 * value is refused or the record is off. Call it after rsx_chain_configure. */
static inline int rsx_chain_retain(rsx_chain_record* c, const char* value)
{
    long n = RSX_CHAIN_FRAMES_DEFAULT;
    char* end;
    if (value && *value) {
        n = strtol(value, &end, 10);
        if (*end || n < 0 || n > RSX_CHAIN_FRAMES_MAX) return -1;
    }
    /* The record off: no frame count, or 0, is accepted; a count above 0 needs the record. */
    if (!RSX_CHAIN_ON(c)) return (value && *value && n) ? -1 : 0;
    size_t dir = strlen(c->path) - (sizeof "rsx_chain.csv" - 1);
    if (dir + sizeof RSX_CHAIN_BUDGET_FILE > sizeof c->budget) return -1;
    memcpy(c->budget, c->path, dir);
    memcpy(c->budget + dir, RSX_CHAIN_BUDGET_FILE, sizeof RSX_CHAIN_BUDGET_FILE);
    c->frames = (int)n;
    return 0;
}

/* The frame in progress is lost whole: its rows leave the table, the record
 * stops, and the chain file gets the final counts. */
static inline void rsx_chain_frame_drop(rsx_chain_record* c, const char* reason)
{
    c->count = c->window_first;
    c->dropped += (unsigned long long)c->window_n;
    c->dropped_frames++;
    c->open = c->collect = c->live = 0;
    c->stopped = 1;
    fprintf(stderr, "[rsxchain] frame dropped: %s\n", reason);
    rsx_chain_write(c);
}

static inline void rsx_chain_resume_callbacks(rsx_chain_record* c)
{
    c->callback_mark = c->callback_end = RSX_CHAIN_CLOCK();
    if (RSX_CHAIN_STAGES(c) && c->stage_open) {
        /* A draw flushed the full batch. Only its suffix belongs to the new batch. */
        c->stage_mark = c->callback_mark;
        c->stage_count = 0;
        c->stage_draws = 1;
        c->stage_fill_mark = c->callback_mark;
        memset(c->completed_ms, 0, sizeof c->completed_ms);
        c->completed_fills = 0;
    }
}

static inline void rsx_chain_frame_open(rsx_chain_record* c)
{
    c->open = 1;
    c->collect = 1;
    c->window_first = c->count;
    c->window_n = 0;
    c->run_n = 0;
    memset(c->targets, 0, sizeof c->targets);
    memset(&c->run, 0, sizeof c->run);
    rsx_chain_resume_callbacks(c);
}

/* Opens the row of a batch. One call per batch, before the first hook. */
static inline void rsx_chain_batch_begin(rsx_chain_record* c)
{
    c->live = 0;
    if (!RSX_CHAIN_ON(c) || c->stopped) return;
    if (!c->armed) {
        if (c->marker[0]) {
            FILE* f = fopen(c->marker, "rb");
            if (!f) return;
            fclose(f);
        }
        c->armed = 1;
        c->go = RSX_CHAIN_CLOCK();
    }
    if (!c->frames) {
        if (c->count >= RSX_CHAIN_ON(c)) { c->dropped++; return; }
    } else {
        if (!c->open) return;
        if (c->count >= RSX_CHAIN_ON(c)) { rsx_chain_frame_drop(c, "the row table is full"); return; }
    }
    /* A draw can flush the preceding batch synchronously. Split its CPU
     * interval at the flush. The prefix has no completed draw record yet. */
    /* Time after the last completed callback stays in the production
     * gap. It cannot be assigned to any draw in this batch. */
    memset(&c->row, 0, sizeof c->row);
    c->row.callback_ms = c->callback_ms;
    c->row.between_ms = c->between_ms;
    c->row.captured = c->collect;
    c->callback_ms = c->between_ms = 0.0;
    if (RSX_CHAIN_STAGES(c)) {
        /* The stages and the counters of the callbacks before this batch go to its row. */
        memcpy(c->row.stage_ms, c->stage_open ? c->completed_ms : c->stage_ms, sizeof c->row.stage_ms);
        c->row.stage_draws = c->stage_draws - (c->stage_open && c->stage_draws ? 1u : 0u);
        c->row.stage_records = c->stage_records;
        c->row.stage_fills = c->stage_open ? c->completed_fills : c->stage_fills;
        memset(c->stage_ms, 0, sizeof c->stage_ms);
        c->stage_draws = c->stage_records = c->stage_fills = 0;
    }
    c->live = 1;
    c->replay_end = c->replay_stamp = 0.0;
    c->run_base = c->run_n;
    c->row.presents = RSX_CHAIN_PRESENTS();   /* the frame id: read before the Present of the batch */
}

static inline void rsx_chain_mark(rsx_chain_record* c)
{
    if (c->live) c->mark = RSX_CHAIN_CLOCK();
}

/* Adds the time since the mark to one column of the open row. */
static inline void rsx_chain_span(rsx_chain_record* c, double* ms)
{
    if (c->live) *ms += (RSX_CHAIN_CLOCK() - c->mark) * 1000.0;
}

/* Sets one flag of the open row. */
static inline void rsx_chain_note(rsx_chain_record* c, int* flag)
{
    if (c->live) *flag = 1;
}

/* Start of a draw callback. The record collects while the callbacks of a
 * recorded batch run: they run before the batch, after the previous batch.
 * `count` is the number of records before the callback: with the stage
 * record, the end of the callback counts a record when the number grew. */
static inline void rsx_chain_callback_begin(rsx_chain_record* c, unsigned count)
{
    if (!RSX_CHAIN_ON(c)) return;
    c->capture_stamp = 0.0;
    if (c->collect) c->callback_mark = RSX_CHAIN_CLOCK();
    if (RSX_CHAIN_STAGES(c) && !c->collect) {
        c->stage_open = 1;
        c->stage_cur = RSX_CHAIN_S_HEAD;
        c->stage_fill = 0;
    }
    if (RSX_CHAIN_ON(c) && RSX_CHAIN_STAGES(c) && c->collect) {
        c->stage_cur = RSX_CHAIN_S_HEAD;
        c->stage_mark = c->callback_mark;   /* the same reading as the callback: no second clock call */
        memcpy(c->completed_ms, c->stage_ms, sizeof c->completed_ms);
        c->completed_fills = c->stage_fills;
        c->stage_count = count;
        c->stage_draws++;
        c->stage_fill = 0;
        c->stage_open = 1;
    }
}

/* A stage boundary of the draw callback in progress: the time since the last
 * boundary goes to the stage that ends here, and the stage `stage` starts.
 * The backend calls it at the stage boundaries of its draw callbacks. */
static inline void rsx_chain_stage(rsx_chain_record* c, int stage)
{
    if (RSX_CHAIN_ON(c) && RSX_CHAIN_STAGES(c) && c->collect) {
        const double now = RSX_CHAIN_CLOCK();
        c->stage_ms[c->stage_cur] += (now - c->stage_mark) * 1000.0;
        c->stage_cur = stage;
        c->stage_mark = now;
    }
}

/* The record takes a conversion only inside a draw callback. The join of the
 * native shadow pass uploads between two callbacks: that conversion changes
 * no state, reads no clock and counts no fill, and between_ms holds its
 * time. */
static inline int rsx_chain_stage_fill_on(const rsx_chain_record* c)
{
    return RSX_CHAIN_ON(c) && RSX_CHAIN_STAGES(c) && c->collect && c->stage_open;
}

/* A conversion starts inside the vertex stage (a miss of the vertex cache):
 * its time goes to the fill stage and the vertex stage does not count it.
 * The backend calls rsx_chain_stage_fill_end at the end of the conversion. */
static inline void rsx_chain_stage_fill_begin(rsx_chain_record* c)
{
    if (rsx_chain_stage_fill_on(c)) {
        c->stage_fill = 1;
        c->stage_fill_mark = RSX_CHAIN_CLOCK();
    }
}

static inline void rsx_chain_stage_fill_end(rsx_chain_record* c)
{
    if (rsx_chain_stage_fill_on(c) && c->stage_fill) {
        const double now = RSX_CHAIN_CLOCK();
        c->stage_ms[RSX_CHAIN_S_FILL] += (now - c->stage_fill_mark) * 1000.0;
        /* The stage in progress started before the conversion: it skips the time of it. */
        c->stage_mark += now - c->stage_fill_mark;
        c->stage_fill = 0;
        c->stage_fills++;
    }
}

/* End of a draw callback. `count` is the number of records after the
 * callback; the time goes to the last record, as the pass timer does. */
static inline void rsx_chain_callback_end(rsx_chain_record* c, unsigned count)
{
    if (!RSX_CHAIN_ON(c)) return;
    if (RSX_CHAIN_STAGES(c)) c->stage_open = 0;   /* no callback is open on any path below */
    if (!c->collect) return;
    const double now = c->capture_stamp > 0.0 ? c->capture_stamp : RSX_CHAIN_CLOCK();
    const double inside = (now - c->callback_mark) * 1000.0;
    c->callback_ms += inside;
    c->between_ms += (c->callback_mark - c->callback_end) * 1000.0;
    c->callback_end = now;
    if (RSX_CHAIN_STAGES(c)) {
        /* The callback ends in a stage: its part goes there. A number of records that grew names a new record. */
        c->stage_ms[c->stage_cur] += (now - c->stage_mark) * 1000.0;
        if (count > c->stage_count) c->stage_records++;
    }
    if (!count) return;
    if (count > RSX_CHAIN_RECS_MAX) { rsx_chain_frame_drop(c, "a batch has too many records"); return; }
    c->rec_capture[count - 1] += (float)inside;
    if ((int)count > c->rec_high) c->rec_high = (int)count;
}

/* Preparation time of one record of the open batch: the prep loop of the
 * backend, in seconds. */
static inline void rsx_chain_prep(rsx_chain_record* c, unsigned rec, double seconds)
{
    if (RSX_CHAIN_ON(c) && c->live && c->frames && rec < RSX_CHAIN_RECS_MAX)
        c->rec_prep[rec] += (float)(seconds * 1000.0);
}

static inline unsigned rsx_chain_target_slot(unsigned off)
{
    return (off * 2654435761u) >> 20 & (RSX_CHAIN_TARGET_SLOTS - 1u);
}

/* Adds a sampled surface of the run in progress. A read of a target of an
 * earlier run of the frame takes a cell before a surface that is not one. */
static inline void rsx_chain_sample_add(rsx_chain_record* c, unsigned off)
{
    rsx_chain_run* r = &c->run;
    for (unsigned i = 0; i < r->samples_n; ++i) if (r->samples[i] == off) return;
    const unsigned read = off && c->targets[rsx_chain_target_slot(off)] == off;
    if (r->samples_n < RSX_CHAIN_SAMPLES_MAX) {
        r->samples[r->samples_n] = off;
        r->reads |= (unsigned char)(read << r->samples_n);
        r->samples_n++;
        return;
    }
    r->extra++;
    if (!read) return;
    for (unsigned i = RSX_CHAIN_SAMPLES_MAX; i-- > 0; ) {
        if (!(r->reads & (1u << i))) {
            r->samples[i] = off;
            r->reads |= (unsigned char)(1u << i);
            return;
        }
    }
}

/* Ends the run in progress. */
static inline void rsx_chain_run_close(rsx_chain_record* c)
{
    if (!c->run.draws) return;
    c->run.index = (unsigned short)(c->run_n - c->run_base);
    c->runs[c->run_n++] = c->run;
    memset(&c->run, 0, sizeof c->run);
}

/* A record draws in the replay loop of the open batch. A new run starts at
 * a change of the key or at a barrier: a transition before a record shows
 * that the record depends on an earlier record of the batch. `barriers` is
 * the number of transitions before the draw. `rec` is the index of the
 * record. `set_mask` bit u is set when unit u samples; `raw` is the first
 * raw guest offset of the 16 units, `stride` bytes apart. */
static inline void rsx_chain_run_draw(rsx_chain_record* c, unsigned rt0, unsigned rt1,
                                      unsigned rt2, unsigned rt3, unsigned zeta, unsigned w,
                                      unsigned h, unsigned barriers, unsigned rec, unsigned verts,
                                      unsigned set_mask, const unsigned* raw, size_t stride)
{
    if (!RSX_CHAIN_ON(c) || !c->live || !c->frames) return;
    if (rec >= RSX_CHAIN_RECS_MAX) { rsx_chain_frame_drop(c, "a batch has too many records"); return; }
    rsx_chain_run* r = &c->run;
    if (r->draws && (barriers || r->rt0 != rt0 || r->rt1 != rt1 || r->rt2 != rt2 || r->rt3 != rt3 ||
                     r->zeta != zeta || r->w != w || r->h != h)) {
        if (c->run_n >= RSX_CHAIN_RUNS_MAX) { rsx_chain_frame_drop(c, "the run table is full"); return; }
        rsx_chain_run_close(c);
        r = &c->run;
    }
    if (!r->draws) {
        r->rt0 = rt0; r->rt1 = rt1; r->rt2 = rt2; r->rt3 = rt3; r->zeta = zeta; r->w = w; r->h = h;
        r->window = (unsigned short)c->window_n;
        r->barriers = barriers;
        if (rt0) c->targets[rsx_chain_target_slot(rt0)] = rt0;
        if (rt1) c->targets[rsx_chain_target_slot(rt1)] = rt1;
        if (rt2) c->targets[rsx_chain_target_slot(rt2)] = rt2;
        if (rt3) c->targets[rsx_chain_target_slot(rt3)] = rt3;
        if (zeta) c->targets[rsx_chain_target_slot(zeta)] = zeta;
    }
    r->draws++;
    r->verts += verts;
    r->capture += c->rec_capture[rec];
    r->prep += c->rec_prep[rec];
    /* The pass and ordered run must use the same draw boundary. */
    const double now = c->replay_stamp > 0.0 ? c->replay_stamp : RSX_CHAIN_CLOCK();
    if (c->replay_end > 0.0) r->replay += (float)((now - c->replay_end) * 1000.0);
    c->replay_end = now;
    for (unsigned u = 0; u < 16; ++u)
        if (set_mask & (1u << u)) {
            unsigned off;
            memcpy(&off, (const char*)raw + u * stride, sizeof off);
            rsx_chain_sample_add(c, off);
        }
}

/* Writes the runs of the frame that closed. The first kept frame makes the
 * file; the next ones append their rows. */
static inline void rsx_chain_budget_write(rsx_chain_record* c)
{
    FILE* f = fopen(c->budget, c->kept > 1 ? "a" : "w");
    if (!f) {
        fprintf(stderr, "[rsxchain] cannot open %s\n", c->budget);
        return;
    }
    if (c->kept <= 1) fprintf(f, RSX_CHAIN_BUDGET_HEADER "\n");
    for (int i = 0; i < c->run_n; ++i) {
        const rsx_chain_run* r = &c->runs[i];
        char samples[RSX_CHAIN_SAMPLES_MAX * 9 + 1];
        int n = 0;
        for (unsigned s = 0; s < r->samples_n; ++s)
            n += snprintf(samples + n, sizeof samples - (size_t)n, "%s%08X", s ? "." : "", r->samples[s]);
        samples[n] = 0;
        fprintf(f, "%llu,%llu,%u,%08X,%08X,%08X,%08X,%08X,%u,%u,%u,%u,%u,%.3f,%.3f,%.3f,%s,%u\n",
            c->presents, c->rows[c->window_first + r->window].frame, r->index,
            r->rt0, r->rt1, r->rt2, r->rt3, r->zeta, r->w, r->h, r->draws, r->verts, r->barriers,
            r->capture, r->prep, r->replay, samples, r->extra);
    }
    fclose(f);
}

/* Closes the row of a batch. `win` is the batch number, the stamp of the
 * batch row of rsx_phases.csv is `now`, in seconds. The row keeps the frame
 * id it read when the batch opened. */
static inline void rsx_chain_batch_end(rsx_chain_record* c, unsigned long long win,
                                unsigned long tid, double now, int presented)
{
    if (!RSX_CHAIN_ON(c) || !c->armed || c->stopped) return;
    if (!c->frames) {
        if (!c->live) return;
        c->live = 0;
        c->row.frame = win;
        c->row.tid = tid;
        c->row.t_ms = now * 1000.0;
        c->row.presented = presented != 0;
        c->rows[c->count++] = c->row;
        if (c->count >= RSX_CHAIN_ON(c)) { c->collect = 0; rsx_chain_write(c); return; }
    } else {
        if (c->live) {
            c->live = 0;
            rsx_chain_run_close(c);
            c->row.frame = win;
            c->row.tid = tid;
            c->row.t_ms = now * 1000.0;
            c->row.presented = presented != 0;
            c->rows[c->count++] = c->row;
            c->window_n++;
            c->presents = c->row.presents;   /* the id of the frame that this presenting batch closes */
            if (c->rec_high) {
                memset(c->rec_capture, 0, (size_t)c->rec_high * sizeof c->rec_capture[0]);
                memset(c->rec_prep, 0, (size_t)c->rec_high * sizeof c->rec_prep[0]);
                c->rec_high = 0;
            }
        }
        if (!c->open) {
            /* The crowded start ends at a presenting batch. The next frame
             * is kept: its draw callbacks start now. After the frame count
             * no frame opens. */
            if (c->kept < c->frames && presented && now >= c->go + RSX_CHAIN_CROWD_S)
                rsx_chain_frame_open(c);
            return;
        }
        if (!presented) { rsx_chain_resume_callbacks(c); return; }
        c->kept++;
        c->open = 0;                /* the frame is closed before its footer is written */
        rsx_chain_write(c);
        rsx_chain_budget_write(c);
        if (c->kept < c->frames) { rsx_chain_frame_open(c); return; }
        c->collect = 0;
        return;
    }
    c->collect = 1;
    rsx_chain_resume_callbacks(c);
}

/* The close site of the backend: writes the rows of a short run, and the
 * file again when batches followed the bound or a frame is open. */
static inline void rsx_chain_close(rsx_chain_record* c)
{
    if (RSX_CHAIN_ON(c) && (c->count != c->written || c->dropped != c->footer_dropped ||
                            c->open != c->footer_partial))
        rsx_chain_write(c);
}

#endif
