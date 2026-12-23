#pragma once

#include <util/system/types.h>

#include <optional>

namespace NKikimr::NStorage {

class TReplicationRateController {
public:
    static constexpr ui32 IncreaseWindowCount = 6;

    struct TResult {
        ui64 CurrentRate = 0;
        ui64 DesiredRate = 0;
        ui64 OnlineRtBytesPerSecond = 0;
        ui64 ForegroundWriteBytesPerSecond = 0;
        ui32 IncreaseEligibleWindows = 0;
        bool RateChanged = false;
    };

    bool Configure(ui64 baseRate, std::optional<ui64> adaptiveMaxRate) noexcept;

    TResult Update(ui64 windowMicroseconds, ui64 onlineRtReadBytes, ui64 foregroundWriteBytes,
        bool hasReplicationDemand) noexcept;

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

    ui32 GetIncreaseEligibleWindows() const noexcept {
        return IncreaseEligibleWindows;
    }

private:
    static ui64 CalculateBytesPerSecond(ui64 bytes, ui64 windowMicroseconds) noexcept;

    ui64 BaseRate = 0;
    std::optional<ui64> AdaptiveMaxRate;
    ui64 CurrentRate = 0;
    ui32 IncreaseEligibleWindows = 0;
};

} // namespace NKikimr::NStorage
