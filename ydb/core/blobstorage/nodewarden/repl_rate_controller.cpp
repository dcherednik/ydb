#include "repl_rate_controller.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace NKikimr::NStorage {

bool TReplicationRateController::Configure(ui64 baseRate, std::optional<ui64> adaptiveMaxRate,
        std::optional<ui64> maxUserLatencyMs) noexcept {
    if (adaptiveMaxRate && (!baseRate || !*adaptiveMaxRate || *adaptiveMaxRate < baseRate)) {
        return false;
    }
    if (maxUserLatencyMs && (!adaptiveMaxRate || !*maxUserLatencyMs)) {
        return false;
    }

    if (BaseRate == baseRate && AdaptiveMaxRate == adaptiveMaxRate && MaxUserLatencyMs == maxUserLatencyMs) {
        return true;
    }

    const bool wasEnabled = IsEnabled();
    BaseRate = baseRate;
    AdaptiveMaxRate = adaptiveMaxRate;
    MaxUserLatencyMs = maxUserLatencyMs;
    IncreaseEligibleWindows = 0;

    if (!IsEnabled() || !wasEnabled) {
        CurrentRate = BaseRate;
    } else {
        CurrentRate = std::clamp(CurrentRate, BaseRate, *AdaptiveMaxRate);
    }

    return true;
}

TReplicationRateController::TResult TReplicationRateController::Update(ui64 windowMicroseconds,
        ui64 foregroundCostNanoseconds, ui64 deviceBusyMicroseconds,
        ui64 driveModelCorrectionPermille, ui64 userLatencyMs, ui64 userLatencySamples,
        bool deviceStalled, bool hasReplicationDemand) noexcept {
    TResult result;
    result.CurrentRate = CurrentRate;
    result.DesiredRate = CurrentRate;
    result.UserLatencyMs = userLatencyMs;
    result.IncreaseEligibleWindows = IncreaseEligibleWindows;

    if (!IsEnabled()) {
        return result;
    }
    if (!windowMicroseconds) {
        return result;
    }

    result.ForegroundLoadPermille = CalculatePermille(foregroundCostNanoseconds,
        windowMicroseconds * 1000.0);
    result.DeviceBusyPermille = CalculatePermille(deviceBusyMicroseconds, windowMicroseconds);
    result.DriveModelCorrectionPermille = driveModelCorrectionPermille
        ? driveModelCorrectionPermille
        : 1000;

    const double correctedForegroundLoad = static_cast<double>(result.ForegroundLoadPermille)
        * result.DriveModelCorrectionPermille / 1000.0;
    result.CorrectedForegroundLoadPermille = correctedForegroundLoad
        >= static_cast<double>(std::numeric_limits<ui64>::max())
        ? std::numeric_limits<ui64>::max()
        : static_cast<ui64>(std::ceil(correctedForegroundLoad));

    const double availableShare = std::clamp(
        1.0 - correctedForegroundLoad / 1000.0, 0.0, 1.0);
    const double desiredRate = static_cast<double>(*AdaptiveMaxRate) * availableShare;
    const ui64 availableRate = desiredRate >= static_cast<double>(std::numeric_limits<ui64>::max())
        ? std::numeric_limits<ui64>::max()
        : static_cast<ui64>(desiredRate);
    result.DesiredRate = std::clamp(availableRate, BaseRate, *AdaptiveMaxRate);

    const bool latencyLimitHit = MaxUserLatencyMs && userLatencySamples
        && userLatencyMs >= *MaxUserLatencyMs;
    if (latencyLimitHit) {
        result.DesiredRate = BaseRate;
    }

    if (result.DesiredRate < CurrentRate) {
        CurrentRate = result.DesiredRate;
        IncreaseEligibleWindows = 0;
        result.RateChanged = true;
    } else if (result.DesiredRate > CurrentRate && hasReplicationDemand && !deviceStalled
            && result.DeviceBusyPermille < DeviceBusyIncreaseLimitPermille) {
        IncreaseEligibleWindows = std::min(IncreaseEligibleWindows + 1, IncreaseWindowCount);
        if (IncreaseEligibleWindows == IncreaseWindowCount) {
            CurrentRate += std::min(GetRateStep(), result.DesiredRate - CurrentRate);
            IncreaseEligibleWindows = 0;
            result.RateChanged = true;
        }
    } else if (result.DesiredRate <= CurrentRate || deviceStalled || !hasReplicationDemand) {
        IncreaseEligibleWindows = 0;
    } else {
        IncreaseEligibleWindows = 0;
        result.IncreaseBlockedByDeviceBusy = true;
    }

    result.CurrentRate = CurrentRate;
    result.IncreaseEligibleWindows = IncreaseEligibleWindows;
    return result;
}

ui64 TReplicationRateController::GetRateStep() const noexcept {
    return *AdaptiveMaxRate / 10 + (*AdaptiveMaxRate % 10 != 0);
}

ui64 TReplicationRateController::CalculatePermille(ui64 value, double window) noexcept {
    if (!window) {
        return 0;
    }

    const double permille = static_cast<double>(value) * 1000.0 / window;
    return permille >= static_cast<double>(std::numeric_limits<ui64>::max())
        ? std::numeric_limits<ui64>::max()
        : static_cast<ui64>(permille);
}

} // namespace NKikimr::NStorage
