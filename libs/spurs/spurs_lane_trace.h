/* SPURS lane trace hook.
 *
 * A build that installs no hook pays one branch per call site. The game
 * installs a hook only for a diagnostic run. The hook runs on the lane thread
 * or the coordinator thread, and it must not take the SPURS instance lock,
 * write guest memory or do I/O.
 *
 * Kinds:
 *   10 pick      a workload was taken: value = mode (bits 0..7, 0 full,
 *                1 kick, 2 self) and wanted (bits 8..15)
 *   11 pick_none the scan took nothing: value = mode
 *   12 run_begin the lane starts its policy module run
 *   13 run_end   the run returned: value = polls
 *   14 park      the lane sleeps until a workload is ready
 *   15 wake      the lane sleeps no more and holds a workload
 *   16 pass      the coordinator starts a scan: value = timed (bit 0) and
 *                pass_no (bits 1..31); lane = 0
 *   17 kick      a publication woke the coordinator; lane = 0
 *   18 poll      the policy module called cellSpursModulePoll */
#ifndef PS3EMU_SPURS_LANE_TRACE_H
#define PS3EMU_SPURS_LANE_TRACE_H

enum {
    SPURS_LANE_PICK = 10, SPURS_LANE_PICK_NONE, SPURS_LANE_RUN_BEGIN,
    SPURS_LANE_RUN_END, SPURS_LANE_PARK, SPURS_LANE_WAKE, SPURS_LANE_PASS,
    SPURS_LANE_KICK, SPURS_LANE_POLL
};

#ifdef __cplusplus
extern "C" {
#endif
/* Set by the game before the SPURS scheduler starts. Default 0: no hook.
 * The header holds the zero definition, so a build links the users of the
 * hook (cellSpurs.c, spu_channels.c) in any combination. */
#if defined(_MSC_VER)
__declspec(selectany)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((weak))
#endif
extern void (*spurs_lane_trace_hook)(unsigned lane, unsigned kind, unsigned wid, unsigned value) = 0;
#ifdef __cplusplus
}
#endif

static inline void spurs_lane_trace(unsigned lane, unsigned kind, unsigned wid, unsigned value)
{
    if (spurs_lane_trace_hook) spurs_lane_trace_hook(lane, kind, wid, value);
}

#endif
