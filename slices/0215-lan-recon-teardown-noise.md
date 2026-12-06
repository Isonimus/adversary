---
id: '0215'
title: "LAN recon: silence benign ESP_ERR_WIFI_NOT_INIT teardown noise"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close the last two items on the v0.13.0 cleanup ledger: both are benign
`ESP_ERR_WIFI_NOT_INIT` (12289 = 0x3001) log lines emitted at teardown
when the WiFi driver has already been pulled down by an upstream owner.
Noise, not a defect, but a noisy teardown hides a real ordering bug if
one ever appears: today an operator watching serial cannot tell "WiFi
got deinit'd behind us" from "WiFi deinit actually failed".

From the ledger's `[cleanup-v0.13.0]` section:

- **h.** `LanSniffer::stop()` logs
  `LAN_SNIFF: stop: set_rx_cb(nullptr) failed: 12289` +
  `set_promiscuous(false) failed: 12289`
  on the second LAN recon run of a session, after an upstream teardown
  has already deinit'd the radio. The stop() fail-loud contract
  (slice-0186) is correct in principle but overfires on this specific
  sequence.

- **i.** Arduino-ESP32 core logs `[E] STA.cpp:530 disconnect():
  ESP_ERR_WIFI_NOT_INIT` at every scanner->LAN-recon transition. The
  noisy caller is our own `WiFiConnection::connect()`:
  `WiFi.disconnect(true)` fires unconditionally, which triggers the
  core's own error line when the stack was previously torn down via
  `WiFi.mode(WIFI_OFF)` (scanner stopScan does exactly that). Matching
  guard already exists in `WiFiConnection::disconnect()` at line 108 of
  the same file; `connect()` just lacks the same check.

## Definition of Done

- **Given** an operator cycles through two LAN recon sessions in one
  boot
- **When** the second session's sniffer is torn down after an upstream
  WiFi deinit
- **Then** `LanSniffer::stop()` treats `ESP_ERR_WIFI_NOT_INIT` as a
  success no-op (one `LOG_D` audit line, not `LOG_W`); any other error
  still logs at `LOG_W` so a real teardown bug stays visible

- **Given** the scanner has been running (WiFi mode flipped to
  `WIFI_OFF` on exit) and the operator navigates into LAN recon
- **When** `WiFiConnection::connect()` begins its clean-state sequence
- **Then** `WiFi.disconnect(true)` fires only when
  `WiFi.getMode() != WIFI_MODE_NULL`; no `STA.cpp:530 ESP_ERR_WIFI_NOT_INIT`
  error line appears in serial

## Design

Two small, independent edits:

1. **`LanSniffer::stop`: treat NOT_INIT as benign.** Change the two
   warning branches to distinguish `ESP_ERR_WIFI_NOT_INIT` from any
   other failure. The driver-already-gone case is a legitimate teardown
   ordering (an upstream WiFi deinit tore the radio down before our
   screen's hide() ran), not a bug: dropping the rx cb pointer on a
   deinit'd stack is a no-op anyway. Log at `LOG_D` with "driver
   already deinit'd" context; any other error (unlikely but plausible
   if a future IDF introduces a new code) still logs `LOG_W` so a real
   bug stays visible. The `dropped_` ring-overflow log stays
   unconditional at `LOG_W`.

2. **`WiFiConnection::connect`: guard the disconnect call.** Mirror the
   existing `WiFiConnection::disconnect()` pattern (line 108): wrap the
   `WiFi.disconnect(true)` + `delay(100)` pair in
   `if (WiFi.getMode() != WIFI_MODE_NULL) { ... }`. When the stack is
   uninit'd (which is exactly the scanner->LAN-recon case), there is no
   association to disconnect from and the subsequent `WiFi.mode(WIFI_STA)`
   + `WiFi.begin` do the right thing on their own. The clean-state
   purpose of the early disconnect (reset the internal state machine)
   only applies when the stack is up.

Native build is a no-op for both: the entire block is already inside
`#ifdef ESP32`.

Reuse considered:
- `WiFiConnection::disconnect()` already has the right guard shape;
  copy its idiom rather than invent a new one.
- Promoting the LAN_SNIFF warning to a tri-state result enum was
  considered and rejected: there is exactly one call site
  (`~LanSniffer` and the screen's cleanup), nothing programmatically
  consumes the outcome, and the log line is the only signal. YAGNI.

## Verification

- `pio test -e native` green at 1455/1455 (both edits are ESP32-only).
- Both device builds link clean.
- Smoke (deferred to hardware): enter scanner, exit to menu, enter LAN
  recon, exit, enter LAN recon again. No `STA.cpp:530` error line on
  the first transition; no `LAN_SNIFF: stop:` warning on the second
  session's teardown.

## As built

Shipped as one commit alongside the slice doc. Both items closed:

- **h.** `LanSniffer::stop` now branches `ESP_ERR_WIFI_NOT_INIT` from
  any other error on both `esp_wifi_set_promiscuous_rx_cb(nullptr)` and
  `esp_wifi_set_promiscuous(false)` calls: NOT_INIT demotes to `LOG_D`
  with "on deinit'd driver (benign)" context; any other non-OK still
  `LOG_W`s with the raw code. The fail-loud invariant is preserved for
  real failures while the known-benign case stops shouting.

- **i.** `WiFiConnection::connect` now wraps its early
  `WiFi.disconnect(true) + delay(100)` reset in
  `if (WiFi.getMode() != WIFI_MODE_NULL)`, mirroring the existing guard
  in `WiFiConnection::disconnect` (same file). The scanner->LAN-recon
  path (and scanner->Evil-Twin, scanner->Karma AP) no longer triggers
  Arduino-ESP32's `STA.cpp:530 ESP_ERR_WIFI_NOT_INIT` error line.

Verification: native suite unchanged (1455/1455); both device builds
link clean. On-device smoke is the "no error line on scanner->LAN-recon
transition, no LAN_SNIFF warning on second session's teardown" check
listed in Definition of Done; deferred to the next hardware session.

The v0.13.0 cleanup ledger `[cleanup-v0.13.0]` bundle is now empty.
