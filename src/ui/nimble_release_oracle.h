#pragma once

/**
 * @file nimble_release_oracle.h
 * @brief Fail-loud oracle for NimBLE host release across screen transitions (slice-0221).
 *
 * BLE scanner / tracker intentionally leave NimBLE initialized on hide() as a fast-path
 * optimization between consecutive BLE screens. That optimization has no "next is non-BLE"
 * branch, so a BLE_SCANNER -> MENU transition leaves ~100 KB of NimBLE host state pinned
 * until reboot. Other BLE screens (spam, attacks, wardriving) release correctly by
 * convention; nothing enforces that convention.
 *
 * This oracle runs at each ScreenManager transition. If NimBLE is still initialized and
 * the new screen is not a known BLE-stack user, it logs ERROR and releases the stack as a
 * self-healing fallback. The pure verdict logic is testable natively without NimBLE.
 */

#include "screens/screen_interface.h"

namespace adversary {
namespace ui {

enum class NimbleReleaseVerdict {
    Skip,          // NimBLE not init'd, or next screen expects BLE stack live
    ForceRelease,  // NimBLE init'd and next screen does not expect it; fire oracle
};

/**
 * Pure verdict: should ScreenManager release NimBLE before entering the next screen?
 *
 * @param nimbleInitd        is NimBLEDevice::getInitialized() true right now
 * @param nextScreenUsesBle  is the incoming ScreenId in the BLE-using allow-list
 */
constexpr NimbleReleaseVerdict nimbleReleaseVerdict(bool nimbleInitd,
                                                     bool nextScreenUsesBle) {
    if (!nimbleInitd) return NimbleReleaseVerdict::Skip;
    if (nextScreenUsesBle) return NimbleReleaseVerdict::Skip;
    return NimbleReleaseVerdict::ForceRelease;
}

/**
 * Allow-list of screens that legitimately hold the NimBLE host initialized during their
 * display. Any other screen on the incoming side of a transition means "the outgoing BLE
 * screen pinned the heap"; the oracle fires.
 *
 * WARDRIVING appears because BOTH/BLE-only modes hold NimBLE init'd during a session;
 * WiFi-only mode never init's it, so the oracle's nimbleInitd==false short-circuit covers
 * the WiFi-only wardriving -> non-BLE case naturally.
 */
constexpr bool screenUsesBleStack(ScreenId id) {
    switch (id) {
        case ScreenId::BLE_SCANNER:
        case ScreenId::BLE_TRACKER:
        case ScreenId::BLE_SPAM:
        case ScreenId::BLE_BAD_BLE:
        case ScreenId::BLE_APPLE_ATTACK:
        case ScreenId::BLE_SPOOF:
        case ScreenId::WARDRIVING:
            return true;
        default:
            return false;
    }
}

/**
 * Device-side oracle entry point called by ScreenManager after each hide()+delete and
 * before the incoming screen's show(). Queries live NimBLE state, logs on leak, and
 * force-releases via BLESpanner. Native build compiles to a no-op (no NimBLE headers in
 * the native filter).
 */
void runNimbleReleaseOracle(ScreenId nextId);

} // namespace ui
} // namespace adversary
