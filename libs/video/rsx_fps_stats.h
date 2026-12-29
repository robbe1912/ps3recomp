/*
 * ps3recomp - present/flip rate instrumentation (FPS_STATS)
 *
 * Measures the frames a title actually puts on screen: hooks every
 * successful swapchain Present (legacy d3d12 backend render_frame and the
 * live-draw engine's Present / movie Present) plus every accepted guest flip
 * request in cellGcmSys, and reports per second on stderr.
 *
 * Env (each resolved once from getenv, then cached -- GCM_FLIPCOUNT pattern):
 *   FPS_STATS=1         Enable. One report line per elapsed second:
 *                         [FPS] t=5.000s presents=60 flips=60 dt_ms min=15.800 avg=16.666 max=17.900 hist=0/0/0/58/2/0/0/0/0/0
 *                       (t is seconds since the first present; hist buckets
 *                       are frame deltas in ms: <=4 / <=8 / <=12 / <=16 /
 *                       <=20 / <=25 / <=33 / <=50 / <=100 / >100.)
 *                       A one-shot summary prints at process exit.
 *   FPS_STATS_CSV=path  Also write one CSV row per present:
 *                         frame,t_ms,dt_ms,flips_since_prev_present
 *                       dt_ms is 0 on the first row (no predecessor); t_ms is
 *                       ms since the first successful present, measured on
 *                       the same monotonic clock (QueryPerformanceCounter /
 *                       CLOCK_MONOTONIC) -- not since process start.
 *                       Rows are flushed whole, once per report window (or
 *                       sooner if the 64 KiB buffer would fill), and each
 *                       [FPS] line then ends with csv_persisted=<rows>@<t_ms>:
 *                       the complete rows already handed to the OS. An abrupt
 *                       termination can lose only rows after the last such
 *                       mark. A write/flush failure is reported with that
 *                       coverage and closes the CSV. The exit summary flushes,
 *                       closes and prints "[FPS] csv rows=N persisted=N".
 *
 * Hot path: one QueryPerformanceCounter read + integer ops per present;
 * nothing is allocated per frame and the CSV FILE* opens once. Disabled cost
 * is one cached-flag compare.
 */

#ifndef PS3RECOMP_RSX_FPS_STATS_H
#define PS3RECOMP_RSX_FPS_STATS_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 once FPS_STATS is set (and not "0"); resolved on first call. Also
 * registers the exit summary, so a flip-only run (zero presents) still
 * reports. */
int rsx_fps_stats_enabled(void);

/* Timestamp one completed swapchain Present (call AFTER Present returns, so
 * vsync blocking is inside the measured delta). */
void rsx_fps_stats_on_present(void);

/* Count one accepted guest flip request. */
void rsx_fps_stats_on_flip(void);

/* Completed presents since process start. Read-only. It stays 0 while
 * FPS_STATS is off. */
unsigned long long rsx_fps_stats_presents(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_FPS_STATS_H */
