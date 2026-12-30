# Dynamic Replication Read Rate Control

## Goal and scope

Replication should use spare PDisk bandwidth without causing persistent latency
degradation for user traffic. The controller changes only the existing shared
per-PDisk replication read quoter. It does not change replication tokens, the
PDisk scheduler, network limits, write quotas, or the replication state
machine.

The control loop is deliberately slow and simple. A temporary rate overshoot,
undershoot, or a one-step oscillation around the configured latency limit is
acceptable. Avoiding a self-sustaining overload and retaining a strictly
positive replication limit are the safety requirements.

## Existing limits

NodeWarden owns one replication read quoter and one replication write quoter
for every local PDisk. All VDisks on that PDisk share these objects.

| Limit | Scope | Adaptive controller |
|---|---|---|
| `MediaTypeQuota.ReadBytesPerSecond` | PDisk | Initial rate and minimum |
| `MediaTypeQuota.AdaptiveMaxReadBytesPerSecond` | PDisk | Optional maximum |
| `MediaTypeQuota.WriteBytesPerSecond` | PDisk | Unchanged |
| `TotalRequestBytesPerSecond` | Node | Unchanged |
| `TotalResponseBytesPerSecond` | Node | Unchanged |
| `MaxInFlightReadBytes` | Node | Unchanged |
| Replication token | Destination PDisk | Unchanged |

Balancing reads share the replication read quoter and therefore receive the
same limit.

The existing ICB controls remain the runtime source of the static/minimum
read rate. The adaptive result is stored as a separate quoter override and is
never written back to ICB.

## Configuration and compatibility

Adaptive control extends the existing per-media quota:

```protobuf
message TMediaTypeQuota {
    optional EPDiskType Type = 1;
    optional uint64 ReadBytesPerSecond = 2;
    optional uint64 WriteBytesPerSecond = 3;
    optional uint64 AdaptiveMaxReadBytesPerSecond = 4;
    optional uint64 MaxUserLatencyOnReplicationMs = 5;
}
```

The fields select one of three modes:

1. Without `AdaptiveMaxReadBytesPerSecond`, the read limit is static. This is
   the original behavior.
2. With `AdaptiveMaxReadBytesPerSecond`, but without
   `MaxUserLatencyOnReplicationMs`, the existing foreground-bandwidth feedback
   algorithm is used.
3. With both optional fields, the latency-gradient algorithm described below
   is used.

This makes adding the latency controller backward compatible: existing
configurations and configurations using the first adaptive controller retain
their behavior.

For either adaptive mode:

```text
0 < ReadBytesPerSecond <= CurrentRate <= AdaptiveMaxReadBytesPerSecond
```

Both bounds must be positive. Zero is invalid because `TEventsQuoter`
interprets a zero byte rate as unlimited. The maximum user latency must also be
positive. Invalid adaptive settings are ignored and NodeWarden retains the
static `ReadBytesPerSecond` behavior.

`ReadBytesPerSecond` is a limiter value, not a progress guarantee. Replication
can still wait for a token, source data, the network, or the destination write
path.

## User-latency signal

The latency controller protects these existing PDisk response-time
histograms:

- `GetResponseHullOnlineRt` for `FastRead` and `Discover`;
- `LogResponseTime` for `PutTabletLog`;
- `WriteResponseHullHugeUser` for large `TabletLog` and `PutUserData` writes.

PDisk takes cumulative snapshots of the three existing histograms. Every five
seconds it subtracts the previous bucket values, pools the interval buckets,
and calculates one p90 value in milliseconds. The percentile is linearly
interpolated inside the selected histogram bucket, using the same model as
Prometheus `histogram_quantile`. Using the bucket upper bound directly would
turn a small distribution change into a `32 -> 64 ms` step on the default ROT
histogram and produce a false 100% latency gradient. No new request latency
instrumentation is introduced.

Regular replication reads use `HullOnlineOther`, and replicated SST writes use
`HullComp`, so neither enters this signal. `LogResponseTime` may contain a small
amount of internal log traffic; this conservative contamination is accepted.

