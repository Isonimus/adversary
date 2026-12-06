---
id: '0218'
title: "WiFiConnection::autoConnect: pre-scan to pick the reachable saved SSID (+ sync log polish)"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Primary fix: the handshake/upload sync bug observed on 2026-12-06
during the slice-0217 smoke.

Two boyscout log-polish items folded in from the first smoke of this
slice (CLAUDE.md §3 boyscout rule): sync paths produce two kinds of
noisy log lines that make it hard to tell real bugs from benign
events. Both are small enough to live in this slice; a third
observation (cross-core serial log interleaving) is cross-cutting
and parked as a LEDGER bug for its own ADR-first slice.

Primary bug context: with credentials saved for TWO SSIDs (one reachable,
one not), opening Captures/Handshakes → Sync all auto-connected to
the absent SSID repeatedly (`GESTIONET_movil`, `Reason: 201 -
NO_AP_FOUND`) and never tried the reachable one, even though the
operator had credentials for both.

Root cause: `WiFiConnection::autoConnect()` at `wifi_connection.cpp:292`
unconditionally picks `creds.back()` (the most recently saved SSID) and
calls `connect()` on it. There is no pre-scan to check which saved
SSIDs are actually in range. The current behaviour is deterministic but
wrong whenever the most-recently-saved SSID is out of reach.

The bug affects every caller of `autoConnect()`: three sync flows in
`captures_screen.cpp` (`:192` WPA-SEC/pwncrack upload, `:290` crack
result refresh, `:349` WiGLE wardriving upload). All three fail the
same way when the "last used" credential is away from the operator.

## Definition of Done

- **Given** the operator has credentials for two SSIDs, one reachable
  and one not, and the unreachable one is `creds.back()`
- **When** `WiFiConnection::autoConnect()` is called (any of the three
  sync paths)
- **Then** the reachable SSID is picked and connected to on the first
  try; no `NO_AP_FOUND` loop against the unreachable SSID

- **Given** the operator has credentials for three reachable SSIDs
- **When** `WiFiConnection::autoConnect()` is called
- **Then** the SSID with the strongest observed RSSI in the pre-scan
  is picked; ties broken by scan order (first match wins)

- **Given** none of the saved SSIDs are visible in the pre-scan (all
  out of range, or scan returned no networks)
- **When** `WiFiConnection::autoConnect()` is called
- **Then** the current fallback behaviour is preserved: pick
  `creds.back()` and attempt connect; a `LOG_I` line names the
  fallback so the serial reflects what happened

- **Given** the pre-scan itself fails (`WiFi.scanNetworks` returns a
  negative count)
- **When** `WiFiConnection::autoConnect()` is called
- **Then** fall back to `creds.back()` and `LOG_W` the scan failure
  (fail-loud; the operator should see something went wrong at the
  scan layer even though the upper flow still tries a connect)

## Design

Three edits across three files.

**A. `WiFiConnection::autoConnect()` pre-scan + pick-strongest.**
Replace the body with: scan, intersect with saved creds, pick
strongest; fall back on empty/failed scan.

```cpp
void WiFiConnection::autoConnect() {
#ifdef ESP32
    auto& settings = SettingsManager::getInstance();
    const auto& creds = settings.getSavedCredentials();
    if (creds.empty()) {
        LOG_I("WIFICONN", "No saved credentials for auto-connect");
        return;
    }

    // Pre-scan to find which saved SSIDs are actually in range; without
    // this we would blindly pick creds.back() and hit NO_AP_FOUND when
    // the operator last associated at a different location (slice-0218).
    // Keep the scan tight: synchronous, active, default dwell; the sync
    // callers (captures_screen) already wait up to 10 s for the connect,
    // so a 2-3 s scan budget is well-shaped for the flow.
    if (WiFi.getMode() == WIFI_MODE_NULL) {
        WiFi.mode(WIFI_STA);
    }
    int16_t count = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/true);

    const WiFiCredential* chosen = nullptr;
    int8_t  chosenRssi = INT8_MIN;

    if (count < 0) {
        LOG_W("WIFICONN", "Pre-scan failed (%d); falling back to last-saved",
              static_cast<int>(count));
    } else {
        for (int i = 0; i < count; i++) {
            String ssid = WiFi.SSID(i);
            if (ssid.length() == 0) continue;  // skip hidden rows with no SSID
            int8_t rssi = static_cast<int8_t>(WiFi.RSSI(i));
            for (const auto& c : creds) {
                if (strcmp(c.ssid, ssid.c_str()) == 0) {
                    if (chosen == nullptr || rssi > chosenRssi) {
                        chosen = &c;
                        chosenRssi = rssi;
                    }
                    break;  // this scan row matched; next row
                }
            }
        }
        WiFi.scanDelete();
    }

    if (chosen != nullptr) {
        LOG_I("WIFICONN", "Auto-connecting to %s (RSSI %d, picked from pre-scan)",
              chosen->ssid, static_cast<int>(chosenRssi));
        connect(chosen->ssid, chosen->password, 0, false);
        return;
    }

    // No reachable saved SSID. Preserve prior behaviour: try the last-
    // saved one. Likely to fail with NO_AP_FOUND but it's the honest
    // "we have no better option" attempt, and the caller's own 10 s
    // wait + failure toast still surfaces the result to the operator.
    const auto& last = creds.back();
    LOG_I("WIFICONN", "No saved SSID in scan; falling back to %s", last.ssid);
    connect(last.ssid, last.password, 0, false);
#endif
}
```

