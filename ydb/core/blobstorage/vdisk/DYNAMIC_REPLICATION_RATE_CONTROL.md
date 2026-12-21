# Dynamic Replication Rate Control Design

## Status and scope

This document proposes a deliberately simple controller that adjusts the
per-PDisk replication read limit from the existing `ReadOnlineRt` load
counters. It is a design only; none of the described changes are implemented
yet.

The controller may react with a delay of several seconds. Short periods with a
rate that is too high or too low are acceptable. The design therefore favors a
small implementation and predictable failure behavior over exact attribution
of every background request.

The first version is load-based rather than latency-based. It reserves read
bandwidth according to offered `ReadOnlineRt` bytes and uses existing latency
monitoring only to validate the policy in shadow mode and during rollout.

The first version must:

- preserve current behavior while disabled;
- protect latency-sensitive `FastRead` and `Discover` traffic;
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

DSProxy `FastRead` and `Discover` requests map to
`NPriRead::HullOnlineRt`. PDisk already accounts them in the existing
`ReadOnlineRt` counters: `Requests`, `Bytes`, and `Results`.

Regular replication VGets use `AsyncRead`, which maps to
`NPriRead::HullOnlineOther` and is accounted in `ReadOnlineOther`. Therefore
replication does not pollute `ReadOnlineRt`; the first version needs no new
request marker or foreground-load metric. Foreground `AsyncRead` is not
protected by the first version.

## Components

The implementation consists of three parts:

1. snapshot five-second deltas of the existing PDisk `ReadOnlineRt` counters;
2. keep a plain controller class in each `TPDiskRecord`;
3. update the existing shared read quoter from NodeWarden.

```text
FastRead / Discover -> HullOnlineRt -> existing ReadOnlineRt counters
                                               |
                                     delta every 5 s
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

## PDisk load snapshot

`ReadOnlineRt` is an existing `TPDiskMon::TIoCounters` group. PDisk increments
its `Requests` and `Bytes` counters when a `HullOnlineRt` request arrives and
increments `Results` when it completes. The controller reuses these counters;
it does not add a second metric or inspect individual read sizes.

The primary input is the `Bytes` delta. Large reads naturally contribute more
bytes, so they reduce the replication budget without a size cutoff or latency
normalization. `Requests` and `Results` deltas are carried for monitoring and
for detecting an abnormal completion backlog, but they do not affect the first
control algorithm.

Balancing uses `HullLow`, and regular replication uses `HullOnlineOther`, so
neither contributes to `ReadOnlineRt` while both remain subject to their
existing scheduling and throttling rules.

### Publication

The PDisk actor wakeup follows `StatisticsUpdateIntervalMs`, which defaults to
one second. PDisk, not NodeWarden, owns the five-second observation interval. It
stores the monotonic time of the previous rate snapshot and, on each wakeup,
checks whether at least five seconds have elapsed. Only then does it read the
cumulative `ReadOnlineRt` counters and publish deltas from the previous
snapshot:

```cpp
struct TReplicationRateSample {
    ui32 PDiskId;
    ui64 WindowMicroseconds;
    ui64 OnlineRtReadRequests;
    ui64 OnlineRtReadBytes;
    ui64 OnlineRtReadResults;
};
```

Send the snapshot to the existing NodeWarden service ID as a small local
`TEvReplRateSample`. This keeps it separate from the protobuf-backed
`TEvControllerUpdateDiskStatus`, which continues to be sent on every PDisk
wakeup. No new monitoring counter and no new cluster protocol are required.

The snapshot must not reset the monitoring counters. It stores previous values
and calculates monotonically increasing counter deltas. Counter wrap or a value
smaller than the stored value starts a new baseline and produces no decision
for that window.

## Controller placement and state

`TPDiskRecord` owns a plain `TReplicationRateController` object next to
`ReplPDiskReadQuoter`. This placement has useful properties:

- the class is deterministic and easy to unit test;
- NodeWarden already receives PDisk metrics and runtime configuration;
- NodeWarden remains the only quoter writer;
- `TPDiskRecord`, the quoter, current rate, and controller state survive a PDisk
  actor restart;
- a restarted PDisk establishes a new counter baseline and produces no rate
  decision from the incomplete first window.

No action is taken when a snapshot is missing. The controller holds its current
rate until fresh data arrives.

## Control algorithm

For each PDisk the controller stores:

```text
MinRate <= CurrentRate <= MaxRate
ConsecutiveGoodWindows
```

For every valid snapshot, calculate the observed latency-sensitive read rate:

```text
OnlineRtBytesPerSecond =
    OnlineRtReadBytes * 1,000,000 / WindowMicroseconds

AvailableReplicationRate =
    max(0, MaxRate - OnlineRtBytesPerSecond)

DesiredRate =
    clamp(AvailableReplicationRate, MinRate, MaxRate)
