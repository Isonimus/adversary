/**
 * @file test_rfid_absence_tracker.cpp
 * @brief Native tests for the RFID presence-loss debounce state machine (slice-0197).
 */

#include <unity.h>

#include "hal/rfid/rfid_absence_tracker.h"

using namespace adversary;

void setUp() {}
void tearDown() {}

void test_initial_state_not_lost(void) {
    RfidAbsenceTracker t;
    TEST_ASSERT_FALSE(t.isLost());
    TEST_ASSERT_EQUAL_UINT8(0, t.absentCount());
}

void test_single_miss_does_not_fire(void) {
    RfidAbsenceTracker t;
    AbsenceVerdict v = t.onProbeFailed();
    TEST_ASSERT_FALSE(v.lostFired);
    TEST_ASSERT_FALSE(t.isLost());
    TEST_ASSERT_EQUAL_UINT8(1, t.absentCount());
}

void test_two_consecutive_misses_fire_once(void) {
    RfidAbsenceTracker t;
    AbsenceVerdict v1 = t.onProbeFailed();
    AbsenceVerdict v2 = t.onProbeFailed();
    TEST_ASSERT_FALSE(v1.lostFired);
    TEST_ASSERT_TRUE(v2.lostFired);
    TEST_ASSERT_TRUE(t.isLost());
}

void test_further_misses_after_lost_do_not_refire(void) {
    RfidAbsenceTracker t;
    t.onProbeFailed();
    AbsenceVerdict firing = t.onProbeFailed();
    TEST_ASSERT_TRUE(firing.lostFired);
    // Subsequent failures must stay quiet; the LOST edge is a one-shot.
    for (int i = 0; i < 5; i++) {
        AbsenceVerdict quiet = t.onProbeFailed();
        TEST_ASSERT_FALSE(quiet.lostFired);
    }
    TEST_ASSERT_TRUE(t.isLost());
}

void test_reset_clears_lost_and_counter(void) {
    RfidAbsenceTracker t;
    t.onProbeFailed();
    t.onProbeFailed();
    TEST_ASSERT_TRUE(t.isLost());
    t.reset();
    TEST_ASSERT_FALSE(t.isLost());
    TEST_ASSERT_EQUAL_UINT8(0, t.absentCount());
}

void test_miss_then_success_rearms_full_debounce(void) {
    RfidAbsenceTracker t;
    t.onProbeFailed();                    // count = 1
    t.onProbeSuccess(0);                  // count = 0, not fired
    TEST_ASSERT_EQUAL_UINT8(0, t.absentCount());
    AbsenceVerdict v1 = t.onProbeFailed();
    TEST_ASSERT_FALSE(v1.lostFired);      // single miss after re-arm is not enough
    AbsenceVerdict v2 = t.onProbeFailed();
    TEST_ASSERT_TRUE(v2.lostFired);       // still needs two in a row
}

void test_threshold_value_documented(void) {
    // Pins the cadence contract: 2 misses at 1 Hz = ~2 s to LOST. If this
    // changes, the slice's "~2 s to LOST" promise and the on-device verify
    // window change with it.
    TEST_ASSERT_EQUAL_UINT8(2, RfidAbsenceTracker::kAbsenceThreshold);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_initial_state_not_lost);
    RUN_TEST(test_single_miss_does_not_fire);
    RUN_TEST(test_two_consecutive_misses_fire_once);
    RUN_TEST(test_further_misses_after_lost_do_not_refire);
    RUN_TEST(test_reset_clears_lost_and_counter);
    RUN_TEST(test_miss_then_success_rearms_full_debounce);
    RUN_TEST(test_threshold_value_documented);
    return UNITY_END();
}
