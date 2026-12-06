---
id: '0217'
title: "BLEScanner: add deinitFull() and real fail-loud grounded in ESP-IDF controller state"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Second item of the v0.14.0 wardriving heap-reclaim epic (LEDGER),
**pivoted three times mid-slice** as hardware smokes knocked down each
successive premise. This is the final, honest shape.

Original premise from the LEDGER audit: `BLEScanner::deinit()` calls
`NimBLEDevice::deinit(false)`, retaining ~5-10 KB of NimBLE host
objects; a `deinitFull()` that calls `deinit(true)` would reclaim
them at session end. The 2026-12-06 hardware smoke did not back this
up: both deinit modes end up releasing essentially everything via
NimBLE-Arduino's idempotent cleanup chain (slice-0216 baseline
70736 B, with `deinitFull` wired through every "reclaim-now" callsite
69824 B; difference within noise).

A separate issue the first smoke surfaced: the current `deinit()`
emits a success INFO line (`Scanner shut down ...`) unconditionally
after `NimBLEDevice::deinit()`, even though the underlying ESP-IDF
`esp_nimble_hci_and_controller_deinit()` prints
`[E] NimBLEDevice: ... failed with error: 259` (`ESP_ERR_INVALID_STATE`)
on every teardown. The 259 itself is cosmetic noise (the cleanup is
still functionally complete via the idempotent
`esp_bt_controller_disable/_deinit` later in the chain), but the
unconditional success line is a fail-loud violation: if teardown
ever did genuinely break, our wrapper would lie about it.

Two pivots tried to silence the E line at the source and both
failed:

- **v1: mirror BLESpanner's "skip when status != ENABLED" pattern.**
  Hardware smoke: the controller IS ENABLED at the call site in both
  the wardriving stop and the BLE Spam stop paths (scan or
  advertising was running), so the skip branch never fires and the
  259 reappeared. Cosmetically dead pattern in both callers.
- **v2: mute the `NimBLEDevice` ESP-IDF log tag across the deinit
  call via `esp_log_level_set(..., ESP_LOG_NONE)`.** Hardware smoke:
  still fired. Cause: the arduino-esp32 build lacks
  `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL`, so `esp_log_level_set` is a
  silent no-op. LEDGER audit item "Measure flash cost of enabling
  `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL`" tracks the potential one-flip
  fix in a follow-up.

**What this slice actually ships (v3):**

