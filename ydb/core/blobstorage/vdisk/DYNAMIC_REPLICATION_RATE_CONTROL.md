# Dynamic Replication Read Rate Control

## Goal and scope

Replication should use spare PDisk capacity without permanently degrading user
traffic. The controller changes only the existing shared per-PDisk replication
read quoter. It does not change replication tokens, the PDisk scheduler, network
limits, write quotas, or the replication state machine.

NodeWarden owns the read quoter. All VDisks on the PDisk share it. Balancing
reads also use this quoter and receive the same limit.

## Configuration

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

`ReadBytesPerSecond` is the static rate and the adaptive minimum.
`AdaptiveMaxReadBytesPerSecond` enables adaptive control and sets its maximum.
Without the adaptive maximum, behavior is unchanged.

Both bounds must be positive and the maximum must not be below the minimum.
Zero is invalid because `TEventsQuoter` interprets a zero byte rate as
unlimited.

`MaxUserLatencyOnReplicationMs` is optional. When present, it is an emergency
guard rather than the primary feedback signal. Reaching it resets the rate to
`ReadBytesPerSecond`.

The existing ICB controls remain the runtime source of the minimum. The
adaptive result is a separate quoter override and is not written back to ICB.

## Foreground load model

PDisk already assigns every request an estimated device-time cost using
`TDriveModel`:

```text
Cost = seek time + request bytes / modelled device speed
```

The model accounts for media speed, request size, HDD seeks, and the position
of an HDD chunk. PDisk accumulates `TotalCost` for the traffic protected from
replication:

- log writes, including `PutTabletLog`;
- `HullOnlineRt` reads, used by `FastRead` and `Discover`;
- `HullHugeUserData` writes, used by large user-data writes.

Replication reads are not included. Every five seconds PDisk calculates:

```text
ForegroundLoad = ForegroundCostNanoseconds / WindowNanoseconds
```

PDisk also compares the accumulated estimated device cost with actual device
execution time. The controller applies that existing correction:

```text
CorrectedForegroundLoad =
    ForegroundLoad * DeviceActualCost / DeviceEstimatedCost
```

A missing initial correction is treated as 1.0.

The desired replication rate is the remaining modelled capacity:

```text
DesiredRate = clamp(
    AdaptiveMaxReadBytesPerSecond * (1 - CorrectedForegroundLoad),
    ReadBytesPerSecond,
    AdaptiveMaxReadBytesPerSecond)
```

The controller decreases immediately when `DesiredRate` falls below the
current rate.

## Device busy and slow increase

`DeviceBusyTimeMsPerSec` measures time with at least one read, write, or trim
in flight. It is not a bandwidth measurement: one operation is enough to mark
the device busy. Therefore high busy time never decreases the rate by itself.

Busy time only validates that physical idle capacity exists before an
increase. An increase window is eligible when all these conditions hold:

- replication demand is present: the shared read quoter accumulated throttled
  time during the window;
- the device is not stalled;
- `DeviceBusyTimeMsPerSec` is below 900;
- `DesiredRate` is above `CurrentRate`.

After six eligible five-second windows, the controller increases the rate by
ten percent of `AdaptiveMaxReadBytesPerSecond`, rounded upward and clamped to
`DesiredRate`. Thus growth requires about 30 seconds of sustained demand and
physical idle.

A device may have outstanding I/O but complete nothing for the whole window.
PDisk marks this as a stall when takeoffs and landings differ and the landing
counter does not advance. A stalled window cannot increase the rate.

## Optional latency guard

The controller continues to observe the pooled p90 of these existing response
histograms:

- `GetResponseHullOnlineRt`;
- `LogResponseTime`;
- `WriteResponseHullHugeUser`.

When `MaxUserLatencyOnReplicationMs` is configured and a nonempty sample
reaches the limit, the rate immediately returns to `ReadBytesPerSecond`. No
latency gradient participates in normal control.

## Sampling and ownership

The PDisk actor wakes every `StatisticsUpdateIntervalMs`, normally one second,
but emits an adaptive sample only after at least five seconds. The local
`TEvReplRateSample` contains:

```cpp
ui32 PDiskId;
ui64 WindowMicroseconds;
ui64 ForegroundCostNanoseconds;
ui64 DeviceBusyMicroseconds;
ui64 DriveModelCorrectionPermille;
ui64 UserLatencyMs;
ui64 UserLatencySamples;
bool DeviceStalled;
```

This is a local actor event and is never serialized or sent between nodes.
Changing it has no cluster wire-compatibility requirement.

The controller and quoter live in `TNodeWarden::TPDiskRecord`, so their current
rate survives a PDisk actor restart. The restarted PDisk establishes new
counter and histogram baselines before sending a complete sample.

NodeWarden remains the only quoter writer:

```text
PDisk cost and device counters
        |
        | five-second local sample
        v
NodeWarden::TPDiskRecord
  TReplicationRateController
        |
        | adaptive override
        v
shared ReplPDiskReadQuoter
```

Already scheduled quoter events retain their old schedule after a rate change.
This causes a short delayed response but does not change the eventual limit.

## Monitoring

The following per-PDisk gauges show the current state:

- `ReplPDiskReadRateBytesPerSecond`;
- `ReplPDiskReadDesiredRateBytesPerSecond`;
- `ReplPDiskReadForegroundLoadPermille`;
- `ReplPDiskReadCorrectedForegroundLoadPermille`;
- `ReplPDiskReadDeviceBusyPermille`;
- `ReplPDiskReadDriveModelCorrectionPermille`;
- `ReplPDiskReadIncreaseEligibleWindows`;
- `ReplPDiskReadHasDemand`;
- `ReplPDiskReadUserLatencyMs` and
  `ReplPDiskReadUserLatencySamples`.

The following cumulative counters explain decisions:

- `ReplPDiskReadRateIncreases`;
- `ReplPDiskReadRateDecreases`;
- `ReplPDiskReadBusyIncreaseBlocks`;
- `ReplPDiskReadLatencyLimitHits`;
- `ReplPDiskReadDeviceStallWindows`.

PDisk also exports cumulative `ForegroundEstimatedCostNs` in the scheduler
monitoring subgroup.

## Tests

Controller unit tests cover:

- disabled adaptive control;
- delayed growth with demand and physical idle;
- conversion of estimated device cost into available replication capacity;
- correction for a DriveModel that underestimates device time;
- immediate decrease and clamping to the positive minimum;
- high busy time blocking growth without reducing the current rate;
- device stalls;
- the optional latency guard;
- counter overflow boundaries and invalid configuration.

PDisk unit tests cover foreground request classification.

## Possible future improvements

If production data shows persistent underutilization, consider a media-specific
busy gate or a BBR-like delivered-bandwidth estimate. If it shows queue buildup
despite a low modelled load, add a foreground scheduler-backlog signal. Keep the
current model until measurements justify either addition.
