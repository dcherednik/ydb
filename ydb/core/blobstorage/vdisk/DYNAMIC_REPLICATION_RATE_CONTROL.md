# Dynamic Replication Rate Control Design

## Status and scope

This document describes a deliberately simple controller that adjusts the
per-PDisk replication read limit from existing latency-sensitive read and
foreground write load counters.

The controller may react with a delay of several seconds. Short periods with a
rate that is too high or too low are acceptable. The design therefore favors a
small implementation and predictable failure behavior over exact attribution
of every background request.

The first version is load-based rather than latency-based. It reserves device
bandwidth according to offered `ReadOnlineRt`, `WriteLog`, and `WriteHugeUser`
bytes and uses existing latency monitoring to validate the policy during
canary rollout.

The first version must:

- preserve current behavior while disabled;
- protect latency-sensitive `FastRead` and `Discover` traffic;
- protect foreground log and huge-user writes;
- use otherwise idle PDisk bandwidth for replication;
- operate independently for each PDisk;
- keep every adaptive rate strictly positive because rate zero means unlimited;
- avoid changes to the PDisk scheduler and replication state machine.

## Current behavior

NodeWarden creates one replication read quoter and one replication write quoter
for every local PDisk. All local VDisks on that PDisk share those objects. The
static read rate can already be changed at runtime through the existing
`VDiskControls.ReplPDiskReadBytesPerSecond*` ICB controls.

The relevant limits have different scopes:

| Limit | Scope | First-version handling |
|---|---|---|
| `MediaTypeQuota.ReadBytesPerSecond` | Per PDisk | Static rate and adaptive minimum |
| `MediaTypeQuota.AdaptiveMaxReadBytesPerSecond` | Per PDisk | Optional adaptive maximum |
| `MediaTypeQuota.WriteBytesPerSecond` | Per PDisk | Static |
| `TotalRequestBytesPerSecond` | Per node | Static upper bound |
| `TotalResponseBytesPerSecond` | Per node | Static upper bound |
| `MaxInFlightReadBytes` | Per node | Unchanged |
| Replication token | Per destination PDisk | Unchanged |
| Balancing reads | Share the replication read quoter | Follow the same adaptive rate |

DSProxy `FastRead` and `Discover` requests map to
`NPriRead::HullOnlineRt`. PDisk already accounts them in the existing
`ReadOnlineRt` counters: `Requests`, `Bytes`, and `Results`.

PDisk accounts log writes in `WriteLog` and large `TabletLog`/`UserData`
writes in `WriteHugeUser`. The first version treats their request-byte deltas
as foreground write load. It deliberately excludes `WriteHugeAsync`,
`WriteFresh`, `WriteComp`, and `WriteSyncLog`; in particular, replication SST
writes use `WriteComp` and must not feed back into the replication read
controller.

Regular replication VGets use `AsyncRead`, which maps to
`NPriRead::HullOnlineOther` and is accounted in `ReadOnlineOther`. Therefore
replication does not pollute `ReadOnlineRt`; the first version needs no new
request marker or foreground-load metric. Foreground `AsyncRead` is not
protected by the first version.

## Components

The implementation consists of three parts:

1. snapshot five-second deltas of the existing PDisk `ReadOnlineRt`,
   `WriteLog`, and `WriteHugeUser` counters;
2. keep a plain controller class in each `TPDiskRecord`;
3. update the existing shared read quoter from NodeWarden.

```text
FastRead / Discover -> HullOnlineRt -> existing ReadOnlineRt counters
                                               |
foreground writes -> WriteLog + WriteHugeUser -+
                                               |
                                     delta every 5 s
                                               |
                                               v
                                NodeWarden::TPDiskRecord
                             TReplicationRateController
                                               |
                                               v
                          ReplPDiskReadQuoter adaptive override
```

No separate controller actor, actor ID, generation, or lifecycle protocol is
needed.

## PDisk load snapshot

`ReadOnlineRt`, `WriteLog`, and `WriteHugeUser` are existing
`TPDiskMon::TIoCounters` groups. PDisk increments their `Requests` and `Bytes`
counters when a request arrives and increments `Results` when it completes.
The controller reuses only the existing `Bytes` counters; it does not add a
second metric or inspect individual request sizes.

The primary input is the combined `Bytes` delta. Large reads and writes
naturally contribute more bytes, so they reduce the replication budget without
a size cutoff or latency normalization. Existing `Requests` and `Results`
monitoring remains unchanged and is not duplicated in the controller sample.

Balancing uses `HullLow`, and regular replication uses `HullOnlineOther`, so
neither contributes to `ReadOnlineRt` while both remain subject to their
existing scheduling and throttling rules.

