/**
 * @file test_rogue_ap_classifier.cpp
 * @brief Native tests for the ROGUE_AP classifier (slice-0191).
 *
 * Covers rogueApObserve + classifyWifiRowForRogueAp. Rows are hand-built;
 * the classifier is pure (no sockets, no singletons) so no mocks beyond
 * what NetworkInfo already drags in.
 */

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "utils/rogue_ap_classifier.h"
#include "modules/wifi/wifi_scanner.h"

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

const uint8_t kBssidAppleA[6]   = {0xA4, 0x83, 0xE7, 0x11, 0x22, 0x33};
const uint8_t kBssidAppleB[6]   = {0xA4, 0x83, 0xE7, 0x44, 0x55, 0x66};  // same OUI
const uint8_t kBssidTpLink[6]   = {0x14, 0xCC, 0x20, 0xAA, 0xBB, 0xCC};  // different OUI
const uint8_t kBssidAsus[6]     = {0x04, 0xD4, 0xC4, 0x11, 0x22, 0x33};  // third OUI
const uint8_t kBssidNetgear[6]  = {0x9C, 0x3D, 0xCF, 0x44, 0x55, 0x66};

} // namespace

// ============================================================================
// Baseline + single-row cases
// ============================================================================

void test_classifyRogue_singleBssidIsNone() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    NetworkInfo n = makeNet("HomeNet", kBssidAppleA);
    BadgeVerdict v = classifyWifiRowForRogueAp(n, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
}

void test_classifyRogue_unknownSsidIsNone() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    NetworkInfo n = makeNet("NeverSeen", kBssidTpLink);
    BadgeVerdict v = classifyWifiRowForRogueAp(n, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
}

void test_classifyRogue_hiddenSsidIsNone() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "", kBssidAppleA);   // observe no-ops
    rogueApObserve(h, "", kBssidTpLink);
    NetworkInfo n = makeNet("", kBssidAppleA);
    BadgeVerdict v = classifyWifiRowForRogueAp(n, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
    TEST_ASSERT_EQUAL_UINT8(0, h.count);
}

// ============================================================================
// Multi-BSSID classification
// ============================================================================

void test_classifyRogue_twoBssidsSameOuiPossible() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "MeshNet", kBssidAppleA);
    rogueApObserve(h, "MeshNet", kBssidAppleB);
    NetworkInfo n = makeNet("MeshNet", kBssidAppleB);
    BadgeVerdict v = classifyWifiRowForRogueAp(n, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::ROGUE_AP, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::POSSIBLE, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("rogue: mesh?", v.label);
}

void test_classifyRogue_twoBssidsDifferentOuiLikely() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    rogueApObserve(h, "HomeNet", kBssidTpLink);
    NetworkInfo n = makeNet("HomeNet", kBssidTpLink);
    BadgeVerdict v = classifyWifiRowForRogueAp(n, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::ROGUE_AP, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
    TEST_ASSERT_EQUAL_STRING("rogue: clone", v.label);
}

void test_classifyRogue_threeOuisNoiseFilter() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "attwifi", kBssidAppleA);
    rogueApObserve(h, "attwifi", kBssidTpLink);
    rogueApObserve(h, "attwifi", kBssidAsus);
    NetworkInfo n = makeNet("attwifi", kBssidTpLink);
    BadgeVerdict v = classifyWifiRowForRogueAp(n, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE, (int)v.kind);
}

// ============================================================================
// Cross-scan + observation details
// ============================================================================

void test_classifyRogue_crossScanAccumulates() {
    RogueApHistory h;
    rogueApReset(h);

    // Scan 1
    h.scan_seq++;
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    NetworkInfo n1 = makeNet("HomeNet", kBssidAppleA);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE,
                      (int)classifyWifiRowForRogueAp(n1, h).kind);

    // Scan 2 — same SSID, different OUI shows up
    h.scan_seq++;
    rogueApObserve(h, "HomeNet", kBssidTpLink);
    NetworkInfo n2 = makeNet("HomeNet", kBssidTpLink);
    BadgeVerdict v = classifyWifiRowForRogueAp(n2, h);
    TEST_ASSERT_EQUAL((int)BadgeKind::ROGUE_AP, (int)v.kind);
    TEST_ASSERT_EQUAL((int)BadgeTier::LIKELY, (int)v.tier);
}

