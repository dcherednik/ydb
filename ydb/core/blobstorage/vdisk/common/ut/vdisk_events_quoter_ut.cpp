#include <ydb/core/blobstorage/vdisk/common/vdisk_events_quoter.h>

#include <library/cpp/testing/unittest/registar.h>

namespace NKikimr {

Y_UNIT_TEST_SUITE(TEventsQuoterTest) {
    Y_UNIT_TEST(AdaptiveOverrideDoesNotModifySharedDefault) {
        TControlWrapper rate(100);
        TEventsQuoter quoter(rate);

        UNIT_ASSERT_VALUES_EQUAL(quoter.GetMaxPacketSize(), 10);
        rate = 200;
        UNIT_ASSERT_VALUES_EQUAL(quoter.GetMaxPacketSize(), 20);

        quoter.SetBytesPerSecondOverride(300);
        rate = 400;
        UNIT_ASSERT_VALUES_EQUAL(quoter.GetMaxPacketSize(), 30);

        quoter.ClearBytesPerSecondOverride();
        UNIT_ASSERT_VALUES_EQUAL(quoter.GetMaxPacketSize(), 40);
    }

    Y_UNIT_TEST(CountsOnlyTheUnionOfThrottledIntervals) {
        TEventsQuoter quoter;

        UNIT_ASSERT_VALUES_EQUAL(quoter.MergeThrottledIntervalAndGetDeltaMicrosec(
            TMonotonic::Seconds(1), TDuration::MilliSeconds(100)), 100'000);
        UNIT_ASSERT_VALUES_EQUAL(quoter.GetThrottledMicroseconds(), 100'000);

        // The second interval overlaps the first one by 50 ms, so only its
        // non-overlapping suffix is new throttling demand.
        UNIT_ASSERT_VALUES_EQUAL(quoter.MergeThrottledIntervalAndGetDeltaMicrosec(
            TMonotonic::MilliSeconds(1'050), TDuration::MilliSeconds(100)), 50'000);
        UNIT_ASSERT_VALUES_EQUAL(quoter.GetThrottledMicroseconds(), 150'000);

        // An interval fully covered by the previously recorded union adds no
        // demand and must not increase the cumulative counter.
        UNIT_ASSERT_VALUES_EQUAL(quoter.MergeThrottledIntervalAndGetDeltaMicrosec(
            TMonotonic::MilliSeconds(1'060), TDuration::MilliSeconds(20)), 0);
        UNIT_ASSERT_VALUES_EQUAL(quoter.GetThrottledMicroseconds(), 150'000);
    }
}

} // namespace NKikimr
