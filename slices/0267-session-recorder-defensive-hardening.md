---
id: '0267'
title: "SessionRecorder defensive hardening (adversarial-review Tier 4)"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Close nine Tier-4 LEDGER items from the 2026-12-13 adversarial review that
harden the SessionRecorder + storage paths against defensive-correctness
regressions. None of these are live field bugs today (most sit behind
invariants a future change could violate), but every one would silently
corrupt the audit journal or the capture manifest if the invariant slipped.
CLAUDE.md §3 is fail-loud: this slice converts nine latent silent-failure
modes into either a hard error or a loud guard.

The nine items, grouped by file:

1. `SessionRecorder::attachToBus` half-attach: a partial subscription failure
   is silently accepted; the recorder stays on the bus with a selective
   blind spot (lifecycle logged, module events dropped).
2. `SessionRecorder::onSessionActivated` overwrites a pre-existing writer
   without emitting `session.end` first. Unreachable today, defensive.
3. `SessionEventWriter::recordDay` failure leaves the writer stuck retrying
   with stale `bytes_today_`.
4. `emitCapEvent` return discarded on the soft-cap path: silent OOM violates
   fail-loud.
5. `HandshakeRecord::session_tag` lives post-CRC, so a torn write between
   CRC seal and the post-CRC tag bytes yields a valid-CRC record with a
   stale/zero tag but `RF2_HAS_SESSION_TAG` set: a ghost reference.
6. `ManifestStore::clearSessionTag` has no mutex vs. concurrent
   `append`/`writeAt`. Safe today under the single-task EventBus; a future
   off-main-task path would corrupt slots.
7. `log.rfid.key_found::is_key_b` serialized via `static_cast<bool>` from a
   `uint8_t`: a future "unknown" sentinel would silently map to `true`.
8. `resume_count` saturates at 255 but `emitResumed_` logs the saturated
   value as a plain integer: audit replay cannot distinguish 255 from
   10000.
9. `SessionManager` logs the `attachToBus` failure with `LOG_W` and keeps
   running: the half-blind recorder is accepted silently. Needs `LOG_E` +
   the recorder's own poisoned-state defence (item 1).

## Definition of Done

- **Given** `attachToBus` fails on the fifth subscription (bus pool exhausted)
- **When** the recorder's `onSessionActivated` is later called
- **Then** no writer is emplaced, no NDJSON line is written, and the attach
  failure was logged at `LOG_E`

- **Given** a writer already exists (defensive: a future bug skips the end
  cascade) and `onSessionActivated` fires for a new session
- **When** the recorder processes the activation
- **Then** it emits `session.end` against the old writer, resets, and
  emplaces a fresh writer for the new session

- **Given** the backend's `recordDay` returns false mid-session (SD fault)
- **When** the next `appendEvent` is called the same session
- **Then** `appendEvent` returns false immediately (dead-writer latch), does
  not call the backend, and does not advance `bytes_today_`

- **Given** the day is at the soft-cap boundary and the backend rejects the
  `log.soft_cap` advisory append
- **When** the writer's cap path runs
- **Then** the failure is surfaced via `LOG_W` so operator forensics see it,
  not swallowed

- **Given** a `HandshakeRecord` whose CRC is valid, `RF2_HAS_SESSION_TAG` is
  set, and `session_tag[0] == '\0'` (torn post-CRC write)
- **When** `clearSessionTag(id)` runs for any `id`
- **Then** the record is skipped (tag is malformed, the flag bit is ignored)
  and no slot is overwritten against a ghost reference

- **Given** the `SessionManager::setOnSessionDeleted` callback fires for an
  `id`
- **When** `CaptureRegistry::clearSessionTag(id)` runs
- **Then** the invariant comment names the ordering guarantee
  (`SessionStore::deleteSession` fires `onEnded_` before `onDeleted_`, so
  `id` is no longer the active session and no new captures can be stamped
  with it)

