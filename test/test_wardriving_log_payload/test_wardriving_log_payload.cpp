/**
 * @file test_wardriving_log_payload.cpp
 * @brief Native tests for the WARDRIVING_NETWORK_LOGGED payload builder (slice-0196).
 */

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <ctime>

#ifndef ESP32
#include "../common/arduino_mocks.h"
#endif

#include "utils/wardriving_log_payload.h"

using namespace adversary;
using namespace adversary::wardriving;

void setUp() {}
void tearDown() {}

namespace {

NetworkEntry makeWifiEntry() {
    NetworkEntry e;
    const uint8_t bssid[6] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33};
    std::memcpy(e.bssid, bssid, 6);
    std::strncpy(e.ssid, "Home-5G", sizeof(e.ssid) - 1);
    e.rssi = -72;
    e.channel = 6;
    e.encryptionType = 3;  // WPA2_PSK
    e.type = ObservationType::WIFI;
    e.firstSeenMs = 20000;
    return e;
}

NetworkEntry makeBleEntry() {
    NetworkEntry e;
    const uint8_t addr[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    std::memcpy(e.bssid, addr, 6);
    std::strncpy(e.ssid, "iPhone", sizeof(e.ssid) - 1);
    e.rssi = -58;
    e.channel = 0;  // WiGLE convention for BLE
    e.encryptionType = 0;
    e.type = ObservationType::BLE;
    e.firstSeenMs = 15000;
    return e;
}

}  // namespace

void test_payload_wifi_no_gps() {
    const NetworkEntry e = makeWifiEntry();
    const auto p = utils::makeWardrivingLogPayload(e, /*millis=*/25000, /*epoch=*/0);

    TEST_ASSERT_EQUAL_STRING("Home-5G", p.ssid);
    TEST_ASSERT_EQUAL_UINT8(0xAA, p.bssid[0]);
    TEST_ASSERT_EQUAL_UINT8(0x33, p.bssid[5]);
    TEST_ASSERT_EQUAL_INT8(-72, p.rssi);
    TEST_ASSERT_EQUAL_UINT8(6, p.channel);
    TEST_ASSERT_EQUAL_UINT8(3, p.security);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ObservationType::WIFI), p.obsType);
    TEST_ASSERT_FALSE(p.hasGPS);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, p.latitude);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, p.longitude);
    TEST_ASSERT_EQUAL_UINT8(0, p.satellites);
    TEST_ASSERT_EQUAL_UINT32(0, p.firstSeenEpoch);  // epoch unset
}

void test_payload_wifi_with_gps() {
    NetworkEntry e = makeWifiEntry();
    e.hasGPS = true;
    e.latitude = 40.712800;
    e.longitude = -74.006000;
    e.altitude = 12.5f;
    e.satellites = 9;

    const auto p = utils::makeWardrivingLogPayload(e, /*millis=*/25000, /*epoch=*/0);

    TEST_ASSERT_TRUE(p.hasGPS);
    TEST_ASSERT_EQUAL_DOUBLE(40.712800, p.latitude);
    TEST_ASSERT_EQUAL_DOUBLE(-74.006000, p.longitude);
    TEST_ASSERT_EQUAL_FLOAT(12.5f, p.altitude);
    TEST_ASSERT_EQUAL_UINT8(9, p.satellites);
}

void test_payload_ble_entry() {
    const NetworkEntry e = makeBleEntry();
    const auto p = utils::makeWardrivingLogPayload(e, /*millis=*/16000, /*epoch=*/0);

    TEST_ASSERT_EQUAL_STRING("iPhone", p.ssid);
    TEST_ASSERT_EQUAL_UINT8(0x01, p.bssid[0]);
    TEST_ASSERT_EQUAL_UINT8(0x06, p.bssid[5]);
    TEST_ASSERT_EQUAL_UINT8(0, p.channel);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ObservationType::BLE), p.obsType);
}

void test_payload_epoch_reconstruction() {
    // Entry first seen at millis=20000; current millis=27000 => 7s ago.
    // Current epoch = 1764800000; firstSeenEpoch = 1764800000 - 7.
    NetworkEntry e = makeWifiEntry();  // firstSeenMs = 20000
    const std::time_t now = 1764800000;
    const auto p = utils::makeWardrivingLogPayload(e, /*millis=*/27000, now);

    TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(now) - 7, p.firstSeenEpoch);
}

void test_payload_epoch_unset_yields_zero() {
    NetworkEntry e = makeWifiEntry();
    const auto p = utils::makeWardrivingLogPayload(e, /*millis=*/27000, /*epoch=*/0);
    TEST_ASSERT_EQUAL_UINT32(0, p.firstSeenEpoch);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_payload_wifi_no_gps);
    RUN_TEST(test_payload_wifi_with_gps);
    RUN_TEST(test_payload_ble_entry);
    RUN_TEST(test_payload_epoch_reconstruction);
    RUN_TEST(test_payload_epoch_unset_yields_zero);
    return UNITY_END();
}
