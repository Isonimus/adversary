/**
 * @file test_pwncrack_breaker.cpp
 * @brief Unit tests for the pwncrack consecutive-failure circuit breaker.
 *
 * Covers the two pure predicates (@see pwncrack_breaker.h). The state machine
 * that wraps them lives on `PwncrackService` (ESP32-only); the predicates here
 * are what every state transition depends on, so bugs land in both places if
 * these are wrong.
 */

#include <unity.h>

#include "modules/network/pwncrack_breaker.h"

using namespace adversary::pwncrack_breaker;

void setUp(void) {}
void tearDown(void) {}

// ---------------------------------------------------------------------------
// isServiceHealthFailure
// ---------------------------------------------------------------------------

void test_health_failure_includes_connection_failed(void) {
    TEST_ASSERT_TRUE(isServiceHealthFailure("connection failed"));
}

void test_health_failure_includes_upload_failed(void) {
    TEST_ASSERT_TRUE(isServiceHealthFailure("upload failed"));
}

void test_health_failure_includes_upload_timeout(void) {
    TEST_ASSERT_TRUE(isServiceHealthFailure("upload timeout"));
}

void test_health_failure_includes_server_rejected(void) {
    TEST_ASSERT_TRUE(isServiceHealthFailure("server rejected"));
}

void test_health_failure_excludes_no_wifi(void) {
    // Local failure: a breaker that trips on "no wifi" would wrongly conclude
    // the service is down when the problem is on our side.
    TEST_ASSERT_FALSE(isServiceHealthFailure("no wifi"));
}

void test_health_failure_excludes_low_heap(void) {
    TEST_ASSERT_FALSE(isServiceHealthFailure("low heap"));
}

void test_health_failure_excludes_time_not_synced(void) {
    TEST_ASSERT_FALSE(isServiceHealthFailure("time not synced"));
}

void test_health_failure_excludes_bad_file(void) {
    TEST_ASSERT_FALSE(isServiceHealthFailure("no .22000 file"));
    TEST_ASSERT_FALSE(isServiceHealthFailure("bad .22000 size"));
    TEST_ASSERT_FALSE(isServiceHealthFailure("cannot reopen file"));
}

void test_health_failure_excludes_missing_key(void) {
    TEST_ASSERT_FALSE(isServiceHealthFailure("no pwncrack key"));
}

void test_health_failure_excludes_internal_overflow(void) {
    TEST_ASSERT_FALSE(isServiceHealthFailure("preamble overflow"));
    TEST_ASSERT_FALSE(isServiceHealthFailure("request overflow"));
}

void test_health_failure_excludes_service_down_marker(void) {
    // The wrapper's own short-circuit reason must not feed back into itself:
    // a breaker-open return was NOT a real upload attempt, so counting it as
    // a service-health failure would wedge the breaker permanently.
    TEST_ASSERT_FALSE(isServiceHealthFailure("service down"));
}

void test_health_failure_nullptr_safe(void) {
    TEST_ASSERT_FALSE(isServiceHealthFailure(nullptr));
}

// ---------------------------------------------------------------------------
// isBreakerOpen
// ---------------------------------------------------------------------------

void test_breaker_sentinel_zero_is_closed(void) {
    // 0 is the "never tripped" sentinel; the breaker is closed (allow uploads)
    // regardless of now.
    TEST_ASSERT_FALSE(isBreakerOpen(0, 0));
    TEST_ASSERT_FALSE(isBreakerOpen(123456, 0));
    TEST_ASSERT_FALSE(isBreakerOpen(0xFFFFFFFFu, 0));
}

void test_breaker_open_while_now_before_deadline(void) {
    TEST_ASSERT_TRUE(isBreakerOpen(1000, 2500));
}

void test_breaker_closed_at_deadline_exactly(void) {
    // Strictly less-than so the cooldown releases exactly at the deadline
    // instead of a tick past it.
    TEST_ASSERT_FALSE(isBreakerOpen(2500, 2500));
}

void test_breaker_closed_past_deadline(void) {
    TEST_ASSERT_FALSE(isBreakerOpen(3000, 2500));
}

// ---------------------------------------------------------------------------
// Constants (pin the policy so a thoughtless tweak fails a test).
// ---------------------------------------------------------------------------

void test_failure_threshold_is_three(void) {
    TEST_ASSERT_EQUAL_UINT8(3, kFailureThreshold);
}

void test_cooldown_is_five_minutes(void) {
    TEST_ASSERT_EQUAL_UINT32(5UL * 60UL * 1000UL, kCooldownMs);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_health_failure_includes_connection_failed);
    RUN_TEST(test_health_failure_includes_upload_failed);
    RUN_TEST(test_health_failure_includes_upload_timeout);
    RUN_TEST(test_health_failure_includes_server_rejected);
    RUN_TEST(test_health_failure_excludes_no_wifi);
    RUN_TEST(test_health_failure_excludes_low_heap);
    RUN_TEST(test_health_failure_excludes_time_not_synced);
    RUN_TEST(test_health_failure_excludes_bad_file);
    RUN_TEST(test_health_failure_excludes_missing_key);
    RUN_TEST(test_health_failure_excludes_internal_overflow);
    RUN_TEST(test_health_failure_excludes_service_down_marker);
    RUN_TEST(test_health_failure_nullptr_safe);
    RUN_TEST(test_breaker_sentinel_zero_is_closed);
    RUN_TEST(test_breaker_open_while_now_before_deadline);
    RUN_TEST(test_breaker_closed_at_deadline_exactly);
    RUN_TEST(test_breaker_closed_past_deadline);
    RUN_TEST(test_failure_threshold_is_three);
    RUN_TEST(test_cooldown_is_five_minutes);
    return UNITY_END();
}
