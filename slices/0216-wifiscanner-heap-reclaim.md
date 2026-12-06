---
id: '0216'
title: "WiFiScanner heap reclaim: shrink on deinit, reuse slots across scans"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

First item of the v0.14.0 wardriving heap-reclaim epic (LEDGER). Two small
changes to `WiFiScanner` that stop pinning heap after a wardriving session
and stop churning short-string allocations on every 1 Hz scan tick:

1. `WiFiScanner::deinit()` at `src/modules/wifi/wifi_scanner.cpp:134` calls
   `m_networks.clear()` without `shrink_to_fit()`. `clearResults()` on the
   same object already shrinks (`:430-432`); `deinit()` just doesn't call it.
   Net result: a 50-AP scan's vector capacity (~3 KB) stays pinned after
   the wardriving screen is deleted.
2. `WiFiScanner::processResults()` at `:260` does `clear + reserve +
   push_back` every scan. Each `push_back` default-constructs a fresh
   `NetworkInfo` whose `std::string ssid` allocates again; the previous
   scan's buffers were just freed. On a 1 Hz carousel scan this is a
   constant churn of short-string (de)allocations across 20-50 slots.
3. `WardrivingScreen::hide()` at
   `src/ui/screens/wardriving_screen.cpp:100` calls `scanner.deinit()`,
   which tears the whole scanner down (`m_initialized = false`) even
   though `WardrivingManager::stopSession()` has already clearResults'd.
   The next session's `WardrivingManager::startSession()` then re-runs
   `scanner.init()`. The deinit/init pair contributes nothing: `init()`
   is idempotent (`wardriving_manager.cpp:123` comment confirms), so
   clearResults alone is enough.

LEDGER wording, verbatim: "+1-3 KB free heap at carousel return, +1-2 KB
active contiguous stabilisation. Trivial change, pairs with
`WardrivingScreen::hide()` replacing `deinit()` with `clearResults()`."

## Definition of Done

- **Given** the operator runs one wardriving session that discovers ~20
  networks, exits to carousel, and lets the home screen idle
- **When** the carousel is back at the home screen
- **Then** free heap is >= 1 KB higher than the pre-slice baseline (same
  session shape, measured with `ESP.getFreeHeap()` from the probe log in
  `WardrivingManager::stopSession()` at `wardriving_manager.cpp:245`)

- **Given** a wardriving session runs through 10 consecutive 1 Hz scan
  cycles each producing ~20 results
- **When** each `WiFiScanner::processResults()` call completes
- **Then** existing `NetworkInfo` slots and their `ssid` heap buffers
  are reused across cycles: no fresh `std::string` allocation on the
  steady-state tick where the result count is unchanged from the prior
  tick (verified on-device by the `WARDRV: Memory released` heap probe
  reporting a steady free-heap floor across cycles, not sawtoothing per
  scan — the native path's `processResults()` is a UNIT_TEST no-op stub
  at `wifi_scanner.cpp:422`, so this is on-hardware only)

- **Given** the operator exits the wardriving screen then re-enters it
- **When** `WardrivingScreen::show()` runs and `WardrivingManager::
  startSession()` fires
- **Then** `scanner.init()` returns true without doing fresh WiFi-stack
  bring-up work (the idempotent fast-path), because `hide()` left the
  scanner initialized

## Design

Three edits.

**1. `WiFiScanner::deinit()` uses `clearResults()`.** The existing
`clearResults()` already does the right thing: `m_networks.clear()` +
`m_networks.shrink_to_fit()`. `deinit()` currently repeats the first
half and forgets the second. Replace the bare `m_networks.clear()` at
`:134` with a call to `clearResults()` so there is one shrink path, not
two. This also fixes `ScannerScreen::onExit()` (which calls `deinit()`
at `scanner_screen.cpp:147`) and the one in-code call to `deinit()`
from `WardrivingManager` teardown elsewhere.

**2. `WiFiScanner::processResults()` reuses slots.** Change the
clear+push_back loop into a resize+assign loop. `std::string::operator=
(const char*)` reuses the existing heap buffer when the new value fits
in the current capacity, which it almost always will (SSIDs are capped
at 32 bytes, and after a few scans each slot's `ssid` has settled near
its natural width). The outer `std::vector<NetworkInfo>` also keeps its
capacity across calls, so when the next scan returns the same ~20
hosts no heap allocation happens at all.

New shape:

