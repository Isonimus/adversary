/**
 * @file rogue_ap_classifier.h
 * @brief Pure classifier for the ROGUE_AP scanner badge (slice-0191).
 *
 * Flags WiFi rows where a known SSID appears on a BSSID / OUI that does
 * not match prior observations of that SSID in the session.
 *
 * Contract (ADR-0189): pure function over a row + a scanner-owned
 * `RogueApHistory` state table. No singletons, no heap past the fixed
 * `Entry` array. The caller (wifi_scanner) feeds every row into
 * `rogueApObserve` before classifying so within-scan clones see each
 * other in the distinct-OUI count.
 *
 * Signatures and policy credit: `src/utils/rogue_ap_classifier.md`.
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "passive_classifier.h"

namespace adversary {

struct NetworkInfo;

/**
 * @brief Per-SSID observation table.
 *
 * Fixed-size POD. Owned by the scanner, cleared on scanner `init()`
 * (cross-scan evidence is the point of this classifier, so we do NOT
 * clear between scans). Memory: ~3.4 KB.
 */
struct RogueApHistory {
    // Dimensioned against the real-world upper bound of a dense WiFi scan
    // (~20 distinct SSIDs) with headroom, and the classifier's actual
    // distinguish threshold (1 vs >=2 BSSIDs / OUIs; >=3 OUIs trips the
    // noise filter). Shrinking either dim does not change any verdict for
    // the cases the native tests cover; it does speed up LRU eviction on
    // long sessions, which is the intended behaviour. Total ~2.4 KB.
    static constexpr size_t kMaxTrackedSsids = 32;
    static constexpr size_t kMaxBssidsPerSsid = 4;

    struct Entry {
        char    ssid[33];                              // nul-terminated
        uint8_t bssids[kMaxBssidsPerSsid][6];
        uint8_t bssid_count;
        uint8_t distinct_oui_count;
        uint8_t ouis[kMaxBssidsPerSsid][3];            // mirrors bssids order
        uint32_t last_seen_scan_seq;                   // for eviction
    };

    Entry    entries[kMaxTrackedSsids];
    uint8_t  count = 0;                                // number of used entries
    uint32_t scan_seq = 0;                             // incremented by the scanner each scan
};

/**
 * Record one (SSID, BSSID) pair. No-op on empty SSID. Adds the BSSID /
 * OUI to the SSID's entry if new; evicts the least-recently-updated
 * entry when the table is full and the SSID is unknown.
 */
void rogueApObserve(RogueApHistory& h, const char* ssid, const uint8_t bssid[6]);

/** Clear the full table. */
void rogueApReset(RogueApHistory& h);

/**
 * Classify a WiFi row. Returns a verdict with `kind == BadgeKind::NONE`
 * when the row is clean (single BSSID per SSID, hidden SSID, or
 * three-plus-OUI noise). Non-NONE verdicts are always `ROGUE_AP`.
 */
BadgeVerdict classifyWifiRowForRogueAp(const NetworkInfo& net,
                                       const RogueApHistory& h);

} // namespace adversary