### Publication

The PDisk actor wakeup follows `StatisticsUpdateIntervalMs`, which defaults to
one second. PDisk, not NodeWarden, owns the five-second observation interval. It
stores the monotonic time of the previous rate snapshot and, on each wakeup,
checks whether at least five seconds have elapsed. Only then does it read the
cumulative `ReadOnlineRt.Bytes`, `WriteLog.Bytes`, and `WriteHugeUser.Bytes`
counters and publish their deltas from the previous snapshot:

```cpp
struct TReplicationRateSample {
    ui32 PDiskId;
    ui64 WindowMicroseconds;
    ui64 OnlineRtReadBytes;
    ui64 ForegroundWriteBytes;
};
```

Send the snapshot to the existing NodeWarden service ID as a small local
`TEvReplRateSample`. This keeps it separate from the protobuf-backed
`TEvControllerUpdateDiskStatus`, which continues to be sent on every PDisk
wakeup. No new monitoring counter and no new cluster protocol are required.

The snapshot must not reset the monitoring counter. It stores the previous
value and calculates a monotonically increasing counter delta. Counter wrap or
a value smaller than the stored value starts a new baseline and produces no
decision for that window.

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
ReadBytesPerSecond <= CurrentRate <= AdaptiveMaxReadBytesPerSecond
IncreaseEligibleWindows
```

For every valid snapshot, calculate the observed foreground load rates:

```text
OnlineRtBytesPerSecond =
    OnlineRtReadBytes * 1,000,000 / WindowMicroseconds

ForegroundWriteBytesPerSecond =
    ForegroundWriteBytes * 1,000,000 / WindowMicroseconds

AvailableReplicationRate =
    max(0, AdaptiveMaxReadBytesPerSecond
        - OnlineRtBytesPerSecond
        - ForegroundWriteBytesPerSecond)

DesiredRate =
    clamp(AvailableReplicationRate,
          ReadBytesPerSecond,
          AdaptiveMaxReadBytesPerSecond)
```

This deliberately uses a one-foreground-byte-to-one-replication-byte
approximation. `AdaptiveMaxReadBytesPerSecond` is both the maximum replication
rate on an idle PDisk and the device bandwidth budget shared with
`ReadOnlineRt`, `WriteLog`, and `WriteHugeUser` traffic. It is not an estimate
of all device work: background writes, `HullOnlineOther`, and IOPS/seek cost
are absent from the first version.

For each five-second snapshot:

1. If `DesiredRate < CurrentRate`, decrease immediately to `DesiredRate` and
   reset `IncreaseEligibleWindows`.
2. If `DesiredRate > CurrentRate`, increment `IncreaseEligibleWindows`, capped
   at six. After six consecutive windows and only when the shared read quoter
   reported nonzero throttled time, increase by one bounded step toward
   `DesiredRate` and reset the counter.
3. If the rates are equal, reset `IncreaseEligibleWindows` and hold the rate.

This gives a fast decrease after one window of increased foreground read or
write load and a slow increase after about 30 seconds of lower load. A window
with no foreground reads or writes produces
`DesiredRate = AdaptiveMaxReadBytesPerSecond`; it does not bypass the
replication-demand check.

The demand check is deliberately narrow: increase only when the shared quoter's
throttled time for the five-second window is greater than zero. Do not infer
demand from throughput or token state.

The demand gate prevents low or absent foreground load from raising the limit
when replication has no work or is blocked elsewhere. It must not be removed
as redundant.

Reuse the merged throttled-time calculation already performed by
`TEventsQuoter`. The shared per-PDisk quoter should expose a cumulative
throttled-microseconds value, and `TPDiskRecord` keeps the previous value to
obtain the five-second delta. Existing per-VDisk throttling monitoring may remain
unchanged. This is part of NodeWarden/quoter wiring, not a second demand model.

Define the additive increase step as 10% of the configured adaptive maximum:

```text
IncreaseStep = max(1, ceil(AdaptiveMaxReadBytesPerSecond * 0.10))
```

With one increase after every six increase-eligible five-second windows, moving
from a very small `ReadBytesPerSecond` to
`AdaptiveMaxReadBytesPerSecond` takes at most ten steps, or about five minutes.
If production needs faster recovery, reduce the number of required
increase-eligible windows; do not enlarge the percentage step, which would
make every media type jump too aggressively near its limit.

The 10% increase ratio, five-second interval, and six increase-eligible windows
should initially be code constants. They can become configuration only if
production data shows that tuning is necessary.

## Future control improvements

The first version intentionally does not implement the following mechanisms.
Consider them only if disabled-mode telemetry, canary enforcement, or production
data shows oscillation, systematic underutilization, or weak correlation
between `ReadOnlineRt.Bytes` and `GetFast` latency.

### Stabilization around the desired rate

A rate deadband can suppress changes caused by small window-to-window load
fluctuations:

```text
RateDeadband = 0.05 * AdaptiveMaxReadBytesPerSecond

