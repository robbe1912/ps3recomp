/* spurs_lane_hold.h - SPURS_LANE_HOLD: one lane stays free for the workload
 * that a PPU thread waits on.
 *
 * SPURS_WAIT_PRIORITY=1 tests the waited workload at the first position of
 * the scan of each free lane. The workload gets a lane when a lane is free
 * and the workload has demand at that moment. A lane that completes while
 * the waited workload has no demand takes other work. From then on the other
 * workloads can hold all lanes, and the next demand of the waited list waits
 * for the next completion.
 *
 * With SPURS_LANE_HOLD=1 a free lane runs another workload only while the
 * other workloads hold fewer than lanes - 1 lanes of the instance. One lane
 * stays free for the waited workload for the whole wait: no job and no poll
 * of another workload starts on it. A lane that the rule keeps free sleeps
 * on its own condition variable, and the next pass admits the waited
 * workload on it after the game publishes demand.
 *
 * The rule holds a lane only for a workload that can run on that lane: the
 * admission checks pass except the check for demand. The first position of
 * the scan does not change. The rule never takes a lane from other work. It
 * is off for an instance with one lane.
 *
 * The rule needs SPURS_WAIT_PRIORITY=1: it reads the owner of the wait
 * through the callback of that switch. The rule has no state. It ends when
 * the owner of the wait returns 0.
 *
 * The counters count the scans of a free lane that ended with the lane held
 * (holds) and the admissions of other workloads that the rule refused
 * (blocked_jobs). The coordinator prints them at most one line per second.
 *
 * PS3_SPURS_LANE_HOLD=0 compiles the rule out of the translation unit.
 *
 * Include this header in one translation unit: libs/spurs/cellSpurs.c, after
 * struct SpursInst. The rule reads nspus, slots[].busy and slots[].wid.
 */
#ifndef PS3EMU_SPURS_LANE_HOLD_H
#define PS3EMU_SPURS_LANE_HOLD_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef PS3_SPURS_LANE_HOLD
#define PS3_SPURS_LANE_HOLD 1
#endif

#if PS3_SPURS_LANE_HOLD

#define SPURS_LANE_HOLD_LINE_MS 1000

static uint64_t s_lane_hold_holds, s_lane_hold_blocked;
static unsigned long s_lane_hold_last_line;

/* SPURS_LANE_HOLD=1, and no other value. */
static int spurs_lane_hold_on(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("SPURS_LANE_HOLD"); v = e && e[0] == '1' && !e[1]; }
    return v;
}

/* Nonzero when the free lane must stay free for workload wanted of the
 * instance si. wanted_here says that the workload passed each admission
 * check of this lane except the check for demand. The lane stays free while
 * the other workloads hold lanes - 1 lanes or more. The caller holds the
 * instance lock. */
static int spurs_lane_hold(struct SpursInst *si, int wanted, int wanted_here)
{
    if (!spurs_lane_hold_on() || wanted < 0 || !wanted_here || si->nspus < 2) return 0;
    uint32_t others = 0;
    for (uint32_t sn = 0; sn < si->nspus; sn++)
        others += si->slots[sn].busy && (int)si->slots[sn].wid != wanted;
    return others >= si->nspus - 1;
}

/* One scan of a free lane that ended with the lane held. */
static void spurs_lane_hold_wait(void)
{
    s_lane_hold_holds++;
}

/* One admission of another workload that the rule refused. */
static void spurs_lane_hold_block(void)
{
    s_lane_hold_blocked++;
}

/* Prints the counters. At most one line per second, and only with the switch. */
static void spurs_lane_hold_report(unsigned long now_ms)
{
    if (!spurs_lane_hold_on() || now_ms - s_lane_hold_last_line < SPURS_LANE_HOLD_LINE_MS)
        return;
    s_lane_hold_last_line = now_ms;
    fprintf(stderr, "[SPURS_LANE_HOLD] holds=%llu blocked_jobs=%llu\n",
            (unsigned long long)s_lane_hold_holds, (unsigned long long)s_lane_hold_blocked);
}

#endif

#endif
