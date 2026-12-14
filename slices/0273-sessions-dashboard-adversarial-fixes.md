---
id: '0273'
title: "Sessions dashboard + delete adversarial fixes"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Close the six merge-blocking defects an adversarial pass surfaced across
slice-0271 (dashboard sessions view + NDJSON events endpoint) and
slice-0272 (indeterminate progress for session delete). Three are
correctness, three are UX; all land as one bundle because they touch the
same handler, same screen and same JS module, and splitting them would
produce three trivial-churn PRs over one coherent fix.

Scope is defects on the just-landed surfaces, not new capability. Polish
nits (byte-unit scaling, live-day indicator, loading placeholder,
keyboard activation, empty-state voice drift, dashboard magic colors)
move to a follow-up slice-0274 and the ledger.

The defects, with their adversarial-pass id:

1. `handleApiSessionEvents` pass-1 drops every event from an oversize
   NDJSON line (>4 KiB) onward, silently. A single >4 KiB line → 204
   with `next = total` and the stream is permanently truncated at that
   offset.
2. `snapForwardToLineStart` dead-ends on a resumed offset inside a >4 KiB
   line: one read, no newline, handler reports EOF, pagination is stuck
   at that offset forever.
3. `dashboard.js:streamDay` leaks its 50 ms poll timer when the operator
   switches away to Dashboard / Handshakes / Captures / Wardriving /
   Settings — the ESP32 keeps taking ~20 req/s to
   `/api/sessions/*/events` out of view.
4. The poll cadence itself is too aggressive: 20 req/s on a device with
   a ~43 KB post-WiFi-init contiguous ceiling is more than the view
   needs (there is no live-tail invariant: a resumed poll just wants to
   finish the day).
5. `sessions_screen.cpp` discards the `deleteSession` bool. Partial SD
   unlink returns `false`, the overlay hides, the list refreshes, a
   half-deleted session directory is still on disk, and the operator
   sees nothing. Violates CLAUDE.md §3 fail-loud.
6. `"%u files removed"` reads "1 files removed" when a session has a
   single file. Minor copy bug, trivial to fix next to #5.

## Definition of Done

- **Given** a session day file that contains a single NDJSON line
  larger than the handler's current 4 KiB chunk window
- **When** the dashboard opens that day and reaches the long line
- **Then** the long line and every event after it stream to the client
  without the endpoint prematurely signalling EOF

- **Given** the client resumes with an `offset` that lands inside a
  >4 KiB NDJSON line
- **When** `handleApiSessionEvents` runs for that request
- **Then** the handler advances to the next real `\n` across however
  many chunks it takes, instead of returning EOF after one window

- **Given** the operator is viewing a session day in the dashboard
  and has started streaming events
- **When** the operator clicks any other top-level nav tab (Dashboard,
  Handshakes, Captures, Wardriving, Settings)
- **Then** the events poll timer is cancelled within one tick and no
  further `/api/sessions/*/events` requests go out until the operator
  re-enters the Sessions view

- **Given** the operator confirms a session delete
- **When** `SessionStore::deleteSession` returns `false`
- **Then** the overlay hides, a toast surfaces `"Delete failed"` at
  ERROR severity, and the session row is still present in the refreshed
  list (not misleadingly removed from the UI)

- **Given** a session delete that removes exactly one file
- **When** the overlay's status line renders the per-file callback
- **Then** it reads `"1 file removed"`, not `"1 files removed"`;
  counts ≥ 2 keep the plural form

## Design

**#1 and #2 share one fix.** The root cause for both is the same: the
pass-1 "no newline in this window" break and `snapForwardToLineStart`'s
single-shot read both assume a complete NDJSON line fits in one 4 KiB
chunk. The fix is to loop the newline-seek across chunks until either
`\n` is found or a named hard limit is crossed. The handler already has
a `kLimitHardMax = 256 KiB` constant; add `kMaxEventLineBytes = 16 KiB`
(a comfortable 4× today's largest recorder payload, under the 43 KiB
contiguous ceiling) and treat a line longer than that as a corrupt day:
return 500 with a terse log, rather than silently skipping. The 4 KiB
chunk size itself picks up a name (`kEventChunkBytes`) so the reasoning
is auditable at the call sites (CLAUDE.md §3 no magic values).

