---
id: '0266'
title: "SessionRecorder event coverage: operator-visible lifecycle events"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Close the Tier-3 gap from the 2026-12-13 adversarial review: the SessionRecorder's NDJSON
journal currently records handshakes, credentials, attack-state flips, scope decisions, and
RFID key-crack results, but misses a dozen operator-visible lifecycle events that already
flow on the bus: SD-card faults, AP lifecycle on karma/evil-twin, client-join on the fake
AP, passive-classifier badge hits, PMKID captures, attack-target selection, sniffer
lifecycle, BLE attack lifecycle, and IR blaster completion. A post-engagement reviewer
reading the journal today cannot reconstruct "the AP went up at 14:02, a client joined at
14:04, a PMKID dropped at 14:06" because only the last of those three leaves a trace.

This slice adds the subscriptions and `log.*` lines. Each handler is the same shape as
slice-0262's RFID handlers: take the already-typed payload, format the MAC fields, write
one NDJSON line via the pooled `payload_doc_`.

EAPOL_CAPTURED is deliberately not subscribed: `handshake_capture.cpp` fires it per-frame
on M1 receive, and `HANDSHAKE_CAPTURED` already fires once per terminal handshake. A
second subscription would add 4-8 frame-chatter lines per handshake with no new identity
information.

Closes these ledger items from the 2026-12-13 adversarial review (Tier 3):
- SD_ERROR subscription missing
- AP_STARTED / AP_STOPPED subscriptions missing
- CLIENT_CONNECTED subscription missing
- BADGE_HIT subscription missing
- PMKID_CAPTURED subscription missing
- ATTACK_TARGET_SELECTED subscription missing
- SNIFFER_STARTED / SNIFFER_STOPPED subscriptions missing
- BLE_ATTACK_STARTED / BLE_ATTACK_STOPPED subscriptions missing
- IR_TRANSMISSION_COMPLETED subscription missing

## Definition of Done

- **Given** an active session
- **When** `SDManager::init` fails and the bus fires `SD_ERROR`
- **Then** one `log.sd.error` line lands in the day's NDJSON with the `status` byte and
  `free_bytes = 0`

- **Given** an active session and the karma AP starts
- **When** `karma_ap.cpp` fires `AP_STARTED` with `payload.network.ssid = "coffee"`
- **Then** a `log.ap.started` line records `ssid: "coffee"`; the paired `AP_STOPPED`
  writes `log.ap.stopped` with the same identity

- **Given** an active session and the evil-twin portal is up
- **When** a victim joins and `CLIENT_CONNECTED` fires
- **Then** a `log.client.connected` line records the SSID the client joined

- **Given** an active session and a passive classifier verdict fires `BADGE_HIT`
- **When** the handler runs
- **Then** a `log.badge.hit` line records `kind`, `tier`, `target_kind`, `target_mac`,
  `label`, `reason`

- **Given** an active session and `handshake_capture` emits `PMKID_CAPTURED`
- **When** the handler runs
- **Then** a `log.pmkid.captured` line records ssid / bssid / channel

- **Given** an active session and the scanner fires `ATTACK_TARGET_SELECTED`
- **When** the handler runs
- **Then** a `log.attack.target_selected` line records `target_screen`, ssid, bssid,
  channel

- **Given** an active session and `packet_sniffer` fires `SNIFFER_STARTED` /
  `SNIFFER_STOPPED`
- **When** the handlers run
- **Then** a `log.sniffer.started` records the channel; `log.sniffer.stopped` records the
  total packet count

- **Given** an active session and `ble_spanner` fires `BLE_ATTACK_STARTED` /
  `BLE_ATTACK_STOPPED`
- **When** the handlers run
- **Then** a `log.ble_attack.started` records the provider id; `log.ble_attack.stopped`
  records provider and packet count

- **Given** an active session and `tvbgone_blaster` fires `IR_TRANSMISSION_COMPLETED`
- **When** the handler runs
- **Then** a `log.ir.transmission_completed` line lands with an empty payload

- **Given** no active session
- **When** any of the above events fires
- **Then** no NDJSON line is written (same short-circuit as the existing handlers)

## Design

**Reused.** The existing `logHandshakeCaptured_` already handles the `payload.handshake`
shape, and the PMKID handler could share it; a new `logPmkidCaptured_` is kept as a
distinct function only so the emitted event name differs (`log.pmkid.captured` vs
`log.handshake.captured`). All new handlers follow the slice-0262 pattern:
`writer_.has_value()` guard, format the MAC, clear `payload_doc_`, fill fields, emit.

**Deliberately not reused.** The pooled `payload_doc_` is shared across every handler;
no per-handler sub-doc. AJ7's variant pool stays sized to the largest payload shape
(badge-hit, ~200 B) and reclaims capacity for the smaller shapes via `clear()`, so the
contiguous-ask ceiling is unchanged from slice-0264.