DesiredRate < CurrentRate - RateDeadband -> decrease
DesiredRate > CurrentRate + RateDeadband -> count an increase-eligible window
otherwise                               -> hold
```

Another option is a short max-filter over two or three `ReadOnlineRt` windows.
It prevents a temporary reduction in the observed foreground rate from being
treated as immediately available bandwidth. The existing requirement for six
increase-eligible windows already provides similar protection on the increase
path, so add a max-filter only if measurements show that it adds value.

### BBR-inspired bandwidth estimation

A later controller may estimate available PDisk bandwidth from delivered
foreground and replication throughput instead of treating configured
`AdaptiveMaxReadBytesPerSecond` as the bandwidth budget. BBR-like ideas
applicable here are:

- keep a windowed maximum of observed delivered bandwidth;
- distinguish a bandwidth-limited replication flow from an application-limited
  one; the existing nonzero quoter-throttled-time check already serves this
  purpose approximately;
- pace replication through the existing read quoter.

Do not add BBR gain cycling or deliberate bandwidth probes by default. Such
probes intentionally overshoot the estimated capacity and may periodically
hurt `GetFast` latency. A complete BBR analogue would also require actual
delivered replication throughput and control of in-flight replication bytes,
which are outside the first-version scope.

### Vegas-inspired latency guard

If `ReadOnlineRt.Bytes` does not protect `GetFast` latency sufficiently, add a
secondary guard based on existing `HullOnlineRt` latency monitoring:

```text
QueueDelayEstimate = CurrentOnlineRtLatency - BaseOnlineRtLatency