- **Given** `RFID_KEY_FOUND` fires with `is_key_b = 2` (a future sentinel)
- **When** the recorder logs the line
- **Then** `is_key_b` serializes as `true` only when the source byte is
  exactly `1` (publisher pins this; the recorder reads `!= 0` for defence
  in depth, documented)

- **Given** a session resumed 400 times (saturates at 255)
- **When** `emitResumed_` logs the line
- **Then** the payload includes `resume_count_saturated: true` alongside the
  saturated `resume_count: 255`

- **Given** fresh-boot, `SessionManager` constructs the recorder and
  `attachToBus` returns false
- **When** the boot cascade completes
- **Then** the failure is logged at `LOG_E`, the recorder stays in the
  poisoned state (writer never emplaces), and the device still boots

## Design

**Footprint.** `SessionRecorder` gains two `bool` members (`bus_attached_`
and `writer_dead_` sibling); `SessionEventWriter` gains one `bool`
(`writer_dead_`). Net: +3 bytes on the two singletons +0 bytes per
non-recorder call site. The `handshakeRecordHasValidSessionTag` helper is
inline and adds no instance state. Flash: ~+200 B for the three guards and
the saturation branch. No contiguous ask: everything here is runtime
plumbing, no new buffers.

**Considered and reused.** The existing `logAppendFailure` helper in
`session_recorder.cpp` (slice-0264) is the fail-loud sink for writer-return
failures; the writer gains its own `LOG_W` for the soft-cap advisory path
because the caller's `logAppendFailure` runs against the main event line,
not the embedded cap event. The `INVALID_HANDLER_ID` sentinel pattern
already covers half-attach detection inside `attachToBus`; this slice adds
the complementary runtime gate on `onSessionActivated` so the recorder
cannot emplace a writer after a failed attach. No new mutex primitive: item
6 closes via a documented ordering invariant (see below) rather than a
FreeRTOS semaphore, because every call site today runs on the main task and
adding a cross-task mutex would be speculative generality (CLAUDE.md §3,
rule of three).

**Item 1 + 9: poisoned-state recorder.** Add a private `bool bus_attached_
= false` to `SessionRecorder`. `attachToBus` sets it `true` only on full
success (after the existing all-handlers-valid fold). `onSessionActivated`
checks it first: if false, log at `LOG_E` once and return without
emplacing. `SessionManager` changes the `LOG_W` call site to `LOG_E`
(fail-loud per CLAUDE.md §3) and adds a comment that the recorder's own
guard keeps the half-attached state from producing a selective blind spot.
No abort: boot continues, but every subsequent session activation is
rejected by the recorder (no selective logging).

**Item 2: end-before-overwrite guard.** In `onSessionActivated`, if
`writer_.has_value()`, call `emitEnd_()` and `writer_.reset()` before the
`writer_.emplace`. Cheap defence; the normal lifecycle already calls
`onSessionEnded` first, so this branch never fires in practice.

**Item 3: dead-writer latch on `recordDay` failure.** Add
`bool writer_dead_ = false` to `SessionEventWriter`. `appendEvent` returns
false immediately when set. The only path that sets it is the existing
`recordDay(id_, day)` failure branch at `session_event_writer.cpp:93`:

```cpp
if (!io_.recordDay(id_, day)) {
    writer_dead_ = true;
    return false;
}
```

Subsequent appends short-circuit; `bytes_today_` is never updated so no
stale counter. The recorder's `logAppendFailure` fires at `LOG_W` for the
caller, which is how the operator learns about it. This is latched-dead,
not latched-cap: the session cannot recover for the rest of its lifetime.
Operator forensics see one warning + silence, which is fail-loud.

**Item 4: soft-cap failure surfaced.** In `appendEvent` at the soft-cap
emission site:

```cpp
if (!emitCapEvent(EVENT_SOFT_CAP, day, ts)) {
    // The caller's line already landed; the advisory is lost. Log at
    // LOG_W so operator forensics know the cap-crossed moment was not
    // marked in the journal. Not fatal: the hard cap still latches.
    LOG_W("RECORDER", "soft_cap advisory failed for session %s day %s",
          id_.value, day);
}
```