```

This deliberately uses a one-user-byte-to-one-replication-byte approximation.
`MaxRate` is both the maximum replication rate on an idle PDisk and the read
bandwidth budget shared with `ReadOnlineRt` traffic. It is not an estimate of
all device work: writes, `HullOnlineOther`, and IOPS/seek cost are absent from
the first version.

For each five-second snapshot:

1. If `DesiredRate < CurrentRate`, decrease immediately to `DesiredRate` and
   reset `ConsecutiveGoodWindows`.
2. If `DesiredRate > CurrentRate`, increment `ConsecutiveGoodWindows`, capped
   at six. After six consecutive windows and only when the shared read quoter
   reported nonzero throttled time, increase by one bounded step toward
   `DesiredRate`, reset the counter, and apply unless shadow mode is enabled.
3. If the rates are equal, reset `ConsecutiveGoodWindows` and hold the rate.

This gives a fast decrease after one window of increased `ReadOnlineRt` load
and a slow increase after about 30 seconds of lower load. An empty
`ReadOnlineRt` window produces `DesiredRate = MaxRate`; it does not bypass the
replication-demand check.

The demand check is deliberately narrow: increase only when the shared quoter's
throttled time for the five-second window is greater than zero. Do not infer
demand from throughput or token state.

The demand gate prevents a low or absent `ReadOnlineRt` rate from raising the
limit when replication has no work or is blocked elsewhere. It must not be
removed as redundant.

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

The 10% increase ratio, five-second interval, and six good windows should
initially be code constants. They can become configuration only if production
data shows that tuning is necessary.

## Rate semantics and configuration

Minimal adaptive configuration per media type:

```text
AdaptiveReadRate {
    Enabled = false
    ShadowMode = false

    MediaType {
        MinReadBytesPerSecond
        MaxReadBytesPerSecond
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
- subtraction is saturating, and the result is always clamped to the positive
  `MinRate`;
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

- only `FastRead` and `Discover` (`HullOnlineRt`) being protected;
- foreground `AsyncRead` (`HullOnlineOther`) being absent from the signal;
- bytes being used as an approximation of device cost, without accounting for
  HDD seek rate or request size distribution;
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
- configured min and max rates;
- `ReadOnlineRt` request, byte, and result deltas for the window;
- calculated `ReadOnlineRt` bytes per second;
- consecutive good-window count;
- shared-quoter throttled time for the window;
- rate increase/decrease counters;
- reason for the last decision;
- time since the last snapshot.

Shadow mode calculates decisions but does not update the quoter. It validates
the relationship between `ReadOnlineRt` load and the calculated replication
budget, but it is open loop and therefore does not prove closed-loop
convergence.

## Rollout

1. Deploy counter snapshotting, controller, and monitoring in shadow mode.
   Compare `ReadOnlineRt` load, calculated rate, and existing read/write latency
   monitoring on each media type.
2. Enable enforcement with `MaxRate` equal to the old static rate. This permits
   decreases without expanding the previous resource envelope.
3. Raise `MaxRate` above the old static rate on a small set of nodes.
4. Validate foreground latency and replication completion during idle load,
   steady load, and foreground bursts.
5. Enable independently by media type and cluster.

## Test plan

### Counter snapshot tests

- `FastRead` and `Discover` increment `ReadOnlineRt`;
- replication and foreground `AsyncRead` do not increment `ReadOnlineRt`;
- large and small `HullOnlineRt` reads contribute their full byte sizes;
- one-second PDisk wakeups do not publish a sample before five seconds elapse;
- the first wakeup at or after five seconds publishes correct counter deltas;
- snapshotting does not reset the existing monitoring counters;
- counter reset or wrap establishes a new baseline without producing an
  invalid rate decision.

### Controller tests

- increased `ReadOnlineRt` bytes decrease the desired rate after one window;
- the desired rate subtracts observed `ReadOnlineRt` bytes per second and is
  clamped to positive min/max bounds;
- the increase step is 10% of `MaxRate`, rounded upward and clamped;
- six good windows increase the rate only when throttled time is nonzero, then
  reset the good-window counter;
- six good windows without demand hold the counter and rate;
- an empty `ReadOnlineRt` window cannot increase the rate without replication
  throttling demand;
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

With real YDB processes, run `GetFast` traffic and replication on the same
PDisk:

1. start replication with an active read-quoter limit;
2. apply `GetFast` load and observe a one-window rate decrease proportional to
   `ReadOnlineRt.Bytes`;
3. remove or reduce foreground load while replication still hits the quoter;
4. observe a rate increase after six good windows;
5. verify `GetFast` latency and eventual replication completion.

Run at least one HDD and one SSD/NVMe case. Include small random and large
sequential `GetFast` workloads to measure the limits of the byte-cost
approximation.

## Recommended first implementation

Implement only:

1. five-second deltas of the existing `ReadOnlineRt` counters;
2. a plain `TReplicationRateController` inside `TPDiskRecord`;
3. NodeWarden configuration, quoter update, and monitoring wiring.

This keeps the existing scheduler, token protocol, network limits, write limit,
VDisk/PDisk request path, and replication state machine unchanged.
