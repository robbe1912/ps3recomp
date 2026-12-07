# SPURS lane hold

Set `SPURS_LANE_HOLD=1` with `SPURS_WAIT_PRIORITY=1` to keep one lane free for
the workload that a PPU thread waits on. The rule is off by default. Only the
exact value `1` turns it on.

`SPURS_WAIT_PRIORITY=1` tests the waited workload at the first position of the
scan of each free lane. The workload gets a lane only when a lane is free. When
the other workloads hold every lane, the PPU thread waits for the next job that
ends.

With `SPURS_LANE_HOLD=1` a free lane runs another workload only while the
other workloads hold fewer than `lanes - 1` lanes. One lane stays free for the
waited workload, and the other workloads run on at most `lanes - 1` lanes while
the wait lasts. No job and no poll of another workload starts on the free lane.
Lanes that run the waited workload are not counted, so the waited workload can
use every lane.

The rule holds a lane only for a workload that can run on that lane: the lane
has a priority for the workload, and the workload is below its maximum
contention. A lane that cannot run the waited workload takes other work. One
lane cannot hold anything: with one lane the rule is off.

The rule ends when the owner of the wait clears the waited job list. It keeps
no state. A lane that the rule keeps free sleeps on its own condition variable,
and the coordinator gives it to the waited workload when that workload has
demand. A running job is never preempted: when every lane is busy, the rule
starts at the next job that ends.

The admission checks do not change. `PS3_SPURS_LANE_HOLD=0` compiles the rule
out of `libs/spurs/cellSpurs.c`, and the object is then equal to the object of
the revision before the rule.

## Cost

The other workloads lose one lane for the time of the wait, also for their
polls. Work that moves away can make a later wait longer. A workload that the
game waits for later is delayed, not stopped: it runs on `lanes - 1` lanes
during the wait and on every lane after it.

## Counters

The coordinator prints `[SPURS_LANE_HOLD] holds=<n> blocked_jobs=<n>` at most
one line per second, and only with the switch. `holds` counts the scans of a
free lane that ended with the lane held. `blocked_jobs` counts the admissions
of another workload that the rule refused.

## Test

`python tools/test_spurs_lane_hold.py --mutants --syntax` runs the real
scheduler with manufactured policy modules. The cases are five busy lanes with
one free lane, six busy lanes, the owner that clears after the wait, one lane,
a lane without priority for the waited workload, the waited workload beside
other work, and the switch without `SPURS_WAIT_PRIORITY`. Every case runs with
the rule on and with the rule off, in both coordinator modes. The driver
rejects 15 mutants of the header and of `libs/spurs/cellSpurs.c`. With
`--base <path>` it also checks that `cellSpurs.c` with the rule compiled out
gives the object of that base file.

The fixture models the demand of a workload with ready counts and jobs that it
authors. It does not run a game policy module. No frame time was measured for
this rule.
