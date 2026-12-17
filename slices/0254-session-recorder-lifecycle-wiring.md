---
id: '0254'
title: "SessionRecorder singleton and lifecycle NDJSON events"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Slice-0251 shipped `SessionEventWriter`, 0252 added per-day rotation, 0253 added
soft/hard byte caps. Nothing calls it: the writer is a module with no consumer. This
slice wires it up for the three session-lifecycle moments that `SessionStore` already
exposes as callbacks (`OnSessionActivated`, `OnSessionEnded`), via a new
`SessionRecorder` singleton living next to the existing `SessionManager` under
`src/modules/session/`. Module-level events (SCAN_COMPLETED, HANDSHAKE_CAPTURED,
CREDENTIAL_CAPTURED, ATTACK_STATE_CHANGED) are a later slice: we keep this one pure
plumbing + lifecycle so the NDJSON streams prove out end-to-end before mapping
functions enter the picture.

The three lines this slice writes:

- `session.start` on create (resume_count == 0 at activation time)
- `session.resumed` on any reactivation (resume_count >= 1 at activation time, covers
  both the UI-driven `resumeSession` and the boot-time `installActiveFromDisk` paths)
- `session.end` on `endSession`

Reserved `session.*` event-type namespace for Recorder lifecycle bookkeeping; mirrors
the reserved `log.*` namespace from slice-0253.

## Definition of Done

- **Given** a fresh SessionStore with no active session
- **When** `createSession` succeeds and the installed `OnSessionActivated` callback
  fires
- **Then** exactly one `session.start` line is appended to
  `events-YYYY-MM-DD.ndjson` with payload fields `name`, `scope_csv`,
  `clock_source`, `redact_on_export` taken from `CurrentSession`

- **Given** an active session with an open Recorder
- **When** `endSession` succeeds and the installed `OnSessionEnded` callback fires
- **Then** exactly one `session.end` line is appended (envelope `ts` carries the end
  time; payload is empty)

- **Given** a session on disk with `resume_count >= 1` (reboot rehydration path)
- **When** `installActiveFromDisk` fires `OnSessionActivated`
- **Then** exactly one `session.resumed` line is appended (NOT `session.start`) with
  payload fields `resume_count` and `last_resumed_at`

- **Given** a session on disk resumed via the UI (`resumeSession`)
- **When** `OnSessionActivated` fires after the resume bumps `resume_count` to >= 1
- **Then** exactly one `session.resumed` line is appended (same payload shape as the
  rehydration path)

- **Given** an active session with a Recorder bound to session A
- **When** `endSession` fires, then `createSession` creates session B
- **Then** the new `session.start` line writes to session B's directory, not A's;
  session A's directory sees no further writes

- **Given** no active session (post-end)
- **When** any lifecycle callback would otherwise fire
- **Then** the Recorder holds no writer and no backend `append` call happens

## Design

Footprint (CLAUDE.md §3.5): one resident `SessionRecorder` singleton holding a
`std::optional<SessionEventWriter>` (writer is ~96 B; optional adds 1 B + padding),
plus one owned `SdSessionEventIO` (empty struct). Steady state ~110 B, zero when no
session is active. No contiguous ask: the Recorder's heap touch is one JsonDocument
serialization at ~256 B already budgeted inside the writer.

**Approach.** New `SessionRecorder` class, constructed with an injected
`SessionEventIO&` so native tests pass a stub and the device singleton wires in a
`SdSessionEventIO`. Three member hooks:

```cpp
void onSessionActivated(const CurrentSession& s);  // start OR resumed
void onSessionEnded();                              // end + drop writer
```

`onSessionActivated` disambiguates start vs. resumed by `s.resume_count`:
`0` means `createSession` just fired (fresh), `>= 1` means either `resumeSession`
(UI) or `installActiveFromDisk` (boot) just fired. Both resume paths bump the
counter before firing the callback, so one test seam covers both. `OnSessionResumed`
stays unused by the Recorder in this slice: the activation-based dispatch already
covers it, and keeping the Recorder off the extra callback avoids a double-fire from
the boot path (where `installActiveFromDisk` fires activated-then-resumed by design).

Writer lifecycle: `onSessionActivated` constructs a fresh `SessionEventWriter` for
`s.id` and appends the lifecycle line. `onSessionEnded` appends `session.end` then
drops the writer (`optional::reset()`). A second `onSessionActivated` for a
different session constructs a new writer against the new id.

**Wiring (device).** `SessionManager`'s constructor already installs captureless
lambdas for `OnSessionActivated` and `OnSessionEnded`. Chain the recorder into those
lambdas:

