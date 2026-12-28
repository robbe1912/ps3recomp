/* Opt-in submission-reason counters for the D3D12 record-batch submitter.
 *
 * RSX_RETIRE_STATS=1 attributes every batch submission to the boundary that
 * forced it, and prints one line at the end of every window of
 * RSX_RETIRE_STATS_FRAMES submissions. The switch is read once at backend
 * init through rsx_env_once.h; unset or any other value keeps the counters
 * off. The line separates avoidable boundaries from required CPU feedback:
 *
 *   [RETIRE] frames=300 cap=0 submitcap=0 read=120 eager=179 present=1 frameend=0 total=300 contexts=1
 *
 *   cap       the record array is full (MAX_DRAWS): rsx_record_batch_room
 *             submitted before taking the next record
 *   submitcap RSX_SUBMIT_DRAWS: the batch reached the requested draw count
 *   read      a queued CPU read (surface read, or a snapshot at its FIFO
 *             boundary) needs a recorded, unsubmitted write
 *   eager     a listed eager surface (RSX_CPU_SURFACE_EAGER) was written
 *   present   a present request: the backend present callback, or the host
 *             ticker present
 *   frameend  the next display clear closed the guest frame
 *   frames    counted submissions in the window that just ended, so
 *             frames == cap + submitcap + read + eager + present + frameend;
 *             every render_frame call has exactly one count, so a production
 *             line shows RSX_RETIRE_STATS_FRAMES
 *   total     submissions since backend init, at the end of the window
 *   contexts  command lists per submission: submit_recorded_commands executes
 *             one, so the value is constant
 *
 * The reason counters hold one window and reset after the line; total is the
 * run count. Off path each hook is one compare of s_retire_stats: no clock,
 * no allocation, no file. The counters are plain statics; every submission
 * path runs on the frame-clock thread (frame_clock_iteration in src/main.cpp). */
#ifndef PS3RECOMP_RSX_RETIRE_STATS_H
#define PS3RECOMP_RSX_RETIRE_STATS_H
#include <stdio.h>
#include <string.h>
#include "rsx_env_once.h"

enum {
    RSX_RETIRE_CAP = 0,
    RSX_RETIRE_SUBMITCAP,
    RSX_RETIRE_READ,
    RSX_RETIRE_EAGER,
    RSX_RETIRE_PRESENT,
    RSX_RETIRE_FRAME_END,
    RSX_RETIRE_REASON_COUNT
};
#define RSX_RETIRE_STATS_FRAMES 300u

static int s_retire_stats;                     /* 1 = on; set by init */
static unsigned long long s_retire_frames;     /* render_frame calls since init */
static unsigned long long s_retire_reasons[RSX_RETIRE_REASON_COUNT];   /* this window */

/* Backend init: read RSX_RETIRE_STATS once. Only "1" enables the counters. */
static void rsx_retire_stats_init(void)
{
    const char* value = rsx_env_once("RSX_RETIRE_STATS");
    s_retire_stats = value && value[0] == '1' && !value[1];
    if (s_retire_stats)
        fprintf(stderr, "[D3D12] RSX_RETIRE_STATS=1: submission reasons every %u frames\n",
                RSX_RETIRE_STATS_FRAMES);
}

/* One submission forced by `reason`. Off path: one compare. */
static void rsx_retire_stats_submit(int reason)
{
    if (s_retire_stats) s_retire_reasons[reason]++;
}

/* End of render_frame: the report line closes each window and resets the
 * reason counters. The frames field is the sum of the window counts. */
static void rsx_retire_stats_frame_end(void)
{
    if (!s_retire_stats) return;
    if (++s_retire_frames % RSX_RETIRE_STATS_FRAMES) return;
    const unsigned long long* r = s_retire_reasons;
    fprintf(stderr, "[RETIRE] frames=%llu cap=%llu submitcap=%llu read=%llu eager=%llu"
            " present=%llu frameend=%llu total=%llu contexts=1\n",
            r[RSX_RETIRE_CAP] + r[RSX_RETIRE_SUBMITCAP] + r[RSX_RETIRE_READ] + r[RSX_RETIRE_EAGER] +
            r[RSX_RETIRE_PRESENT] + r[RSX_RETIRE_FRAME_END],
            r[RSX_RETIRE_CAP], r[RSX_RETIRE_SUBMITCAP], r[RSX_RETIRE_READ],
            r[RSX_RETIRE_EAGER], r[RSX_RETIRE_PRESENT], r[RSX_RETIRE_FRAME_END], s_retire_frames);
    memset(s_retire_reasons, 0, sizeof s_retire_reasons);
}
#endif
