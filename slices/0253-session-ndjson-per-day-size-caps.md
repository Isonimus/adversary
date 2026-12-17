---
id: '0253'
title: "Session NDJSON per-day soft and hard size caps with LOG_CAPPED"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Close the second half of ADR-0246 decision 8: bound a runaway day. When the
current day's events file crosses 5 MB the writer emits a single
`LOG_SOFT_CAP` advisory event and keeps appending; when it crosses 10 MB the
writer emits a single `LOG_CAPPED` event and stops appending for the rest of
the day. Capture flows (pcap, handshake, portal) are not touched, only the
NDJSON event log: the operator keeps capturing, the audit trail stays
bounded. Day roll (slice-0252) resets both flags so a multi-day engagement is
not permanently gagged by one noisy day.

The cap counter is recovered on every day transition by asking the backend
for the current file size, so a reboot mid-day does not reset the budget and
a session that crossed the cap before the reboot stays capped.

## Definition of Done

- **Given** today's events file holds fewer than 5 MB and no cap event has
  been emitted
- **When** `appendEvent` is called
- **Then** the line is appended and no cap event is emitted (fast path
  unchanged from slice-0252).

- **Given** today's events file is at 5 MB minus one line, no `LOG_SOFT_CAP`
  has been emitted today
- **When** one more `appendEvent` is called that pushes the total past 5 MB
- **Then** the caller's line lands, one `LOG_SOFT_CAP` line is appended
  immediately after it, and no further `LOG_SOFT_CAP` is emitted for the
  rest of the day (even if more appends keep landing).

- **Given** today's events file is near 10 MB and `LOG_CAPPED` has not yet
  been emitted today
- **When** an `appendEvent` arrives whose line would push the file past 10 MB
- **Then** the caller's line is NOT written; one `LOG_CAPPED` line is written
  instead; `appendEvent` returns `true` (designed state, not a caller error).

- **Given** today's events file is already hard-capped (`LOG_CAPPED` emitted
  earlier the same day)
- **When** `appendEvent` is called again
- **Then** nothing is written and `appendEvent` returns `true` (silent drop
  is the designed behavior per ADR-0246 decision 8; returning `false` would
  flood the caller with errors for a state the operator asked for).

- **Given** a writer is constructed mid-day against a session whose today's
  events file already exceeds 10 MB (prior boot hit the cap)
- **When** `appendEvent` is called for today
- **Then** nothing is written, no second `LOG_CAPPED` is emitted, and the
  call returns `true`. The reboot does not grant a second budget.

- **Given** the writer is hard-capped for day D
- **When** the clock advances to day D+1 and `appendEvent` is called
- **Then** the new day's file receives the line normally, the soft/hard cap
  flags are reset for D+1, and the day-index machinery from slice-0252
  records D+1 as usual.

## Design

Approach: add one method to `SessionEventIO`,
`dayBytes(id, day) -> size_t`, which returns the current size of
`events-<day>.ndjson` for that session, or `0` if the file does not exist.
The SD backend implements it with a single `SD.exists` + `SD.open(...).size()`
pair; the native fake tracks a per-`(id, day)` byte total that it increments
on each `append` call.

`SessionEventWriter` grows three fields:

- `size_t bytes_today_` — running byte count for the day in `last_written_day_`.
- `bool soft_cap_logged_today_` — true once `LOG_SOFT_CAP` has been emitted
  for the current cached day.
- `bool hard_cap_logged_today_` — true once `LOG_CAPPED` has been emitted
  for the current cached day (also the "stop appending" latch).

On each `appendEvent`:

1. Resolve `ts` and today (slice-0252 flow).
2. If today differs from `last_written_day_`: run the day-index step
   (slice-0252), then prime the cap state from the backend:
   `bytes_today_ = io_.dayBytes(id_, today)`,
   `soft_cap_logged_today_ = bytes_today_ >= SOFT_CAP`,
   `hard_cap_logged_today_ = bytes_today_ >= HARD_CAP`.
   This is the reboot-recovery seam.
3. If `hard_cap_logged_today_`: return `true` without touching the SD.
4. Serialize the caller's envelope into `char line[LINE_CAP]` (unchanged).
5. If `bytes_today_ + line_len > HARD_CAP` and not yet logged:
   emit a self-serialized `LOG_CAPPED` line (one-shot), set the latch,
   return `true`. The caller's line is dropped so the file stays under the
   cap; `LOG_CAPPED` is the last line of the day.
6. Else append the caller's line normally; add its length to `bytes_today_`.
7. If `bytes_today_` crossed `SOFT_CAP` on this append and
   `soft_cap_logged_today_` is false: emit a self-serialized `LOG_SOFT_CAP`
   line, bump `bytes_today_`, set the flag. (The soft-cap event itself lands
   in the file: the ADR wants the operator to see why the file is the size
   it is on later replay.)

Constants, named in the writer's cpp:

- `SOFT_CAP_BYTES = 5 * 1024 * 1024` (ADR-0246 decision 8).
- `HARD_CAP_BYTES = 10 * 1024 * 1024` (ADR-0246 decision 8).
- Event type strings: `"log.soft_cap"` and `"log.capped"` (dot-prefixed to
  stay under the `log.*` namespace the Recorder reserves for its own
  bookkeeping events).

