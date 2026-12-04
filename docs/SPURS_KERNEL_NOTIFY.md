# SPURS kernel notification

Set `SPURS_KERNEL_NOTIFY=1` to make the coordinator of a SPURS instance react
at once when work arrives. The switch is off by default. The coordinator thread
gives each free lane to a workload.

Without the switch the coordinator runs one pass, then sleeps 1 ms. With the
switch it waits on a waitable timer until one of two events:

- A kick. `spurs_kick()` sends one when a lane returns and when a ReadyCount
  call stores a nonzero value. A kick makes the timer signal at once. The pass
  after a kick admits only workloads that have a ready count or a signal.
- The fallback deadline, `SPURS_KERNEL_POLL_MS` after the last timed pass (1 ms
  in a normal build). The pass after a deadline is a timed pass. It admits
  every eligible workload. A kick does not move the deadline.

## Clock and timer

The first version of the switch kept the deadline in `GetTickCount64` and
waited with `SleepConditionVariableSRW`. On a Windows desktop at its default
timer resolution both parts failed:

- `GetTickCount64` advances with the system tick. Measured step on one host:
  15.55 ms, with and without `timeBeginPeriod(1)`. A deadline of 1 ms was
  reached at a tick edge only. The timed pass ran about every 15.6 ms.
- A condition-variable timeout ends at the next system tick when no process
  raises the timer resolution. Measured on the same host: a timeout of 1 ms
  took 15.59 ms. Windows ignores a `timeBeginPeriod` request of a process
  whose window is minimized or covered.

Now the deadline uses `QueryPerformanceCounter`, and the wait uses a
manual-reset waitable timer that `CreateWaitableTimerExW` creates with
`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`. The coordinator arms the timer for
the deadline and waits with the instance lock released. A kick arms the timer
to expire at once. To arm the timer replaces a signal that is pending, so one
arm ends one wait. The source is `libs/spurs/spurs_notify_wait.h`.

## Kick event

Set `SPURS_KICK_EVENT=1` together with `SPURS_KERNEL_NOTIFY=1` to deliver a
kick through an auto-reset event. The switch is off by default and is read
when the scheduler starts. The coordinator then waits on the event and the
timer with `WaitForMultipleObjects`. A kick sets the event; the timer keeps
only the fallback deadline.

A high-resolution timer armed to expire at once does not end a wait at once.
Measured on one Windows 11 host (i7-12700K), 400 wakes each of a thread that
slept 2 ms first:

| wake | p10 | p50 | p90 |
|---|---|---|---|
| `SetWaitableTimer` with a due time of -1 | 385 us | 510 us | 993 us |
| `SetEvent` | 1.9 us | 2.9 us | 58 us |
| `WakeAllConditionVariable` | 2.6 us | 4.7 us | 141 us |

Each kick therefore waited about 0.5 ms before the coordinator admitted the
kicked workload, with the lanes idle. A kick that sets the event before the
coordinator waits is not lost: the wait ends at once, and `si->kicks`, read
under the lock, decides the pass as before. A kick consumed under the lock
can leave the event set; the next wait then ends at once and runs one spare
notified pass.

If the event cannot be created, a kick keeps the timer wake.

## Limits

- Windows 10 1803 and later end a wait on a high-resolution timer below the
  system tick. Measured on one Windows 11 host: a deadline of 2 ms took
  about 2 ms. An older system falls back to a standard timer. There the
  fallback pass keeps the cadence of the system tick.
- The POSIX shim has no high-resolution timer. Its waits end at the
  granularity of the shim.
- If the timer cannot be created, the coordinator keeps the reference cadence
  of `Sleep(1)`.

## Cost

One timer handle for each SPURS instance that runs with the switch. Each kick
is one `SetWaitableTimer` call. With `SPURS_KICK_EVENT=1`, one event handle
more, and each kick is one `SetEvent` call instead.

## Measure

MotorStorm with lifted SPU jobs, first version of the switch (system-tick
clock): no change inside the noise. Vehicle wait 29.57 ms against 28.29 ms per
frame, PVS wait 18.06 ms against 19.62 ms, median frame 165.9 ms against
166.5 ms. This version has no game measurement.

`SPURS_KICK_EVENT=1`, MotorStorm on robbe1912/motorstorm-mv-recomp
`codex/pvs-job-timeline` 0a375c31 merged with main 9dce4ec8 (#370, #371) and
local input aids, with this vendor change, PGO build, i7-12700K
and RTX 4070 SUPER. Idle-vehicle races, 8 against 8 in shuffled pairs, one exe,
switch off and on, presents per second over game time:

| window | off | on | difference |
|---|---|---|---|
| 60-150 s | 40.84 | 42.36 | +1.52 |
| 60-90 s | 36.76 | 39.24 | +2.47 |
| 90-120 s | 41.96 | 44.99 | +3.03 |
| 120-150 s | 43.81 | 42.86 | -0.95 |

The batch ran in two sessions (3 + 3 and 5 + 5 races) whose levels differ by
about 2.3 fps. Permutation tests within the sessions: 60-150 s p = 0.0014,
60-90 s p = 0.010, 90-120 s p = 0.001, 120-150 s p = 0.06. A plain test over
all 16 races gives p = 0.055 for 60-150 s. In a profile of the same build
without the change, all six lanes slept during 36% of the samples in which the
main thread waited for the vehicle job marker, and 66% of those for the PVS
job marker.

## Check

Run `python tests/check_spurs_notify_wait.py`. It compiles the production wait
header with an authored harness and asserts the unit conversion of the clock,
the period, that the clock has no system-tick step, that the timer ends a wait
at a 2 ms deadline below the tick, that a wake from another thread ends a long
wait, and that a new arm replaces a pending signal. For the kick event it
asserts that only the value 1 makes the event, that a kick from another thread
ends a long wait on the event and the timer, that a kick before the wait is
not lost and that the event resets itself. It checks the wiring in
`libs/spurs/cellSpurs.c` and rejects one mutant per rule. Then it runs
`tools/test_spurs_scheduler.py` without mutants: the real coordinator in
notification mode, with a faked performance counter for the deadline, and
again with `SPURS_KICK_EVENT=1`. `tools/test_spurs_scheduler.py --mutants`
also rejects a kick that does not set the event and a wait without it.
