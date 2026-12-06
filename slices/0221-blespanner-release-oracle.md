---
id: '0221'
title: "Fail-loud oracle for NimBLE host release across BLE screen exits"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

The three-agent memory-reclaim audit (2026-12-06, post-slice-0220) flagged
`BLESpanner::stop()` vs `forceRelease()` discipline as the single largest
potential heap pin in the firmware: `stop()` by design does **not** call
`NimBLEDevice::deinit(true)` or null `m_pServer`/`m_pAdvertising`
(`ble_spanner.cpp:362` comment), because some callers want the stack kept
hot. Only `forceRelease()` releases the NimBLE host (~100 KB). If any BLE
spam / attack screen exits via `stop()` without `forceRelease()`, the
host stays pinned across every subsequent WiFi / scan / wardriving
screen for the rest of the uptime.

Inspection of every BLE-touching screen's exit path (grep over
`src/ui/screens/`) found a **mixed picture**:

- **Attack screens release correctly**: `ble_apple_attack_screen.cpp:47`,
  `ble_spam_screen.cpp:48`, `ble_bad_ble_screen.cpp:114`,
  `ble_spoof_screen.cpp:59` all call `BLESpanner::getInstance().forceRelease()`
  from `hide()`.
- **Wardriving releases correctly**: `WardrivingScreen::hide()` →
  `WardrivingManager::stopSession()` → `BLEScanner::deinitFull()` on
  BOTH / BLE-only sessions (`wardriving_manager.cpp:192`).
- **BLE scanner and BLE tracker intentionally leave NimBLE
  initialized** on `hide()` as an optimization — the comments at
  `ble_scanner_screen.cpp:71` and `ble_tracker_screen.cpp:98` call it
  out: "don't do a destructive deinit/init cycle between BLE screens".
  Neither `hide()` checks whether the NEXT screen is a BLE screen; it
  just leaves the stack up unconditionally.

Consequence: a `BLE_SCANNER → MENU` (or any non-BLE screen) transition
is a **live leak today**. NimBLE host (~100 KB) stays pinned until
another BLE screen enters, or until the next reboot. Same shape for
`BLE_TRACKER → MENU`. The optimization's premise ("next screen is a
BLE screen that will reuse the stack") is true for BLE-screen-to-BLE-screen
nav but silently wrong for BLE-screen-to-anything-else nav.

This slice adds one fail-loud oracle at the ScreenManager layer: after
each transition, if `NimBLEDevice::getInitialized()` is true and the
new screen is not a known BLE-stack user, log ERROR and release the
stack as a self-healing fallback. This:

1. **Closes the live leak on the scanner/tracker → non-BLE exit paths**
   without touching the BLE-screen → BLE-screen fast path.
2. **Enforces the invariant going forward** so a new BLE screen that
   forgets its release call cannot silently pin the heap.

The oracle cannot miss a forgotten release; it also cannot false-positive,
since the table of BLE-using screens is explicit.

## Definition of Done

- **Given** a BLE spam / attack / scanner screen has exited correctly
  (its `hide()` called `forceRelease()` as today)
- **When** `ScreenManager::setActiveScreen` transitions to any non-BLE
  screen (menu, WiFi scanner, wardriving, …)
- **Then** the oracle check at the end of the transition observes
  `NimBLEDevice::getInitialized() == false` and does nothing; serial
  carries no new line

- **Given** a BLE screen's `hide()` is intentionally stubbed to skip
  `forceRelease()` (test-only mutation to prove the oracle fires)
- **When** the screen transitions out to a non-BLE screen
- **Then** the oracle logs `LOG_E("SCREEN", "NimBLE still init'd on
  transition to <new>; forcing release (BLE screen left host pinned)")`
  and calls `BLESpanner::getInstance().forceRelease()`; a probe of
  `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` before and
  after the oracle shows the ~100 KB NimBLE slab returned