```cpp
store_.setOnSessionActivated([](const CurrentSession& s) {
    scope::ScopeTable::instance().load(scope::sdScopeIO(), s.scope_csv);
    onSessionActivatedForStatus(s);
    SessionRecorder::instance().onSessionActivated(s);
});
store_.setOnSessionEnded([]() {
    scope::ScopeTable::instance().clear();
    onSessionEndedForStatus();
    SessionRecorder::instance().onSessionEnded();
});
```

Recorder singleton is Meyers-local, owned `SdSessionEventIO`. ESP32-gated like
`SessionManager`.

**Payload schemas** (ArduinoJson objects, documented here so the operator export
tooling in later slices has a stable contract):

- `session.start`:
  ```json
  {"name": "<session name>", "scope_csv": "<path>", "clock_source": "ntp|gps|rtc|none",
   "redact_on_export": true}
  ```
  `clock_source` is the `CurrentSession::clock_source_at_start` field; the envelope's
  `clock_source` is resolved per line at write time, so a session started on RTC and
  upgraded to GPS mid-session will carry the start source in the `session.start`
  payload *and* the live source on every subsequent envelope.
- `session.resumed`:
  ```json
  {"resume_count": 2, "last_resumed_at": 1765635123}
  ```
- `session.end`: empty object. End time is carried by the envelope `ts`; duplicating
  it in the payload buys nothing.

**Fail-loud posture.** `appendEvent` returning false from any lifecycle hook is
logged to serial and swallowed: the lifecycle event itself has already happened (the
session really did start/end), so returning the error to `SessionStore` would
corrupt its state for a bookkeeping failure. An SD write that fails here deserves a
log line, not a cascade. (This matches the slice-0250 precedent for
`setSessionRecording(true)` being void: lifecycle state and recording state are
intentionally decoupled.)

**Reuse considered.** SessionManager's Meyers-singleton + callback-wiring pattern is
the direct model; I reuse the same shape. Folding recording into SessionManager was
rejected: `SessionManager` owns metadata (SessionStore + reconciliation) and
`SessionRecorder` owns bytes-to-NDJSON. Mixing them would make it harder to leave
the recorder detached in native tests where the SessionStore paths are already
exercised against stub IO without any NDJSON side effects. Each singleton runs
~110 B; the split is cheap.

Rejected alternative for start-vs-resumed disambiguation: subscribing to
`OnSessionResumed` and letting it fire `session.resumed`. Breaks on the `resumeSession`
path (UI resume), which does not fire `OnSessionResumed` (only `installActiveFromDisk`
does). The `resume_count` check covers both.

## Verification

Native unit tests in `test/test_session_recorder/test_session_recorder.cpp`,
reusing the `FakeSessionEventIO` from `test_session_event_writer` (copy into the
test binary; it is 40 LOC and sharing would require a lib). Scenarios by name:

- `test_recorder_start_on_create_emits_session_start_with_payload`
- `test_recorder_end_on_endsession_emits_session_end_empty_payload`
- `test_recorder_resumed_on_installfromdisk_emits_session_resumed`
- `test_recorder_resumed_on_resumesession_emits_session_resumed`
- `test_recorder_create_after_end_writes_to_new_session_dir`
- `test_recorder_no_writer_no_append_after_end`
- `test_recorder_payload_shapes_match_documented_schemas`

Device verify: pre/post slice RAM/Flash from `pio run -e cardputer -j 2`. No screen
is touched by this slice; the wiring runs from boot via the SessionManager
constructor path that the existing slice-0250 tests already exercise.

## As built

Shipped as designed.

- `src/modules/session/session_recorder.{h,cpp}` added. Class is pure over the
  injected `SessionEventIO&`; Meyers-local `instance()` with an owned
  `SdSessionEventIO` is `#ifdef ESP32`.
- `SessionManager` constructor's existing captureless lambdas chain into
  `SessionRecorder::instance().onSessionActivated(s)` and `onSessionEnded()`.
  `OnSessionResumed` remains unused by the recorder; the `resume_count`
  dispatch in `onSessionActivated` covers both the UI-driven `resumeSession`
  and the boot-time `installActiveFromDisk` paths from one callback.
- `platformio.ini` native env picks up `session_recorder.cpp` (the SD backend
  stays ESP32-gated inside the file).
- Lifecycle append failures are logged at `WARN` on device and swallowed; the
  session state at the SessionStore layer is authoritative and must not be
  corrupted by a bookkeeping SD failure.

Verification: `pio test -e native -f test_session_recorder` → 7/7 PASS in
2.62 s. `pio test -e native -f test_session_event_writer` → 18/18 PASS (no
regression). `pio run -e cardputer -j 2` → SUCCESS; RAM 24.0% (78736 B,
+88 B over slice-0253), Flash 80.8% (2699143 B, +9288 B over slice-0253).
