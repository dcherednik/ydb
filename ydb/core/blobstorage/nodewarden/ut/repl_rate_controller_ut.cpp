#include <ydb/core/blobstorage/nodewarden/repl_rate_controller.h>

#include <library/cpp/testing/unittest/registar.h>

#include <limits>

namespace NKikimr::NStorage {

namespace {

constexpr ui64 WindowUs = 5'000'000;
constexpr ui64 WindowNs = WindowUs * 1000;

TReplicationRateController::TResult Update(TReplicationRateController& controller,
        ui64 foregroundCostNs = 0, ui64 deviceBusyUs = 0,
        ui64 driveModelCorrectionPermille = 1000, ui64 userLatencyMs = 0,
        ui64 userLatencySamples = 0, bool deviceStalled = false,
        bool hasReplicationDemand = true) {
    return controller.Update(WindowUs, foregroundCostNs, deviceBusyUs,
        driveModelCorrectionPermille, userLatencyMs, userLatencySamples,
        deviceStalled, hasReplicationDemand);
}

void CompleteIncreaseWindow(TReplicationRateController& controller,
        ui64 foregroundCostNs = 0, ui64 deviceBusyUs = 0) {
    for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
        Update(controller, foregroundCostNs, deviceBusyUs);
    }
}

} // anonymous namespace

Y_UNIT_TEST_SUITE(TReplicationRateControllerTest) {
    Y_UNIT_TEST(AbsentAdaptiveMaximumKeepsStaticRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, std::nullopt));

        const auto result = Update(controller);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT(!result.RateChanged);
    }

    Y_UNIT_TEST(IncreasesSlowlyWithDemandAndPhysicalIdle) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        CompleteIncreaseWindow(controller);
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 130);

        for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            const auto result = Update(controller, 0, 0, 1000, 0, 0, false, false);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 130);
        }
    }

    Y_UNIT_TEST(EstimatedForegroundCostDefinesAvailableReplicationShare) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 1'000));

        for (ui32 step = 0; step < 6; ++step) {
            CompleteIncreaseWindow(controller);
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 700);

        // Foreground requests consume 40% of the modelled device time. The
        // remaining 60% permits at most 600 bytes/s of replication.
        const auto result = Update(controller, WindowNs * 4 / 10);
        UNIT_ASSERT_VALUES_EQUAL(result.ForegroundLoadPermille, 400);
        UNIT_ASSERT_VALUES_EQUAL(result.CorrectedForegroundLoadPermille, 400);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 600);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 600);
        UNIT_ASSERT(result.RateChanged);
    }

    Y_UNIT_TEST(DriveModelCorrectionScalesForegroundLoad) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 1'000));

        for (ui32 step = 0; step < 6; ++step) {
            CompleteIncreaseWindow(controller);
        }

        // The device takes twice the time predicted by DriveModel. A modelled
        // 30% foreground load therefore consumes 60% of actual capacity.
        const auto result = Update(controller, WindowNs * 3 / 10, 0, 2000);
        UNIT_ASSERT_VALUES_EQUAL(result.ForegroundLoadPermille, 300);
        UNIT_ASSERT_VALUES_EQUAL(result.CorrectedForegroundLoadPermille, 600);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 400);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 400);
    }

    Y_UNIT_TEST(DeviceBusyBlocksGrowthButDoesNotDecreaseRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        for (ui32 i = 0; i < 20; ++i) {
            const auto result = Update(controller, 0, WindowUs);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
            UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 300);
            UNIT_ASSERT_VALUES_EQUAL(result.DeviceBusyPermille, 1000);
            UNIT_ASSERT(result.IncreaseBlockedByDeviceBusy);
        }
    }

    Y_UNIT_TEST(DeviceBusyBelowLimitAllowsGrowth) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        CompleteIncreaseWindow(controller, 0,
            WindowUs * (TReplicationRateController::DeviceBusyIncreaseLimitPermille - 1) / 1000);
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 130);
    }

    Y_UNIT_TEST(DeviceStallPreventsGrowth) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        for (ui32 i = 0; i < 20; ++i) {
            const auto result = Update(controller, 0, 0, 1000, 0, 0, true);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
            UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
        }
    }

    Y_UNIT_TEST(OptionalLatencyLimitRemainsAHardGuard) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 1'000, 500));

        CompleteIncreaseWindow(controller);
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 200);

        const auto result = Update(controller, 0, 0, 1000, 500, 1);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT(result.RateChanged);
    }

    Y_UNIT_TEST(NeverDropsBelowStaticRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        CompleteIncreaseWindow(controller);
        const auto result = Update(controller, WindowNs * 2);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
    }

    Y_UNIT_TEST(ZeroLengthWindowDoesNotAffectState) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        const auto result = controller.Update(0, 1, 1, 1000, 0, 0, false, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
        UNIT_ASSERT(!result.RateChanged);
    }

    Y_UNIT_TEST(LargeValuesSaturateMonitoringLoad) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(1, std::numeric_limits<ui64>::max()));

        const auto result = controller.Update(1, std::numeric_limits<ui64>::max(), 0,
            std::numeric_limits<ui64>::max(), 0, 0, false, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CorrectedForegroundLoadPermille,
            std::numeric_limits<ui64>::max());
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 1);
    }

    Y_UNIT_TEST(RemovingAdaptiveMaximumRestoresStaticRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));
        CompleteIncreaseWindow(controller);
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 130);

        UNIT_ASSERT(controller.Configure(100, std::nullopt));
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 100);
        UNIT_ASSERT(!controller.IsEnabled());
    }

    Y_UNIT_TEST(RejectsInvalidAdaptiveRange) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));
        UNIT_ASSERT(!controller.Configure(0, 300));
        UNIT_ASSERT(!controller.Configure(100, 0));
        UNIT_ASSERT(!controller.Configure(100, 99));
        UNIT_ASSERT(!controller.Configure(100, std::nullopt, 500));
        UNIT_ASSERT(!controller.Configure(100, 300, 0));
        UNIT_ASSERT_VALUES_EQUAL(controller.GetBaseRate(), 100);
        UNIT_ASSERT_VALUES_EQUAL(controller.GetAdaptiveMaxRate().value(), 300);
    }
}

} // namespace NKikimr::NStorage