- **Given** the native test build
- **When** `nimbleReleaseOracle(fromScreen, toScreen, nimbleInitd)` is
  called in every combination of BLE/non-BLE from × BLE/non-BLE to ×
  init'd/released
- **Then** the free function returns the correct verdict
  (`ShouldForceRelease` or `Skip`) for every combination; `pio test
  -e native` passes the new cases plus the existing 1455

## Design

**Shape: a pure free function plus a wrapper that invokes it at the
transition point.** The verdict logic is extracted from the ScreenManager
glue so it is unit-testable natively without any NimBLE or display.

```cpp
// src/ui/nimble_release_oracle.h (new)
namespace adversary { namespace ui {

enum class NimbleReleaseVerdict { Skip, ForceRelease };

// Pure: given whether NimBLE host is currently init'd and whether the
// incoming screen expects the BLE stack, return whether the ScreenManager
// should force-release the stack and log an error.
inline NimbleReleaseVerdict nimbleReleaseVerdict(bool nimbleInitd,
                                                 bool nextScreenUsesBle) {
    if (!nimbleInitd) return NimbleReleaseVerdict::Skip;
    if (nextScreenUsesBle) return NimbleReleaseVerdict::Skip;
    return NimbleReleaseVerdict::ForceRelease;
}

// Table of screens that intentionally hold the BLE stack init'd during
// their display. Everything else is a leak if NimBLE is still up on
// entry.
bool screenUsesBleStack(ScreenId id);

}}
```

`screenUsesBleStack` lives next to the verdict function so the list is
discoverable. Initial membership (grepped today):

- `BLE_SCANNER` (`ble_scanner_screen`)
- `BLE_SPAM` (`ble_spam_screen`)
- `BLE_BAD_BLE` (`ble_bad_ble_screen`)
- `BLE_APPLE_ATTACK` (`ble_apple_attack_screen`)
- `BLE_SPOOF` (`ble_spoof_screen`)
- `BLE_TRACKER` (`ble_tracker_screen`)
- `WARDRIVING` (`wardriving_screen`) — BOTH / BLE-only modes legitimately
  hold NimBLE init'd during a session; WiFi-only mode never init's it,
  so the oracle's `nimbleInitd == false` check short-circuits naturally

**Integration site: one call in ScreenManager.** After each `hide() +
delete` of the outgoing screen and before `show()` on the new one, call
the oracle. Four transition paths today (lines 51, 67, 98, 169 of
`screen_manager.cpp`); the call is one line per path, or one line in a
small inline helper. Preferred: a single `invokeNimbleReleaseOracle(ScreenId
nextId)` private method in ScreenManager, called from each path.

On device the oracle calls `NimBLEDevice::getInitialized()` directly. On
native the function is guarded so the ScreenManager builds without
NimBLE headers; the pure verdict function is testable regardless.

**Why not assert.** An assert in the field reboots the device mid-session,
which is worse than a 100 KB pin. Log-and-heal is the right posture: the
log line names the screen and makes the root cause visible in the next
serial trace, and the forced release recovers the heap immediately.

**Why not centralize `forceRelease` in ScreenManager instead of at each
site.** The site-by-site `forceRelease()` in `hide()` is correct because
some transitions legitimately keep the stack up (BLE scanner → BLE spam);
only the site knows whether its own exit is semantic end-of-BLE. The
oracle complements the site discipline, it does not replace it.

**Out of scope.** `BLESpanner::stop()` itself; the `stop()`/`forceRelease()`
split stays as designed. The audit's other items (`WardrivingManager`
bloom, `BeaconSpam`/`ProbeFlood` list retention, `HandshakeCapture`
`shrink_to_fit`, `TvBGoneBlaster` leak) are their own slice-0223 bundle.

Reuse considered:
- The existing `EventBus` could emit a `NIMBLE_RELEASED` event on each
  release and a subscriber in ScreenManager could track state. Rejected:
  adds coupling and an events-ordering risk for a one-line query that
  NimBLE already answers.
