/**
 * @file test_surveillance_classifier.cpp
 * @brief Native tests for the SURVEILLANCE classifier (slice-0190).
 *
 * Covers the WiFi and BLE rules in surveillance_classifier.cpp. Rows are
 * hand-built; the classifier is pure, so no mocks are needed beyond the
 * NimBLE address stub NetworkInfo / BLEDeviceInfo pull in.
 */

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "utils/surveillance_classifier.h"
#include "modules/wifi/wifi_scanner.h"
#include "modules/ble/ble_scanner.h"

#ifndef ESP32
#include "../common/arduino_mocks.h"
#include "../common/esp32_mocks.h"
#endif

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

namespace {

NetworkInfo makeNet(const char* ssid, const uint8_t bssid[6]) {
    NetworkInfo n;
    n.ssid = ssid ? ssid : "";
    std::memcpy(n.bssid, bssid, 6);
    n.rssi = -50;
    n.channel = 6;
    n.security = WiFiSecurity::WPA2_PSK;
    n.isHidden = false;
    n.lastSeen = 0;
    return n;
}

BLEDeviceInfo makeBleRow() {
    BLEDeviceInfo d;
    d.name = "";
    d.rssi = -60;
    d.isFastPair = false;
    d.manufacturerId = 0xFFFF;
    d.lastSeen = 0;
    d.service_uuid16_count = 0;
    d.has_service_uuid128 = false;
    return d;
}

void setBle128(BLEDeviceInfo& d, const uint8_t uuid[16]) {
    std::memcpy(d.service_uuid128, uuid, 16);
    d.has_service_uuid128 = true;
}

const uint8_t kFlockMaBssid[6]      = {0xb4, 0x1e, 0x52, 0x11, 0x22, 0x33};
const uint8_t kQualcommBssid[6]     = {0x00, 0x03, 0x7f, 0xaa, 0xbb, 0xcc};
const uint8_t kFlockListBssid[6]    = {0x14, 0xb5, 0xcd, 0x01, 0x02, 0x03};
const uint8_t kShotSpotterBssid[6]  = {0xd4, 0x11, 0xd6, 0xaa, 0xbb, 0xcc};
const uint8_t kGenericBssid[6]      = {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc};

const uint8_t kFlockGattUuid[16] = {
    0xe8, 0xcc, 0xbb, 0x38, 0x95, 0x32, 0x46, 0xa8,
    0x9f, 0xe5, 0x18, 0x14, 0xdf, 0x17, 0x2e, 0x6f,
};
const uint8_t kNordicDfuUuid[16] = {
    0x00, 0x00, 0x15, 0x30, 0x12, 0x12, 0xef, 0xde,
    0x15, 0x23, 0x78, 0x5f, 0xea, 0xbc, 0xd1, 0x23,
};
const uint8_t kUnrelatedUuid[16] = {
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
};

} // namespace

// ============================================================================
// WiFi
// ============================================================================