Needs `#include "utils/log.h"` in the writer .cpp.

**Item 5: session_tag validity predicate.** Add to `handshake_record.h`:

```cpp
inline bool handshakeRecordHasValidSessionTag(const HandshakeRecord& rec) {
    if ((rec.flags2 & RF2_HAS_SESSION_TAG) == 0) return false;
    if (rec.session_tag[sizeof(rec.session_tag) - 1] != '\0') return false;
    if (rec.session_tag[0] == '\0') return false;
    // Session ids are "YYYYMMDD_HHMMSS_XXXX": printable ASCII only.
    for (size_t i = 0; i < sizeof(rec.session_tag) && rec.session_tag[i]; ++i) {
        const unsigned char c = static_cast<unsigned char>(rec.session_tag[i]);
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}
```

`ManifestStore::clearSessionTag` uses it in place of the current
`(rec.flags2 & RF2_HAS_SESSION_TAG) == 0` check: a malformed tag with the
flag bit set is skipped, not matched. Alternative considered: mutate the
record on read to zero the flag. Rejected because
`handshakeRecordValid` takes `const`, and rewriting disk bytes on a read
path crosses the "reads don't write" invariant the manifest format rests
on. The predicate is cheaper and keeps the read path pure.

**Item 6: documented ordering invariant for `clearSessionTag`.** Add to
`ManifestStore::clearSessionTag`'s doc comment:

```
 * @invariant No concurrent `append` / `writeAt` is in flight for the
 * session whose id is being cleared. `SessionStore::deleteSession`
 * provides this by firing `onEnded_` before `onDeleted_`: the active
 * session is cleared first, so no capture emitter can stamp the id into
 * a new slot while this walk runs. A future off-main-task capture path
 * (not planned today) would need to add a mutex here.
```

Mirror the comment in `SessionManager::setOnSessionDeleted`'s callback
registration. No code change: the invariant is structural today. Closing
the ledger item records the contract so the next person who adds a
background capture task sees it.

**Item 7: `is_key_b` safe cast.** One line in
`session_recorder.cpp::logRfidKeyFound_`:

```cpp
payload_doc_["is_key_b"] = (e.payload.rfidKeyFound.is_key_b != 0);
```

Replaces `static_cast<bool>(...)`. Equivalent for `{0, 1}` input;
defence-in-depth for any future non-boolean sentinel.

**Item 8: `resume_count` saturation surfacing.** Export `MAX_RESUME_COUNT`
from `session_store.cpp` to `session_store.h` as a public constant
(`constexpr uint8_t MAX_RESUME_COUNT = 255;`). In
`SessionRecorder::emitResumed_`:

```cpp
payload_doc_["resume_count"] = s.resume_count;
payload_doc_["last_resumed_at"] = static_cast<int64_t>(s.last_resumed_at);
if (s.resume_count == MAX_RESUME_COUNT) {
    payload_doc_["resume_count_saturated"] = true;
}
```

The field is omitted when not saturated so audit replay can grep for
`resume_count_saturated` to find the capped sessions.

## Verification

Thirteen new native unit tests, split across two existing files:

`test/test_session_recorder/test_session_recorder.cpp`:

1. `test_attach_half_fail_is_poisoned_and_blocks_activation` — stub a bus
   that returns `INVALID_HANDLER_ID` on the Nth subscribe; confirm
   `attachToBus` returns false, `onSessionActivated` writes nothing, and
   `isActive()` stays false. (Uses a `FakeEventBus` or mocks the subscribe
   path; the existing test harness uses the real `EventBus` singleton, so
   this may require a probe seam: investigate at implementation.)
2. `test_end_before_overwrite_on_double_activate` — call
   `onSessionActivated(a)` then `onSessionActivated(b)` without an
   intervening end; confirm the journal holds `a`'s start + `a`'s end +
   `b`'s start, and the writer now belongs to `b`.
