/*
 * ps3recomp - the clock of the physics plan for the input scripts
 *
 * PAD_SCRIPT_CLOCK=plan (libs/input/cellPad.c) fires the events of PAD_SCRIPT
 * on the ticks of the physics plan, not on the host clock. The guest pad code
 * reads the clock through one host hook, motorstorm_plan_clock. The runtime
 * gives the hook its default (libs/input/plan_clock_weak.c): -1, no plan. A
 * port replaces the default with a strong definition: the frame-time wrapper
 * of motorstorm-mv-recomp (src/motorstorm/frame_time.cpp) returns the
 * counters of its physics plan (a tick pattern or the measured frame time)
 * and of its fidelity log.
 */
#ifndef PS3EMU_PLAN_CLOCK_H
#define PS3EMU_PLAN_CLOCK_H

#ifdef __cplusplus
extern "C" {
#endif

/* The counters of the plan at the time of the call. */
struct plan_clock {
    long long race;           /* The number of countdown starts so far. A
                                 countdown belongs to the race it leads to: 1
                                 in the first countdown and the first race,
                                 2 after the first restart. 0 before the
                                 first countdown. */
    long long race_tick;      /* The ticks of the race since GO. -1 before the
                                 first countdown and inside a countdown. */
    long long countdown_tick; /* 1 on the first tick of a countdown, one more
                                 per tick. -1 outside a countdown. */
    long long frame;          /* The frames with a plan of the frame wrapper
                                 since the start of the process. */
};

/* Returns 0 and fills *out. Returns -1 and leaves *out alone when the host
 * runs no plan clock. The pad code calls this on each poll of port 0. */
int motorstorm_plan_clock(struct plan_clock *out);

#ifdef __cplusplus
}
#endif

#endif