void test_classifyWifi_flockMaLConfirmed() {
    NetworkInfo n = makeNet("home", kFlockMaBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeKind::SURVEILLANCE, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock", v.label);
}

void test_classifyWifi_flockListOuiLikely() {
    NetworkInfo n = makeNet("home", kFlockListBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeKind::SURVEILLANCE, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock", v.label);
}

void test_classifyWifi_qualcommAloneIsPossible() {
    NetworkInfo n = makeNet("GenericRouter", kQualcommBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeKind::SURVEILLANCE, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::POSSIBLE, (int)v.tier);
}

void test_classifyWifi_qualcommPlusFlockSsidConfirms() {
    NetworkInfo n = makeNet("Flock-ABC123", kQualcommBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock+", v.label);
}

void test_classifyWifi_ssidTokenAloneLikely() {
    NetworkInfo n = makeNet("Penguin-1234567890", kGenericBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock", v.label);
}

void test_classifyWifi_shotspotterOuiConfirmed() {
    NetworkInfo n = makeNet("hidden", kShotSpotterBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: shotspt", v.label);
}

void test_classifyWifi_genericRowIsNone() {
    NetworkInfo n = makeNet("MyHomeWiFi", kGenericBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::NONE, (int)v.tier);
}

void test_classifyWifi_ssidMatchIsCaseInsensitive() {
    NetworkInfo n = makeNet("FLOCK-UPPER", kGenericBssid);
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
}

// slice-0195: vendor-IE corroboration promotes OUI-only matches.

void test_classifyWifi_surveillanceIePromotesPossibleToConfirmed() {
    NetworkInfo n = makeNet("GenericRouter", kQualcommBssid);
    n.surveillance_ie = true;
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock+", v.label);
}

void test_classifyWifi_surveillanceIePromotesLikelyToConfirmed() {
    NetworkInfo n = makeNet("GenericRouter", kFlockListBssid);
    n.surveillance_ie = true;
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock+", v.label);
}

void test_classifyWifi_surveillanceIeAloneDoesNotMatch() {
    NetworkInfo n = makeNet("MyHomeWiFi", kGenericBssid);
    n.surveillance_ie = true;
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::NONE, (int)v.tier);
}

void test_classifyWifi_surveillanceIeFalseLeavesTierUnchanged() {
    NetworkInfo n = makeNet("GenericRouter", kQualcommBssid);
    // surveillance_ie defaults to false
    BadgeVerdict v = classifyWifiRowForSurveillance(n);
    TEST_ASSERT_EQUAL((int)BadgeTier::POSSIBLE, (int)v.tier);
}

// ============================================================================
// BLE
// ============================================================================

void test_classifyBle_flockManufAloneLikely() {
    BLEDeviceInfo d = makeBleRow();
    d.manufacturerId = 0x09C8;
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeKind::SURVEILLANCE, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock-ble", v.label);
}

void test_classifyBle_flockManufPlusGattUuidConfirms() {
    BLEDeviceInfo d = makeBleRow();
    d.manufacturerId = 0x09C8;
    setBle128(d, kFlockGattUuid);
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: flock-ble", v.label);
}

void test_classifyBle_flockGattAloneLikely() {
    BLEDeviceInfo d = makeBleRow();
    setBle128(d, kFlockGattUuid);
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
}

void test_classifyBle_nordicDfuPlusPenguinNameLikely() {
    BLEDeviceInfo d = makeBleRow();
    d.name = "Penguin-1234567890";
    setBle128(d, kNordicDfuUuid);
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
}

void test_classifyBle_nameTokenAloneIsPossible() {
    BLEDeviceInfo d = makeBleRow();
    d.name = "Penguin-0000";
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeTier::POSSIBLE, (int)v.tier);
}

void test_classifyBle_ravenOneServiceLikely() {
    BLEDeviceInfo d = makeBleRow();
    d.service_uuid16[0] = 0x3200;
    d.service_uuid16_count = 1;
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: raven", v.label);
}

void test_classifyBle_ravenTwoServicesConfirmed() {
    BLEDeviceInfo d = makeBleRow();
    d.service_uuid16[0] = 0x3100;
    d.service_uuid16[1] = 0x3300;
    d.service_uuid16_count = 2;
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeTier::CONFIRMED, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("surv: raven", v.label);
}

void test_classifyBle_ravenIgnoresNonRavenServices() {
    BLEDeviceInfo d = makeBleRow();
    d.service_uuid16[0] = 0x180A;  // Standard Device Info (SIG)
    d.service_uuid16[1] = 0x1809;
    d.service_uuid16_count = 2;
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
}

void test_classifyBle_genericRowIsNone() {
    BLEDeviceInfo d = makeBleRow();
    d.name = "My Earbuds";
    d.manufacturerId = 0x004C;  // Apple
    setBle128(d, kUnrelatedUuid);
    BadgeVerdict v = classifyBleRowForSurveillance(d);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
}

// ============================================================================
// Size + label-drift pins
// ============================================================================

void test_badgeVerdictSize_regression() {
    // ADR-0189 Consequences cite 66 B. A change needs an ADR amendment + a
    // re-check of slice-0184's heap-floor numbers.
    TEST_ASSERT_EQUAL_size_t(66, sizeof(BadgeVerdict));
}

void test_labelDrift_stableUiCopy() {
    NetworkInfo flock = makeNet("", kFlockMaBssid);
    TEST_ASSERT_EQUAL_STRING("surv: flock",
                             classifyWifiRowForSurveillance(flock).label);

    NetworkInfo sst = makeNet("", kShotSpotterBssid);
    TEST_ASSERT_EQUAL_STRING("surv: shotspt",
                             classifyWifiRowForSurveillance(sst).label);

    BLEDeviceInfo ble = makeBleRow();
    ble.manufacturerId = 0x09C8;
    TEST_ASSERT_EQUAL_STRING("surv: flock-ble",
                             classifyBleRowForSurveillance(ble).label);

    BLEDeviceInfo raven = makeBleRow();
    raven.service_uuid16[0] = 0x3100;
    raven.service_uuid16[1] = 0x3400;
    raven.service_uuid16_count = 2;
    TEST_ASSERT_EQUAL_STRING("surv: raven",
                             classifyBleRowForSurveillance(raven).label);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_classifyWifi_flockMaLConfirmed);
    RUN_TEST(test_classifyWifi_flockListOuiLikely);
    RUN_TEST(test_classifyWifi_qualcommAloneIsPossible);
    RUN_TEST(test_classifyWifi_qualcommPlusFlockSsidConfirms);
    RUN_TEST(test_classifyWifi_ssidTokenAloneLikely);
    RUN_TEST(test_classifyWifi_shotspotterOuiConfirmed);
    RUN_TEST(test_classifyWifi_genericRowIsNone);
    RUN_TEST(test_classifyWifi_ssidMatchIsCaseInsensitive);
    RUN_TEST(test_classifyWifi_surveillanceIePromotesPossibleToConfirmed);
    RUN_TEST(test_classifyWifi_surveillanceIePromotesLikelyToConfirmed);
    RUN_TEST(test_classifyWifi_surveillanceIeAloneDoesNotMatch);
    RUN_TEST(test_classifyWifi_surveillanceIeFalseLeavesTierUnchanged);
    RUN_TEST(test_classifyBle_flockManufAloneLikely);
    RUN_TEST(test_classifyBle_flockManufPlusGattUuidConfirms);
    RUN_TEST(test_classifyBle_flockGattAloneLikely);
    RUN_TEST(test_classifyBle_nordicDfuPlusPenguinNameLikely);
    RUN_TEST(test_classifyBle_nameTokenAloneIsPossible);
    RUN_TEST(test_classifyBle_ravenOneServiceLikely);
    RUN_TEST(test_classifyBle_ravenTwoServicesConfirmed);
    RUN_TEST(test_classifyBle_ravenIgnoresNonRavenServices);
    RUN_TEST(test_classifyBle_genericRowIsNone);
    RUN_TEST(test_badgeVerdictSize_regression);
    RUN_TEST(test_labelDrift_stableUiCopy);
    return UNITY_END();
}
