# Design

Why the harness works the way it does. Measurements are from a 2-core Linux VM.

## Load and latency

**Open-loop load.** A closed loop ("send the next request when one finishes") stops sending when the
system freezes, so the freeze is barely recorded. This is known as coordinated omission. The same
800 ms freeze of a single worker, measured both ways with `configs/coordinated_omission.yaml`:

| Load model | p95 | p99 |
|---|---:|---:|
| Closed loop | 11 ms | 15 ms |
| Open loop | 341 ms | 685 ms |

Requests therefore follow a fixed arrival schedule, and latency runs from the scheduled start. Closed
loop is kept for saturation throughput only. The config parser rejects a latency gate on a closed
loop, and a throughput gate on an open one, where throughput only repeats the offered rate.

**Failures count as the full deadline.** Otherwise a build that fails fast would improve its p99.

**Warm-up is sent and left out,** so cold starts do not land in the tail.

**One retry layer.** gRPC's own retries are off, because two layers multiply. The client uses backoff
with full jitter and a retry budget.

## Correctness

**An audit outside the worker.** If a worker stores a result and dies before replying, the client never
learns that the first execution happened. Counting responses cannot reveal a duplicate. Workers
instead commit through a `Ledger` hosted by the harness, which records every write independently.

**Running twice is allowed; taking effect twice is not.** Re-execution after a crash is correct
recovery. The ledger reports `reexecuted` and fails the run only on a duplicate effect.

**Every task ends in a write.** Pure functions such as matrix multiplication give the same answer
however often they run, so on their own they can never expose a duplicate.

**An independent oracle.** Expected outputs come from different algorithms than the worker uses, and are
computed before the run. Only input generation is shared. Integer arithmetic makes the comparison
exact.

## Faults

**Triggered by position in the workload, not by time.** A time trigger would land on different work in a
faster or slower build.

**Deterministic ambiguity.** A timed kill almost never lands between "stored" and "reported". The ledger
applies the write, then kills the worker before replying, so `kill_after_commit` hits every time.
`stall_commit` holds a write until another worker has finished the same task, then lets it land late.

**Applied from outside.** Network faults go through a TCP proxy per worker, and process faults use
signals or container controls. The system under test needs no hooks and no root.

**A fault must leave evidence.** A scenario whose fault had no effect proves nothing by passing, so the
run is marked `INVALID`.

**Kept apart from performance gates.** An injected fault would drown the comparison. The config parser
rejects a scenario that has both.

**Recovery time** is the time until five consecutive 200 ms windows have no failures and a p95 within
twice the pre-fault p99.

## Comparing two builds

**Paired rounds.** Baseline and candidate alternate within every round, in flipping order, with the same
inputs and arrival times. Slow drift of the machine lands on both.

**The run is the unit, not the request.** Requests in one run share the same conditions, so treating
them as independent would overstate confidence.

**A t interval on log ratios.** With five rounds, a nominal 5% false-alarm rate measured 5.2% for a
t interval and 10.9% for a percentile bootstrap (`Intervals.CoverageAtFiveRounds`).

**Three outcomes.** If the whole interval is beyond the limit, the gate fails. If the whole interval is
within it, the gate passes. If the limit falls inside the interval, the result is *inconclusive*.

**Leaks are measured as a slope** of memory against requests served. A single reading cannot tell a leak
from a large process.

**Unknown config keys are errors.** A misspelt limit must not silently mean "no limit".

## Process layout

The harness runs on the host and starts workers as processes or containers. Running it inside a
container would require mounting the Docker socket, which gives root on the host.

Event order comes only from the harness's monotonic clock. Workers report durations, never
timestamps, because clocks on different machines disagree.

## Platforms

Linux is the reference. Code that depends on the operating system sits behind `src/platform/platform.h`,
with one implementation per system chosen by CMake.

**Memory on macOS is the physical footprint.** It is what the kernel charges to a process. Resident size
keeps counting pages the allocator has already given back. The memory cap and the leak gate use the same
reading.

**Freed memory must leave the reading.** By default the macOS allocator keeps freed large blocks, and they
stay charged to the process. A worker then sits at its peak, the cap is set above that peak, and
`memory_limit` never kills anything. The harness reported such runs as `INVALID`. Workers are therefore
started with `MallocLargeCache=0`, which unmaps large blocks when they are freed, as glibc does.

**The proxy waits on a kqueue inside `poll`.** `poll` alone rounds timeouts up to a millisecond, and misses a
peer that hangs up during the wait while unread data is queued. The timer uses `NOTE_CRITICAL`, because
coalescing would otherwise deliver a 20 ms delay about 4 ms late.

**The load generator asks macOS to wake it on time.** Coalescing also applies to ordinary timed waits. It
put the generator 6 to 10 ms behind schedule, which counts as latency because latency runs from the
scheduled start. The generator thread uses the time-constraint policy, which ends waits within 0.1 ms.

## Not covered

- **Several machines.** This needs a remote launcher and an authenticated channel.
- **Containers and CPU pinning on macOS.** Containers run in a virtual machine there, so their processes
  and bridge network cannot be reached from the host.
- **Trends across commits.** `report.json` holds the data a change-point detector would use.
- **Harness crashes.** If the harness dies, the run is lost and must be started again.
