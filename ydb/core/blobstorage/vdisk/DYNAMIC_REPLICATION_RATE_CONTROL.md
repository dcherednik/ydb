# Dynamic Replication Rate Control Design

## Status and scope

This document proposes a deliberately simple controller that adjusts the
per-PDisk replication read limit from foreground read latency. It is a design
only; none of the described changes are implemented yet.

The controller may react with a delay of several seconds. Short periods with a
rate that is too high or too low are acceptable. The design therefore favors a
small implementation and predictable failure behavior over exact attribution
of every background request.

The first version must:

- preserve current behavior while disabled;
- protect foreground read latency;
- use otherwise idle PDisk bandwidth for replication;
- operate independently for each PDisk;
- keep every adaptive rate strictly positive because rate zero means unlimited;
- avoid changes to the PDisk scheduler and replication state machine.

## Current behavior

NodeWarden creates one replication read quoter and one replication write quoter
for every local PDisk. All local VDisks on that PDisk share those objects. The
read rate can already be changed at runtime with
`TReplQuoter::UpdateBytesPerSecond()`.

The relevant limits have different scopes:

| Limit | Scope | First-version handling |
|---|---|---|
| `MediaTypeQuota.ReadBytesPerSecond` | Per PDisk | Adaptive |
| `MediaTypeQuota.WriteBytesPerSecond` | Per PDisk | Static |
| `TotalRequestBytesPerSecond` | Per node | Static upper bound |
| `TotalResponseBytesPerSecond` | Per node | Static upper bound |
| `MaxInFlightReadBytes` | Per node | Unchanged |
| Replication token | Per destination PDisk | Unchanged |
| Balancing reads | Share the replication read quoter | Follow the same adaptive rate |

Regular replication VGets use `AsyncRead`, which maps to
`NPriRead::HullOnlineOther`. They share the existing Forseti gate with
foreground asynchronous reads; they are not `HullLow`. The scheduler class must
not be changed by this feature.

The VDisk query path already knows whether a regular VGet belongs to replication
through `IsRepl()`, but this information is not carried by `TEvChunkRead` to
PDisk. Without that marker, replication latency pollutes the foreground signal
and the controller throttles replication in response to its own I/O.

## Components

The implementation consists of four parts:

1. propagate `IsRepl` for regular replication reads to PDisk;
2. collect one five-second foreground-latency snapshot in PDisk;
3. keep a plain controller class in each `TPDiskRecord`;
4. update the existing shared read quoter from NodeWarden.

```text
regular VGet -> query IsRepl -> TEvChunkRead.IsRepl
                                      |
                                      v
                PDisk foreground-read accumulator
                       total latency in us
                                      |
                         snapshot every 5 s
                                      |
                                      v
                       NodeWarden::TPDiskRecord
                    TReplicationRateController
                                      |
                                      v
                 ReplPDiskReadQuoter::UpdateBytesPerSecond
```

No separate controller actor, actor ID, generation, or lifecycle protocol is
needed.

## Regular replication marker

Add a boolean `IsRepl` flag, or an equivalent small origin enum, to the local
PDisk read request path:

```text
VDisk query IsRepl()
  -> TEvChunkRead
  -> internal TChunkRead/TChunkReadPiece
  -> queue and completion accounting
```

The marker has two uses:

- exclude regular replication reads from the foreground latency accumulator;
- count replication bytes in the PDisk snapshot if that is useful for
  monitoring.

The existing PDisk priority remains `HullOnlineOther`.

### Phantom checks

Phantom checks are intentionally not tagged in the first version. They travel
from the destination replication job through DSProxy as ordinary `TEvGet` and
reach source VDisks through a normal DSProxy queue. Propagating their origin
would require coordinated changes in DSProxy, `TEvVGet`, and backpressure
queues.

Today these reads do not pass through `ReplPDiskReadQuoter`. Leaving them as
unquoted `HullOnlineOther` reads is therefore not a regression. They are a small
number of requests per replication job and are accepted as noise in the
foreground signal. This noise is conservative: it can cause temporary extra
throttling, but it cannot hide bad foreground latency.

