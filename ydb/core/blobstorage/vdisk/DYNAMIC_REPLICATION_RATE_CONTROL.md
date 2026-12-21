# Dynamic Replication Rate Control Design

## Status and scope

This document proposes a design for adapting the replication I/O rate to the
latency of foreground user requests. It is a design only; none of the described
components or configuration fields are implemented yet.

The initial scope is replication reads. Replication read throttling currently
reserves disk bandwidth for foreground reads, but a static limit cannot reuse
the reserved bandwidth while foreground traffic is low. The intended response
time of the controller is 5--15 seconds, so the control loop does not have to be
integrated into the PDisk scheduler.

The design must have these properties:

- preserve the current static-rate behavior while the feature is disabled;
- protect foreground request latency;
- use otherwise idle device bandwidth for replication;
- operate independently for every PDisk;
- keep replication progressing at a configured minimum rate;
- retain static node-level network limits as safety boundaries;
- provide a shadow mode and enough monitoring for a gradual rollout.

## Existing control points

NodeWarden creates separate replication read and write quoters for every local
PDisk. All VDisks placed on that PDisk share these objects. The relevant rates
can already be changed at runtime with `TReplQuoter::UpdateBytesPerSecond()`.

The existing limits have different scopes:

| Limit | Scope | Proposed handling |
|---|---|---|
| `MediaTypeQuota.ReadBytesPerSecond` | One quoter object per PDisk | Dynamically adjusted for replication reads |
| `MediaTypeQuota.WriteBytesPerSecond` | One quoter object per PDisk | Remains static in the first version |
| `TotalRequestBytesPerSecond` | Aggregate per node | Remains a static upper bound |
| `TotalResponseBytesPerSecond` | Aggregate per node | Remains a static upper bound |
| `MaxInFlightReadBytes` | Aggregate per node | Not changed by the controller |
| Replication token | One active holder per destination PDisk | Orthogonal to rate control |
| `ReplMaxQuantumBytes` | One destination replication job | Not changed by the controller |

Replication reads are classified as `HullLow` at the PDisk boundary. Foreground
reads use `HullOnlineRt` and `HullOnlineOther`. PDisk already records queue and
response latency separately for these priority classes, which makes it possible
to observe foreground latency without including replication requests in the
feedback signal.

## Proposed architecture

Use one `TReplicationRateController` actor per local PDisk:

```text
Foreground PDisk reads
 HullOnlineRt / HullOnlineOther
              |
              v
   Rolling latency accumulator
 p95/p99, sample count, busy time
              |
              | sample every 5 seconds
              v
 TReplicationRateController[PDisk]
              |
              v
 ReplPDiskReadQuoter::UpdateBytesPerSecond()
              |
              v
       Replication reads
```

NodeWarden should own the controller lifecycle because it already owns the
per-PDisk quoter, creates and removes local PDisks, and applies runtime
BlobStorage configuration updates. The controller may run on the regular
BlobStorage executor pool; it is not on the request execution path.

PDisk remains responsible only for collecting device-local measurements. Its
periodic statistics update should publish a compact structured snapshot to the
controller. Monitoring counters must not be used as an internal API: looking up
counter trees by string names would create a fragile dependency between the
controller and monitoring layout.

A conceptual snapshot is:

```cpp
struct TForegroundReadLatencySample {
    ui32 PDiskId;
    TDuration Window;
    ui64 OnlineRtSamples;
    TDuration OnlineRtQueueP95;
    TDuration OnlineRtQueueP99;
    TDuration OnlineRtResponseP95;
    TDuration OnlineRtResponseP99;
    ui64 OnlineOtherSamples;
    TDuration OnlineOtherQueueP95;
    TDuration OnlineOtherQueueP99;
    TDuration OnlineOtherResponseP95;
    TDuration OnlineOtherResponseP99;
    ui64 DeviceBusyTimeMs;
};
```

