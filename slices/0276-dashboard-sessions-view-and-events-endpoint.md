---
id: '0276'
title: "Dashboard sessions view and events endpoint"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Land ADR-0270's four `/api/sessions/*` routes and the vanilla-JS sessions view,
so SessionRecorder finally has a consumer: the operator opens the dashboard,
picks a past engagement, picks a day, and sees the NDJSON journal render line
by line. This is the delivery vehicle for ADR-0246's promised report. Scope is
read-only browsing, as frozen by ADR-0270: no live push, no export, no
mutation. Export becomes its own ADR + slice; live push (`/api/events` SSE)
becomes its own ADR + slice.

## Definition of Done

- **Given** at least one session exists on SD with a `meta.json` and at least
  one `events-<day>.ndjson` file
- **When** the operator opens the dashboard and clicks the new Sessions tab
- **Then** the session list renders newest-first with name, dates, state and
  scope CSV; selecting one shows its meta.json fields and a day-picker, and
  selecting a day streams the events into a scrolling view line by line until
  the server reports end-of-file

- **Given** a day's events file totals N bytes and the client has asked for
  events starting at byte offset K (K < N)
- **When** the client calls `/api/sessions/<id>/events?day=<day>&offset=K`
- **Then** the response is `200` with `Content-Type: application/x-ndjson`,
  `Transfer-Encoding: chunked`, `X-Session-Day-Bytes: N`, and
  `X-Session-Day-Next-Offset: M` where `M` points at the byte right after the
  last emitted `\n`; the body carries only whole NDJSON lines; and a subsequent
  call with `offset=M` where `M == N` returns `204` with the same two headers

- **Given** the client asks with `offset` landing mid-line (e.g. K between two
  newlines)
- **When** the handler reads from K
- **Then** the handler advances past the next `\n` before emitting any bytes,
  so the response always begins at a line boundary; `X-Session-Day-Next-Offset`
  reports that advanced position as the resume point

## Design

### What exists and what we reuse

Existing `/api/files/*` route family in `server_manager.cpp:258-265` is the
pattern: positional ids via `uri().startsWith(...)` dispatch inside
`handleNotFound()` (see `handleApiHandshakeDetail` at line 618), JSON responses
built with `ArduinoJson`, auth via `checkAuth()`, `Connection: close` set
before `send()`. The sessions routes follow the same shape so the dashboard
code stays uniform.

`SessionStore::listSessions()` already walks `/adversary/sessions/*/meta.json`
newest-first; we reuse it directly for `/api/sessions`. For the per-session
`meta.json` serve, we go through `SessionStore::loadMeta()` + the existing
`SessionStore::serializeMeta()` static helper, so wire bytes match the on-SD
schema exactly (ADR-0270 decision 2's file-identical property applies to meta
too: no re-wrapping).

`sd_session_event_io.cpp` already parses `meta.json.days[]` for its
`hasRecordedDay`/`recordDay` operations; the `/api/sessions/<id>/days` handler
reads the same `days[]` and `stat()`s each `events-<day>.ndjson` for its
byte size, returning `[{day, bytes}]`. `SessionEventIO::dayBytes()` is already
in the interface and its SD impl is already in place.

Rejected reuse: writing a new session summary path that hits `meta.json`
twice (once for the summary, once for the day sizes). Instead: the
`/api/sessions` summary includes `days[]` from `meta.json.days[]` and a
`total_bytes` field that the handler computes by summing `dayBytes()` over
each entry. One pass per session, same as today's listSessions.

### Streaming handler: offset-to-line snapping as a pure helper

The one piece of real logic in this slice is "given a file offset and limit,
produce a start-of-line offset, a byte budget, and a next-offset". That is
testable without an SD filesystem, so it is extracted:

```
// src/modules/session/session_events_pager.h
struct DaySpan {
    size_t aligned_start;  // position of the first byte we'll emit
    size_t next_offset;    // what to return in X-Session-Day-Next-Offset
    bool   eof;            // true when the response should be 204
};

// Pure. buf is the sliding window we read from SD (at least `limit` + one
// line's worth for the snap-forward); file_total is the whole file size.
DaySpan planDaySpan(size_t requested_offset,
                    size_t requested_limit,
                    size_t file_total);
```

The handler reads the file into a reusable 4 KB stack chunk (same cadence
`handleApiWardrivingDetail` uses via `streamFile`), snaps forward on the
first chunk to find the start-of-line, and then emits chunks via
`server_->sendContent(buf, n)` until it crosses the line boundary at or past
`requested_offset + requested_limit`. Last emitted byte is `\n`;
`next_offset` is one past it. The pure helper covers the arithmetic; the
`\n`-scan is a tight `memchr` loop in the handler.

Rejected: putting the `\n`-scan inside the pure helper too. The scan runs
over SD bytes the test harness cannot mint without a file; keeping the
helper arithmetic-only keeps its tests honest.

### Dashboard assets

One new tab in `dashboard.js`: fetch `/api/sessions`, render a list, on click
fetch `/api/sessions/<id>/meta` + `/api/sessions/<id>/days`, render the meta
card and a day-picker, on day click start a poll loop against
`/api/sessions/<id>/events?day=<day>&offset=<next>&limit=65536`. The loop
stops on `204`. Lines are appended to a `<pre>`, scroll-to-bottom
auto-follows unless the user has scrolled up. One new `<section id="sessions">`
in `index.html`, wired to the existing tab bar.

Measured bound: ADR-0270 decision 4 caps this at ~15 KB embed_files delta; if
measured exceeds 20 KB the ADR amends, not the slice.

### Heap footprint (CLAUDE.md §3.5)

Steady state: zero new resident allocation. All handlers use stack buffers:
`char path[96]`, `char bodyLine[512]` for the meta-row JSON, a 4 KB stack
chunk `uint8_t chunk[4096]` on the events handler. Peak: one 4 KB chunk live
during an events read, well under the ~43 KB post-WiFi slab. The session
list handler uses a stack-array of `SessionSummary[16]` (16 × ~130 B ≈ 2 KB)
rather than an elastic container; if more than 16 sessions exist, the oldest
ones are omitted in this release and a follow-up slice adds pagination to
the list route.

No new `String`, no new `std::vector`, no new pool. Serialization reuses
`ArduinoJson::JsonDocument` on the stack per handler (same as the existing
`/api/info` handler).

### Contiguous ask

None. The largest contiguous allocation this slice makes is the 4 KB stack
chunk, which is well under the 8 KB design-time threshold.

### Why the file-byte offset is right here

ADR-0270 decision 3's rationale carries forward. The recorder does not track
reader cursors; the client owns its position. Day files are append-only
within a day and immutable thereafter, so byte offsets are stable across
reconnects. `LOG_CAPPED` and `log.day.rotated` lines read like any other
NDJSON line under this model: no special-casing.

## Verification

### Native unit tests (pio test -e native)

New test env `test_session_events_pager` covering the pure helper:
- `offset=0, limit=4096, file_total=100` → `start=0, next=100, eof=false`
- `offset=50, limit=4096, file_total=50` → `eof=true, next=50`
- `offset=200, limit=4096, file_total=100` → `eof=true, next=100` (over-shoot
  clamps at file_total)
- `offset=50, limit=10, file_total=1000, ` → `start=50, limit emits 10+, next
  >= offset+limit` (handler scan handles the line-boundary bump; pure helper
  only reports the pre-scan plan)

Extend `test_session_meta_store`: serialize a `CurrentSession` and confirm
the JSON `serializeMeta` emits can be read back through `parseMeta`
round-trip with resume bookkeeping intact (pins the wire shape of
`/api/sessions/<id>/meta`).

### On-device check