## PDisk latency snapshot

### Observed requests

The accumulator accepts a completed read when all conditions hold:

- it is not marked `IsRepl`;
- its priority is `HullOnlineRt` or `HullOnlineOther`;
- its requested size does not exceed `MaxTrackedReadSizeBytes`, initially
  256 KiB.

The size cutoff keeps one signal meaningful across HDD, SSD, and NVMe without
introducing size buckets. Large reads are excluded rather than normalized.

Balancing uses `HullLow`, so it is naturally absent from the foreground signal
while still consuming the shared replication read quota.

### Measured value

Measure total PDisk request time from request creation until device completion:

```text
TotalReadTime = CompletionTime - RequestCreationTime
```

This includes PDisk scheduler queue time and device/service time. It therefore
captures scheduler contention on HDD and deep-device-queue contention on
SSD/NVMe.

The new accumulator must use high-resolution timestamps and microseconds.
Existing `IncrementQueueTime()` rounds to whole milliseconds and is too coarse
for solid-state devices. Existing monitoring counters remain unchanged.

### Statistic and publication

Use one fixed bounded histogram and report nearest-rank p90. With few samples,
nearest-rank p90 naturally approaches the maximum, so no separate p90/p99/max
policy is needed. A single sample is valid.

The PDisk actor wakeup follows `StatisticsUpdateIntervalMs`, which defaults to
one second. PDisk, not NodeWarden, owns the five-second observation interval. It
stores the monotonic time of the previous rate snapshot and, on each wakeup,
checks whether at least five seconds have elapsed. Only then does it atomically
snapshot and reset the histogram:

```cpp
struct TReplicationRateSample {
    ui32 PDiskId;
    ui64 ForegroundReadSamples;
    ui64 ForegroundReadP90Us;
};
```

Send the snapshot to the existing NodeWarden service ID as a small local
`TEvReplRateSample`. This keeps it separate from the protobuf-backed
`TEvControllerUpdateDiskStatus`, which continues to be sent on every PDisk
wakeup. NodeWarden must not aggregate one-second percentile values: percentiles
are not composable, and the complete five-second histogram exists only in
PDisk. No new cluster protocol is required.

The completion path only increments bounded atomic histogram buckets. Snapshot
rotation and event sending remain in the PDisk actor thread.

## Controller placement and state

`TPDiskRecord` owns a plain `TReplicationRateController` object next to
`ReplPDiskReadQuoter`. This placement has useful properties:

- the class is deterministic and easy to unit test;
- NodeWarden already receives PDisk metrics and runtime configuration;
- NodeWarden remains the only quoter writer;
- `TPDiskRecord`, the quoter, current rate, and controller state survive a PDisk
  actor restart;
- a restarted PDisk begins with an empty accumulator and sends a new snapshot
  after five seconds.

No action is taken when a snapshot is missing. The controller holds its current
rate until fresh data arrives.

## Control algorithm

For each PDisk the controller stores:

```text
MinRate <= CurrentRate <= MaxRate
ConsecutiveGoodWindows
```

The media type selects one `TargetP90Us`. Optionally `HullOnlineRt` and
`HullOnlineOther` can have separate targets later; the first version combines
them into one distribution and one target per media type.

Use a fixed hysteresis ratio, for example:

```text
GoodThreshold = 0.7 * TargetP90Us
```

For each five-second snapshot:

1. If there are samples and `ForegroundReadP90Us > TargetP90Us`:
   - set `CurrentRate = max(MinRate, ceil(CurrentRate * DecreaseFactor))`;
   - reset `ConsecutiveGoodWindows`;
   - apply the new rate unless shadow mode is enabled.
2. Otherwise, if there are no samples or
   `ForegroundReadP90Us < GoodThreshold`:
   - increment `ConsecutiveGoodWindows`, capped at six;
   - when it has reached six and the shared read quoter reported nonzero
     throttled time in the current window, increase by one bounded step, clamp
     to `MaxRate`, reset `ConsecutiveGoodWindows`, and apply unless in shadow
     mode;
   - when there is no throttling demand, keep the counter at six and hold the
     rate.
