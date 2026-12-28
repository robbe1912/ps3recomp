/*
 * ps3recomp - the default of the plan clock hook of PAD_SCRIPT_CLOCK=plan
 *
 * A port with a frame-time wrapper replaces motorstorm_plan_clock with a
 * strong definition (motorstorm-mv-recomp: src/motorstorm/frame_time.cpp).
 * The runtime library builds under MSVC, which has no GNU weak attribute, so
 * the default is a plain definition in its own unit: the linker loads this
 * member of the archive only when no other unit defines the symbol. This is
 * the pattern of runtime/syscalls/job_complete_weak.c.
 */
#include "ps3emu/plan_clock.h"

int motorstorm_plan_clock(struct plan_clock *out)
{
    (void)out;
    return -1;
}
