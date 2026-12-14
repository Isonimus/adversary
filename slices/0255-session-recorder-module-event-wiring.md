---
id: '0255'
title: "SessionRecorder EventBus subscriptions for module events"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Slice-0254 wired lifecycle (`session.start` / `session.resumed` / `session.end`).
Module-level events the firmware already publishes stay unlogged: scan completions,
handshake captures, credential captures, attack state transitions. This slice
subscribes `SessionRecorder` to the four `EventType`s listed in CLAUDE.md's
"Currently Emitting Events" block and maps each to a `log.*` NDJSON line:

| EventType                | NDJSON type                 | Source module          |
|--------------------------|-----------------------------|------------------------|
| `WIFI_SCAN_COMPLETED`    | `log.scan.completed`        | `wifi_scanner.cpp`     |
| `HANDSHAKE_CAPTURED`     | `log.handshake.captured`    | `handshake_capture.cpp`|
| `CREDENTIAL_CAPTURED`    | `log.credential.captured`   | `evil_twin.cpp`, `karma_ap.cpp` |
| `ATTACK_STATE_CHANGED`   | `log.attack.state_changed`  | `deauth.cpp`           |

Credentials (SSID / username / password / client MAC) are written raw to the NDJSON
on SD per decision 10 (same model as SSIDs/BSSIDs): the operator export tool is the
pseudonymization gate, not the recorder. The engagement-session ndjson is as
sensitive as the capture directory already is; splitting the threat model between
the two would cost clarity for no real gain.

`SCOPE_REJECTED` / `SCOPE_OVERRIDE` events are a separate slice (ADR-0246 decision 4
autohunt gate), not covered here. Everything beyond these four is a follow-up.

## Definition of Done

- **Given** an active session attached to an `EventBus`
- **When** an event of type `WIFI_SCAN_COMPLETED` is published
- **Then** exactly one `log.scan.completed` NDJSON line is appended with payload
  fields `count` and `duration_ms`

- **Given** an active session
- **When** `HANDSHAKE_CAPTURED` is published
- **Then** exactly one `log.handshake.captured` line is appended with payload
  fields `ssid`, `bssid` (lowercase `aa:bb:cc:dd:ee:ff`), `channel`,
  `type` (`"4WAY"` / `"PMKID"` / `"EAPOL"`), `filename`

- **Given** an active session
- **When** `CREDENTIAL_CAPTURED` is published
- **Then** exactly one `log.credential.captured` line is appended with payload
  fields `ssid`, `username`, `password`, `client_mac` (lowercase hex)

- **Given** an active session
- **When** `ATTACK_STATE_CHANGED` is published
- **Then** exactly one `log.attack.state_changed` line is appended with payload
  fields `attack_type`, `old_state`, `new_state`, `packet_count`

- **Given** no active session (recorder has no writer)
- **When** any of the four events is published on the bus the recorder is attached to
- **Then** no NDJSON line is appended (handler gated by `writer_.has_value()`)

- **Given** an active session that just ended
- **When** one of the four events is subsequently published
- **Then** no NDJSON line is appended; the recorder has dropped its writer

## Design

Footprint (CLAUDE.md §3.5): four `std::function`-backed subscriptions added to the
recorder singleton. Each `Handler` in the EventBus is a `std::function<void(const
EventData&)>`, measured elsewhere in the codebase at ~32 B of inline small-buffer
storage per handler, so ~128 B total for the four subscriptions. One
`ArduinoJson::JsonDocument` is stack-allocated per event (~256 B peak during
serialization, released immediately). No contiguous ask; nothing grows with field
data.

**Approach.** Extend `SessionRecorder` with:

```cpp
void attachToBus(EventBus& bus);    // subscribes four handlers
void detachFromBus(EventBus& bus);  // unsubscribes (tests + optional teardown)
```

Device wiring: `SessionManager::SessionManager()` calls
`SessionRecorder::instance().attachToBus(EventBus::getInstance())` right after the
existing callback setup. The subscription is permanent for the device's uptime;
handlers short-circuit when `writer_` is empty (no active session). This is simpler
than subscribe-on-activate / unsubscribe-on-end: no risk of leaking handlers, no
resubscribe timing to get wrong, and the handler's `has_value()` check is cheaper
than a repeated subscribe/unsubscribe hop.

Each handler is a captureless lambda that calls a private member function; the
`EventBus` stores a `std::function`, so capturing `this` is fine (recorder outlives
the subscription). Private writers:

```cpp
void logScanCompleted_(const EventData& e);
void logHandshakeCaptured_(const EventData& e);
void logCredentialCaptured_(const EventData& e);
void logAttackStateChanged_(const EventData& e);
```

Each builds an `ArduinoJson::JsonDocument`, populates the payload fields, and
delegates to `writer_->appendEvent(type, doc.as<JsonVariantConst>())`. Append
failures are logged at WARN and swallowed (same posture as lifecycle events in
slice-0254: a bus-event SD failure must not leave the EventBus caller in a
corrupted state).