**Deliberately omitted.** `EAPOL_CAPTURED` is per-frame chatter (M1 arrival triggers one;
four frames per handshake), and `HANDSHAKE_CAPTURED` already fires terminal. Adding
EAPOL would quadruple the journal's handshake chatter with no new identity.
`CLIENT_DISCONNECTED` is emitted by karma but omitted here on the same principle as the
adversarial review's shortlist: a reviewer learns the client joined the fake AP; the
disconnect is implied by `session.end` / `AP_STOPPED`.

**Event-name scheme.** All new lines use the `log.<domain>.<event>` form already
established in slice-0255 / slice-0262. `log.sniffer.started`, `log.ble_attack.started`,
etc.

**Heap footprint (CLAUDE.md §3.5).** Ten new `EventBus::HandlerId` members
(`uint32_t` each, ~40 B total) plus ten new lambda subscriptions on the bus side (bus
holds the lambda; subscription overhead is bus-internal and already measured). No new
heap allocations in the hot path: every handler reuses `payload_doc_`, the single pooled
`JsonDocument` added in slice-0264. Steady-state resident: unchanged from slice-0265.
Peak: unchanged (badge-hit payload is already the largest at ~168 B which is under the
credential's ~200 B variant-pool watermark). No contiguous ask.

**Attach / detach symmetry.** `attachToBus` adds the ten new subscriptions and folds them
into the terminal `ok` check so a half-attached recorder still fails loud. `detachFromBus`
unsubscribes each.

**AJ7 string lifetimes.** All new handlers use `strncpy`-safe payload fields (ssid /
label / reason are fixed-size `char[]` inside `EventData`'s union, zero-terminated at
publish); passing them to `payload_doc_[key] = ...` stores a pointer that stays valid for
the `appendEvent` call because the union lives on the stack frame of the bus dispatch.
This is the same contract every existing handler relies on.

## Verification

Unit tests in `test/test_session_recorder/test_session_recorder.cpp`:

- `test_bus_sd_error_appends_log_sd_error`
- `test_bus_ap_started_appends_log_ap_started`
- `test_bus_ap_stopped_appends_log_ap_stopped`
- `test_bus_client_connected_appends_log_client_connected`
- `test_bus_badge_hit_appends_log_badge_hit`
- `test_bus_pmkid_captured_appends_log_pmkid_captured`
- `test_bus_attack_target_selected_appends_log_attack_target_selected`
- `test_bus_sniffer_started_appends_log_sniffer_started`
- `test_bus_sniffer_stopped_appends_log_sniffer_stopped`
- `test_bus_ble_attack_started_appends_log_ble_attack_started`
- `test_bus_ble_attack_stopped_appends_log_ble_attack_stopped`
- `test_bus_ir_transmission_completed_appends_log_ir_transmission_completed`
- `test_bus_eapol_captured_is_not_subscribed` (negative: EAPOL stays off by design)

Device verification: cardputer build green serial; compare RAM/Flash deltas against
slice-0265 baseline (RAM 78,896 B, Flash 2,708,679 B); the ten new handler ids are
`sizeof(uint32_t)` each (40 B of static, instance-member). Lambda subscriptions on the
bus side push flash up by the usual ~1-2 KB for ten function objects.

## As built

Twelve new `EventBus` subscriptions landed in `SessionRecorder::attachToBus`, each
mapped to a `log.*` line via the pooled `payload_doc_`:

- `SD_ERROR` -> `log.sd.error` (status byte + free_bytes)
- `AP_STARTED` / `AP_STOPPED` -> `log.ap.started` / `log.ap.stopped` (ssid)
- `CLIENT_CONNECTED` -> `log.client.connected` (ssid)
- `BADGE_HIT` -> `log.badge.hit` (kind, tier, target_kind, target_mac, label, reason)
- `PMKID_CAPTURED` -> `log.pmkid.captured` (ssid, bssid hex, channel)
- `ATTACK_TARGET_SELECTED` -> `log.attack.target_selected` (target_screen, ssid, bssid, channel)
- `SNIFFER_STARTED` / `SNIFFER_STOPPED` -> `log.sniffer.started` (channel) / `log.sniffer.stopped` (packet_count)
- `BLE_ATTACK_STARTED` / `BLE_ATTACK_STOPPED` -> `log.ble_attack.started` / `log.ble_attack.stopped` (provider, packet_count)
- `IR_TRANSMISSION_COMPLETED` -> `log.ir.transmission_completed` (empty payload)

`EAPOL_CAPTURED` was left unsubscribed as planned, with a regression test
(`test_bus_eapol_captured_is_not_subscribed`) pinning the decision.

Thirteen new native tests in `test/test_session_recorder/test_session_recorder.cpp`,
all PASS alongside the existing 22. Cardputer build green: RAM 24.1% (78,920 B, +24 B
vs slice-0265), Flash 81.2% (2,712,675 B, +3,996 B for the twelve new handler lambdas
and their format calls). No new contiguous ask; `payload_doc_` variant pool unchanged.
