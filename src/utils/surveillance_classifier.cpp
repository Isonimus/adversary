/**
 * @file surveillance_classifier.cpp
 * @brief SURVEILLANCE classifier implementation + frozen signature tables.
 *
 * Signatures ship inline, frozen in firmware (ADR-0189 Decision 2). Upstream
 * attribution is in `surveillance_classifier.md`; each signature also carries
 * a short `source` tag in `BadgeVerdict::reason` so a hit on the device traces
 * back to the right community without an internet round-trip.
 */

#include "surveillance_classifier.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "modules/wifi/wifi_scanner.h"
#include "modules/ble/ble_scanner.h"

namespace adversary {

namespace {

// -----------------------------------------------------------------------------
// WiFi: Flock OUI prefixes.
// Source: colonelpanichacks/flock-you main.cpp target_ouis[] (lines 164-185),
// credits DeFlockJoplin / NitekryDPaul.
// Tiers:
//   CONFIRMED: Flock Safety IEEE MA-L (b4:1e:52)
//   POSSIBLE:  silicon-noisy OUIs that only promote when paired with an SSID
//              substring match. Today: Qualcomm QCA9377 (00:03:7f).
//   LIKELY:    everything else on the upstream list.
// -----------------------------------------------------------------------------
struct FlockOuiEntry {
    uint8_t   prefix[3];
    BadgeTier tier;
};

constexpr FlockOuiEntry kFlockOuis[] = {
    {{0x00, 0x03, 0x7f}, BadgeTier::POSSIBLE},   // Qualcomm Atheros QCA9377 (FP-prone)
    {{0x08, 0x3a, 0x88}, BadgeTier::LIKELY},
    {{0x14, 0x5a, 0xfc}, BadgeTier::LIKELY},
    {{0x14, 0xb5, 0xcd}, BadgeTier::LIKELY},
    {{0x24, 0xb2, 0xb9}, BadgeTier::LIKELY},
    {{0x3c, 0x71, 0xbf}, BadgeTier::LIKELY},
    {{0x3c, 0x91, 0x80}, BadgeTier::LIKELY},
    {{0x48, 0x27, 0xea}, BadgeTier::LIKELY},
    {{0x58, 0x00, 0xe3}, BadgeTier::LIKELY},
    {{0x58, 0x8e, 0x81}, BadgeTier::LIKELY},
    {{0x5c, 0x93, 0xa2}, BadgeTier::LIKELY},
    {{0x64, 0x6e, 0x69}, BadgeTier::LIKELY},
    {{0x70, 0x08, 0x94}, BadgeTier::LIKELY},
    {{0x70, 0xc9, 0x4e}, BadgeTier::LIKELY},
    {{0x74, 0x4c, 0xa1}, BadgeTier::LIKELY},
    {{0x80, 0x30, 0x49}, BadgeTier::LIKELY},
    {{0x82, 0x6b, 0xf2}, BadgeTier::LIKELY},      // DeFlockJoplin, locally-administered
    {{0x90, 0x35, 0xea}, BadgeTier::LIKELY},
    {{0x94, 0x08, 0x53}, BadgeTier::LIKELY},
    {{0x9c, 0x2f, 0x9d}, BadgeTier::LIKELY},
    {{0xa4, 0xcf, 0x12}, BadgeTier::LIKELY},
    {{0xb4, 0x1e, 0x52}, BadgeTier::CONFIRMED},   // Flock Safety IEEE MA-L (HQ Atlanta)
    {{0xb8, 0x1e, 0xa4}, BadgeTier::LIKELY},
    {{0xb8, 0x35, 0x32}, BadgeTier::LIKELY},
    {{0xc0, 0x35, 0x32}, BadgeTier::LIKELY},
    {{0xd0, 0x39, 0x57}, BadgeTier::LIKELY},
    {{0xd8, 0xf3, 0xbc}, BadgeTier::LIKELY},
    {{0xe0, 0x0a, 0xf6}, BadgeTier::LIKELY},
    {{0xe0, 0x4f, 0x43}, BadgeTier::LIKELY},
    {{0xe4, 0xaa, 0xea}, BadgeTier::LIKELY},
    {{0xe8, 0xd0, 0xfc}, BadgeTier::LIKELY},
    {{0xec, 0x1b, 0xbd}, BadgeTier::LIKELY},
    {{0xf4, 0x6a, 0xdd}, BadgeTier::LIKELY},
    // 00:f4:8d is in the upstream list but overlaps consumer TP-Link ranges;
    // kept here with LIKELY as upstream treats it.
    {{0x00, 0xf4, 0x8d}, BadgeTier::LIKELY},
};

// -----------------------------------------------------------------------------
// WiFi: ShotSpotter / SoundThinking OUI.
// Source: operations-ivy/wigle-sync detect.py SHOTSPOTTER_OUI.
// -----------------------------------------------------------------------------
constexpr uint8_t kShotSpotterOui[3] = {0xd4, 0x11, 0xd6};

// -----------------------------------------------------------------------------
// WiFi: Flock SSID substrings (case-insensitive).
// Source: colonelpanichacks/flock-you main.cpp ~line 155.
// -----------------------------------------------------------------------------
constexpr const char* kFlockSsidSubstrings[] = {
    "flock",
    "penguin",
    "fs ext battery",
};

// -----------------------------------------------------------------------------
// BLE: Flock.
// Source: colonelpanichacks/flock-you main.cpp:1794-1802.
// -----------------------------------------------------------------------------
constexpr uint16_t kFlockBleManufacturerId = 0x09C8;  // XUNTONG (Flock's BLE radio supplier)

// Flock accessory GATT service UUID: e8ccbb38-9532-46a8-9fe5-1814df172e6f.
constexpr uint8_t kFlockGattUuid128[16] = {
    0xe8, 0xcc, 0xbb, 0x38, 0x95, 0x32, 0x46, 0xa8,
    0x9f, 0xe5, 0x18, 0x14, 0xdf, 0x17, 0x2e, 0x6f,
};

// Nordic legacy DFU service UUID: 00001530-1212-efde-1523-785feabcd123.
// Penguin battery exposes this for firmware updates; paired with the name
// `Penguin-` prefix it is a strong Flock-family signal.
constexpr uint8_t kNordicDfuUuid128[16] = {
    0x00, 0x00, 0x15, 0x30, 0x12, 0x12, 0xef, 0xde,
    0x15, 0x23, 0x78, 0x5f, 0xea, 0xbc, 0xd1, 0x23,
};

// BLE name tokens. Case-insensitive substring match.
constexpr const char* kFlockBleNameTokens[] = {
    "penguin-",         // Penguin-NNNNNNNNNN
    "fs ext battery",
    "dfutarg",          // Nordic DFU bootloader stand-in
};

// -----------------------------------------------------------------------------
// BLE: ShotSpotter Raven 16-bit services.
// Source: colonelpanichacks/flock-you main.cpp:1795-1796 and
//         operations-ivy/wigle-sync detect.py RAVEN_SERVICES.
// -----------------------------------------------------------------------------
constexpr uint16_t kRavenServiceUuids[] = {
    0x3100,  // GPS
    0x3200,  // Power
    0x3300,  // Network
    0x3400,  // Upload stats
    0x3500,  // Diagnostics
};

// -----------------------------------------------------------------------------
// Helpers.
// -----------------------------------------------------------------------------

bool ouiMatches(const uint8_t bssid[6], const uint8_t prefix[3]) {
    return bssid[0] == prefix[0] && bssid[1] == prefix[1] && bssid[2] == prefix[2];
}

bool ssidContainsAnyFlockToken(const char* ssid) {
    if (!ssid || *ssid == '\0') return false;
    char lower[64];
    size_t n = 0;
    for (; n + 1 < sizeof(lower) && ssid[n] != '\0'; ++n) {
        lower[n] = static_cast<char>(std::tolower(static_cast<unsigned char>(ssid[n])));
    }
    lower[n] = '\0';
    for (const char* needle : kFlockSsidSubstrings) {
        if (std::strstr(lower, needle) != nullptr) return true;
    }
    return false;
}

bool ble128MatchesLowercase(const uint8_t a[16], const uint8_t b[16]) {
    return std::memcmp(a, b, 16) == 0;
}

bool bleNameContainsAnyFlockToken(const std::string& name) {
    if (name.empty()) return false;
    char lower[64];
    size_t n = 0;
    for (; n + 1 < sizeof(lower) && n < name.size(); ++n) {
        lower[n] = static_cast<char>(std::tolower(static_cast<unsigned char>(name[n])));
    }
    lower[n] = '\0';
    for (const char* needle : kFlockBleNameTokens) {
        if (std::strstr(lower, needle) != nullptr) return true;
    }
    return false;
}

size_t countRavenServices(const uint16_t uuids[], size_t count) {
    size_t hits = 0;
    for (size_t i = 0; i < count; ++i) {
        for (uint16_t raven : kRavenServiceUuids) {
            if (uuids[i] == raven) { ++hits; break; }
        }
    }
    return hits;
}

BadgeVerdict makeVerdict(BadgeTier tier, const char* label, const char* reason) {
    BadgeVerdict v;
    v.kind = BadgeKind::SURVEILLANCE;
    v.tier = tier;
    std::strncpy(v.label, label, sizeof(v.label) - 1);
    v.label[sizeof(v.label) - 1] = '\0';
    std::strncpy(v.reason, reason, sizeof(v.reason) - 1);
    v.reason[sizeof(v.reason) - 1] = '\0';
    return v;
}

} // namespace

// =============================================================================
// WiFi row.
// =============================================================================
BadgeVerdict classifyWifiRowForSurveillance(const NetworkInfo& net) {
    // ShotSpotter sensor OUI is always CONFIRMED.
    if (ouiMatches(net.bssid, kShotSpotterOui)) {
        return makeVerdict(BadgeTier::CONFIRMED, "surv: shotspt",
                           "ShotSpotter OUI D4:11:D6; src: wigle-sync");
    }

    // Flock OUI table.
    BadgeTier oui_tier = BadgeTier::NONE;
    for (const auto& e : kFlockOuis) {
        if (ouiMatches(net.bssid, e.prefix)) {
            oui_tier = e.tier;
            break;
        }
    }

    const bool ssid_hit = ssidContainsAnyFlockToken(net.ssid.c_str());

    // Promotion: OUI hit + SSID hit → CONFIRMED.
    if (oui_tier != BadgeTier::NONE && ssid_hit) {
        return makeVerdict(BadgeTier::CONFIRMED, "surv: flock+",
                           "flock oui + ssid token; src: flock-you");
    }
    // Promotion (slice-0195): OUI hit + vendor-IE corroboration → CONFIRMED.
    // Vendor-IE alone does NOT create a verdict (two-signal minimum).
    if (oui_tier != BadgeTier::NONE && net.surveillance_ie) {
        return makeVerdict(BadgeTier::CONFIRMED, "surv: flock+",
                           "flock oui + vendor-ie; src: flock-you");
    }
    if (oui_tier == BadgeTier::CONFIRMED) {
        return makeVerdict(BadgeTier::CONFIRMED, "surv: flock",
                           "Flock IEEE MA-L B4:1E:52; src: flock-you");
    }
    if (oui_tier == BadgeTier::LIKELY) {
        return makeVerdict(BadgeTier::LIKELY, "surv: flock",
                           "flock-oui match; src: flock-you");
    }
    if (ssid_hit) {
        return makeVerdict(BadgeTier::LIKELY, "surv: flock",
                           "flock-ssid token; src: flock-you");
    }
    if (oui_tier == BadgeTier::POSSIBLE) {
        return makeVerdict(BadgeTier::POSSIBLE, "surv: flock?",
                           "silicon OUI (QCA9377); src: flock-you");
    }

    return BadgeVerdict{};
}

// =============================================================================
// BLE row.
// =============================================================================
BadgeVerdict classifyBleRowForSurveillance(const BLEDeviceInfo& dev) {
    // Raven service-count check (16-bit UUIDs). ≥2 → CONFIRMED, 1 → LIKELY.
    const size_t raven_hits = countRavenServices(dev.service_uuid16,
                                                 dev.service_uuid16_count);
    if (raven_hits >= 2) {
        char reason[48];
        std::snprintf(reason, sizeof(reason),
                      "Raven svc %d/5 hit; wigle-sync", static_cast<int>(raven_hits));
        return makeVerdict(BadgeTier::CONFIRMED, "surv: raven", reason);
    }

    const bool flock_manuf = (dev.manufacturerId == kFlockBleManufacturerId);
    const bool flock_gatt =
        dev.has_service_uuid128 &&
        ble128MatchesLowercase(dev.service_uuid128, kFlockGattUuid128);
    const bool nordic_dfu =
        dev.has_service_uuid128 &&
        ble128MatchesLowercase(dev.service_uuid128, kNordicDfuUuid128);
    const bool name_hit = bleNameContainsAnyFlockToken(dev.name);

    if (flock_manuf && flock_gatt) {
        return makeVerdict(BadgeTier::CONFIRMED, "surv: flock-ble",
                           "flock manuf 0x09C8 + GATT; src: flock-you");
    }
    if (flock_manuf) {
        return makeVerdict(BadgeTier::LIKELY, "surv: flock-ble",
                           "flock manuf 0x09C8; src: zmattmanz");
    }
    if (flock_gatt) {
        return makeVerdict(BadgeTier::LIKELY, "surv: flock-ble",
                           "flock GATT uuid; src: flock-you");
    }
    if (nordic_dfu && name_hit) {
        return makeVerdict(BadgeTier::LIKELY, "surv: flock-ble",
                           "Nordic DFU + Penguin name; src: flock-you");
    }
    if (raven_hits == 1) {
        return makeVerdict(BadgeTier::LIKELY, "surv: raven",
                           "Raven svc 1/5 hit; src: wigle-sync");
    }
    if (name_hit) {
        return makeVerdict(BadgeTier::POSSIBLE, "surv: flock?",
                           "name token only; src: flock-you");
    }

    return BadgeVerdict{};
}

} // namespace adversary
