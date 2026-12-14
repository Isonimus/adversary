/**
 * @file test_session_events_pager.cpp
 * @brief Native unit tests for the /api/sessions/<id>/events pager
 *        (ADR-0270 decision 3, slice-0271).
 *
 * The helper is pure; these tests mint byte buffers in memory and assert the
 * offset/line arithmetic. The on-SD handler bolts the newline scan onto
 * whatever bytes it reads from the real file.
 */

#include <unity.h>

#include <cstring>
#include <string>

#include "modules/session/session_events_pager.h"

using adversary::session::DaySpan;
using adversary::session::lineAlignedEmitEnd;
using adversary::session::planDaySpan;
using adversary::session::snapForwardToLineStart;

void setUp() {}
void tearDown() {}

// planDaySpan --------------------------------------------------------------

static void test_planDaySpan_at_start_of_nonempty_file() {
    DaySpan s = planDaySpan(0, 4096, 100);
    TEST_ASSERT_FALSE(s.eof);
    TEST_ASSERT_EQUAL_UINT(0, s.aligned_start);
}

static void test_planDaySpan_at_exact_eof_is_204() {
    DaySpan s = planDaySpan(50, 4096, 50);
    TEST_ASSERT_TRUE(s.eof);
    TEST_ASSERT_EQUAL_UINT(50, s.next_offset_on_eof);
}

static void test_planDaySpan_past_eof_clamps() {
    DaySpan s = planDaySpan(200, 4096, 100);
    TEST_ASSERT_TRUE(s.eof);
    TEST_ASSERT_EQUAL_UINT(100, s.next_offset_on_eof);
}

static void test_planDaySpan_empty_file_at_zero_is_204() {
    DaySpan s = planDaySpan(0, 4096, 0);
    TEST_ASSERT_TRUE(s.eof);
    TEST_ASSERT_EQUAL_UINT(0, s.next_offset_on_eof);
}

static void test_planDaySpan_mid_file_not_eof() {
    DaySpan s = planDaySpan(37, 1024, 100);
    TEST_ASSERT_FALSE(s.eof);
    TEST_ASSERT_EQUAL_UINT(37, s.aligned_start);
}

// snapForwardToLineStart ---------------------------------------------------

static void test_snap_at_file_start_returns_zero() {
    const char buf[] = "line1\nline2\n";
    TEST_ASSERT_EQUAL_UINT(0, snapForwardToLineStart(buf, sizeof(buf) - 1, 0));
}

static void test_snap_midline_advances_past_newline() {
    // buf represents bytes read from the file starting at file position 3
    // (mid "line1\n"); the first \n in buf is at index 2 (the one after "e1").
    const char buf[] = "e1\nline2\nline3\n";
    size_t snap = snapForwardToLineStart(buf, sizeof(buf) - 1, 3);
    TEST_ASSERT_EQUAL_UINT(3, snap);  // one past the first '\n'
    TEST_ASSERT_EQUAL_STRING_LEN("line2", buf + snap, 5);
}

static void test_snap_no_newline_in_window_returns_len() {
    const char buf[] = "no_newline_here";
    size_t snap = snapForwardToLineStart(buf, sizeof(buf) - 1, 100);
    TEST_ASSERT_EQUAL_UINT(sizeof(buf) - 1, snap);
}

static void test_snap_empty_window_returns_zero() {
    TEST_ASSERT_EQUAL_UINT(0, snapForwardToLineStart(nullptr, 0, 42));
}

// lineAlignedEmitEnd -------------------------------------------------------

static void test_emit_end_stops_at_last_newline_in_budget() {
    const char buf[] = "line1\nline2\nline3\n";
    // budget 12 covers "line1\nline2\n" exactly; last \n is at index 11.
    TEST_ASSERT_EQUAL_UINT(12, lineAlignedEmitEnd(buf, sizeof(buf) - 1, 12));
}

static void test_emit_end_clamps_budget_to_len() {
    const char buf[] = "line1\nline2\n";
    TEST_ASSERT_EQUAL_UINT(12, lineAlignedEmitEnd(buf, sizeof(buf) - 1, 9999));
}

static void test_emit_end_no_newline_in_budget_returns_zero() {
    // budget 5 covers "line1" but not the trailing \n; nothing to emit yet.
    const char buf[] = "line1\nline2\n";
    TEST_ASSERT_EQUAL_UINT(0, lineAlignedEmitEnd(buf, sizeof(buf) - 1, 5));
}

static void test_emit_end_partial_last_line_truncates() {
    // Three full lines at [0..6), [6..12), [12..18), then a partial "lin" with
    // no newline. Budget of 15 covers past the third \n at index 17? No: index
    // 17 is 'e' of "line3". The last \n in [0..15) is at index 11, so the emit
    // end is 12 (whole "line1\nline2\n").
    const char buf[] = "line1\nline2\nline3\nlin";
    TEST_ASSERT_EQUAL_UINT(12, lineAlignedEmitEnd(buf, sizeof(buf) - 1, 15));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_planDaySpan_at_start_of_nonempty_file);
    RUN_TEST(test_planDaySpan_at_exact_eof_is_204);
    RUN_TEST(test_planDaySpan_past_eof_clamps);
    RUN_TEST(test_planDaySpan_empty_file_at_zero_is_204);
    RUN_TEST(test_planDaySpan_mid_file_not_eof);
    RUN_TEST(test_snap_at_file_start_returns_zero);
    RUN_TEST(test_snap_midline_advances_past_newline);
    RUN_TEST(test_snap_no_newline_in_window_returns_len);
    RUN_TEST(test_snap_empty_window_returns_zero);
    RUN_TEST(test_emit_end_stops_at_last_newline_in_budget);
    RUN_TEST(test_emit_end_clamps_budget_to_len);
    RUN_TEST(test_emit_end_no_newline_in_budget_returns_zero);
    RUN_TEST(test_emit_end_partial_last_line_truncates);
    return UNITY_END();
}