**#3 and #4** both live in `src/web/dashboard_dev/dashboard.js`. The
poll handle `_eventPoll` is already a field on the view controller;
`switchView` learns to `clearTimeout(this._eventPoll)` and null it on
every tab change, mirroring the existing teardown in `openSession` /
`streamDay`. The 50 ms cadence drops to 300 ms, which at 64 KiB per
chunk gives ~210 KB/s ceiling — still well above a human-paced scroll.
No new DOM, no new state machine.

**#5 and #6** live in `src/ui/screens/sessions_screen.cpp`'s `onConfirm`
lambda. The `deleteSession` call returns a bool; capture it, branch to
either the current reload path or a `ToastManager::show("Delete
failed", ERROR)` + keep-the-row path. `ToastManager` is already in use
on this screen (the stub Open path at line 195). The pluralisation fix
is a one-line branch on `filesRemoved == 1`.

**Heap footprint.** No new allocations. The named `kEventChunkBytes =
4096` is the existing `uint8_t chunk[4096]` stack-local, unchanged.
`kMaxEventLineBytes = 16 * 1024` is a compile-time constant with no
runtime cost. Toast and overlay reuse existing fixed buffers. Net
delta: 0 heap bytes, 0 stack bytes.

**What this slice does NOT do.** No byte-unit scaling on the day
buttons. No keyboard activation on table rows. No live-day indicator.
No empty-state copy pass. No dashboard theme-var pass on the events
`<pre>` colors. No `BusyOverlay::show()` reset redesign. No LoopTask
stack measurement on `handleApiSessionDays`. Those sit in a follow-up
polish slice; this slice fixes the defects that affect correctness or
operator feedback, nothing more (rule-of-three; defer until a second
instance earns the pass).

**Reuse considered.** `ToastManager` already in `sessions_screen.cpp`
at line 195, reused directly. The newline-seek loop pattern is the same
shape as the pass-2 emit loop in the same handler, so the loop body is
a straight copy with a different exit condition; not yet a third
instance, so no helper extraction (CLAUDE.md §3 rule-of-three).

## Verification

- **Native unit:** extend `test/test_server_manager_sessions_events/`
  (or add if absent) with two cases: `oversize_line_passes_through` and
  `resume_offset_inside_oversize_line_advances`. Both feed a synthetic
  day buffer that spans multiple chunks and assert the handler returns
  200 with the expected body bytes and `X-Session-Day-Next-Offset` past
  the long line.
- **Native unit:** extend `test/test_session_store/` (or the nearest
  existing fixture) with `deleteSession_returns_false_on_partial_fail`
  — a fake `SessionIO` that unlinks one file then fails; assert the
  bool propagates and the progress callback saw the one success.
- **On-device verify:** `scripts/0273-verify.md`
  1. Record a session, force one NDJSON line > 4 KiB (synthetic event
     with a long field), confirm the dashboard streams past it.
  2. Reload the dashboard mid-stream and confirm the resumed offset
     paginates past the long line without stalling.
  3. Start streaming a day, switch to Handshakes, confirm Serial shows
     no further `/api/sessions/*/events` hits for that session.
  4. SD-eject mid-delete (or inject a failure path), confirm the toast
     fires and the row persists in the list.
  5. Delete a single-file session, confirm the overlay reads
     `"1 file removed"`.

## As built

(filled in at merge)

## Amendment — 2026-12-14: field-verified on cardputer

Shipped as commit `db1ed65`. All six defects fixed in a single bundle on
the shared surfaces: events handler, dashboard JS, sessions screen.

- Pass-1 and snap-forward in `handleApiSessionEvents` both loop across
  chunk windows; a line longer than `kMaxEventLineBytes` (16 KiB)
  returns 500 rather than silently truncating.
- `kEventChunkBytes` and `kMaxEventLineBytes` named; magic `4096`
  retired at this handler's call sites.
- `switchView` in `dashboard.js` cancels `_eventPoll`; cadence dropped
  from 50 ms to 300 ms.
- `onConfirm` in `sessions_screen.cpp` captures the `deleteSession`
  bool and fires a `ToastType::ERROR` "Delete failed" on false; the
  per-file status branches on `filesRemoved == 1` for correct plural.

Measurements: native 1723/1723 PASS. Cardputer build SUCCESS. All five
on-device verify steps field-passed on cardputer 2026-12-14: oversize
line streams through, resumed mid-oversize offset advances, poll stops
on nav switch, fail toast surfaces on injected delete failure, single
file reads "1 file removed".

