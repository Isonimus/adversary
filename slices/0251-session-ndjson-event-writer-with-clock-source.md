---
id: '0251'
title: "Session NDJSON event writer with per-event clock_source"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Introduce `SessionEventWriter`: the append-only NDJSON event log that ADR-0033 and
ADR-0246 decision 3 call for, with `clock_source` stamped on every line (not only on
the session's `meta.json.clock_source_at_start`). One JSONL file per active session
(`/adversary/sessions/<id>/events.ndjson`), opened and closed per append for atomic
persist; no per-day rotation yet (that is ADR-0246 decision 8, a later slice), and no
event-bus wiring (consumers land in follow-on slices). The sole deliverable here is the
writer primitive and its per-event `clock_source` field, so the rotation and consumer
slices build on a stable shape.

## Definition of Done

- **Given** an active session
- **When** `SessionEventWriter::appendEvent(type, payload)` is called
- **Then** one line is appended to `/adversary/sessions/<id>/events.ndjson` containing
  `ts` (epoch seconds), `type` (the caller's string), `clock_source` (`gps`,
  `ntp_prior`, or `rtc_only`, resolved for this call via `clock::sourceThisBoot()`),
  and `payload` (the caller's JSON object, possibly empty).

- **Given** two consecutive `appendEvent` calls with a different `clock::sourceThisBoot()`
  between them (probe swapped mid-stream)
- **When** the file is read back
- **Then** the two lines carry the two different `clock_source` values respectively,
  confirming the field is resolved per event and not frozen at writer construction.

- **Given** no active session (writer handed a session id whose dir does not exist)
- **When** `appendEvent` is called
- **Then** the call returns `false`, writes nothing, and does not create the dir;
  the operator's log is not silently redirected.

- **Given** a malformed payload (serialization fails)
- **When** `appendEvent` is called
- **Then** the call returns `false` and writes nothing: fail loud rather than appending
  a half-serialized line that later readers would silently drop.

## Design

Approach: one small class `adversary::session::SessionEventWriter`. Constructor takes
a backend (`SessionEventIO`) and a session id. `appendEvent(type, payload)` composes
the line via an `ArduinoJson::JsonDocument` envelope (AJ7 house pattern, matching
`SessionStore::serializeMeta`) which embeds the caller's `JsonVariantConst` payload by
reference, serializes into `char line[768]`, appends a `\n`, and hands the bytes to the
backend's single `append(sessionId, bytes, len)` operation. The backend interface keeps
native tests off the SD tree, matching the pattern already in use for `SessionIO` and
`ScopeIO`.

Per-event `clock_source` is resolved inside `appendEvent` by a direct call to
`clock::sourceThisBoot()`; no local caching. This is the whole point of the slice:
if a GPS fix lands mid-session, the next line carries `gps` even though the session
was created with `rtc_only`. Tests swap the probe between calls to prove it.

Considered reuse: `ArduinoJson` for the envelope (already a repo dependency; the
`meta.json` writer uses it the same way). Considered and rejected: a per-session held
`File` handle, because the rotation slice (ADR-0246 decision 8) will have to reopen
anyway at midnight and under size caps, and holding a handle across calls complicates
reboot recovery without a measured throughput win at the one-line-per-event rate the
recorder operates at. Considered and rejected: inlining the writer into `SessionStore`,
because the store's responsibility is `meta.json` + lifecycle; event-log append is a
separate concern a separate slice (rotation) will extend.

Heap footprint (CLAUDE.md §3.5): zero steady-state resident. Per-call: one
`JsonDocument` (AJ7 is heap-backed, released on scope exit; envelope + a reference to
the caller's payload stays well under 1 KB) + stack `char line[768]`. No dynamic
containers kept across calls, no `String`, nothing that grows with field data.
Contiguous ask: none above the small stack frame; the writer never asks for a large
slab. The same pattern is already in production for `SessionStore::serializeMeta`.

File layout: one `events.ndjson` per session directory. The rotation slice will rename
this to `events-YYYY-MM-DD.ndjson` + introduce the `days[]` index in `meta.json`; this
slice leaves `meta.json.days` as the already-reserved empty array so the rotation slice
is purely additive.

## Verification

Native tests in `test/test_session_event_writer/test_session_event_writer.cpp` using
an in-memory `FakeSessionEventIO` that records every append:

- `test_appendEvent_writes_envelope_with_ts_type_clock_source_payload` —
  one call, parse the recorded line, assert all four top-level fields are present and
  typed correctly.
- `test_appendEvent_clock_source_is_resolved_per_call` — probe set to GPS, append;
  probe set to RTC_ONLY, append; parse both lines; assert the two `clock_source`
  strings differ accordingly.
- `test_appendEvent_returns_false_when_session_dir_missing` — backend reports no such
  dir; writer returns false, backend records zero appends.
- `test_appendEvent_returns_false_when_payload_serialization_fails` — backend
  signals a serialize failure; writer returns false, backend records zero appends.
- `test_appendEvent_payload_can_be_empty_object` — minimal line still parses and
  carries the three mandatory fields.
- `test_appendEvent_newline_terminated` — every recorded append ends in `\n`
  (JSONL contract readers depend on).

No on-device spot check this slice: no event source is wired. The rotation and
consumer slices will each flash + confirm on-device.

## As built

(Filled at merge.)