**B. Pwncrack 522 operator-friendly wording.** The current error path
at `pwncrack_service.cpp:254` emits `HTTP 522 (server status)` which
looks like a device bug to an operator reading serial. 522 is
Cloudflare's "origin connection timed out" status (520/523 are
adjacent CF server-side codes), meaning pwncrack.org's backend was
unresponsive to CF, not that our firmware did anything wrong.
Branch the message so the CF 5xx family names itself:

```cpp
if (httpCode < 0) {
    LOG_E("PWNCRACK", "results fetch failed: HTTP %d (%s)",
          httpCode, http.errorToString(httpCode).c_str());
} else if (httpCode == 520 || httpCode == 522 || httpCode == 523) {
    LOG_E("PWNCRACK", "results fetch failed: HTTP %d "
          "(pwncrack.org unavailable, Cloudflare %d - retry later)",
          httpCode, httpCode);
} else {
    LOG_E("PWNCRACK", "results fetch failed: HTTP %d (server status)",
          httpCode);
}
```

The errorToString call stays only inside the negative-code branch
where the String temporary's `.c_str()` is consumed within the same
full-expression (no use-after-free).

**C. Demote `CAPREG: Cracked result unmatched` W→D.** At
`capture_registry.h:992`. A cracked SSID we don't have locally is
information, not a warning: the sync path's job is to update what we
have, not flag what we don't. The log line also updates to name the
cause ("no local capture") so a developer looking at debug output
understands the difference between "mismatch" (genuine error) and
"no local record" (expected).

Reuse considered:
- `WiFiScanner::startScan()` was considered as the scan source
  instead of calling `WiFi.scanNetworks()` directly. Rejected: the
  singleton is async + event-driven for the carousel/wardriving UI,
  and `autoConnect()` is a blocking function called from screen
  handlers that already expect a synchronous outcome. A direct
  `WiFi.scanNetworks(false, ...)` keeps the control flow local and
  avoids pulling the scanner's state machine into this path.
- The exact strcmp loop shape mirrors the existing credential-match
  logic at `karma_ap.cpp` and `wifi_scanner.cpp`'s PMF-bits path;
  no obvious reuse target to extract (second instance; rule-of-three
  pending, CLAUDE.md §3).

Heap: `prepareForMemoryIntensiveTask()` has already run at the sync
callsites before `autoConnect()`, so heap is tight. A synchronous
`scanNetworks` call allocates a transient result array that
`scanDelete()` releases. The scan's own peak contiguous need is well
below our post-WiFi-init ceiling (slice-0216 era measurements: scan
returns ~20-30 networks in a residential area at <5 KB total).

Native build: `wifi_connection.cpp` has an `#ifdef ESP32` guard
around the whole body; the native suite does not link this path and
`WiFi.scanNetworks` has no native stub. No test changes.

## Verification

- `pio test -e native` green at 1455/1455 unchanged.
- Both device builds link clean (`pio run -e cardputer -j 2`,
  `pio run -e m5stick -j 2`, serial).
- On-device smoke (primary fix confirmed 2026-12-06):
  - With two saved credentials (one reachable, one not), triggering
    the handshake sync showed
    `Auto-connecting to Livebox6s-DFF1 (RSSI -54, picked from pre-scan)`
    on the first try and a successful connect; no `NO_AP_FOUND` loop.
  - Pwncrack and CAPREG wording changes are cosmetic log edits
    verified by native/device build and left for the next
    hardware-triggered sync to exercise naturally.

## As built

Shipped as one commit alongside the slice doc. Three edits:

- **A. `wifi_connection.cpp`**: `autoConnect()` now runs a synchronous
  active scan (`show_hidden=true`, default dwell) before picking a
  credential, intersects the scan results against the saved credential
  list by SSID, and connects to the reachable match with the strongest
  RSSI. When no saved SSID appears in the scan, the prior last-saved
  behaviour is preserved and a `LOG_I` names the fallback explicitly.
  When the scan itself fails (negative count), a `LOG_W` records it
  and the same last-saved fallback runs (fail-loud at the scan layer
  without aborting the outer flow). STA mode is brought up if the
  stack is uninit'd at entry, mirroring the existing clean-state
  pattern at `wifi_connection.cpp:75-77`. All three callers in
  `captures_screen.cpp` (`:192`, `:290`, `:349`) inherit the fix
  without touching their own code.
- **B. `pwncrack_service.cpp`**: the HTTP-fetch error path now branches
  on Cloudflare 5xx (520/522/523) to emit a message naming pwncrack.org
  as unavailable and advising retry, instead of the generic "server
  status" wording that looked like a device bug.
- **C. `capture_registry.h`**: "Cracked result unmatched" demoted
  W->D with clarifying text "(no local capture)" so a sync of ten
  cracks for deleted captures no longer shouts over the successful
  refresh.

LEDGER v0.14.0 `[bug]` "Handshake sync picks a saved SSID that is out
of range..." deleted in the same commit (close by deletion per the
ledger's single-writer rule). The third observation from the first
smoke (cross-core serial log interleaving) logged as a new `[bug]`
ledger item for its own ADR-first slice; the fix is cross-cutting
(mutex across `utils/log.h` + Arduino-ESP32 `log_w` reach) and does
not fit boyscout scope here.

Verification: native 1455/1455 unchanged; both device builds link
clean. Primary fix confirmed on hardware 2026-12-06 (RSSI -54,
correct SSID picked on first try); log-polish edits are cosmetic
and ride the next natural sync.

