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
    LatencyReferenceMs.reset();
    SettlingWindows = 0;

    if (!IsEnabled() || !wasEnabled) {
        CurrentRate = BaseRate;
    } else {
        CurrentRate = std::clamp(CurrentRate, BaseRate, *AdaptiveMaxRate);
    }

    return true;
}

TReplicationRateController::TResult TReplicationRateController::Update(ui64 windowMicroseconds,
        ui64 onlineRtReadBytes, ui64 foregroundWriteBytes, bool hasReplicationDemand) noexcept {
    TResult result;
    result.CurrentRate = CurrentRate;
    result.DesiredRate = CurrentRate;
    result.IncreaseEligibleWindows = IncreaseEligibleWindows;

    if (!IsEnabled()) {
        return result;
    }
    if (!windowMicroseconds) {
        return result;
    }

    result.OnlineRtBytesPerSecond = CalculateBytesPerSecond(onlineRtReadBytes, windowMicroseconds);
    result.ForegroundWriteBytesPerSecond = CalculateBytesPerSecond(foregroundWriteBytes, windowMicroseconds);
    ui64 availableRate = *AdaptiveMaxRate;
    availableRate = result.OnlineRtBytesPerSecond < availableRate
        ? availableRate - result.OnlineRtBytesPerSecond
        : 0;
    availableRate = result.ForegroundWriteBytesPerSecond < availableRate
        ? availableRate - result.ForegroundWriteBytesPerSecond
        : 0;
    result.DesiredRate = std::clamp(availableRate, BaseRate, *AdaptiveMaxRate);

    if (result.DesiredRate < CurrentRate) {
        CurrentRate = result.DesiredRate;
        IncreaseEligibleWindows = 0;
        result.RateChanged = true;
    } else if (result.DesiredRate > CurrentRate) {
        IncreaseEligibleWindows = std::min(IncreaseEligibleWindows + 1, IncreaseWindowCount);
        if (IncreaseEligibleWindows == IncreaseWindowCount && hasReplicationDemand) {
            const ui64 increaseStep = *AdaptiveMaxRate / 10 + (*AdaptiveMaxRate % 10 != 0);
            CurrentRate += std::min(increaseStep, result.DesiredRate - CurrentRate);
            IncreaseEligibleWindows = 0;
            result.RateChanged = true;
        }
    } else {
        IncreaseEligibleWindows = 0;
    }

    result.CurrentRate = CurrentRate;
    result.IncreaseEligibleWindows = IncreaseEligibleWindows;
    return result;
}

TReplicationRateController::TResult TReplicationRateController::UpdateLatency(ui64 windowMicroseconds,
        ui64 userLatencyMs, ui64 userLatencySamples, bool deviceStalled, bool hasReplicationDemand) noexcept {
    TResult result;
    result.CurrentRate = CurrentRate;
    result.UserLatencyMs = userLatencyMs;
    result.IncreaseEligibleWindows = IncreaseEligibleWindows;

    if (!IsLatencyControlEnabled() || !windowMicroseconds) {
        return result;
    }

    if (deviceStalled) {
        IncreaseEligibleWindows = 0;
        LatencyReferenceMs.reset();
        SettlingWindows = 0;
        result.IncreaseEligibleWindows = 0;
        return result;
    }

    if (!userLatencySamples) {
        LatencyReferenceMs.reset();
        if (SettlingWindows) {
            --SettlingWindows;
            return result;
        }
        return IncreaseIfEligible(result, hasReplicationDemand);
    }

    if (userLatencyMs >= *MaxUserLatencyMs) {
        result.RateChanged = CurrentRate != BaseRate;
        CurrentRate = BaseRate;
        IncreaseEligibleWindows = 0;
        SettlingWindows = result.RateChanged ? 1 : 0;
        SetLatencyReference(userLatencyMs);
        result.CurrentRate = CurrentRate;
        result.IncreaseEligibleWindows = 0;
        return result;
    }

    if (SettlingWindows) {
        --SettlingWindows;
        SetLatencyReference(userLatencyMs);
        return result;
    }

    if (!LatencyReferenceMs) {
        SetLatencyReference(userLatencyMs);
        return result;
    }

    const double reference = static_cast<double>(std::max<ui64>(*LatencyReferenceMs, 1));
    result.UserLatencyGradient = (static_cast<double>(userLatencyMs)
        - static_cast<double>(*LatencyReferenceMs)) / reference;

    if (result.UserLatencyGradient > LatencyGradientDeadband) {
        const ui64 rateStep = GetRateStep();
        const ui64 availableRate = CurrentRate - BaseRate;
        const ui64 availableSteps = availableRate / rateStep + (availableRate % rateStep != 0);
        const double requestedSteps = std::ceil(
            (result.UserLatencyGradient - LatencyGradientDeadband) / LatencyGradientPerBackStep);
        result.BackSteps = requestedSteps >= static_cast<double>(availableSteps)
            ? static_cast<ui32>(availableSteps)
            : std::max<ui32>(static_cast<ui32>(requestedSteps), 1);
        const ui64 newRate = result.BackSteps >= availableSteps
            ? BaseRate
            : CurrentRate - result.BackSteps * rateStep;
        result.RateChanged = newRate != CurrentRate;
        CurrentRate = newRate;
        IncreaseEligibleWindows = 0;
        SettlingWindows = result.RateChanged ? 1 : 0;
        SetLatencyReference(userLatencyMs);
        result.CurrentRate = CurrentRate;
        result.IncreaseEligibleWindows = 0;
        return result;
    }

    SetLatencyReference(userLatencyMs);
    return IncreaseIfEligible(result, hasReplicationDemand);
}

ui64 TReplicationRateController::GetRateStep() const noexcept {
    return *AdaptiveMaxRate / 10 + (*AdaptiveMaxRate % 10 != 0);
}

TReplicationRateController::TResult TReplicationRateController::IncreaseIfEligible(TResult result,
        bool hasReplicationDemand) noexcept {
    if (CurrentRate < *AdaptiveMaxRate) {
        IncreaseEligibleWindows = std::min(IncreaseEligibleWindows + 1, IncreaseWindowCount);
        if (IncreaseEligibleWindows == IncreaseWindowCount && hasReplicationDemand) {
            CurrentRate += std::min(GetRateStep(), *AdaptiveMaxRate - CurrentRate);
            IncreaseEligibleWindows = 0;
            SettlingWindows = 1;
            result.RateChanged = true;
        }
    } else {
        IncreaseEligibleWindows = 0;
    }
    result.CurrentRate = CurrentRate;
    result.IncreaseEligibleWindows = IncreaseEligibleWindows;
    return result;
}

void TReplicationRateController::SetLatencyReference(ui64 userLatencyMs) noexcept {
    LatencyReferenceMs = userLatencyMs;
}

ui64 TReplicationRateController::CalculateBytesPerSecond(ui64 bytes, ui64 windowMicroseconds) noexcept {
    if (!windowMicroseconds) {
        return 0;
    }

    const double bytesPerSecond = static_cast<double>(bytes) * 1'000'000.0 / windowMicroseconds;
    return bytesPerSecond >= static_cast<double>(std::numeric_limits<ui64>::max())
        ? std::numeric_limits<ui64>::max()
        : static_cast<ui64>(bytesPerSecond);
}

} // namespace NKikimr::NStorage
