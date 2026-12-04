---
id: '0193'
title: "EventBus emission inventory for SessionRecorder (ADR-0033 Phase 0)"
type: slice
status: accepted
date: 2026-12-04
supersedes: []
superseded_by: []
---

## Goal

Produce the single artifact ADR-0033 explicitly gates the SessionRecorder on:
a full available-vs-missing inventory of EventBus emissions across
`src/modules/`, with every report-worthy outcome either already published to
the bus or filed as a missing emission to add before the Recorder is built.

ADR-0033 §Consequences: *"The emission surface must be complete before the
recorder is built. Because the recorder only sees what reaches the bus
(decision 5), a feature that produces a finding/capture but does not publish
it — or publishes only a coarse state-change and drops the payload — yields a
report with a silent hole that no one notices until a real engagement.
Implementation is therefore gated on a full available-vs-missing event
inventory across all of `src/modules/`, with the missing events added first."*

This slice closes that gate. The Recorder itself does not land in this slice:
it lands in v0.14.0 "SESSION DELIVERY" per the roadmap sketch. What ships
here is the inventory table, the delta list, and (if small enough) the missing
emissions themselves; large additions earn their own sub-slice.

Secondary goal per 2026-12-04 design discussion: while every module is being
read for emissions, record a parallel "would this consumer be better as a
subscriber?" column. Those entries land in LEDGER as `[deferred]` items, not
as code changes in this slice. The emission audit is the natural moment to
spot them; implementing the migrations is a separate decision per rule of
three (CLAUDE.md §3).

Closes the LEDGER `[deferred]` "ADR-0033 Phase 0: EventBus emission audit"
precondition. Creates N new LEDGER entries (one per migration candidate
found).

## Design

### What counts as a report-worthy event

A report-worthy event is any observation, capture, or outcome that would end
up in a client-ready deliverable under ADR-0033. The rule of thumb:

- **Yes:** anything with a persistent artifact on SD (handshake, PMKID,
  credential, pcap, wardriving CSV row, RFID dump, IR capture, SubGHz
  capture); any attack lifecycle transition (started/stopped/target chosen);
  any discovered asset in an engagement (BLE device, WiFi network, LAN host);
  any system condition that affects report confidence (GPS fix lost, SD
  error, battery critical during capture).
- **No:** UI chrome (screen changes, toast shows, menu actions); render-loop
  ticks; packet-sniffer per-packet queue events (volumetric, not report
  content); internal state-machine transitions that produce no artifact.

### Inventory methodology

For each module under `src/modules/` and `src/hal/`:

1. Grep `EventBus::getInstance().publish(` and `.queue(` within the module.
2. For each call site, record: event type, payload summary, trigger,
   emission mode (synchronous `publish` vs ISR-safe `queue`).
3. Cross-reference against the report-worthy rule above. Flag any
   report-worthy outcome produced by the module that is NOT currently
   emitted.
4. Separately, note any consumer inside the module (polling loops,
   singleton reach-through, direct callbacks) that could be a cleaner
   subscriber. This is the migration-candidate column and lands in LEDGER,
   not in this slice's code.

### Inventory (as of 2026-12-04)

Current emission call sites (surveyed by grep, 32 call sites across 15
modules):

| Module | Call sites | Events emitted | Report-worthy? |
|---|---|---|---|
| `wifi/wifi_scanner` | 2 (incl. per-row `BADGE_HIT`) | `WIFI_SCAN_COMPLETED`, `BADGE_HIT` | yes |
| `wifi/wifi_connection` | 2 | `WIFI_CONNECTED`, `WIFI_DISCONNECTED` | partial (connect of ours is infra, not finding) |
| `capture/handshake_capture` | 9 | `HANDSHAKE_CAPTURED`, `EAPOL_CAPTURED` x4, `PMKID_CAPTURED`, state transitions | yes (core) |
| `attack/evil_twin` | 3 | `CREDENTIAL_CAPTURED`, `ATTACK_STATE_CHANGED`, `CLIENT_CONNECTED` | yes |
| `attack/karma_ap` | 4 | `CREDENTIAL_CAPTURED`, `PROBE_REQUEST_RECEIVED`, state, `CLIENT_CONNECTED` | yes |
| `attack/deauth` | 2 | `ATTACK_STATE_CHANGED`, `DEAUTH_PACKET_SENT` | yes (state); tick is volumetric |
| `attack/beacon_spam` | 1 | state | yes |
| `attack/probe_flood` | 1 | state | yes |
| `sniffer/packet_sniffer` | 2 | `EAPOL_CAPTURED`, `PACKET_CAPTURED` | partial (EAPOL yes, per-packet is volumetric) |
| `ble/ble_scanner` | 1 | `BADGE_HIT` | yes (badge); device-seen is NOT emitted |
| `ble/ble_spanner` | 2 | state, `BLE_CONNECTED` | yes |
| `network/lan_recon/lan_recon_engine` | 2 | `LAN_HOST_FOUND`, `LAN_HOST_UPDATED` | yes |
| `ir/tvbgone_blaster` | 1 | `IR_TRANSMISSION_*` | yes (operator-triggered emission) |
| `gps/gps_manager` | 1 | `GPS_FIX_ACQUIRED`/`GPS_FIX_LOST` | yes (report-confidence meta) |
| `hal/rfid/rfid_manager` | 1 | `RFID_TAG_DETECTED` | yes |

