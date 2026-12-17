/**
 * @file test_theme_error_color.cpp
 * @brief Guards theme-agnostic red for the REC indicator (slice-0249).
 *
 * The REC dot draws in theme::ERROR() regardless of the active theme preset,
 * because its job is to be the one unambiguous "you are being recorded"
 * signal, not a styled accent. This test asserts that invariant.
 */

#include <unity.h>

#include "ui/theme_manager.h"

using namespace adversary;

namespace {
constexpr uint16_t EXPECTED_RED = rgb565(0xFF, 0x00, 0x00);

void assertErrorIsRedAfter(ThemePreset preset) {
    ThemeManager::getInstance().setTheme(preset);
    TEST_ASSERT_EQUAL_UINT16(EXPECTED_RED, theme::ERROR());
}
}  // namespace

void setUp() {}
void tearDown() {}

void test_theme_error_is_red_across_all_presets() {
    assertErrorIsRedAfter(ThemePreset::RED_TEAM);
    assertErrorIsRedAfter(ThemePreset::MATRIX);
    assertErrorIsRedAfter(ThemePreset::T800);
    assertErrorIsRedAfter(ThemePreset::FALLOUT);
    assertErrorIsRedAfter(ThemePreset::CYBERPUNK);
    assertErrorIsRedAfter(ThemePreset::M5STICK);
    assertErrorIsRedAfter(ThemePreset::TRON);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_theme_error_is_red_across_all_presets);
    return UNITY_END();
}