3. Otherwise, keep the rate and reset `ConsecutiveGoodWindows`.

This gives a fast decrease after one bad window and a slow increase after about
30 seconds of healthy latency. Zero samples and a few samples follow the same
rule; light traffic does not freeze the controller.

The demand check is deliberately narrow: increase only when the shared quoter's
throttled time for the five-second window is greater than zero. Do not infer
demand from throughput or token state.

This demand gate is also a stalled-device safeguard. The accumulator records a
sample only at completion, so a device whose requests never complete produces
an apparently good zero-sample window. Replication reads stall as well, however,
so the quoter stops accumulating throttled time and the controller cannot
increase the rate. The demand check must not be removed as redundant.

Reuse the merged throttled-time calculation already performed by
`TEventsQuoter`. The shared per-PDisk quoter should expose a cumulative
throttled-microseconds value, and `TPDiskRecord` keeps the previous value to
obtain the five-second delta. Existing per-VDisk throttling monitoring may remain
unchanged. This is part of NodeWarden/quoter wiring, not a second demand model.

Define the additive increase step as 10% of the configured maximum:

```text
IncreaseStep = max(1, ceil(MaxRate * 0.10))
```

With one increase after every six good five-second windows, moving from a very
small `MinRate` to `MaxRate` takes at most ten steps, or about five minutes. If
production needs faster recovery, reduce the number of required good windows;
do not enlarge the percentage step, which would make every media type jump too
aggressively near its limit.

`DecreaseFactor`, the 10% increase ratio, the 0.7 hysteresis ratio, five-second
interval, and six good windows should initially be code constants. They can
become configuration only if production data shows that tuning is necessary.

## Rate semantics and configuration

Minimal adaptive configuration per media type:

```text
AdaptiveReadRate {
    Enabled = false
    ShadowMode = false
    MaxTrackedReadSizeBytes = 256 KiB

    MediaType {
        MinReadBytesPerSecond
        MaxReadBytesPerSecond
        TargetForegroundReadP90Us
    }
}
```

Rules:

- adaptive control is disabled by default;
- disabled mode applies the existing static `ReadBytesPerSecond` exactly as it
  does today;
- enabling adaptive control without explicit bounds resolves both bounds to the
  existing static rate, so enabling it alone does not change behavior;
- adaptive min, max, initial, and fallback rates must be greater than zero;
- zero is invalid in adaptive configuration because `TEventsQuoter` interprets
  zero as unlimited;
- multiplicative decrease uses ceiling arithmetic and cannot round a positive
  rate to zero;
- invalid runtime adaptive configuration is rejected and the last valid
  configuration remains active;
- dynconfig updates are handled synchronously by NodeWarden and clamp the
  controller's current rate to the new bounds.

`MinRate` is the lowest value of the limiter, not a progress guarantee.
Replication may still wait for a token, source data, network capacity, or the
destination write path.

NodeWarden keeps one update path: in disabled mode it asks the controller object
to apply the static rate; in enabled mode the same object applies adaptive
decisions. `ApplyReplBrokerConfig()` must not independently overwrite the quoter
after updating the controller.

## Accepted approximations

The first version deliberately accepts:

- phantom-check reads as conservative noise in the foreground signal;
- large foreground reads being excluded by the size cutoff;
- foreground writes being absent from the control signal;
- already scheduled quoter events retaining the previous rate;
- a five-second empty period after PDisk restart;
- temporary over- or under-throttling while the controller converges.

Existing `LogResponseTime` and `WriteResponseHullFresh` monitoring can be
compared with replication rate offline during shadow rollout. No write-latency
fields are added to the new snapshot.

Already scheduled events are not rescheduled by
`TReplQuoter::UpdateBytesPerSecond()`. Measure the resulting delay in a focused
quoter test; no backlog model is required for the first version.

