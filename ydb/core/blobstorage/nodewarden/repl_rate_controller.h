#pragma once

#include <util/system/types.h>

#include <optional>

namespace NKikimr::NStorage {

class TReplicationRateController {
public:
    static constexpr ui32 IncreaseWindowCount = 6;
    static constexpr ui64 DeviceBusyIncreaseLimitPermille = 900;

    struct TResult {
        ui64 CurrentRate = 0;
        ui64 DesiredRate = 0;
        ui64 ForegroundLoadPermille = 0;
        ui64 CorrectedForegroundLoadPermille = 0;
        ui64 DeviceBusyPermille = 0;
        ui64 DriveModelCorrectionPermille = 1000;
        ui64 UserLatencyMs = 0;
        ui32 IncreaseEligibleWindows = 0;
        bool RateChanged = false;
        bool IncreaseBlockedByDeviceBusy = false;
    };

    bool Configure(ui64 baseRate, std::optional<ui64> adaptiveMaxRate,
        std::optional<ui64> maxUserLatencyMs = std::nullopt) noexcept;

    TResult Update(ui64 windowMicroseconds, ui64 foregroundCostNanoseconds,
        ui64 deviceBusyMicroseconds, ui64 driveModelCorrectionPermille, ui64 userLatencyMs,
        ui64 userLatencySamples, bool deviceStalled, bool hasReplicationDemand) noexcept;

    bool IsEnabled() const noexcept {
        return AdaptiveMaxRate.has_value();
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
    static ui64 CalculatePermille(ui64 value, double window) noexcept;
    ui64 GetRateStep() const noexcept;

    ui64 BaseRate = 0;
    std::optional<ui64> AdaptiveMaxRate;
    std::optional<ui64> MaxUserLatencyMs;
    ui64 CurrentRate = 0;
    ui32 IncreaseEligibleWindows = 0;
};

} // namespace NKikimr::NStorage