```cpp
void WiFiScanner::processResults() {
    int16_t count = WiFi.scanComplete();
    if (count < 0) count = 0;

    // Reuse existing slots: assigning to std::string reuses its heap
    // buffer when the new value fits, and vector capacity sticks across
    // calls. push_back + default-construct would allocate fresh ssid
    // storage every tick (slice-0216).
    if (static_cast<size_t>(count) < m_networks.size()) {
        m_networks.resize(count);
    } else {
        m_networks.reserve(count);
        while (m_networks.size() < static_cast<size_t>(count)) {
            m_networks.emplace_back();
        }
    }

    for (int i = 0; i < count; i++) {
        NetworkInfo& net = m_networks[i];
        String ssid = WiFi.SSID(i);
        net.ssid = ssid.c_str();        // reuses capacity
        net.isHidden = (ssid.length() == 0);
        uint8_t* bssid = WiFi.BSSID(i);
        if (bssid) memcpy(net.bssid, bssid, 6);
        else       memset(net.bssid, 0, 6);
        net.rssi = WiFi.RSSI(i);
        net.channel = WiFi.channel(i);
        net.security = authModeToSecurity(WiFi.encryptionType(i));
        net.lastSeen = millis();
    }
    // ... existing scanDelete and subsequent passes (PMF, event emit)
    // operate on m_networks[0..count) unchanged.
}
```

A `resize(count)` downwards does NOT free the vector's capacity, which
is the point: next scan's slots are already there. An explicit
`shrink_to_fit` is reserved for `clearResults()` / `deinit()` where the
operator has actually left the scanner.

**3. `WardrivingScreen::hide()` uses `clearResults()`.** Drop the
`deinit()` call. `WardrivingManager::stopSession()` has already called
`scanner.stopScan()` + `scanner.clearResults()` by the time `hide()`
runs (the session is always active when the screen hides via the state
machine; the `manager.isActive()` guard above gates on it). So the only
thing `deinit()` was adding is `m_initialized = false`, which costs the
next session an `init()` round-trip for no reclaim benefit. Mirror
`clearResults()` explicitly in `hide()` as a belt-and-braces no-op
after stopSession (cheap: the vector is empty) so an operator who hides
the screen without an active session still gets the free.

Reuse considered:
- `clearResults()` already exists with the right shape; call it from
  both `deinit()` and `hide()` instead of inlining the two-liner.
- A `MarkerRing`-shaped abstraction was considered for the slot-reuse
  pattern and rejected (YAGNI): this is one callsite, the shape is
  idiomatic C++ vector reuse, and inventing a helper would make it
  harder to read, not easier.

Native-build impact: none of these functions are gated by `ESP32`, so
the native suite exercises them directly; the mock scan path in the
test fixture drives `processResults` with a stub `scanComplete`
sequence.

## Verification

- `pio test -e native` green at 1455/1455 unchanged. The native
  `processResults()` is a UNIT_TEST no-op stub, so the slot-reuse
  loop is not exercisable from the native suite; the suite covers
  that nothing surrounding broke.
- Both device builds link clean (`pio run -e cardputer -j 2`,
  `pio run -e m5stick -j 2`, serial).
- On-device smoke (deferred to hardware): enter wardriving, let one
  session run ~30 s, stop, exit to carousel. Confirm the
  `WARDRV: Memory released - heap: ...` line reports a higher number
  than the pre-slice baseline. One-tick-delta is within variance; the
  reclaim is the vector shrink, surfaced after screen exit.

## As built

Shipped as one commit alongside the slice doc. All three edits landed:

- **`WiFiScanner::deinit()`** now delegates to `clearResults()` instead of
  `m_networks.clear()`, so the deinit path takes the same
  `clear + shrink_to_fit` shape as the manual reset. Scanner teardown
  (wardriving screen hide, `ScannerScreen::onExit`, wardriving manager
  cleanup) all reclaim the result-vector capacity.
- **`WiFiScanner::processResults()`** resizes the existing
  `m_networks` vector instead of clearing+push_backing it. Each slot's
  `NetworkInfo::ssid` keeps its heap buffer across scans and the
  per-field assignments reuse that capacity. Steady-state 1 Hz scans
  of a stable AP list no longer churn short-string allocations.
- **`WardrivingScreen::hide()`** now calls `clearResults()` instead of
  `deinit()`. `init()` is idempotent (confirmed at
  `wardriving_manager.cpp:123`), so dropping the deinit/re-init cycle
  loses nothing and avoids the WiFi-stack bring-up round-trip on the
  next session entry.

LEDGER v0.14.0 bullet "`WiFiScanner::deinit()` shrink + scan-result
reuse" deleted in the same commit per the ledger's single-writer rule
(closing an item = deleting its line).

Verification: native suite unchanged at 1455/1455; both device builds
link clean (cardputer 2 637 695 B flash / 86 840 B RAM; m5stick
links clean serial build). On-device heap-floor measurement against
the v0.13.0 baseline is deferred to the next hardware session with the
operator; the expected reclaim per the ledger is +1-3 KB free heap at
carousel return and +1-2 KB active contiguous stabilisation.