QueueDelayEstimate > HighThreshold -> decrease
QueueDelayEstimate < LowThreshold  -> allow increase
otherwise                          -> hold
```

Reuse the existing `GetResponseHullOnlineRt` histogram rather than introduce a
new request class or monitoring metric. Before enforcement, define how to
derive interval values from the cumulative histogram and validate the effects
of request size, media type, sparse traffic, and an outdated minimum-latency
baseline.

## Rate semantics and configuration

Adaptive control extends the existing per-media quota with one optional field:

```protobuf
message TMediaTypeQuota {
    required EPDiskType Type = 1;
    optional uint64 ReadBytesPerSecond = 2;
    optional uint64 WriteBytesPerSecond = 3;
    optional uint64 AdaptiveMaxReadBytesPerSecond = 4;
}
```

Rules:

- absence of `AdaptiveMaxReadBytesPerSecond` disables adaptive control and
  applies `ReadBytesPerSecond` exactly as before;
- presence of `AdaptiveMaxReadBytesPerSecond` enables adaptive control for that
  media type;
- `ReadBytesPerSecond` is both the initial rate and the adaptive lower bound;
- `AdaptiveMaxReadBytesPerSecond` is the upper bound and the bandwidth budget
  shared with `ReadOnlineRt`, `WriteLog`, and `WriteHugeUser` traffic;
- when adaptive control is enabled, both values must be greater than zero and
  the maximum must not be smaller than `ReadBytesPerSecond`;
- zero is invalid for either adaptive bound because `TEventsQuoter` interprets
  zero as unlimited;
- subtraction is saturating, and the result is always clamped to the positive
  `ReadBytesPerSecond` lower bound;
- an invalid adaptive maximum is ignored and the static
  `ReadBytesPerSecond` behavior is retained;
- `AdaptiveMaxReadBytesPerSecond` is read from the startup BlobStorage config;
- the existing per-media ICB read-rate control remains the runtime source of
  the lower/static rate and clamps the controller on the next sample;
- if an ICB value makes the adaptive range invalid, NodeWarden clears the
  adaptive override and retains the static ICB behavior.

`ReadBytesPerSecond` is the lowest value of the adaptive limiter, not a progress
guarantee.
Replication may still wait for a token, source data, network capacity, or the
destination write path.

The quoter keeps the shared ICB control as its static default and a separate
per-PDisk adaptive override. The controller never writes its result back into
the shared ICB control, so one PDisk cannot change another PDisk's base rate.

## Accepted approximations

The first version deliberately accepts:

- only `FastRead` and `Discover` (`HullOnlineRt`) being protected;
- foreground `AsyncRead` (`HullOnlineOther`) being absent from the signal;
- bytes being used as an approximation of device cost, without accounting for
  HDD seek rate or request size distribution;
- background writes and foreground `AsyncBlob` writes being absent from the
  control signal;
- `WriteLog` containing some internal metadata writes in addition to
  foreground payload;
- already scheduled quoter events retaining the previous rate;
- a five-second empty period after PDisk restart;
- temporary over- or under-throttling while the controller converges.

Existing `LogResponseTime` and `WriteResponseHullHugeUser` monitoring can be
compared with replication rate during canary rollout. No write-latency fields
are added to the new snapshot.

Already scheduled events are not rescheduled by
the quoter's adaptive override. Measure the resulting delay in a focused
quoter test; no backlog model is required for the first version.

## Monitoring

Expose per PDisk:

- enabled state;
- current allowed read rate as the `ReplPDiskReadRateBytesPerSecond` gauge;
- calculated rate;
- configured min and max rates;
- `ReadOnlineRt` byte delta for the window;
- calculated `ReadOnlineRt` bytes per second;
- foreground write byte delta for the window;
- calculated foreground write bytes per second;
- increase-eligible window count;
- shared-quoter throttled time for the window;
- rate increase/decrease counters;
- time since the last snapshot.

## Rollout

1. Deploy counter snapshotting, controller code, and monitoring without setting
   `AdaptiveMaxReadBytesPerSecond`. This preserves the old static behavior.
2. On a small canary set, set `AdaptiveMaxReadBytesPerSecond` equal to the old
   static rate. This enables the control path without expanding the previous
   resource envelope.
3. Validate convergence, foreground latency, and replication completion during
   idle load, steady load, and foreground bursts.
4. Raise `AdaptiveMaxReadBytesPerSecond` above the old static rate on the
   canary set.
5. Enable independently by media type and cluster.

## Test plan

### Counter snapshot tests

- `FastRead` and `Discover` increment `ReadOnlineRt`;
- replication and foreground `AsyncRead` do not increment `ReadOnlineRt`;
- large and small `HullOnlineRt` reads contribute their full byte sizes;
- `WriteLog` and `WriteHugeUser` contribute to foreground write bytes;
- replication `WriteComp` and background write classes do not contribute;
- one-second PDisk wakeups do not publish a sample before five seconds elapse;
- the first wakeup at or after five seconds publishes the correct byte delta;
- snapshotting does not reset the existing monitoring counters;
- counter reset or wrap establishes a new baseline without producing an
  invalid rate decision.

### Controller tests

- increased `ReadOnlineRt` bytes decrease the desired rate after one window;
- foreground write bytes decrease the desired rate after one window;
- the desired rate subtracts observed foreground read and write bytes per
  second and is clamped to positive min/max bounds;
- the increase step is 10% of `AdaptiveMaxReadBytesPerSecond`, rounded upward
  and clamped;
- six increase-eligible windows increase the rate only when throttled time is
  nonzero, then reset the counter;
- six increase-eligible windows without demand hold the counter and rate;
- a window without foreground reads or writes cannot increase the rate without
  replication throttling demand;
- rates are clamped to positive min/max bounds;
- missing snapshots hold the current rate;
- ICB updates of the lower/static rate clamp the current rate;
- absence of `AdaptiveMaxReadBytesPerSecond` does not change current production
  behavior;
- PDisk actor restart preserves controller state and current rate.

### Quoter and NodeWarden tests

- the adaptive override does not modify the shared ICB default;
- an ICB update does not reset an adaptive rate unexpectedly;
- lowering and raising the rate changes throughput for newly quoted events;
- already scheduled events keep the old schedule for a measured bounded delay;
- balancing remains subject to the shared read quoter.

### Functional test

With real YDB processes, run foreground traffic and replication on the same
PDisk:

1. start replication with an active read-quoter limit;
2. apply `GetFast` load and observe a one-window rate decrease proportional to
   `ReadOnlineRt.Bytes`;
3. separately apply foreground write load and observe a one-window rate
   decrease from `WriteLog.Bytes` and `WriteHugeUser.Bytes`;
4. remove or reduce foreground load while replication still hits the quoter;
5. observe a rate increase after six increase-eligible windows;
6. verify foreground latency and eventual replication completion.

Run at least one HDD and one SSD/NVMe case. Include small random and large
sequential `GetFast` workloads to measure the limits of the byte-cost
approximation.

## Recommended first implementation

Implement only:

1. five-second deltas of the existing `ReadOnlineRt`, `WriteLog`, and
   `WriteHugeUser` counters;
2. a plain `TReplicationRateController` inside `TPDiskRecord`;
3. NodeWarden configuration, quoter update, and monitoring wiring.

This keeps the existing scheduler, token protocol, network limits, write limit,
VDisk/PDisk request path, and replication state machine unchanged.