This is a local implementation interface, not a proposed wire protocol. A push
model is preferable: PDisk already rotates its statistics periodically and can
send a snapshot after completing an observation interval. A pull event is also
possible, but it adds request state without improving the control loop.

The completion path must only update bounded atomic accumulators. Percentile
calculation, window rotation, actor messaging, and rate decisions must stay off
the PDisk completion thread.

## Feedback signal

### Why PDisk-local latency

VDisk records end-to-end latency by request handle class. This is useful for
validation and alerting, but it includes network delay, actor scheduling, Hull
processing, and VDisk queues. A controller using that value could reduce the
replication rate in response to a problem unrelated to the physical disk. It is
also harder to attribute an end-to-end sample to one PDisk when aggregating
several VDisks.

PDisk-local latency is a better control signal because it measures the resource
whose replication rate is being adjusted. The proposed signal combines:

1. foreground read queue latency, which directly reflects contention;
2. foreground read response latency, which also detects service-time and seek
   degradation, particularly on rotational media;
3. device busy time as a secondary guard and diagnostic signal.

`DeviceBusyTimeMsPerSec` alone is insufficient. It includes both foreground and
replication I/O, so a successful replication workload naturally drives it close
to 1000 ms/s even when no user traffic exists.

### Request classes

The read controller should observe:

- `HullOnlineRt`, representing latency-sensitive online reads;
- `HullOnlineOther`, representing other foreground online reads.

It must exclude:

- `HullLow`, which contains replication/background reads;
- `HullComp`, `HullLoad`, and `SyncLog`, which do not represent the foreground
  read latency objective of the first version.

The two foreground classes should retain separate targets. Taking the maximum
normalized pressure prevents a healthy best-effort class from hiding excessive
latency in real-time reads.

### Windowing

The controller should make a decision every 5 seconds from a rolling 10--15
second window. This filters individual outliers while meeting the required
reaction time.

The window must be time based rather than expressed as a fixed number of PDisk
statistics frames because `StatisticsUpdateIntervalMs` is configurable. Every
snapshot must include sample counts so that the controller can distinguish low
latency from an empty observation window.

## Control algorithm

Use an additive-increase/multiplicative-decrease controller with hysteresis.
For each PDisk it maintains:

```text
MinRate <= CurrentRate <= MaxRate
```

For a window with enough samples, calculate normalized pressure:

```text
ReadPressure = max(
    OnlineRtQueueP99       / OnlineRtQueueTarget,
    OnlineRtResponseP99    / OnlineRtResponseTarget,
    OnlineOtherQueueP99    / OnlineOtherQueueTarget,
    OnlineOtherResponseP99 / OnlineOtherResponseTarget)
```

Recommended state transitions:

- `ReadPressure > 1.0`: immediately decrease the rate, initially by a factor of
  0.7, and clamp it to `MinRate`;
- `ReadPressure < 0.7` for two consecutive windows: increase the rate by a
  bounded step, and clamp it to `MaxRate`;
- `0.7 <= ReadPressure <= 1.0`: keep the current rate;
- no foreground samples for several windows: gradually increase toward
  `MaxRate`, because idle bandwidth is the resource the feature is intended to
  recover;
- too few but nonzero samples: keep the current rate until there is enough
  evidence to move it;
- device halt, I/O errors, stale telemetry, or extreme foreground latency:
  immediately use the configured safe rate.

Rate reduction should be faster than rate increase. This limits the latency
impact of a foreground burst and reduces oscillation when the device is near
saturation.

The first implementation should keep the algorithm deterministic and avoid a
general PID controller. Device latency is nonlinear, traffic is bursty, and the
actuator has delay; a PID controller would require substantially more tuning and
anti-windup logic without a demonstrated benefit.

## Configuration model

The adaptive settings belong with the existing per-media replication quotas.
A minimal conceptual configuration is:

```text
AdaptiveReadRateEnabled
ShadowMode

MinReadBytesPerSecond
MaxReadBytesPerSecond

OnlineRtQueueP99TargetMs
OnlineRtResponseP99TargetMs
OnlineOtherQueueP99TargetMs
OnlineOtherResponseP99TargetMs

ControlIntervalMs
LatencyWindowMs
MinSamples
```