Pooling means the signal is the p90 of all protected requests, not the maximum
of three independent class percentiles. This intentionally keeps the first
implementation and its configuration small.

### Sampling and transport

The PDisk actor wakes with `StatisticsUpdateIntervalMs`, normally every second.
PDisk itself waits until at least five seconds have elapsed before taking the
next histogram delta; NodeWarden must not combine one-second percentiles.

The local `TEvReplRateSample` sent to the NodeWarden service contains:

```cpp
ui32 PDiskId;
ui64 WindowMicroseconds;
ui64 OnlineRtReadBytes;
ui64 ForegroundWriteBytes;
ui64 UserLatencyMs;
ui64 UserLatencySamples;
bool DeviceStalled;
```

The byte fields are retained for the original bandwidth-feedback mode. The
latency mode uses the latency value, sample count, and stall flag. This is a
local actor event; it is not serialized or sent between nodes and adds no
cluster wire-compatibility requirement.

Histogram reset, counter reset, or PDisk actor restart establishes a new
baseline and produces no decision from the incomplete interval. The controller
and quoter live in `TPDiskRecord`, so their current rate survives a PDisk actor
restart.

## Latency-gradient controller

For each PDisk the controller stores:

```text
CurrentRate
LatencyReference
IncreaseEligibleWindows
SettlingWindows
```

The increase step is ten percent of the configured maximum, rounded upward:

```text
RateStep = ceil(AdaptiveMaxReadBytesPerSecond / 10)
```

The latency gradient compares consecutive usable windows:

```text
Gradient = (CurrentLatency - LatencyReference)
           / max(LatencyReference, 1 ms)
```

The fixed five-second interval makes an additional division by elapsed time
unnecessary. The value is a relative window-to-window slope rather than a
physical derivative in milliseconds per second.

### Absolute latency guard

First, for every nonempty window:

```text
if CurrentLatency >= MaxUserLatencyOnReplicationMs:
    CurrentRate = ReadBytesPerSecond
    IncreaseEligibleWindows = 0
```

This check is unconditional, including during a settling window and when the
rate is already at the minimum. It recovers from a missed rising edge and from
a stable high-latency plateau.

No separate saturated state or hysteresis is needed:

- if user traffic alone exceeds the limit at the minimum rate, every window
  resets the growth counter and the rate cannot increase;
- if the minimum is safe but the first increase step reaches the limit, the
  controller alternates by at most one step. This small sawtooth is accepted.

### Proportional decrease

A relative increase of up to ten percent is treated as noise and permits the
normal increase path. Above that deadband, the controller moves back one or
more rate steps:

```text
Deadband = 0.10
GradientPerBackStep = 0.25

if Gradient > Deadband:
    BackSteps = max(1, ceil((Gradient - Deadband)
                            / GradientPerBackStep))
    CurrentRate = max(ReadBytesPerSecond,
                      CurrentRate - BackSteps * RateStep)
    IncreaseEligibleWindows = 0
```

Examples:

| Gradient | Decision |
|---:|---|
| `0.00` | Increase remains eligible |
| `0.10` | Increase remains eligible |
| `0.25` | Move back one step |
| `0.50` | Move back two steps |

The decrease is bounded by the configured minimum and cannot underflow.

### Slow increase

For a nonempty window whose gradient is at most the deadband, or an empty
window on a healthy device, increment `IncreaseEligibleWindows`. After six
eligible windows, increase by one bounded `RateStep`, but only if the shared
replication read quoter accumulated nonzero throttled time:

```text
if IncreaseEligibleWindows == 6 and HasReplicationDemand:
    CurrentRate = min(AdaptiveMaxReadBytesPerSecond,
                      CurrentRate + RateStep)
    IncreaseEligibleWindows = 0
```

The demand check prevents an idle PDisk from raising the rate when there is no
active replication, or when replication is blocked somewhere other than the
read quoter. It must not be removed merely because an empty healthy interval is
increase-eligible.

At one increase per six five-second windows, reaching the maximum takes at most
ten steps, or roughly five minutes. If production needs faster probing, reduce
the number of eligible windows rather than enlarge the step.

### Settling after a rate change