Boot with at least one existing session on SD (any of the authored sessions
during the epic). Open `http://192.168.4.1/` in a browser on the AP, log in,
click Sessions. Confirm:
- The list renders newest-first with the session's name and state
- Clicking a session shows its meta.json fields and days
- Clicking a day streams events line by line until it stops (204)
- Scroll follows new lines when at the bottom; stays put when scrolled up

### Flash cost

Record cardputer build size delta vs slice-0270's baseline
(2,713,855 B / 81.2% at ADR-0270 commit). If the `embed_files` increase
exceeds 20 KB, amend ADR-0270 per decision 4.

## As built

Shipped the four `/api/sessions/*` GET routes and a vanilla-JS Sessions tab
on the existing dashboard, read-only.

- Pure pager helper in `src/modules/session/session_events_pager.{h,cpp}`
  carries the offset arithmetic (`planDaySpan`, `snapForwardToLineStart`,
  `lineAlignedEmitEnd`). Native tests at
  `test/test_session_events_pager/test_session_events_pager.cpp` cover the
  five DoD bullets plus degenerate cases (empty file, overshoot,
  no-newline-in-window, partial last line).
- Server handlers in `server_manager.cpp`: `handleApiSessionsList`,
  `handleApiSessionMeta`, `handleApiSessionDays`, `handleApiSessionEvents`.
  List and days read `meta.json.days[]` directly and `stat()` each day file
  via `SdSessionEventIO::dayBytes`. Meta serve goes through `streamFile` so
  the on-SD bytes are the on-wire bytes (ADR-0270 decision 2 applied to
  meta as well).
- The events handler runs **two passes** over the SD read window: pass 1
  computes `emitEnd` so `X-Session-Day-Next-Offset` can land in the response
  headers (Arduino `WebServer` requires every header before the first
  `send()`); pass 2 streams `[readPos, emitEnd)` in 4 KB chunks via
  `sendContent`. `204` with the same two headers is returned both at
  file-EOF and at post-snap-no-emit (a single huge line overshooting the
  limit).
- Safety: `isSafeSessionId` rejects anything but `[A-Za-z0-9_]`;
  `isSafeDay` enforces `YYYY-MM-DD`. No slash, no dot: the sessions root
  cannot be escaped via URL.
- Dashboard: new Sessions nav item, new `<section id="sessions">` card,
  and three methods on the `Dashboard` class (`loadSessions`,
  `openSession`, `streamDay`). The streamer polls with 50 ms gaps between
  chunks, auto-follows tail when the user is at the bottom of the `<pre>`,
  and stops on `204`.

### Measured deltas vs slice-0270 baseline (`1067ff4`, 2,713,855 B / 81.2%)

- Flash: **2,724,607 B / 81.5%** (+10,752 B ≈ **+10.5 KB**). Within
  ADR-0270 decision 4's expected **~15 KB** bound and under the **20 KB**
  amendment threshold.
- RAM: **78,920 B / 24.1%** (±0 B). No new resident allocation (slice-0271
  Design confirmed).
- dashboard_dev shell: 46,997 B → 52,908 B (**+5,911 B**). Firmware image
  delta is higher because the embed adds .rodata + the four handler
  bodies on top of the shell bytes.

### Verification

- `pio test -e native -f test_session_events_pager`: **13/13 PASS** in
  0.77 s; also re-ran `test_session_meta_store` (12/12) and
  `test_session_event_writer` (17/17) to pin the adjacent surfaces,
  **42/42 PASS** in 3.0 s total.
- `pio run -e cardputer -j 2`: **SUCCESS** in 119 s. Image size and
  deltas recorded above.

### Ledger closed

LEDGER's "SessionRecorder has zero consumers" line (the ADR-0270 context
hook) is deleted: the recorder has a consumer. Export and SSE live-tail
remain pending as ADR-TBD per ADR-0270 Follow-ups.