The initial decrease factor, dead band, number of stable windows, and increase
step may remain implementation constants until production data demonstrates a
need to expose them.

Compatibility rules:

- with the feature disabled, the existing static `ReadBytesPerSecond` is used
  exactly as it is today;
- enabling the feature without adaptive bounds must not change behavior: both
  bounds should resolve to the existing static rate;
- the existing static rate is the initial rate and may be used as an explicit
  fallback if configured that way;
- a runtime configuration update immediately clamps `CurrentRate` to new
  bounds;
- invalid bounds or targets disable adaptive control for that PDisk rather than
  creating an unlimited rate.

For latency safety, the default failure policy after adaptive control has been
explicitly enabled should be `MinRate`. A separate `FallbackRate` may be added if
operators need different behavior.

## Current quoter limitation

`TEventsQuoter` calculates a send time in `Take()` and schedules the event at
that time. `UpdateBytesPerSecond()` changes the rate used by future calls but
does not reschedule events that have already been quoted.

Consequences:

- after a rate decrease, already scheduled requests may temporarily preserve
  the old throughput;
- after a rate increase, requests delayed using the previous low rate remain
  delayed;
- the effective feedback delay can exceed the controller interval if the
  pre-scheduled backlog is large.

This does not affect correctness, but it must be measured before relying on a
5--15 second reaction time. The backlog is constrained by the replication
pipeline and resource limits, but not directly by the quoter's 100 ms burst
capacity.

If measurements show an excessive backlog, a later implementation should use
an actor-based quoter that owns a queue and recalculates its next wakeup when the
rate changes. That larger change is not required for the initial prototype.

## Interaction with token priority

Replication token priority and dynamic rate control are orthogonal:

- token priority selects which destination replication scheduler may work on a
  shared destination PDisk;
- the rate controller limits the replication I/O load admitted by a particular
  source or destination PDisk.

The current token does not carry a bandwidth or weight. A source PDisk also does
not know the failure-model urgency of the group requesting data. Therefore,
separate read rates for groups with different token priorities cannot be
implemented by changing the shared read quoter alone. Such a design would have
to propagate urgency through replication requests and maintain multiple quota
classes.

The first version should retain the existing token priority policy and use one
adaptive read rate per PDisk. `MinRate` supplies guaranteed aggregate
replication progress regardless of the currently active group.

## Write-rate extension

Replication writes can also affect foreground latency on the destination
PDisk. A later phase may apply the same architecture to
`ReplPDiskWriteQuoter`, with an independent controller and foreground write
signal.

This should not be part of the first implementation. Foreground write
classification includes log, fresh, and huge user-data paths, and requires a
separate policy for latency-sensitive tablet log writes. Read-only control maps
directly to the original problem and has a clearer attribution model.

The effective end-to-end replication throughput will then remain the minimum of
the source read budget, node network limits, and destination write budget.

## Monitoring

Expose at least the following values for every PDisk:

- current and recommended replication read rate;
- configured minimum and maximum rate;
- foreground queue and response p95/p99 for both observed classes;
- foreground sample counts;
- device busy time;
- number of rate increases and decreases;
- reason and timestamp of the last decision;
- controller state: disabled, shadow, stable, increasing, decreasing,
  insufficient samples, stale telemetry, at minimum, or at maximum;
- actual replication read throughput;
- time spent throttled by the replication read quoter.

Shadow mode must publish the recommended rate while leaving the actual quoter
unchanged.

## Safety properties

The implementation must guarantee:

- adaptive control is disabled by default;
- a positive `MinRate` prevents the controller from stopping replication;
- all calculated rates are clamped before updating the quoter;
- stale or missing telemetry cannot produce an unlimited rate;
- controller failure does not affect replication token ownership or the
  replication state machine;