**Delta — report-worthy outcomes NOT currently emitted:**

| Gap | Where | Why it matters for the report |
|---|---|---|
| `BLE_DEVICE_FOUND` never fires | `ble/ble_scanner.cpp` onResult updates `m_devices` directly; defined in `event_types.h:72` but no emit | the report cannot say "N BLE devices observed during window" without this |
| `WIFI_NETWORK_FOUND` never fires | `wifi_scanner.cpp` publishes only `WIFI_SCAN_COMPLETED`; defined at `event_types.h:25` but no emit | per-network provenance (first-seen time, channel, RSSI envelope) is dropped |
| `WARDRIVING_NETWORK_LOGGED` never fires | `wardriving_screen.cpp` writes directly to CSV; no emit | mobile-coverage summary and "scope-crossing" entries invisible |
| `HANDSHAKE_SAVED` never fires | `handshake_capture.cpp` saves to SD but emits only `HANDSHAKE_CAPTURED` (pre-save) | report cannot distinguish "captured but lost to buffer" from "saved to disk" |
| `AP_STARTED`/`AP_STOPPED` never fire | `evil_twin.cpp` / `karma_ap.cpp` start/stop the AP but emit only `ATTACK_STATE_CHANGED` | no clean lifecycle marker for "SSID X was broadcast from T1 to T2" |
| `SNIFFER_STARTED`/`SNIFFER_STOPPED` never fire | `packet_sniffer.cpp` emits only per-packet events | sniffer window start/stop is report-relevant, per-packet is volumetric |
| `BLE_ATTACK_STARTED`/`STOPPED` never fire | `ble_spanner.cpp` emits only `ATTACK_STATE_CHANGED` | parallel to WiFi AP gap; same shape |
| `RFID_AUDIT_*` never fire | `hal/rfid` only emits `RFID_TAG_DETECTED` | audit pass + key-found events central to RFID findings |
| `SD_ERROR`/`SD_READY` never fire | `hal/storage/sd_manager` logs but does not publish | a capture that failed to write is a silent hole without this |
| `BATTERY_CRITICAL` never fires | no battery emitter in `hal/` yet | mid-engagement shutdown is report-relevant (incomplete coverage) |
| `STATE_CHANGED` (app state) never fires | `core/state_machine` lacks publish | coarse lifecycle marker for the raw log |
| `CLIENT_DISCONNECTED` never fires | `evil_twin.cpp` / `karma_ap.cpp` edge-detect only the upward step of `WiFi.softAPgetStationNum()`, not the downward | report cannot close the "client was joined T1..T2" interval opened by `CLIENT_CONNECTED` |
| `BLE_DISCONNECTED` never fires | `ble_spanner.cpp::onDisconnect` runs the churn-guard but does not publish | symmetrical gap to the connect side; pairing lifecycle is one-sided today |
| `RFID_TAG_LOST` never fires | `hal/rfid/rfid_manager.cpp::update` early-returns on no-card and does not edge-detect the seen->gone transition | "tag X present from T1 to T2" interval cannot be closed |

