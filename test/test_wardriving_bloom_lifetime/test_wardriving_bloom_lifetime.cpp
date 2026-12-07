/**
 * @file test_wardriving_bloom_lifetime.cpp
 * @brief Pin the WardrivingManager bloom filter to session lifetime (slice-0223).
 *
 * Before the slice, seenFilter_ was a value member on the singleton and lived forever
 * from the first getInstance() until reboot. After the slice it is a unique_ptr
 * allocated in startSession() and released in stopSession()/discardSession().
 *
 * These cases pin the observable states (idle / active / idle-again) and the dedup
 * behaviour across start-stop-start (the next session must NOT remember the previous
 * one's keys).
 */

#include <unity.h>
#include <vector>
#include <cstring>

#ifndef ESP32
#include "../common/arduino_mocks.h"
#endif

#include "modules/wardriving/wardriving_manager.h"
#include "modules/wifi/wifi_scanner.h"
#include "modules/storage/settings_manager.h"

using namespace adversary;
using namespace adversary::wardriving;

void setUp(void) {
    // Mirror the shape test_wardriving_manager.cpp uses so update() actually fires a scan.
    auto& settings = SettingsManager::getInstance();
    settings.reset();
    settings.getMutable().wireless.wardrivingScanIntervalMs = 0;
    setMockMillis(10000);

    WardrivingManager& m = WardrivingManager::getInstance();
    if (m.isActive()) {
        m.discardSession();
    }
}
void tearDown(void) {
    WardrivingManager::getInstance().stopSession();
}

// --- Idle vs active ---------------------------------------------------------

void test_bloom_is_null_at_idle_before_any_session(void) {
    // On a fresh test instance, setUp already discarded any leftover session. The singleton
    // itself is persistent across TUs, but after discardSession the bloom is released.
    TEST_ASSERT_FALSE(WardrivingManager::getInstance().hasActiveBloom());
}

void test_bloom_allocates_on_start(void) {
    WardrivingManager& m = WardrivingManager::getInstance();
    TEST_ASSERT_FALSE(m.hasActiveBloom());
    m.startSession();
    TEST_ASSERT_TRUE(m.hasActiveBloom());
    m.discardSession();  // clean up
}

void test_bloom_releases_on_stop(void) {
    WardrivingManager& m = WardrivingManager::getInstance();
    m.startSession();
    TEST_ASSERT_TRUE(m.hasActiveBloom());
    m.stopSession();
    TEST_ASSERT_FALSE(m.hasActiveBloom());
}

void test_bloom_releases_on_discard(void) {
    WardrivingManager& m = WardrivingManager::getInstance();
    m.startSession();
    TEST_ASSERT_TRUE(m.hasActiveBloom());
    m.discardSession();
    TEST_ASSERT_FALSE(m.hasActiveBloom());
}

// --- Dedup across sessions --------------------------------------------------

void test_next_session_does_not_remember_previous_keys(void) {
    WardrivingManager& m = WardrivingManager::getInstance();
    WiFiScanner& scanner = WiFiScanner::getInstance();

    // Session A: observe one network, confirm it is counted.
    m.startSession();
    scanner.init();
    const uint8_t bssidA[6] = {0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA};
    std::vector<NetworkInfo> netsA;
    NetworkInfo n;
    n.ssid = "SessionA";
    memcpy(n.bssid, bssidA, 6);
    n.rssi = -50;
    n.channel = 1;
    n.security = WiFiSecurity::WPA2_PSK;
    netsA.push_back(n);
    scanner.setMockNetworks(netsA);
    scanner.incrementScanCount();
    m.update();
    TEST_ASSERT_EQUAL(1u, m.getNetworkCount());

    m.stopSession();
    TEST_ASSERT_FALSE(m.hasActiveBloom());

    // Session B: same BSSID must count again (bloom was NOT carried over).
    m.startSession();
    TEST_ASSERT_EQUAL(0u, m.getNetworkCount());  // counter reset by startSession
    scanner.setMockNetworks(netsA);
    scanner.incrementScanCount();
    m.update();
    TEST_ASSERT_EQUAL(1u, m.getNetworkCount());

    m.discardSession();
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_bloom_is_null_at_idle_before_any_session);
    RUN_TEST(test_bloom_allocates_on_start);
    RUN_TEST(test_bloom_releases_on_stop);
    RUN_TEST(test_bloom_releases_on_discard);
    RUN_TEST(test_next_session_does_not_remember_previous_keys);
    return UNITY_END();
}
