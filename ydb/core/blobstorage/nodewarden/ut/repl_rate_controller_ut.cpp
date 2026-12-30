#include <ydb/core/blobstorage/nodewarden/repl_rate_controller.h>

#include <library/cpp/testing/unittest/registar.h>

#include <limits>

namespace NKikimr::NStorage {

Y_UNIT_TEST_SUITE(TReplicationRateControllerTest) {
    Y_UNIT_TEST(AbsentAdaptiveMaximumKeepsStaticRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, std::nullopt));

        for (ui32 i = 0; i < 10; ++i) {
            const auto result = controller.Update(5'000'000, 0, 0, true);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
            UNIT_ASSERT(!result.RateChanged);
        }
    }

    Y_UNIT_TEST(IncreasesSlowlyAndOnlyWithDemand) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            const auto result = controller.Update(5'000'000, 0, 0, false);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetIncreaseEligibleWindows(),
            TReplicationRateController::IncreaseWindowCount);

        auto result = controller.Update(5'000'000, 0, 0, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 130);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);

        for (ui32 i = 1; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            result = controller.Update(5'000'000, 0, 0, true);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 130);
        }
        result = controller.Update(5'000'000, 0, 0, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 160);
    }

    Y_UNIT_TEST(DecreasesImmediatelyToForegroundBudget) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        for (ui32 step = 0; step < 3; ++step) {
            for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
                controller.Update(5'000'000, 0, 0, true);
            }
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 190);

        const auto result = controller.Update(5'000'000, 750, 0, true); // 150 bytes/s foreground rate
        UNIT_ASSERT_VALUES_EQUAL(result.OnlineRtBytesPerSecond, 150);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 150);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 150);
        UNIT_ASSERT(result.RateChanged);
    }

    Y_UNIT_TEST(ReadAndWriteLoadShareForegroundBudget) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        for (ui32 step = 0; step < 3; ++step) {
            for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
                controller.Update(5'000'000, 0, 0, true);
            }
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 190);

        // 50 bytes/s of real-time reads and 100 bytes/s of foreground writes
        // leave 150 bytes/s of the shared 300 bytes/s device budget.
        const auto result = controller.Update(5'000'000, 250, 500, true);
        UNIT_ASSERT_VALUES_EQUAL(result.OnlineRtBytesPerSecond, 50);
        UNIT_ASSERT_VALUES_EQUAL(result.ForegroundWriteBytesPerSecond, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 150);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 150);
        UNIT_ASSERT(result.RateChanged);
    }

    Y_UNIT_TEST(NeverDropsBelowStaticRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        for (ui32 step = 0; step < 2; ++step) {
            for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
                controller.Update(5'000'000, 0, 0, true);
            }
        }

        const auto result = controller.Update(5'000'000, 10'000, 0, true);
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
    }

    Y_UNIT_TEST(IncreaseIsClampedToDesiredRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        TReplicationRateController::TResult result;
        for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            result = controller.Update(5'000'000, 950, 0, true); // 190 bytes/s, desired replication rate 110
        }
        UNIT_ASSERT_VALUES_EQUAL(result.DesiredRate, 110);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 110);
    }

    Y_UNIT_TEST(ZeroLengthWindowDoesNotAffectState) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));

        const auto result = controller.Update(0, 0, 0, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
        UNIT_ASSERT(!result.RateChanged);
    }

    Y_UNIT_TEST(LargeSampleSaturatesCalculatedRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(1, std::numeric_limits<ui64>::max()));

        const auto result = controller.Update(1, std::numeric_limits<ui64>::max(), 0, false);
        UNIT_ASSERT_VALUES_EQUAL(result.OnlineRtBytesPerSecond, std::numeric_limits<ui64>::max());
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 1);
    }

    Y_UNIT_TEST(RemovingAdaptiveMaximumRestoresStaticRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300));
        for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            controller.Update(5'000'000, 0, 0, true);
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 130);

        UNIT_ASSERT(controller.Configure(100, std::nullopt));
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 100);
        UNIT_ASSERT(!controller.IsEnabled());
    }

    Y_UNIT_TEST(LatencyGradientIsMonitoringOnly) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 1'000, 1'000));

        // Raise the rate to 500 without foreground samples.
        for (ui32 step = 0; step < 4; ++step) {
            for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
                controller.UpdateLatency(5'000'000, 0, 0, false, true);
            }
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 500);

        controller.UpdateLatency(5'000'000, 100, 1, false, true);
        auto result = controller.UpdateLatency(5'000'000, 125, 1, false, true);
        UNIT_ASSERT_DOUBLES_EQUAL(result.UserLatencyGradient, 0.25, 1e-9);
        UNIT_ASSERT_VALUES_EQUAL(result.BackSteps, 0);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 500);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 2);

        // Alternating noisy latency still completes the six good windows and increases the rate.
        for (ui32 i = 2; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            result = controller.UpdateLatency(5'000'000, i % 2 ? 100 : 150, 1, false, true);
        }
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 600);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
    }

    Y_UNIT_TEST(TenPercentLatencyIncreaseIsInsideDeadband) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300, 1'000));

        controller.UpdateLatency(5'000'000, 100, 1, false, true);
        const auto result = controller.UpdateLatency(5'000'000, 110, 1, false, true);

        UNIT_ASSERT_DOUBLES_EQUAL(result.UserLatencyGradient, 0.1, 1e-9);
        UNIT_ASSERT_VALUES_EQUAL(result.BackSteps, 0);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 2);
    }

    Y_UNIT_TEST(LatencyModeIncreasesOnlyWithDemand) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300, 500));

        TReplicationRateController::TResult result;
        for (ui32 i = 0; i < 10; ++i) {
            result = controller.UpdateLatency(5'000'000, 100, 1, false, false);
        }
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows,
            TReplicationRateController::IncreaseWindowCount);

        result = controller.UpdateLatency(5'000'000, 100, 1, false, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 130);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
    }

    Y_UNIT_TEST(MaximumLatencyResetsRateAndGrowthWindow) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 1'000, 500));

        for (ui32 step = 0; step < 2; ++step) {
            for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
                controller.UpdateLatency(5'000'000, 0, 0, false, true);
            }
        }
        UNIT_ASSERT_VALUES_EQUAL(controller.GetCurrentRate(), 300);

        auto result = controller.UpdateLatency(5'000'000, 500, 1, false, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);

        // Stable overload at the minimum must never accumulate permission to grow.
        for (ui32 i = 0; i < 10; ++i) {
            result = controller.UpdateLatency(5'000'000, 500, 1, false, true);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
            UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
        }

        // Once latency is below the limit, the regular probing cycle starts again.
        for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            result = controller.UpdateLatency(5'000'000, 400, 1, false, true);
        }
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 200);

        // The first unsafe step is allowed, then the absolute guard returns to the minimum.
        result = controller.UpdateLatency(5'000'000, 500, 1, false, true);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
        UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
    }

    Y_UNIT_TEST(DeviceStallPreventsGrowthWithoutLatencySamples) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(100, 300, 500));

        for (ui32 i = 0; i < 10; ++i) {
            const auto result = controller.UpdateLatency(5'000'000, 0, 0, true, true);
            UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 100);
            UNIT_ASSERT_VALUES_EQUAL(result.IncreaseEligibleWindows, 0);
        }

        TReplicationRateController::TResult result;
        for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
            result = controller.UpdateLatency(5'000'000, 0, 0, false, true);
        }
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, 130);
    }

    Y_UNIT_TEST(ExtremeGradientDoesNotChangeRate) {
        TReplicationRateController controller;
        UNIT_ASSERT(controller.Configure(1, std::numeric_limits<ui64>::max(),
            std::numeric_limits<ui64>::max()));

        for (ui32 step = 0; step < 2; ++step) {
            for (ui32 i = 0; i < TReplicationRateController::IncreaseWindowCount; ++i) {
                controller.UpdateLatency(5'000'000, 0, 0, false, true);
            }
        }
        const ui64 rate = controller.GetCurrentRate();

        controller.UpdateLatency(5'000'000, 1, 1, false, true);
        const auto result = controller.UpdateLatency(5'000'000,
            std::numeric_limits<ui64>::max() - 1, 1, false, true);
        UNIT_ASSERT(result.UserLatencyGradient > 1e18);
        UNIT_ASSERT_VALUES_EQUAL(result.CurrentRate, rate);
        UNIT_ASSERT_VALUES_EQUAL(result.BackSteps, 0);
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