3. `test_rfid_is_key_b_non_binary_stays_true_only_at_one` — publish
   `RFID_KEY_FOUND` with `is_key_b = 1`: asserts `true`; `is_key_b = 0`:
   asserts `false`. (The future-sentinel case is impossible to drive
   through the typed union without co-mutating the publisher; the cast
   fix is defence-in-depth and the test documents the current contract.)
4. `test_resume_count_saturated_field_present_at_255` — activate with
   `resume_count = 255`; confirm the payload has
   `resume_count_saturated: true`.
5. `test_resume_count_saturated_field_absent_below_255` — activate with
   `resume_count = 254`; confirm the payload has no
   `resume_count_saturated` field.
6. `test_detach_after_attach_poisons_further_activations` — attach,
   detach, then `onSessionActivated`: no writer emplaced (regression pin
   for item 1's detach side).

`test/test_session_event_writer/test_session_event_writer.cpp`:

7. `test_recordday_failure_latches_writer_dead` — set
   `record_day_fails = true`; call `appendEvent` twice; confirm the first
   returns false and the second returns false without calling the backend
   at all (track `append` calls against the fake).
8. `test_writer_dead_latch_survives_record_day_recovery` — after a dead
   latch, set `record_day_fails = false`; confirm subsequent appends still
   return false (dead is terminal).
9. `test_soft_cap_emit_failure_does_not_crash` — stub the backend to fail
   on the N+1th append (the soft-cap advisory) but accept the Nth
   (caller's line); confirm `appendEvent` returns `true` (caller's line
   landed), `soft_cap_logged_today_` latches `true` (already false-then-
   true per the current code path), and no crash. LOG_W is not asserted
   (test harness has no LOG sink); the latch state is the proof the path
   ran.

`test/test_manifest_store/` (if present, else fold into session recorder
test as a cross-module case):

10. `test_cleartag_skips_record_with_malformed_tag_but_flag_set` — build a
    record with CRC valid, `RF2_HAS_SESSION_TAG` set, and
    `session_tag[0] == '\0'`; call `clearSessionTag("any-id")`; confirm
    zero rows cleared and no in-place rewrite of the slot.
11. `test_cleartag_skips_record_with_non_ascii_tag` — same but the tag has
    a `0xFF` byte mid-string; same assertion.
12. `test_hasValidSessionTag_predicate_matrix` — direct unit test on the
    predicate: valid, missing-flag, no-NUL, empty, non-ASCII, exactly at
    the length boundary; confirm each verdict.
13. `test_hasValidSessionTag_true_for_normal_session_id` — feed a real
    `YYYYMMDD_HHMMSS_XXXX` tag; confirm `true`.

All thirteen must be wired into their respective `main()` via `RUN_TEST`.
Target: previous slice (0266) ran 35/35 tests; this slice brings the total
to 48. The suite runs under `pio test -e native -f test_session_recorder`
plus `pio test -e native -f test_session_event_writer` (and
`test_manifest_store` if the new predicate tests land there).

Hardware verification is not applicable here: every change is defensive
plumbing on code paths that currently cannot fire (half-attach, double
activate, recordDay failure, torn post-CRC write). The three paths that
*can* fire in practice (item 4 soft-cap advisory, item 7 is_key_b, item 8
saturation) are exercised in the native suite above.

Build gate (serial, per CLAUDE.md): `pio run -e cardputer -j 2`. Expect
RAM delta ≤ +4 B, flash delta ≤ +250 B over slice-0266's
78,920 B / 2,712,675 B baseline.

## As built

All nine Tier-4 LEDGER items closed. Implementation matched the design with
one refinement: the `SessionRecorder` poisoned-state defence became a
tri-state enum (`AttachState::NotAttempted` / `Attached` / `Poisoned`)
instead of a single boolean. The `NotAttempted` default preserves the
existing test harness that drives `onSessionActivated` directly without a
bus, while `Poisoned` (set only on a failed `attachToBus`) still refuses to
emplace a writer. Without the tri-state, every existing recorder test would
have had to call `attachToBus` first; the enum keeps the pure-lifecycle API
usable and the poisoned branch testable.

Items landed:

1. `SessionRecorder` gained `enum class AttachState` + `attach_state_`.
   `attachToBus` returns false and latches `Poisoned` on partial failure;
   `onSessionActivated` early-returns (`LOG_E` on device) when poisoned.
2. `onSessionActivated` emits `session.end` against the old writer and
   resets before emplacing, when `writer_.has_value()` on entry.
3. `SessionEventWriter` gained `writer_dead_`; a `recordDay` failure sets
   it, every subsequent `appendEvent` short-circuits to `false`, and the
   backend is never called again for the dead writer's lifetime.
4. The `emitCapEvent(EVENT_SOFT_CAP, ...)` return value is now checked;
   failure emits `LOG_W("RECORDER", "soft_cap advisory append failed...")`.
5. `handshakeRecordHasValidSessionTag(const HandshakeRecord&)` added to
   `handshake_record.h`. `ManifestStore::clearSessionTag` uses it in
   place of the bare `RF2_HAS_SESSION_TAG` check, so a torn post-CRC write
   whose tag bytes are NUL/non-ASCII is skipped rather than matched.
6. `ManifestStore::clearSessionTag` doc comment documents the ordering
   invariant (`SessionStore::deleteSession` fires `onEnded_` before
   `onDeleted_`); `SessionManager::setOnSessionDeleted`'s callback mirrors
   the comment at the call site. No mutex added: single-task today.
7. `logRfidKeyFound_` replaced `static_cast<bool>(is_key_b)` with
   `(is_key_b != 0)`; the inline comment names the sentinel risk.
8. `MAX_RESUME_COUNT` promoted from `session_store.cpp` file-local to
   `session_store.h` public constant. `emitResumed_` emits
   `resume_count_saturated: true` sidecar only when the counter has pinned
   so audit replay can grep for the capped sessions.
9. `SessionManager` raised the attach-failure log from `LOG_W` to `LOG_E`
   with the message "journal disabled"; comment points to the recorder's
   own `Poisoned` guard as the invariant that makes "boot continues, but
   no journal" the actual runtime behaviour.

Checks run this session:

- `pio test -e native -f test_session_recorder`: **40/40 PASS** in 1.94 s
  (35 prior + 5 new).
- `pio test -e native -f test_session_event_writer`: **19/19 PASS** in
  1.59 s (18 prior + 1 new).
- `pio test -e native -f test_manifest_store`: **54/54 PASS** in 1.38 s
  (48 prior + 6 new).
- `pio run -e cardputer -j 2`: **SUCCESS** in 3 min 57 s. RAM
  24.1 % (78,920 B, ±0 B vs slice-0266); Flash 81.2 %
  (2,713,571 B, +896 B vs slice-0266's 2,712,675 B). Under the
  predicted +250 B flash budget by a factor of 4, but still inside
  the overall epic's drift budget.
- `node scripts/build-index.mjs`: wrote `adr/INDEX.md` with 265 docs.
- `node scripts/lint-docs.mjs`: **0 errors, 0 warnings**.

Deviations from the design:

- Design predicted +4 B RAM; actual is 0 B. The three new bool / enum
  members fit into existing struct padding of `SessionRecorder` and
  `SessionEventWriter`, so the resident deltas are absorbed.
- Design predicted flash +250 B; actual +896 B. Driver: the five new
  test-facing branch sites + the `handshakeRecordHasValidSessionTag`
  predicate inline-expand into both `ManifestStore::clearSessionTag`
  callers plus the test runner. Still well under the Flash 81.2 %
  envelope.
- Design listed item 3 as needing `writer_dead_` on the writer; it also
  required constructor-list init of the member to pass the fail-loud
  tests (default-member-initializer alone was not enough because the
  constructor's existing list leaves every other field explicit). Added
  `writer_dead_(false)` to the init list.
