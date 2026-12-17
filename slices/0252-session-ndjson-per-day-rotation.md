---
id: '0252'
title: "Session NDJSON per-day rotation with meta.json.days[] index"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Rotate the per-session NDJSON event log by calendar day (ADR-0246 decision 8,
first half): write to `/adversary/sessions/<id>/events-YYYY-MM-DD.ndjson`
rather than the undated `events.ndjson` slice-0251 opened, and grow
`meta.json.days[]` in write order as new days roll in. A session that spans
midnight transparently rolls to the next day's file; event ordering across
days stays monotonic because timestamps are the sort key, not the filename.

Per-day soft/hard byte caps + `LOG_CAPPED` (the second half of decision 8) are
deferred to slice-0253: the file-naming and day-index shape need to stabilize
first so the cap slice can hook into the rotation point without touching it.

## Definition of Done

- **Given** a session created today with an empty `meta.json.days[]`
- **When** `SessionEventWriter::appendEvent` is called
- **Then** the line is written to `events-YYYY-MM-DD.ndjson` (today's UTC
  date) and `meta.json.days[]` is set to `["YYYY-MM-DD"]`.

- **Given** a prior append already landed today (`days[]` already carries
  today's date)
- **When** `appendEvent` is called again the same day
- **Then** the line is appended to the same file and `days[]` is not
  rewritten (no redundant meta.json churn, no duplicate entry).

- **Given** the writer's clock is advanced past midnight between two
  `appendEvent` calls
- **When** the second call runs
- **Then** it opens `events-YYYY-MM-DD.ndjson` for the new date and appends
  `"YYYY-MM-DD"` (new date) to the existing `days[]`, preserving the previous
  day's entry at index 0 (write order, not sorted).

- **Given** a writer constructed against a session whose `meta.json.days[]`
  already lists today (prior boot wrote some events today)
- **When** `appendEvent` is called
- **Then** today is not re-added; the file reopens in append mode and the
  new line lands at the end.

- **Given** the day-index backend reports a `recordDay` failure (meta.json
  write failed)
- **When** `appendEvent` is called on a day not yet in `days[]`
- **Then** the writer returns `false`, writes no bytes, and does not leave
  the day half-recorded (fail loud, ADR-0010 immutable append semantics).

## Design

Approach: `SessionEventWriter` keeps a short cached `last_written_day_[11]`
(`"YYYY-MM-DD"` + NUL). On each `appendEvent`:

1. Resolve `ts` via the existing `nowFn_`; derive today via `gmtime`.
2. If today differs from the cached day, consult the backend: if today is not
   already in `meta.json.days[]`, call `recordDay(id, today)`. On failure,
   return `false`. On success, update the cache.
3. Compose the envelope as before (per-call `clock_source`, caller's
   payload), serialize into `char line[768]`, append `\n`.
4. Call `io_.append(id, today, line, len)` so the SD backend knows which
   per-day file to open in append mode.

The `SessionEventIO` interface grows two methods: `hasRecordedDay(id, day)`
and `recordDay(id, day)`, both of which the SD backend implements by reading
the session's `meta.json` through `SessionStore` and rewriting it with the
day appended. A missing session directory still fails loud (same contract as
slice-0251: the writer does not create one).

Backend wiring: `SdSessionEventIO` already owns a reference-free function
call to `SessionStore` for the day-index operations. The device build passes
the live `SessionStore` into the backend's constructor; native tests stub
the backend's new methods in `FakeSessionEventIO` with a `std::vector<std::string>`
of recorded days. Writer <-> store decoupling is preserved: `SessionEventWriter`
never includes `session_store.h`.

Considered reuse: `SessionStore::loadMeta` / `saveMeta` for the days[]
update in the SD backend (already public, already atomic write-then-rename).
Considered and rejected: a dedicated `days.json` sidecar, because the `days[]`
field is already reserved in `meta.json` (slice-0247 seeded it as `[]`
exactly so the rotation slice could land purely additive). Considered and
rejected: rolling at wall-clock local date, because `SessionStore` already
stamps `created_at`/`ended_at`/`ts` in UTC-epoch seconds; the audit trail is
one timezone end to end.

Filename: `events-YYYY-MM-DD.ndjson`. ADR-0246 decision 8 names the layout
only as "per-day files"; the hyphenated ISO date matches the existing
`meta.json.clock_source_at_start` discipline and sorts lexicographically.

Heap footprint (CLAUDE.md §3.5): one extra `char[11]` on the writer plus the
SD backend's existing `char path[128]`. Zero steady-state growth; no
dynamic containers. The per-day `recordDay` call reuses the SessionStore's
existing `JsonDocument` (released on scope exit). Contiguous ask: unchanged
from slice-0251.

Schema migration: `meta.json.days[]` was already present as `[]` from
slice-0247 onward, so metas written by 0247-0251 parse unchanged and start
appending entries from the first post-upgrade event. No schema_version bump.

## Verification

Native tests in `test/test_session_event_writer/test_session_event_writer.cpp`
extended with a `recorded_days: std::vector<std::string>` sink on
`FakeSessionEventIO`. New tests:

- `test_rotation_first_append_creates_dated_file_and_records_day` —
  empty days[], one append; assert the backend saw `(today, bytes)` and
  `recorded_days == [today]`.
- `test_rotation_same_day_does_not_rerecord` — two appends same day; assert
  `recorded_days.size() == 1` and both lines landed with the same date tag.
- `test_rotation_midnight_roll_adds_next_day_in_order` — append at 23:59,
  jump `nowFn_` to 00:01 next day, append; assert `recorded_days == [day1,
  day2]` in that order and the two lines carry the two different date tags.
- `test_rotation_existing_days_list_is_respected` — construct the fake with
  `recorded_days = [today]` pre-populated (simulates a prior boot); one
  append; assert no extra `recordDay` call was made and the line still
  landed.
- `test_rotation_returns_false_when_recordDay_fails` — fake's `recordDay`
  returns false on today; append; assert writer returned false, zero lines
  recorded, `recorded_days` unchanged.
- `test_rotation_days_preserve_write_order_not_sorted` — append on day D+1,
  jump clock back to D (contrived, proves write-order semantics), append;
  assert `recorded_days == [D+1, D]`.

No on-device spot check this slice: no event source is wired yet
(consumer wiring is a later slice). The rotation shape will be exercised
on-device at the first consumer flash.

## As built

(Filled at merge.)
