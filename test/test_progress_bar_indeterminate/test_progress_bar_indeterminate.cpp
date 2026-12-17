/**
 * @file test_progress_bar_indeterminate.cpp
 * @brief Native regression for the indeterminate mode added in slice-0272.
 *
 * Scope: the pure arithmetic of the segment position and the mode switch.
 * Rendering is device-only (the component exposes getters; the caller
 * draws). Determinate behaviour must be byte-identical pre- and
 * post-slice: the test pins that explicitly.
 */

#include <unity.h>

#include "ui/components/progress_bar.h"

using adversary::ui::ProgressBar;
using adversary::ui::ProgressBarStyle;

namespace {

// Bar bounds that make the arithmetic easy to assert without magic numbers
// scattered through the file: border 1 px per side -> inner width 100 px,
// segment fraction 0.25 -> segment width 25 px, travel = 100 - 25 = 75 px.
constexpr int16_t  kX = 0;
constexpr int16_t  kY = 0;
constexpr uint16_t kWidth  = 102;
constexpr uint16_t kHeight = 10;

ProgressBar makeBar() {
    ProgressBar bar;
    // Force a known style so innerWidth math is deterministic regardless of
    // ThemeManager defaults (borderWidth=1 matches the ctor default, but we
    // set it explicitly so a future ctor tweak does not drift the test).
    ProgressBarStyle style = bar.getStyle();
    style.borderWidth = 1;
    bar.setStyle(style);
    bar.setBounds(kX, kY, kWidth, kHeight);
    return bar;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_defaults_to_determinate_mode() {
    ProgressBar bar = makeBar();
    TEST_ASSERT_FALSE(bar.isIndeterminate());
    TEST_ASSERT_EQUAL_UINT8(0, bar.getIndeterminateStep());
    TEST_ASSERT_EQUAL_UINT16(0, bar.getIndeterminateSegmentWidth());
    TEST_ASSERT_EQUAL_UINT16(0, bar.getIndeterminateSegmentX());
}

void test_indeterminate_mode_advances_position_each_tick() {
    ProgressBar bar = makeBar();
    bar.setIndeterminate(true);

    const uint16_t x0 = bar.getIndeterminateSegmentX();
    bar.tick();
    const uint16_t x1 = bar.getIndeterminateSegmentX();
    bar.tick();
    const uint16_t x2 = bar.getIndeterminateSegmentX();

    TEST_ASSERT_EQUAL_UINT16(0, x0);  // step 0 sits at the left edge
    TEST_ASSERT_TRUE_MESSAGE(x1 > x0, "tick must advance the segment");
    TEST_ASSERT_TRUE_MESSAGE(x2 > x1, "two ticks must advance further");
}

void test_indeterminate_mode_wraps_at_right_edge() {
    ProgressBar bar = makeBar();
    bar.setIndeterminate(true);

    // Walk one full cycle (INDETERMINATE_STEPS ticks) and land back at 0.
    for (uint8_t i = 0; i < ProgressBar::INDETERMINATE_STEPS; ++i) {
        bar.tick();
    }
    TEST_ASSERT_EQUAL_UINT8(0, bar.getIndeterminateStep());
    TEST_ASSERT_EQUAL_UINT16(0, bar.getIndeterminateSegmentX());
}

void test_indeterminate_segment_width_is_fraction_of_inner() {
    ProgressBar bar = makeBar();
    bar.setIndeterminate(true);
    // inner = 102 - 2 = 100; 0.25 * 100 = 25
    TEST_ASSERT_EQUAL_UINT16(25, bar.getIndeterminateSegmentWidth());
}

void test_indeterminate_last_step_reaches_right_edge() {
    ProgressBar bar = makeBar();
    bar.setIndeterminate(true);
    // Step to the penultimate position (just before wrap).
    for (uint8_t i = 0; i < ProgressBar::INDETERMINATE_STEPS - 1; ++i) {
        bar.tick();
    }
    const uint16_t inner = 100;
    const uint16_t segW  = bar.getIndeterminateSegmentWidth();
    const uint16_t x     = bar.getIndeterminateSegmentX();
    // Segment's right edge must have reached the inner right at the last step.
    TEST_ASSERT_EQUAL_UINT16(inner - segW, x);
}

void test_determinate_mode_unchanged_after_setProgress() {
    // Regression: the indeterminate additions must not drift the determinate
    // fill-width math. inner = 100, progress 0.5 -> fill 50, progress 1.0 -> 100.
    ProgressBar bar = makeBar();
    bar.setProgress(0.5f);
    TEST_ASSERT_EQUAL_UINT16(50, bar.getFillWidth());
    bar.setProgress(1.0f);
    TEST_ASSERT_EQUAL_UINT16(100, bar.getFillWidth());
    bar.setProgress(0.0f);
    TEST_ASSERT_EQUAL_UINT16(0, bar.getFillWidth());
}

void test_tick_is_noop_in_determinate_mode() {
    ProgressBar bar = makeBar();
    // Mode is determinate by default. tick() must not advance any hidden
    // indeterminate state, and the indeterminate accessors must stay zero.
    for (int i = 0; i < 5; ++i) bar.tick();
    TEST_ASSERT_EQUAL_UINT8(0, bar.getIndeterminateStep());
    TEST_ASSERT_EQUAL_UINT16(0, bar.getIndeterminateSegmentX());
    TEST_ASSERT_EQUAL_UINT16(0, bar.getIndeterminateSegmentWidth());
}

void test_mode_switch_resets_segment_position() {
    ProgressBar bar = makeBar();
    bar.setIndeterminate(true);
    bar.tick(); bar.tick(); bar.tick();
    TEST_ASSERT_TRUE(bar.getIndeterminateStep() > 0);
    bar.setIndeterminate(false);
    bar.setIndeterminate(true);
    // A fresh indeterminate session starts at step 0 so the first frame the
    // operator sees always begins from the left.
    TEST_ASSERT_EQUAL_UINT8(0, bar.getIndeterminateStep());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_defaults_to_determinate_mode);
    RUN_TEST(test_indeterminate_mode_advances_position_each_tick);
    RUN_TEST(test_indeterminate_mode_wraps_at_right_edge);
    RUN_TEST(test_indeterminate_segment_width_is_fraction_of_inner);
    RUN_TEST(test_indeterminate_last_step_reaches_right_edge);
    RUN_TEST(test_determinate_mode_unchanged_after_setProgress);
    RUN_TEST(test_tick_is_noop_in_determinate_mode);
    RUN_TEST(test_mode_switch_resets_segment_position);
    return UNITY_END();
}