The self-serialized cap events reuse the same envelope path as
`appendEvent` (same per-call `clock_source`, `ts`, empty `payload: {}`) by
calling a small private helper that takes the type string and skips the
cap-check recursion. This keeps the envelope one place and keeps the cap
lines indistinguishable from any other NDJSON line to a replayer.

Considered reuse: have `SessionStore` persist `bytes_today_` into
`meta.json` so the counter is not recomputed on every day transition.
Rejected: file size is the ground truth on reboot and after an SD swap;
caching it in meta.json just adds a second source of truth and a sync bug
waiting to happen. The `dayBytes` call is one `SD.open(...).size()` per
day transition, not per append.

Considered reuse: emit the cap events through the event bus (ADR-0033) so a
UI toast can surface them at the same time. Deferred: event-bus wiring for
the Recorder is a later slice and does not belong on this file's critical
path; the on-disk record is the sole deliverable here.

Heap footprint (CLAUDE.md §3.5): three POD fields on the writer (two
`bool`, one `size_t`) and one extra per-day backend call (`dayBytes`)
whose SD implementation opens and immediately closes a file handle. Zero
steady-state growth. Contiguous ask: unchanged from slice-0252
(no new slab > 8 KB).

Schema: no `meta.json` change. The cap state is recovered from the file's
own size.

## Verification

Native tests in `test/test_session_event_writer/test_session_event_writer.cpp`
extended. `FakeSessionEventIO` grows a `day_bytes: std::map<string, size_t>`
keyed by `"<id>:<day>"`, bumped on every `append` call; the `dayBytes`
override reads it.

New tests:

- `test_cap_below_soft_no_cap_event` — one small append on a fresh day;
  only the caller's line lands; no `log.soft_cap` or `log.capped` recorded.
- `test_cap_soft_crossing_emits_log_soft_cap_once` — pre-seed
  `day_bytes[today] = SOFT_CAP - 50`; append one 200-byte line; assert the
  caller's line landed and the very next recorded line is a `log.soft_cap`
  envelope; append once more; assert no second `log.soft_cap`.
- `test_cap_hard_crossing_drops_caller_emits_log_capped_once` — pre-seed
  `day_bytes[today] = HARD_CAP - 50`; append one 200-byte line; assert the
  caller's line did NOT land, exactly one `log.capped` line did, and
  `appendEvent` returned `true`.
- `test_cap_hard_once_latched_further_appends_are_silent_true` — after the
  prior scenario, call `appendEvent` three more times same day; assert zero
  new recorded lines and all three returned `true`.
- `test_cap_hard_state_recovered_from_file_size_across_construction` —
  pre-seed `day_bytes[today] = HARD_CAP + 10` before constructing the
  writer; call `appendEvent`; assert nothing was written, no `log.capped`
  was re-emitted, and the call returned `true`.
- `test_cap_day_roll_resets_soft_and_hard_latches` — drive the writer to
  hard-cap on day D; advance `nowFn_` to D+1; append; assert the new line
  lands under `events-<D+1>.ndjson`, no cap event is emitted on D+1, and
  the D+1 `day_bytes` reflects only the new line.

The advisory `log.soft_cap` event's own bytes are tallied into
`bytes_today_` by the implementation so the writer cannot overshoot its
own hard budget via bookkeeping events; this is an internal invariant
rather than a caller-visible contract, so no dedicated test asserts it
(the hard-cap tests above already exercise accurate accounting end-to-end).

No on-device spot check: no event source wired yet (consumer slice pending).
The caps will get a live exercise at first consumer flash.

## As built

Shipped as designed. `SessionEventIO` grew `dayBytes(id, day) -> size_t`;
the SD backend opens the day's events file and returns `size()` (0 when
absent). `SessionEventWriter` grew three private fields
(`bytes_today_`, `soft_cap_logged_today_`, `hard_cap_logged_today_`) and
one helper (`emitCapEvent`) that reuses the envelope serializer without
recursing into the cap check. On every day transition the writer primes
`bytes_today_` from `io_.dayBytes(id_, day)` and sets each latch when the
measured size already meets or exceeds its threshold, so a reboot mid-day
or a session that crossed the cap earlier stays capped. Cap event types
land as `log.soft_cap` and `log.capped` under the reserved `log.*`
namespace; `LOG_CAPPED` is the last line of its day and is followed by
silent `true` returns until the day rolls. Caps are `5*1024*1024` and
`10*1024*1024` per ADR-0246 decision 8.

Verification: six new native tests exercise the fast path, the soft
crossing one-shot, the hard crossing with caller-line drop, the latched
silent `true` state, reboot-recovery from measured file size, and the
day-roll latch reset. 18 of 18 pass (`pio test -e native -f
test_session_event_writer`, 1.48 s). Cardputer build green serially at
`-j 2` (RAM 24.0% / 78648 B, Flash 80.5% / 2689855 B; +724 B over
slice-0252). No schema change; `meta.json` layout is identical to
slice-0252.