## Monitoring

Expose per PDisk:

- enabled and shadow-mode state;
- current and calculated rate;
- configured min, max, and p90 target;
- foreground sample count and p90 in microseconds;
- consecutive good-window count;
- shared-quoter throttled time for the window;
- rate increase/decrease counters;
- reason for the last decision;
- time since the last snapshot.

Shadow mode calculates decisions but does not update the quoter. It validates
request classification and signal quality, but it is open loop and therefore
does not prove closed-loop convergence.

## Rollout

1. Deploy classification, accumulator, controller, and monitoring in shadow
   mode. Compare the new read signal with existing read/write latency monitoring
   on each media type.
2. Enable enforcement with `MaxRate` equal to the old static rate. This permits
   decreases without expanding the previous resource envelope.
3. Raise `MaxRate` above the old static rate on a small set of nodes.
4. Validate foreground latency and replication completion during idle load,
   steady load, and foreground bursts.
5. Enable independently by media type and cluster.

## Test plan

### Marker tests

- regular replication `AsyncRead` reaches PDisk with `IsRepl = true`;
- ordinary foreground `AsyncRead` reaches PDisk with `IsRepl = false`;
- both retain `HullOnlineOther` scheduling priority;
- replication samples do not enter the foreground histogram.

Phantom checks are explicitly expected to remain unmarked in the first version.

### Accumulator tests

- only non-replication `HullOnlineRt` and `HullOnlineOther` reads at or below the
  size cutoff are included;
- total time includes queue and device time;
- sub-millisecond samples retain microsecond resolution;
- nearest-rank p90 is correct for one, a few, and many samples;
- one-second PDisk wakeups do not reset or publish the histogram before five
  seconds have elapsed;
- the first wakeup at or after five seconds publishes one `TEvReplRateSample`
  and resets the accumulator;
- NodeWarden does not aggregate percentiles from shorter intervals;
- concurrent completion updates and snapshot rotation are safe.

### Controller tests

- one bad window decreases the rate;
- multiplication rounds upward and never reaches zero;
- the increase step is 10% of `MaxRate`, rounded upward and clamped;
- six good windows increase the rate only when throttled time is nonzero, then
  reset the good-window counter;
- six good windows without demand hold the counter and rate;
- a stalled device with zero completions and zero throttled-time delta cannot
  increase the rate;
- zero-sample and low-sample windows do not freeze the controller;
- the hysteresis region holds the rate;
- rates are clamped to positive min/max bounds;
- missing snapshots hold the current rate;
- config updates clamp the current rate;
- enabled and shadow flags default to false and are applied independently;
- disabled and shadow modes do not change current production behavior;
- PDisk actor restart preserves controller state and current rate.

### Quoter and NodeWarden tests

- static and adaptive updates use the same NodeWarden/controller path;
- a dynconfig push does not reset an adaptive rate unexpectedly;
- lowering and raising the rate changes throughput for newly quoted events;
- already scheduled events keep the old schedule for a measured bounded delay;
- balancing remains subject to the shared read quoter.

### Functional test

With real YDB processes, run foreground reads and replication on the same PDisk:

1. start replication with an active read-quoter limit;
2. apply foreground load and observe one-window rate decrease when p90 exceeds
   the target;
3. remove or reduce foreground load while replication still hits the quoter;
4. observe a rate increase after six good windows;
5. verify foreground latency recovery and eventual replication completion.

Run at least one HDD and one SSD/NVMe case. Include a light foreground workload
to verify that nearest-rank p90 remains usable with few samples.

## Recommended first implementation

Implement only:

1. `IsRepl` propagation for regular replication reads;
2. a five-second microsecond total-latency histogram for small foreground reads;
3. a plain `TReplicationRateController` inside `TPDiskRecord`;
4. NodeWarden configuration, quoter update, and monitoring wiring.

This keeps the existing scheduler, token protocol, network limits, write limit,
phantom-check path, and replication state machine unchanged.