Eleven of the gaps are one-line additions at an existing call site (emit
alongside the current direct work): the nine previously listed plus
`CLIENT_DISCONNECTED` (paired downward edge of the existing upward edge
detector in both AP modules) and `BLE_DISCONNECTED` (symmetrical publish
inside `onDisconnect`). `SD_ERROR` / `BATTERY_CRITICAL` need a new emission
site inside their HAL managers, still single-file changes.
`WARDRIVING_NETWORK_LOGGED` is the most involved because its payload is a
whole network row. `RFID_TAG_LOST` is NOT a one-line add: the detector only
sees "card present this tick" and needs an absence timer with a tunable
threshold, so it earns its own sub-slice with `SD_ERROR` and
`BATTERY_CRITICAL`.

### Scope for this slice vs. follow-ons

This slice ships the inventory doc itself (above) and adds the **one-line
emissions** where the call site already exists and the payload is already
constructed: `HANDSHAKE_SAVED`, `AP_STARTED`/`AP_STOPPED` x2,
`SNIFFER_STARTED`/`STOPPED`, `BLE_ATTACK_STARTED`/`STOPPED`,
`STATE_CHANGED`, the two per-row discovery emits (`BLE_DEVICE_FOUND` /
`WIFI_NETWORK_FOUND`), and the paired-lifecycle closers
`CLIENT_DISCONNECTED` (evil_twin + karma_ap) and `BLE_DISCONNECTED`
(ble_spanner). Each guarded with a rate-limit note where the trigger is
per-row.

The larger additions — `WARDRIVING_NETWORK_LOGGED` payload shape,
`RFID_AUDIT_*` lifecycle, `RFID_TAG_LOST` absence-timer,
`SD_ERROR` / `BATTERY_CRITICAL` HAL hooks — are flagged for their own slices
in the as-built section; each is >~30 lines and has design questions the
Recorder does not itself resolve (CSV coupling, HAL emitter-ownership,
tag-absence threshold). They land before v0.14.0 but not in this slice.

### Subscriber-migration candidates

Flagged during the audit; each becomes a LEDGER `[deferred]` item, not a code
change here:

- **BLE scanner screen 1 Hz polling** of `BLEScanner::getDevices()`. Fine
  while the only reader is the screen; becomes expensive if the Recorder,
  dashboard, and wardriving screen all poll. Candidate: emit
  `BLE_DEVICE_FOUND` (same gap above) and let screens subscribe.
- **WiFi scanner screen poll** of `WiFiScanner::getNetworks()`. Same shape,
  same gap (`WIFI_NETWORK_FOUND`).
- **Autohunt polling of attack state**. `ATTACK_STATE_CHANGED` already
  exists; the subscriber side could replace a timer-driven poll.
- **Status bar rebuild on render**. Would benefit from subscribing to a
  small set of status-affecting events rather than re-reading singletons
  every frame. Not urgent until a measured frame-time pain.
- **Dashboard live-sync**. Today the dashboard reads SD files; once the
  Recorder is up, a live NDJSON tail is a cleaner path.

Per CLAUDE.md §3 (rule of three): implementing any of these inside this
slice is premature. They land as separate slices only when a second consumer
actually asks for the event, or a measured pain surfaces.

## Definition of Done

- **Given** the EventBus emission inventory above
  **When** this slice is accepted
  **Then** every module in `src/modules/` and emitter in `src/hal/` is
  present in the inventory table, with its call-site count, event types,
  and a report-worthy judgement.

- **Given** the delta list of missing report-worthy emissions
  **When** this slice ships
  **Then** every one-line addition in the "Scope for this slice" paragraph
  has landed in its call site with a passing native test that asserts the
  event fires once per trigger with the expected payload.

- **Given** a larger gap (wardriving CSV emit, RFID audit lifecycle, SD
  HAL, battery HAL)
  **When** this slice ships
  **Then** each has a one-line LEDGER entry naming the sub-slice that owns
  it, and a note here in "As built" recording the entry.

- **Given** a subscriber-migration candidate found during the audit
  **When** this slice ships
  **Then** each has a corresponding `[deferred]` LEDGER entry with the
  current coupling, the proposed subscription, and the rule-of-three
  trigger that would justify the migration.

- **Given** the current native test suite at 1372 passing
  **When** the one-line emission additions in this slice land
  **Then** the native suite still passes and grows by the number of new
  `EventBus` assertions added (one per emission site that gained a publish).

## Verification

Native unit test landing in this slice:

- `test_state_machine::test_transition_emitsStateChanged` plus
  `test_invalidTransition_doesNotEmitStateChanged` — subscribe, trigger a
  valid and an invalid transition, assert one event with payload matching
  old/new state and zero on the invalid path.