After an actual increase or decrease, one subsequent window is ignored for the
gradient calculation. This prevents the response to the rate change from being
immediately interpreted as a new independent trend. The absolute latency guard
still runs during this window.

### Empty samples and a stalled device

No completed protected request means there is no latency percentile. An empty
window on a healthy device is considered increase-eligible; the demand gate
still prevents an increase without throttled replication.

A device may instead have outstanding I/O but complete nothing during the
whole window. PDisk marks this condition when device takeoffs and landings are
unequal and the landing count has not advanced since the previous sample. In
that case the controller holds the current rate, clears the increase counter,
and drops the old latency reference. This rule is important because a stalled
device otherwise looks like an idle device to a completion-based histogram.

## Original bandwidth-feedback mode

When the adaptive maximum is present but the maximum user latency is absent,
the existing controller is unchanged. It derives foreground byte rates from
`ReadOnlineRt`, `WriteLog`, and `WriteHugeUser` deltas:

```text
DesiredRate = clamp(
    AdaptiveMaxReadBytesPerSecond
        - OnlineRtReadBytesPerSecond
        - ForegroundWriteBytesPerSecond,
    ReadBytesPerSecond,
    AdaptiveMaxReadBytesPerSecond)
```

It decreases immediately toward `DesiredRate` and uses the same six-window,
quoter-demand-gated additive increase. Keeping this mode avoids changing the
meaning of an already deployed adaptive configuration.

## Component ownership

```text
PDisk monitoring histograms
        |
        | five-second local sample
        v
NodeWarden::TPDiskRecord
  TReplicationRateController
        |
        | adaptive override
        v
shared ReplPDiskReadQuoter
        |
        +-- replication reads from local VDisks
        +-- balancing reads
```

NodeWarden remains the only quoter writer. No controller actor, actor ID,
generation protocol, or cross-node event is needed.

Already scheduled quoter events retain the old schedule after a rate change.
This produces a short delayed response but does not change the eventual limit.

## Monitoring

`ReplPDiskReadRateBytesPerSecond` exposes the current allowed replication read
rate for each PDisk. Existing latency histograms and quoter throttling counters
provide the inputs needed to compare user latency, replication demand, and the
chosen rate.

The controller additionally exposes these per-PDisk sensors:

- `ReplPDiskReadUserLatencyMs` and `ReplPDiskReadUserLatencySamples`;
- `ReplPDiskReadUserLatencyGradientPermille`;
- `ReplPDiskReadBackSteps`;
- `ReplPDiskReadIncreaseEligibleWindows`;
- `ReplPDiskReadHasDemand`;
- cumulative `ReplPDiskReadLatencyLimitHits`;
- cumulative `ReplPDiskReadGradientHits`;
- cumulative `ReplPDiskReadRateIncreases`;
- cumulative `ReplPDiskReadDeviceStallWindows`.

The hit counters explain the decision without introducing a decision-state
enum into the controller.

## Tests

Controller unit tests cover:

- disabled and original bandwidth-feedback behavior;
- the ten-percent increase step and six-window delay;
- no increase without quoter demand;
- the latency deadband;
- one- and multi-step proportional decreases;
- clamping at the positive minimum and maximum;
- the absolute latency reset, including repeated overload at minimum;
- a small accepted one-step sawtooth around the absolute limit;
- empty healthy windows and empty stalled-device windows;
- one settling window after every actual rate change;
- invalid ranges and a zero maximum latency.

Integration tests should additionally verify:

- a five-second histogram delta and interpolated pooled p90;
- a PDisk restart establishes a new histogram baseline while retaining the
  current quoter rate;
- replication increases on an idle healthy PDisk with sustained demand;
- `FastRead`, `PutTabletLog`, and `PutUserData` latency growth decreases the
  rate;
- stable latency above the configured maximum resets the rate to the minimum;
- foreground work completes and replication eventually finishes.

## Possible future improvements

If production data shows persistent oscillation or poor utilization, consider
BBR-like delivered-bandwidth estimation or Vegas-like queue-delay baselines.
Do not add gain cycling, deliberate overshoot, per-class targets, or size
buckets without measurements showing that the simple relative-gradient model
is insufficient.
