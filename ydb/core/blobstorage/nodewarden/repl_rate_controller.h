#pragma once

#include <util/system/types.h>

#include <optional>

namespace NKikimr::NStorage {

class TReplicationRateController {
public:
    static constexpr ui32 IncreaseWindowCount = 6;
    static constexpr double LatencyGradientDeadband = 0.10;
    static constexpr double LatencyGradientPerBackStep = 0.25;

    struct TResult {
        ui64 CurrentRate = 0;
        ui64 DesiredRate = 0;
        ui64 OnlineRtBytesPerSecond = 0;
        ui64 ForegroundWriteBytesPerSecond = 0;
        ui64 UserLatencyMs = 0;
        double UserLatencyGradient = 0;
        ui32 BackSteps = 0;
        ui32 IncreaseEligibleWindows = 0;
        bool RateChanged = false;
    };

    bool Configure(ui64 baseRate, std::optional<ui64> adaptiveMaxRate,
        std::optional<ui64> maxUserLatencyMs = std::nullopt) noexcept;

    TResult Update(ui64 windowMicroseconds, ui64 onlineRtReadBytes, ui64 foregroundWriteBytes,
        bool hasReplicationDemand) noexcept;
    TResult UpdateLatency(ui64 windowMicroseconds, ui64 userLatencyMs, ui64 userLatencySamples,
        bool deviceStalled, bool hasReplicationDemand) noexcept;

    bool IsEnabled() const noexcept {
        return AdaptiveMaxRate.has_value();
    }

    bool IsLatencyControlEnabled() const noexcept {
        return MaxUserLatencyMs.has_value();
    }

    ui64 GetCurrentRate() const noexcept {
        return CurrentRate;
    }

    ui64 GetBaseRate() const noexcept {
        return BaseRate;
    }

    std::optional<ui64> GetAdaptiveMaxRate() const noexcept {
        return AdaptiveMaxRate;
    }

    std::optional<ui64> GetMaxUserLatencyMs() const noexcept {
        return MaxUserLatencyMs;
    }

    ui32 GetIncreaseEligibleWindows() const noexcept {
        return IncreaseEligibleWindows;
    }

private:
    static ui64 CalculateBytesPerSecond(ui64 bytes, ui64 windowMicroseconds) noexcept;
    ui64 GetRateStep() const noexcept;
    TResult IncreaseIfEligible(TResult result, bool hasReplicationDemand) noexcept;
    void SetLatencyReference(ui64 userLatencyMs) noexcept;

    ui64 BaseRate = 0;
    std::optional<ui64> AdaptiveMaxRate;
    std::optional<ui64> MaxUserLatencyMs;
    ui64 CurrentRate = 0;
    ui32 IncreaseEligibleWindows = 0;
    std::optional<ui64> LatencyReferenceMs;
    ui32 SettlingWindows = 0;
};

} // namespace NKikimr::NStorage