- Making `BLESpanner::forceRelease()` idempotent and calling it
  unconditionally on every screen transition. Rejected: masks the bug
  the oracle is meant to surface; also wastes a NimBLE deinit cycle
  (~tens of ms) on every menu nav even when nothing was up.

## Verification

- **Native unit tests (new):** `test/test_nimble_release_oracle.cpp`
  covers every combination of `(nimbleInitd, nextScreenUsesBle)` for
  `nimbleReleaseVerdict`, and the `screenUsesBleStack` table for each
  current BLE screen plus a representative non-BLE screen. `pio test
  -e native` must stay ≥1455 + the new cases.

- **Device builds link clean:** `pio run -e cardputer -j 2` and
  `pio run -e m5stick -j 2`, serial per the parallel-build invariant
  in CLAUDE.md.

- **Hardware smoke (next session):**
  1. Primary: enter BLE scanner, let a short scan run, BACK to menu.
     Expect `[ERROR] SCREEN: NimBLE still init'd on transition to ...;
     forcing release` on serial and a largest-contig recovery of ~100 KB
     after the oracle fires. This is the live leak the slice closes.
  2. Negative: enter BLE spam, start, stop, BACK to menu. Serial carries
     no oracle line (normal exit path already releases).
  3. Fast path: BLE scanner → BLE tracker (both in allow-list). Serial
     carries no oracle line (NimBLE stays up intentionally).
  4. Wardriving BOTH-mode session, stop, BACK to menu. Serial carries no
     oracle line (`stopSession` already released via `deinitFull`).

## As built

Shipped as one commit alongside the slice doc. Three source files touched,
one test file added:

- **`src/ui/nimble_release_oracle.h`** (new) — pure `constexpr`
  `nimbleReleaseVerdict(bool nimbleInitd, bool nextScreenUsesBle)` plus the
  `screenUsesBleStack(ScreenId)` allow-list (7 entries: BLE_SCANNER,
  BLE_TRACKER, BLE_SPAM, BLE_BAD_BLE, BLE_APPLE_ATTACK, BLE_SPOOF,
  WARDRIVING), plus the device-side `runNimbleReleaseOracle(ScreenId nextId)`
  declaration. Pure pieces are header-only so the native test needs no
  linker surface.
- **`src/ui/nimble_release_oracle.cpp`** (new) — device-only implementation
  of `runNimbleReleaseOracle`: reads `NimBLEDevice::getInitialized()`, runs
  the pure verdict, logs `LOG_E("SCREEN", ...)` with the incoming screen id
  and calls `BLESpanner::getInstance().forceRelease()` on `ForceRelease`.
  Native build compiles to a no-op (no NimBLE headers in the native filter).
- **`src/ui/screen_manager.cpp`** — one `ui::runNimbleReleaseOracle(id)` call
  after each `hide()+delete` and before the new screen's `show()`, at all
  four transition sites (MENU shortcut, factory path, registered path,
  `returnToMenu`).
- **`test/test_nimble_release_oracle/test_nimble_release_oracle.cpp`** (new,
  9 cases): the verdict grid (not-init'd × either, init'd × BLE-next,
  init'd × non-BLE-next), the allow-list (every BLE screen + a sample of
  non-BLE screens so the table is pinned), and four end-to-end scenarios
  (BLE_SCANNER→MENU fires, BLE_SCANNER→BLE_TRACKER stays quiet,
  BLE_SPAM→MENU stays quiet post-release, wardriving WiFi-only→MENU stays
  quiet).

Verification: `pio test -e native` green at **1464/1464** (1455 + 9 new).
`pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` link clean,
serial per the parallel-build invariant.

Hardware smoke deferred to the next device session; the four scenarios in
`## Verification` are the gates.

LEDGER `[feature]` "BLESpanner `stop()` vs `forceRelease()` exit-path audit
+ fail-loud oracle (slice-0221, planned)" deleted in the same commit (close
by deletion).
