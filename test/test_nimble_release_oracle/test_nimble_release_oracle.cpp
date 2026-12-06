/**
 * @file test_nimble_release_oracle.cpp
 * @brief Pure-logic tests for the NimBLE release oracle (slice-0221).
 *
 * The oracle has two pure pieces: nimbleReleaseVerdict() and screenUsesBleStack().
 * The device-side runNimbleReleaseOracle() wraps them around NimBLEDevice state and
 * is not exercised natively (NimBLE is not in the native build filter).
 */

#include <unity.h>
#include "ui/nimble_release_oracle.h"

using adversary::ui::nimbleReleaseVerdict;
using adversary::ui::NimbleReleaseVerdict;
using adversary::ui::screenUsesBleStack;
using adversary::ScreenId;

void setUp() {}
void tearDown() {}

// =============================================================================
// Pure verdict function: every corner of the (nimbleInitd, nextUsesBle) grid.
// =============================================================================

void test_verdict_not_initd_skips_regardless_of_next() {
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::Skip),
                      static_cast<int>(nimbleReleaseVerdict(false, false)));
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::Skip),
                      static_cast<int>(nimbleReleaseVerdict(false, true)));
}

void test_verdict_initd_and_next_is_ble_skips() {
    // BLE->BLE fast path: scanner->tracker, scanner->spam, wardriving BOTH -> BLE scanner, etc.
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::Skip),
                      static_cast<int>(nimbleReleaseVerdict(true, true)));
}

void test_verdict_initd_and_next_is_non_ble_force_releases() {
    // The live-leak path: BLE_SCANNER -> MENU, or any BLE screen whose hide() forgot to release.
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::ForceRelease),
                      static_cast<int>(nimbleReleaseVerdict(true, false)));
}

// =============================================================================
// Allow-list: every current BLE-stack-using screen returns true, and a sample of
// non-BLE screens returns false. Pins the table against accidental edits.
// =============================================================================

void test_allow_list_includes_every_ble_screen() {
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::BLE_SCANNER));
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::BLE_TRACKER));
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::BLE_SPAM));
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::BLE_BAD_BLE));
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::BLE_APPLE_ATTACK));
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::BLE_SPOOF));
    TEST_ASSERT_TRUE(screenUsesBleStack(ScreenId::WARDRIVING));
}

void test_allow_list_excludes_non_ble_screens() {
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::MENU));
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::SCANNER));          // WiFi scanner
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::SETTINGS));
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::LAN_RECON));
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::EVIL_TWIN));
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::CAPTURES));
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::RFID));
    TEST_ASSERT_FALSE(screenUsesBleStack(ScreenId::INFRARED_TVB_GONE));
}

// =============================================================================
// Composition: verdict + allow-list on realistic transitions.
// =============================================================================

void test_scenario_ble_scanner_to_menu_fires_oracle() {
    // The live leak the slice closes: BLE scanner left NimBLE up, user navigates home.
    const bool nimbleInitd = true;
    const bool nextIsBle = screenUsesBleStack(ScreenId::MENU);
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::ForceRelease),
                      static_cast<int>(nimbleReleaseVerdict(nimbleInitd, nextIsBle)));
}

void test_scenario_ble_scanner_to_ble_tracker_stays_quiet() {
    // Fast path the optimization targets.
    const bool nimbleInitd = true;
    const bool nextIsBle = screenUsesBleStack(ScreenId::BLE_TRACKER);
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::Skip),
                      static_cast<int>(nimbleReleaseVerdict(nimbleInitd, nextIsBle)));
}

void test_scenario_ble_spam_to_menu_stays_quiet_when_released() {
    // ble_spam_screen::hide() calls forceRelease, so by the oracle-check moment NimBLE is down.
    const bool nimbleInitd = false;
    const bool nextIsBle = screenUsesBleStack(ScreenId::MENU);
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::Skip),
                      static_cast<int>(nimbleReleaseVerdict(nimbleInitd, nextIsBle)));
}

void test_scenario_wardriving_wifi_only_to_menu_stays_quiet() {
    // WiFi-only wardriving never init's NimBLE; nimbleInitd==false short-circuits.
    const bool nimbleInitd = false;
    const bool nextIsBle = screenUsesBleStack(ScreenId::MENU);
    TEST_ASSERT_EQUAL(static_cast<int>(NimbleReleaseVerdict::Skip),
                      static_cast<int>(nimbleReleaseVerdict(nimbleInitd, nextIsBle)));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_verdict_not_initd_skips_regardless_of_next);
    RUN_TEST(test_verdict_initd_and_next_is_ble_skips);
    RUN_TEST(test_verdict_initd_and_next_is_non_ble_force_releases);
    RUN_TEST(test_allow_list_includes_every_ble_screen);
    RUN_TEST(test_allow_list_excludes_non_ble_screens);
    RUN_TEST(test_scenario_ble_scanner_to_menu_fires_oracle);
    RUN_TEST(test_scenario_ble_scanner_to_ble_tracker_stays_quiet);
    RUN_TEST(test_scenario_ble_spam_to_menu_stays_quiet_when_released);
    RUN_TEST(test_scenario_wardriving_wifi_only_to_menu_stays_quiet);
    return UNITY_END();
}
