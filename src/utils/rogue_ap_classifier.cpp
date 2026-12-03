/**
 * @file rogue_ap_classifier.cpp
 * @brief ROGUE_AP classifier implementation (slice-0191).
 *
 * Behavioural, not signature-based: the "signature DB" here is the
 * session-wide `RogueApHistory` table the scanner builds up as it runs.
 * Rules and false-positive policy: `rogue_ap_classifier.md`.
 */

#include "rogue_ap_classifier.h"

#include <cstring>

#include "modules/wifi/wifi_scanner.h"

namespace adversary {

namespace {

bool ouiEqual(const uint8_t a[3], const uint8_t b[3]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

bool bssidEqual(const uint8_t a[6], const uint8_t b[6]) {
    return std::memcmp(a, b, 6) == 0;
}

RogueApHistory::Entry* findEntry(RogueApHistory& h, const char* ssid) {
    for (uint8_t i = 0; i < h.count; ++i) {
        if (std::strncmp(h.entries[i].ssid, ssid, sizeof(h.entries[i].ssid)) == 0) {
            return &h.entries[i];
        }
    }
    return nullptr;
}

const RogueApHistory::Entry* findEntryConst(const RogueApHistory& h, const char* ssid) {
    for (uint8_t i = 0; i < h.count; ++i) {
        if (std::strncmp(h.entries[i].ssid, ssid, sizeof(h.entries[i].ssid)) == 0) {
            return &h.entries[i];
        }
    }
    return nullptr;
}

RogueApHistory::Entry* evictAndAcquire(RogueApHistory& h) {
    // Pick the entry with the smallest last_seen_scan_seq.
    uint8_t oldest_idx = 0;
    uint32_t oldest_seq = h.entries[0].last_seen_scan_seq;
    for (uint8_t i = 1; i < h.count; ++i) {
        if (h.entries[i].last_seen_scan_seq < oldest_seq) {
            oldest_seq = h.entries[i].last_seen_scan_seq;
            oldest_idx = i;
        }
    }
    RogueApHistory::Entry* e = &h.entries[oldest_idx];
    std::memset(e, 0, sizeof(*e));
    return e;
}

void addBssidToEntry(RogueApHistory::Entry& e, const uint8_t bssid[6]) {
    for (uint8_t i = 0; i < e.bssid_count; ++i) {
        if (bssidEqual(e.bssids[i], bssid)) {
            return;  // already recorded
        }
    }
    if (e.bssid_count >= RogueApHistory::kMaxBssidsPerSsid) {
        return;  // table slot is full; the noise-filter tier will fire anyway
    }
    std::memcpy(e.bssids[e.bssid_count], bssid, 6);
    const uint8_t new_oui[3] = {bssid[0], bssid[1], bssid[2]};
    bool oui_known = false;
    for (uint8_t i = 0; i < e.bssid_count; ++i) {
        if (ouiEqual(e.ouis[i], new_oui)) { oui_known = true; break; }
    }
    std::memcpy(e.ouis[e.bssid_count], new_oui, 3);
    e.bssid_count++;
    if (!oui_known) e.distinct_oui_count++;
}

BadgeVerdict makeVerdict(BadgeTier tier, const char* label, const char* reason) {
    BadgeVerdict v;
    v.kind = BadgeKind::ROGUE_AP;
    v.tier = tier;
    std::strncpy(v.label, label, sizeof(v.label) - 1);
    v.label[sizeof(v.label) - 1] = '\0';
    std::strncpy(v.reason, reason, sizeof(v.reason) - 1);
    v.reason[sizeof(v.reason) - 1] = '\0';
    return v;
}

} // namespace

// =============================================================================
// Observation + reset.
// =============================================================================

void rogueApReset(RogueApHistory& h) {
    std::memset(h.entries, 0, sizeof(h.entries));
    h.count = 0;
    h.scan_seq = 0;
}

void rogueApObserve(RogueApHistory& h, const char* ssid, const uint8_t bssid[6]) {
    if (!ssid || ssid[0] == '\0') return;
    RogueApHistory::Entry* e = findEntry(h, ssid);
    if (!e) {
        if (h.count < RogueApHistory::kMaxTrackedSsids) {
            e = &h.entries[h.count++];
            std::memset(e, 0, sizeof(*e));
        } else {
            e = evictAndAcquire(h);
        }
        std::strncpy(e->ssid, ssid, sizeof(e->ssid) - 1);
        e->ssid[sizeof(e->ssid) - 1] = '\0';
    }
    addBssidToEntry(*e, bssid);
    // Bump scan_seq-based freshness. The scanner increments h.scan_seq once
    // per scan before the observe loop; using it here keeps eviction LRU
    // across scans, not across individual observations.
    e->last_seen_scan_seq = h.scan_seq;
}

// =============================================================================
// Classification.
// =============================================================================

BadgeVerdict classifyWifiRowForRogueAp(const NetworkInfo& net,
                                       const RogueApHistory& h) {
    if (net.ssid.empty()) return BadgeVerdict{};

    const RogueApHistory::Entry* e = findEntryConst(h, net.ssid.c_str());
    if (!e || e->bssid_count < 2) {
        return BadgeVerdict{};  // not enough evidence
    }

    // Noise filter: three+ distinct OUIs => carrier/guest network, drop.
    if (e->distinct_oui_count >= 3) {
        return BadgeVerdict{};
    }

    if (e->distinct_oui_count >= 2) {
        return makeVerdict(BadgeTier::LIKELY, "rogue: clone",
                           "SSID on >=2 distinct OUIs this session");
    }

    // Same OUI, multiple BSSIDs: likely mesh / repeater. POSSIBLE only.
    return makeVerdict(BadgeTier::POSSIBLE, "rogue: mesh?",
                       "SSID on >=2 BSSIDs same OUI (mesh/repeater?)");
}

} // namespace adversary
