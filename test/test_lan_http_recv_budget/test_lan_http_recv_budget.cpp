/**
 * @file test_lan_http_recv_budget.cpp
 * @brief Native tests for `nextHttpRecvBudgetMs` (slice-0201, A3 deadline).
 *
 * The arithmetic is pure: (elapsed_ms, cap_ms, cancelled) -> per-iter budget.
 * Zero means exit the drain loop; non-zero means feed select() with that
 * many ms. A slow-drip peer cannot keep the loop alive because `elapsed`
 * monotonically approaches `cap`.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"

#include <cstdint>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

void test_start_of_window_full_slice(void) {
    TEST_ASSERT_EQUAL_UINT32(LAN_HTTP_RECV_SLICE_MS,
                             nextHttpRecvBudgetMs(0, LAN_HTTP_TOTAL_CAP_MS, false));
}

void test_mid_window_full_slice(void) {
    TEST_ASSERT_EQUAL_UINT32(LAN_HTTP_RECV_SLICE_MS,
                             nextHttpRecvBudgetMs(500, LAN_HTTP_TOTAL_CAP_MS, false));
}

void test_at_cap_returns_zero(void) {
    TEST_ASSERT_EQUAL_UINT32(0,
                             nextHttpRecvBudgetMs(LAN_HTTP_TOTAL_CAP_MS,
                                                  LAN_HTTP_TOTAL_CAP_MS, false));
}

void test_past_cap_returns_zero(void) {
    // elapsed can exceed cap if the final select() ran long; exit cleanly.
    TEST_ASSERT_EQUAL_UINT32(0,
                             nextHttpRecvBudgetMs(LAN_HTTP_TOTAL_CAP_MS + 50,
                                                  LAN_HTTP_TOTAL_CAP_MS, false));
}

void test_cancel_short_circuits(void) {
    // Even with plenty of budget, a set cancel flag must stop the loop.
    TEST_ASSERT_EQUAL_UINT32(0,
                             nextHttpRecvBudgetMs(0, LAN_HTTP_TOTAL_CAP_MS, true));
}

void test_tail_shrinks_below_slice(void) {
    // When remaining < LAN_HTTP_RECV_SLICE_MS, return exactly remaining so
    // the final select() does not overshoot the cap.
    const uint32_t elapsed = LAN_HTTP_TOTAL_CAP_MS - 40;
    TEST_ASSERT_EQUAL_UINT32(40,
                             nextHttpRecvBudgetMs(elapsed, LAN_HTTP_TOTAL_CAP_MS, false));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_start_of_window_full_slice);
    RUN_TEST(test_mid_window_full_slice);
    RUN_TEST(test_at_cap_returns_zero);
    RUN_TEST(test_past_cap_returns_zero);
    RUN_TEST(test_cancel_short_circuits);
    RUN_TEST(test_tail_shrinks_below_slice);
    return UNITY_END();
}