**Payload shapes.** Documented above in the DoD table; the payload keys match the
C++ field names (`ssid`, `bssid`, `channel`, `type`, `filename`, `username`,
`password`, `client_mac`, `count`, `duration_ms`, `attack_type`, `old_state`,
`new_state`, `packet_count`) so the export tool can autogenerate schemas off a one-
line mapping. MAC addresses are formatted via a stack `char[18]` with
`snprintf("%02x:%02x:%02x:%02x:%02x:%02x", ...)` inline; the handshake `type` byte
decodes via a tiny `switch` to `"4WAY"` / `"PMKID"` / `"EAPOL"` with a fallback
`"UNKNOWN"` for an out-of-range value. No new utility file is pulled in: the
mappings are five lines each and only used here (rule-of-three not yet reached).

`AttackStateEventData` carries `attack_type`, `oldState`, `newState`, `packetCount`;
the on-disk record keeps these as raw integers. Translating the module-specific
state enums to strings is a consumer's job (export tool, UI replay) and would
couple the recorder to every attack module's state vocabulary.

**Reuse considered.** The lifecycle plumbing from slice-0254 is extended, not
duplicated: `SessionRecorder::writer_`, `isActive()`, and the writer-is-gone
short-circuit already exist. `EventBus::subscribe` / `unsubscribe` are the same
calls `ScannerScreen`, `SnifferScreen`, and several other screens use. Rejected: a
dispatch table mapping `EventType` → `(type_string, payload_fn)`. With only four
events, the table costs more lines than it saves and adds a layer of indirection
for no present reuse (rule-of-three; a fifth event lands in a different slice and
will say whether the abstraction earns its keep).

**Test strategy.** EventBus compiles natively (reused by `test_event_bus`); the
recorder test subscribes against `EventBus::getInstance()`, publishes typed
`EventData`, and parses the resulting `FakeSessionEventIO.lines` as JSON.
`EventBus::getInstance().reset()` runs in `tearDown` to drop subscriptions between
tests (the pattern already in use in `test_event_bus`).

## Verification

Native unit tests in `test/test_session_recorder/test_session_recorder.cpp`
(extended with a second group of tests, same `FakeSessionEventIO`). Scenarios:

- `test_bus_scan_completed_appends_log_scan_completed`
- `test_bus_handshake_captured_appends_handshake_line_with_bssid_hex`
- `test_bus_handshake_type_decodes_4way_pmkid_eapol`
- `test_bus_credential_captured_appends_full_payload_raw`
- `test_bus_attack_state_changed_appends_integer_payload`
- `test_bus_event_when_inactive_writes_nothing`
- `test_bus_event_after_end_writes_nothing`
- `test_bus_detach_stops_handler_firing`

Device verify: `pio run -e cardputer -j 2` for RAM/Flash delta vs slice-0254.
On-device smoke is implicit: every existing WiFi scan / deauth / handshake test
path will now emit lines to the active session's NDJSON if one exists.

## As built

Shipped as designed.

- `SessionRecorder` gained `attachToBus(EventBus&)` / `detachFromBus(EventBus&)`
  and four private `log...` handlers for the four EventTypes. Four
  `EventBus::HandlerId` members track the subscriptions. All handlers
  short-circuit on `writer_.has_value()` so a bus event published between
  sessions writes nothing.
- `SessionManager::SessionManager()` calls
  `SessionRecorder::instance().attachToBus(EventBus::getInstance())` once at
  startup, right after the lifecycle-callback wiring. Attachment failure is
  logged at WARN; the recorder does not retry (fail-loud posture: a dropped
  subscription means a design mismatch, not a transient fault).
- Payload shapes match the DoD table. MAC formatting uses an inline
  `snprintf` to a stack `char[18]`. Handshake `type` byte decodes through a
  5-line `switch` to `"4WAY" / "PMKID" / "EAPOL" / "UNKNOWN"`. No new utility
  module was pulled in (rule-of-three not reached).

Verification: `pio test -e native -f test_session_recorder` → 15/15 PASS in
2.06 s (7 lifecycle + 8 bus). `pio run -e cardputer -j 2` → SUCCESS;
RAM 24.0% (78744 B, +8 B over slice-0254), Flash 80.8% (2702059 B, +2916 B
over slice-0254).

## Amendment — 2026-12-14

Backfill of the CLAUDE.md §3.5 footprint posture for the `EventData` union
(ledger audit item). Measured at commit time: the union payload is 168 B,
driven by `CredentialEventData` at 167 B. Slice-0255 consumes existing
union members only (no new payload struct); union size is unchanged. The
8 B RAM delta recorded above is the four `HandlerId` + `bool attached_`
subscription state on the recorder itself, not a union growth.
