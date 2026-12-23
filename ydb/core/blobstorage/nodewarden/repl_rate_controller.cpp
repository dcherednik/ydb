#include "repl_rate_controller.h"

#include <algorithm>
#include <limits>

namespace NKikimr::NStorage {

bool TReplicationRateController::Configure(ui64 baseRate, std::optional<ui64> adaptiveMaxRate) noexcept {
    if (adaptiveMaxRate && (!baseRate || !*adaptiveMaxRate || *adaptiveMaxRate < baseRate)) {
        return false;
    }

    if (BaseRate == baseRate && AdaptiveMaxRate == adaptiveMaxRate) {
        return true;
    }

    const bool wasEnabled = IsEnabled();
    BaseRate = baseRate;
    AdaptiveMaxRate = adaptiveMaxRate;
    IncreaseEligibleWindows = 0;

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