void test_classifyRogue_duplicateBssidDoesNotDoubleCount() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    rogueApObserve(h, "HomeNet", kBssidAppleA);  // same pair repeated
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    NetworkInfo n = makeNet("HomeNet", kBssidAppleA);
    TEST_ASSERT_EQUAL((int)BadgeKind::NONE,
                      (int)classifyWifiRowForRogueAp(n, h).kind);
    TEST_ASSERT_EQUAL_UINT8(1, h.entries[0].bssid_count);
    TEST_ASSERT_EQUAL_UINT8(1, h.entries[0].distinct_oui_count);
}

void test_classifyRogue_historyEvictsOldestOnOverflow() {
    RogueApHistory h;
    rogueApReset(h);
    uint8_t bssid[6] = {0, 0, 0, 0, 0, 0};
    char ssid[16];
    // Fill past the cap, each SSID at increasing scan_seq.
    for (uint32_t i = 0; i < RogueApHistory::kMaxTrackedSsids + 5; ++i) {
        h.scan_seq = i + 1;
        bssid[5] = static_cast<uint8_t>(i);
        std::snprintf(ssid, sizeof(ssid), "net%u", static_cast<unsigned>(i));
        rogueApObserve(h, ssid, bssid);
    }
    TEST_ASSERT_EQUAL_UINT8(RogueApHistory::kMaxTrackedSsids, h.count);
    // Oldest entries (net0..net4) should have been evicted.
    for (uint8_t i = 0; i < h.count; ++i) {
        TEST_ASSERT_NOT_EQUAL(0, std::strncmp(h.entries[i].ssid, "net0", 5));
        TEST_ASSERT_NOT_EQUAL(0, std::strncmp(h.entries[i].ssid, "net1", 5));
    }
}

void test_rogueHistoryReset_clearsAllEntries() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;
    rogueApObserve(h, "a", kBssidAppleA);
    rogueApObserve(h, "b", kBssidTpLink);
    TEST_ASSERT_EQUAL_UINT8(2, h.count);

    rogueApReset(h);
    TEST_ASSERT_EQUAL_UINT8(0, h.count);
    TEST_ASSERT_EQUAL_UINT32(0, h.scan_seq);
}

// ============================================================================
// Label-drift pin
// ============================================================================

void test_labelDrift_rogueStableUiCopy() {
    RogueApHistory h;
    rogueApReset(h);
    h.scan_seq = 1;

    // OUI-clone path
    rogueApObserve(h, "HomeNet", kBssidAppleA);
    rogueApObserve(h, "HomeNet", kBssidTpLink);
    NetworkInfo n1 = makeNet("HomeNet", kBssidTpLink);
    TEST_ASSERT_EQUAL_STRING("rogue: clone",
                             classifyWifiRowForRogueAp(n1, h).label);

    // Mesh path
    rogueApObserve(h, "MeshNet", kBssidNetgear);
    uint8_t bssid_sibling[6];
    std::memcpy(bssid_sibling, kBssidNetgear, 6);
    bssid_sibling[5] ^= 0xFF;
    rogueApObserve(h, "MeshNet", bssid_sibling);
    NetworkInfo n2 = makeNet("MeshNet", bssid_sibling);
    TEST_ASSERT_EQUAL_STRING("rogue: mesh?",
                             classifyWifiRowForRogueAp(n2, h).label);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_classifyRogue_singleBssidIsNone);
    RUN_TEST(test_classifyRogue_unknownSsidIsNone);
    RUN_TEST(test_classifyRogue_hiddenSsidIsNone);
    RUN_TEST(test_classifyRogue_twoBssidsSameOuiPossible);
    RUN_TEST(test_classifyRogue_twoBssidsDifferentOuiLikely);
    RUN_TEST(test_classifyRogue_threeOuisNoiseFilter);
    RUN_TEST(test_classifyRogue_crossScanAccumulates);
    RUN_TEST(test_classifyRogue_duplicateBssidDoesNotDoubleCount);
    RUN_TEST(test_classifyRogue_historyEvictsOldestOnOverflow);
    RUN_TEST(test_rogueHistoryReset_clearsAllEntries);
    RUN_TEST(test_labelDrift_rogueStableUiCopy);
    return UNITY_END();
}