1. `BLEScanner::deinitFull()` API as a semantic split from `deinit()`,
   routed through callsites that want session-end teardown
   (wardriving stop/discard, main.cpp module-switch, system_manager
   prepare/restore). Screen `hide()` paths intentionally keep
   `deinit()` (retain-for-restart per main.cpp's existing comment).
   Practical heap delta is zero in this NimBLE-Arduino version per
   the smoke measurement; the value is caller intent clarity.
2. Real fail-loud after `NimBLEDevice::deinit()`: read
   `esp_bt_controller_get_status()` as the oracle.
   - `releaseHost=true` must leave the controller in
     `ESP_BT_CONTROLLER_STATUS_IDLE`.
   - `releaseHost=false` may leave it in `IDLE` or `INITED`.
   - anything else logs `LOG_W` with the status code and the success
     INFO line does NOT fire.
   The 259 noise persists on serial (see above); the shipped
   guarantee is that **our** success line only fires when the
   ESP-IDF controller state confirms teardown.

## Definition of Done

- **Given** a wardriving BOTH-mode session has brought the BLE
  controller up and discovered at least one device
- **When** the operator stops the session
- **Then** the serial trace shows
  `BLE: Releasing controller radio (deinit true)...`, then the
  cosmetic `[E] NimBLEDevice: ...259` line (unchanged, see goal),
  then `BLE: Scanner shut down (radio + host objects released)`
  **only if** the ESP-IDF controller status is now
  `ESP_BT_CONTROLLER_STATUS_IDLE`; the subsequent `WARDRV: Memory
  released - heap:` value stays within variance of the slice-0216
  baseline (70736 B)

- **Given** `NimBLEDevice::deinit(releaseHost)` returns and the
  ESP-IDF controller state does not match the expected post-state
  (IDLE for releaseHost=true, IDLE or INITED for releaseHost=false)
- **When** the post-call check runs
- **Then** the wrapper logs `LOG_W` with the observed status code and
  the success INFO line is NOT emitted

- **Given** a wardriving WIFI_ONLY session where BLE was never
  initialized this boot
- **When** the stop path runs its `BLEScanner::isInitialized()` outer
  guard
- **Then** neither `deinit()` nor `deinitFull()` is called (unchanged
  guard)

## Design

Three edits, all in `src/modules/ble/ble_scanner.{h,cpp}` and the
three call-site files.

**1. Extract a shared teardown body and add the ESP-IDF fail-loud.**
`deinit()` and the new `deinitFull()` differ only in the boolean
passed to `NimBLEDevice::deinit`. Factor the pre-steps into a private
`BLEScanner::teardown(bool)`:

```cpp
void BLEScanner::deinit()     { teardown(/*releaseHost=*/false); }
void BLEScanner::deinitFull() { teardown(/*releaseHost=*/true);  }

void BLEScanner::teardown(bool releaseHost) {
    if (!NimBLEDevice::getInitialized()) return;

    stopScan();
    delay(50);
    clearDevices();
    if (NimBLEScan* pScan = NimBLEDevice::getScan()) {
        pScan->clearResults();
    }

    LOG_I("BLE", "Releasing controller radio (deinit %s)...", ...);
    NimBLEDevice::deinit(releaseHost);  // Cosmetic [E] 259 fires here; cannot cheaply suppress.

    // Fail-loud oracle: ESP-IDF controller state is the truth.
    const esp_bt_controller_status_t post = esp_bt_controller_get_status();
    const bool okTrue  = (releaseHost  && post == ESP_BT_CONTROLLER_STATUS_IDLE);
    const bool okFalse = (!releaseHost && (post == ESP_BT_CONTROLLER_STATUS_IDLE
                                        || post == ESP_BT_CONTROLLER_STATUS_INITED));
    if (!okTrue && !okFalse) {
        LOG_W("BLE", "deinit(%s) incomplete - controller status=%d after call",
              releaseHost ? "true" : "false", static_cast<int>(post));
        return;
    }

    LOG_I("BLE", "Scanner shut down (radio %s)",
          releaseHost ? "+ host objects released" : "released, host objects retained");
}
```

The `try/catch(...)` around `NimBLEDevice::deinit` is removed.
ESP-IDF nimble's deinit does not throw; it returns an `esp_err_t`
that the NimBLE wrapper logs at [E] and swallows. An empty catch was
masking nothing.

New include required: `<esp_bt.h>` for
`esp_bt_controller_get_status()` + status enum.

**2. Route every "reclaim heap now" caller through `deinitFull`.** An
audit of all seven `BLEScanner::deinit()` callsites found a clean
split along the design intent that `main.cpp:135-138`'s own comment
already documents: *"Screens preserve BLE state in hide() for quick
restart, but when switching to a different module we must reclaim
heap."* The pattern is: screen `hide()` keeps host objects for a cheap
re-arm on re-entry; a higher-level "I need heap NOW" caller wants
host objects gone too. Mapping:

| Call site | Intent | New call |
|---|---|---|
| `WardrivingManager::stopSession` | session end | `deinitFull` |
| `WardrivingManager::discardSession` | session end | `deinitFull` |
| `WardrivingManager::update` (WIFI_ONLY flip) | mid-session re-arm pending | keep `deinit` |
| `main.cpp` navigateToScreen cleanup | module switch, reclaim heap | `deinitFull` |
| `SystemManager::prepareForMemoryIntensiveTask` | TLS/upload heap window | `deinitFull` |
| `SystemManager::restoreFromMemoryIntensiveTask` | defensive post-purge | `deinitFull` |
| `BleAppleAttackScreen::hide` | screen exit, retain for restart | keep `deinit` |
| `BleBadBleScreen::hide` | screen exit | keep `deinit` |
| `BleSpoofScreen::hide` | screen exit | keep `deinit` |
| `BleSpamScreen::hide` | screen exit | keep `deinit` |

The `BLEScanner::isInitialized()` outer guards stay as-is at every
callsite.

**3. New public API surface on `BLEScanner`.** Add `void deinitFull();`
in `ble_scanner.h` with a doc comment pointing at `deinit()`'s
mid-session semantics so a reader does not have to grep to see which
one to call.

Reuse considered:
- `BLESpanner::stop` (`ble_spanner.cpp:382`) carries the same 259
  cosmetic noise and the same ineffective skip pattern. A follow-up
  LEDGER item should port the ESP-IDF status-based fail-loud shape
  there too; this slice does not touch BLESpanner to keep the diff
  bounded and the pivot verifiable in one hardware smoke. The second
  instance makes rule-of-three the next refactor trigger (CLAUDE.md
  §3), not this one.
- A single `deinit(bool fullTeardown)` parameter instead of two
  public entry points was considered and rejected: the caller intent
  at the two sites is different (keep-alive flip vs session-end), and
  a bool parameter on a destructor-shaped method reads worse than two
  purpose-named methods.

Native build: the whole file is `#ifdef ARDUINO`-gated at its
wardriving callsites; the native test suite does not link
`ble_scanner.cpp`. No test stub changes.

## Verification

- `pio test -e native` green at 1455/1455 unchanged.
- Both device builds link clean (`pio run -e cardputer -j 2`,
  `pio run -e m5stick -j 2`, serial).
- On-device smoke (completed 2026-12-06):
  - BOTH-mode wardriving session for ~30 s with BLE discoveries,
    stop; serial showed
    `BLE: Releasing controller radio (deinit true)...`, the cosmetic
    `[E] NimBLEDevice: ...259` line (expected), then
    `BLE: Scanner shut down (radio + host objects released)` with
    the ESP-IDF status check passing. Heap floor 70904 B (slice-0216
    baseline was 70736 B, within variance).

## As built

Shipped as one commit alongside the slice doc after three pivots.
The surviving changes:

- `BLEScanner::deinit()` / `deinitFull()` delegate to a private
  `teardown(bool releaseHost)`. The cosmetic 259 line from NimBLE's
  internal `esp_nimble_hci_and_controller_deinit()` still appears on
  serial; we cannot cheaply suppress it in this arduino-esp32 build
  (see LEDGER audit "Measure flash cost of enabling
  `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL`" for the potential one-flip
  fix). What we control instead: our own success INFO line only
  fires when the ESP-IDF controller state confirms a real teardown.
- Fail-loud via `esp_bt_controller_get_status()` after the deinit
  call: `IDLE` for `releaseHost=true`, `IDLE` or `INITED` for
  `releaseHost=false`; anything else logs `LOG_W` with the observed
  status and the success INFO does not fire. ESP-IDF controller
  state is the truth, not NimBLE's wrapper init flag.
- `#include <esp_bt.h>` added to `ble_scanner.cpp`; new public
  `deinitFull()` declared in `ble_scanner.h`; `try/catch(...)` around
  `NimBLEDevice::deinit` removed.
- Three "reclaim-now" callsites rewired to `deinitFull`: wardriving
  stop/discard, main.cpp module-switch, system_manager
  prepare/restore. Four BLE screen `hide()` paths intentionally keep
  `deinit` (retain-for-restart per main.cpp's design comment).
- LEDGER v0.14.0 bullet deleted. The "+5-10 KB from deinit(true)"
  premise was not observable on hardware (both deinit modes reclaim
  the same via NimBLE-Arduino's idempotent cleanup chain). The
  shipped value is a real fail-loud oracle + clearer caller intent
  via the split API.

Verification: native 1455/1455 unchanged; both device builds link
clean; on-device smoke 2026-12-06 confirmed heap within variance of
the slice-0216 baseline and the success INFO only fires after the
status check passes.
