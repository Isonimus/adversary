---
id: '0262'
title: "SessionRecorder RFID audit events"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Close the LEDGER deferral "SessionRecorder RFID audit-event sub-slice". Wire
`RFID_AUDIT_PROGRESS`, `RFID_KEY_FOUND`, and `RFID_AUDIT_COMPLETED` from
`RfidAudit::runDictionaryAttack` through the EventBus into `SessionRecorder`,
emitting three new `log.rfid.*` NDJSON lines.

## Definition of Done

- **Given** a session is active and the recorder is attached to the bus
- **When** `RfidAudit::runDictionaryAttack` cracks a sector's Key A or Key B
- **Then** exactly one `log.rfid.key_found` NDJSON line is appended per cracked
  key with payload `{sector, is_key_b, key: "aa:bb:cc:dd:ee:ff", key_index}`

- **Given** a session is active and the recorder is attached
- **When** `runDictionaryAttack` finishes a sector (regardless of whether any key
  was found)
- **Then** exactly one `log.rfid.audit_progress` line is appended with payload
  `{sector, keys_found, elapsed_ms}` — one per sector, not per key try

- **Given** a session is active and the recorder is attached
- **When** `runDictionaryAttack` returns
- **Then** exactly one `log.rfid.audit_completed` line is appended with payload
  `{total_keys_found, sectors_fully_cracked, sectors_partially_cracked,
  sectors_uncracked, duration_ms}`

- **Given** no session is active (`writer_` is empty)
- **When** any of the three RFID events fires on the bus
- **Then** nothing is appended, same gate the other `log.*` handlers use

## Design

**Footprint.** Zero heap. Three new payload POD structs in the `EventData` union
(the union sizes to the largest existing member, so new small structs are free).
Three new `EventBus::HandlerId` members on `SessionRecorder` (3 × `uint32_t`).
One extra `char keyHex[18]` on the stack per emit. Contiguous ask: none.

**Volume control.** `runDictionaryAttack` already fires a `std::function`
progress callback hundreds of times per audit (per key try); the ledger entry
explicitly described this as "mechanical lift from the callback payload to an
EventData emit". A naive one-to-one emission would eat the per-day NDJSON cap
from slice-0253 for a single MIFARE Classic 1K audit (16 sectors × ~64 keys × 2
= ~2048 try-granularity events). This slice emits at coarser boundaries:
- `RFID_KEY_FOUND` — one per cracked key (bounded: ≤ 32 per audit)
- `RFID_AUDIT_PROGRESS` — one per sector completion (16 per audit)
- `RFID_AUDIT_COMPLETED` — one per audit (always)

Rationale: the SessionRecorder is a bookkeeping log, not a metrics stream. The
screen callback stays wired for the live progress bar.

**Publisher site.** File-local `publishKeyFound` / `publishSectorProgress` /
`publishAuditCompleted` helpers in `rfid_audit.cpp` keep the payload shaping
next to the audit code and leave the recorder's subscriber-side logic
unchanged. No cross-module coupling: `rfid_audit.cpp` already touches
`core/event_bus.h` (via `utils/log.h` indirectly? no — this slice adds the
direct include).

**Reuse.** Payload-shaping follows the existing `logScopeDecision_` /
`logHandshakeCaptured_` pattern byte-for-byte: `char buf[18]` on the stack,
`std::snprintf` MAC-colon format, `ArduinoJson::JsonDocument` payload, one
`appendEvent` call with the `log.rfid.*` event name constant, fail-loud via
`logAppendFailure`. Key bytes use the same colon format as MACs for operator
grep-parity; the key is 6 bytes so the format literally matches.

**Did not reuse.** Did not reuse the existing `onProgress` callback as the
emit site (would need the screen callback registry to decide what to publish,
and both the live progress bar and the NDJSON log are rate-limited against
different signals — bar wants smooth, log wants sparse). Separate emits at
semantic boundaries keeps both clean.

## Verification

Native unit tests in `test/test_session_recorder/test_session_recorder.cpp`
(+4 tests):
- `test_bus_rfid_key_found_appends_log_rfid_key_found` — payload shape
  including colon-hex key encoding.
- `test_bus_rfid_audit_progress_appends_log_rfid_audit_progress` — payload
  shape.
- `test_bus_rfid_audit_completed_appends_log_rfid_audit_completed` — payload
  shape with all five summary fields.
- `test_bus_rfid_event_inactive_session_writes_nothing` — the usual
  no-writer, no-append gate.

Device-side verification (on-card audit with a session active, confirming
NDJSON counts match the actual crack results) remains on the ADR-0246
verification queue: no card-reading host fixture exists.

## As built

Shipped as designed. `event_data.h` gained three new payload POD structs and
their union slots. `rfid_audit.cpp` gained three file-local publish helpers and
emits at the three semantic boundaries (per cracked key, per sector completion,
per audit end). `SessionRecorder` grew three handlers, three log methods, and
one `formatKey6` helper. Four new native tests (22/22 total in
`test_session_recorder`). Cardputer build: RAM 24.0% (78776 B, +8 B vs
slice-0261); Flash 81.1% (2709919 B, +1992 B).

## Amendment — 2026-12-14

Backfill of the CLAUDE.md §3.5 footprint posture for the `EventData` union
(ledger audit item). The three new payload structs measure 8 B
(`RFIDAuditProgressEventData`), 9 B (`RFIDKeyFoundEventData`), and 8 B
(`RFIDAuditCompletedEventData`), each well under the pre-slice union max
of 167 B held by `CredentialEventData`. `sizeof(union payload)` is
unchanged at 168 B after the slice. The 8 B RAM delta recorded above is
the three new `HandlerId` members on `SessionRecorder`, not a union
growth.
