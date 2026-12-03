/**
 * @file passive_classifier.h
 * @brief Shared types for passive scanner-badge classifiers (ADR-0189).
 *
 * Classifier families (SURVEILLANCE in slice-0190, ROGUE_AP in slice-0191,
 * plus any later addition) share one verdict shape, one kind enum, one tier
 * enum, and one event id. The verdict is embedded per-row on `NetworkInfo`
 * and `BLEDeviceInfo`; `BadgeKind::NONE` is the quiet default so every row
 * ships a verdict without allocating a parallel table.
 *
 * Contract (ADR-0189 Decision 1): classifiers are pure functions in
 * `src/utils/`. No sockets, no singletons, no heap past constexpr signature
 * tables. Native-testable with hand-built row structs.
 */

#pragma once

#include <cstdint>

namespace adversary {

/**
 * @brief Badge families. One per classifier.
 *
 * New families extend this enum and land their own `<name>_classifier.{h,cpp}`
 * under `src/utils/`. `NONE` is the quiet default on a freshly constructed
 * row.
 */
enum class BadgeKind : uint8_t {
    NONE = 0,
    SURVEILLANCE = 1,  ///< Known physical-surveillance hardware (Flock, Raven, etc.)
    ROGUE_AP = 2,      ///< Known SSID on unexpected BSSID/OUI
};

/**
 * @brief Confidence tier for a badge hit.
 *
 * Tier policy (ADR-0189 Decision 3): only `LIKELY` and `CONFIRMED` surface in
 * the compact scanner-row gutter; `POSSIBLE` still publishes `BADGE_HIT` and
 * shows in the details screen, but a one-weak-signal badge in the list has
 * false-positive cost higher than its value.
 */
enum class BadgeTier : uint8_t {
    NONE = 0,
    POSSIBLE = 1,   ///< One weak signal (event + details only, not in row gutter)
    LIKELY = 2,     ///< Two corroborating signals
    CONFIRMED = 3,  ///< Exact OUI + SSID / exact BLE service match
};

/**
 * @brief Row-embedded verdict.
 *
 * Carried by value on `NetworkInfo::badges` and `BLEDeviceInfo::badges`. A
 * default-constructed verdict is `{NONE, NONE, "", ""}` and renders as no
 * gutter annotation. `label` is the short gutter tag (fits the 160 px row
 * at font 1); `reason` is the longer "why this tier fired" string shown on
 * the details screen.
 *
 * Size: 2 + 16 + 48 = 66 B. Worst-case list growth under slice-0184's
 * heap-floor numbers: ~4.2 KB on WiFi (64 rows), ~2 KB on BLE.
 */
struct BadgeVerdict {
    BadgeKind kind = BadgeKind::NONE;
    BadgeTier tier = BadgeTier::NONE;
    char label[16] = {0};
    char reason[48] = {0};
};

static_assert(sizeof(BadgeVerdict) == 66,
              "BadgeVerdict size changed; update ADR-0189 Consequences + slice-0184 heap-floor numbers.");

/**
 * @brief Narrow target class for the BADGE_HIT event payload.
 *
 * Kept narrow so a subscriber can filter without touching the scanner
 * module's enums.
 */
enum class BadgeTargetKind : uint8_t {
    WIFI = 0,
    BLE = 1,
};

} // namespace adversary