- node-level network limits remain enforced;
- PDisk restart and removal also stop the associated controller;
- delayed samples from an old PDisk incarnation are ignored;
- completion threads never send actor events or run the control algorithm.

The sample/controller interface should carry a PDisk incarnation or generation
identifier so a restarted PDisk cannot apply an old observation to a new
controller instance.

## Rollout plan

1. Implement collection and shadow mode only.
2. Compare the recommended rate with foreground latency, device busy time, and
   actual replication throughput on HDD and SSD separately.
3. Enable enforcement with `MaxRate` equal to the old static rate. This validates
   rate decreases without increasing the previous resource envelope.
4. Raise `MaxRate` above the old static rate on a limited set of nodes.
5. Validate recovery time and foreground latency during idle periods, steady
   traffic, and sharp foreground bursts.
6. Enable independently by media type and cluster.

## Test plan

### Controller unit tests

Use deterministic sequences of samples to cover:

- rate decrease above the latency target;
- slow increase below the lower threshold;
- dead-band stability;
- min/max clamping;
- empty and insufficient-sample windows;
- stale telemetry and emergency fallback;
- runtime configuration changes;
- shadow mode;
- controller/PDisk incarnation mismatch.

### PDisk statistics tests

Verify that:

- `HullOnlineRt` and `HullOnlineOther` contribute to foreground samples;
- `HullLow` and background classes do not contribute;
- rolling windows expire old samples by elapsed time;
- completion-thread updates remain safe while the actor rotates a window;
- sample counts and percentiles remain valid with concurrent completions.

### Quoter integration tests

Drive the shared quoter with a known request stream, change the rate in both
directions, and measure:

- time until the new throughput becomes visible;
- maximum stale throughput after a decrease;
- delay retained by requests quoted before an increase;
- the worst-case pre-scheduled backlog under the normal replication pipeline.

These measurements decide whether the existing quoter is sufficient or an
actor-based queue is required.

### Functional tests with real processes

Run foreground reads and replication on the same physical or emulated PDisk and
verify the complete sequence:

1. with no foreground traffic, replication rises toward `MaxRate`;
2. foreground traffic starts and latency crosses the configured threshold;
3. within the allowed control delay, replication rate decreases;
4. foreground latency recovers while replication continues at or above
   `MinRate`;
5. foreground traffic stops and replication accelerates again;
6. replication completes successfully.

The test must record actual foreground latency and replication throughput rather
than infer rate changes only from controller counters.

## Alternatives considered

### Integrate directly into the PDisk scheduler

This offers the fastest and most precise response and could allocate unused
service capacity directly. It is more invasive, couples replication policy to
the device scheduler, and is unnecessary for a 5--15 second feedback target.

### Read monitoring counters from NodeWarden

This requires little PDisk code but makes counter names and hierarchy an
internal API, complicates sample-window consistency, and risks reading partially
updated data. A typed local snapshot is safer.

### Use VDisk end-to-end latency

This measures the user-visible objective, but the signal includes unrelated
network, actor, and Hull delays and is difficult to attribute to one PDisk. It
should be used to validate the controller, not as its primary input.

### External controller through monitoring and dynamic configuration

This is suitable for early experiments, but it has higher latency, creates
configuration churn, depends on monitoring availability, and cannot react
independently and reliably for every local PDisk. It should not be the final
control loop.

## Recommended first implementation

The minimum useful implementation is:

- one controller actor per PDisk, owned by NodeWarden;
- a typed PDisk-local rolling foreground read latency snapshot;
- a 5-second control interval and 10--15 second latency window;
- AIMD control between explicit per-media minimum and maximum rates;
- runtime updates of the existing shared `ReplPDiskReadQuoter`;
- unchanged node request/response limits and write rate;
- disabled-by-default and shadow modes;
- full monitoring of signal, decision, and actual replication throughput.

This design reuses the existing per-PDisk actuator, preserves current behavior
when disabled, and avoids changing either the PDisk scheduler or the replication
state machine.