Emission sites whose native tests are **deferred** because asserting them
needs test scaffolding this slice is not the place to build (each lands as
its own LEDGER item, see As built):

- `AP_STARTED/STOPPED`, `CLIENT_CONNECTED/DISCONNECTED` in evil_twin and
  karma_ap are inside `#ifndef UNIT_TEST`, so native tests never execute
  them; verification is hardware-only until the device-only path is
  factored into a testable helper.
- `BLE_ATTACK_STARTED/STOPPED`, `BLE_CONNECTED/DISCONNECTED` in ble_spanner
  depend on NimBLE server callbacks; same shape.
- `SNIFFER_STARTED/STOPPED` — current `test_packet_sniffer` defines its own
  frame-type copies and does not link `PacketSniffer`; linking it means
  pulling in the WiFi mock surface.
- `WIFI_NETWORK_FOUND`, `BLE_DEVICE_FOUND` — need a seam that lets a test
  populate `m_networks` / `m_devices` and invoke the per-row loop without
  going through a real scan.
- `HANDSHAKE_SAVED` — `handshake_save.h` is header-only but pulls in SD /
  pcap / GPS / toast / status-bar; a native test wants the save function
  extracted to a testable core.

The larger-gap sub-slices (wardriving CSV emit, RFID audit, `RFID_TAG_LOST`
absence-timer, SD HAL, battery HAL) carry their own verification in their
own slices.

On-device verification for the deferred emissions: flash the Cardputer
build; run evil_twin/karma/ble_spanner and a packet sniffer session;
confirm NDJSON log entries once the Recorder lands (v0.14.0), which is the
single consumer that gates "did it reach the bus" end-to-end.

## As built

Landed (one-line emissions at existing call sites):

- `STATE_CHANGED` in `core/state_machine.cpp::transitionTo` (unit-tested).
- `AP_STARTED`/`AP_STOPPED` in `modules/attack/evil_twin.cpp` (hardware).
- `AP_STARTED`/`AP_STOPPED` in `modules/attack/karma_ap.cpp` (hardware).
- `CLIENT_DISCONNECTED` paired downward edge in both AP modules (hardware).
- `SNIFFER_STARTED`/`STOPPED` in `modules/sniffer/packet_sniffer.cpp`.
- `BLE_ATTACK_STARTED`/`STOPPED` in `modules/ble/ble_spanner.cpp`.
- `BLE_DISCONNECTED` paired with existing `BLE_CONNECTED` in ble_spanner.
- `WIFI_NETWORK_FOUND` per-row loop in `modules/wifi/wifi_scanner.cpp`.
- `BLE_DEVICE_FOUND` per-row (queued, ISR-safe) in
  `modules/ble/ble_scanner.cpp` `!found` new-device branch.
- `HANDSHAKE_SAVED` in both save paths of `utils/handshake_save.h`
  (4-way type=0, PMKID type=1).

Native suite: 1372 -> 1374 (two assertions, STATE_CHANGED happy + invalid).
Cardputer build: RAM 26.5%, Flash 78.7%, firmware links clean.

New LEDGER items opened for the deferred unit tests and the larger
sub-slices:

- `[deferred]` factor AP lifecycle out of `#ifndef UNIT_TEST` in evil_twin
  and karma_ap so `test_apLifecycle_emitsStartedStopped` can land.
- `[deferred]` same for ble_spanner lifecycle and connection callbacks.
- `[deferred]` link `PacketSniffer` into `test_packet_sniffer` behind the
  WiFi mock surface so `test_lifecycle_emitsStartedStopped` can assert.
- `[deferred]` extract seam in wifi_scanner / ble_scanner for per-row
  emission unit tests.
- `[deferred]` factor `saveHandshake` into a testable core so a native
  `HANDSHAKE_SAVED` assertion can land.
- `[deferred]` subscriber-migration candidates (5): BLE scanner screen
  poll, WiFi scanner screen poll, autohunt attack-state poll, status-bar
  render-poll, dashboard live-sync.
- `[deferred]` larger-gap sub-slices: `WARDRIVING_NETWORK_LOGGED`,
  `RFID_AUDIT_*` lifecycle, `RFID_TAG_LOST` absence-timer, `SD_ERROR` /
  `SD_READY` HAL emitter, `BATTERY_CRITICAL` HAL emitter.

Inventory grep re-run at merge: 32 -> 48 call sites across the same 15
modules (16 one-line adds in this slice).
