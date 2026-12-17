---
id: '0272'
title: "Indeterminate progress on session delete"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Make a long synchronous destructive action in the UI stop looking frozen,
with session delete as the worked example. Today a confirm in the Sessions
screen fires `SessionStore::delete(id)`, which can take several seconds on
SD (per-day NDJSON unlinks + meta.json unlink + directory remove), and
during that whole window the `ConfirmDialog` sits unchanged with "Yes"
still lit. The operator cannot tell the device from a hung device.

This slice:

1. Adds an **indeterminate mode** to `src/ui/components/progress_bar.*`:
   a sliding segment that animates on each `update()` tick. The existing
   determinate API stays, gated by a bool. One component, two modes, no
   parallel widget (rule-of-three: a sibling "spinner" has no second caller
   yet).
2. Introduces a reusable **BusyOverlay** (name provisional) that composes
   the indeterminate bar with a status line. Kept narrow: title + one
   message line + the bar. Not a dialog with buttons.
3. Rewires the Sessions-screen delete path to cooperatively yield so the
   overlay animates. Pattern: unlink one day file → `yield()` + overlay
   `update()` → unlink the next. The overlay's status line reads "Deleting
   day 2 of 7..." when the day count is known from meta.json, falling back
   to "Deleting session..." when it is not.
4. Folds in the open ledger line "Indeterminate progress for long
   synchronous UI operations (UX sweep)" as the parent audit; this slice
   ships the mechanism, siblings pick up WPA-SEC upload, bulk capture
   delete, scan-result clear, karma log flush, PCAP write-close, SubGHz /
   IR saved-signal delete, each in its own slice.

Related ledger items folded in: the UX sweep line (this slice is its
worked example; the sweep item stays open so sibling screens land).

## Definition of Done

### Scenario 1: operator sees progress during session delete

- **Given** a session with multiple days of NDJSON on SD
- **When** the operator selects Delete on the Sessions-screen confirm
- **Then** the confirm dialog yields to a BusyOverlay within ~1 frame,
  the indeterminate bar visibly animates (segment position changes every
  overlay redraw), and the status line reads "Deleting day N of M..." if
  the day count is known or "Deleting session..." otherwise

### Scenario 2: the overlay is driven by cooperative yields, not a timer

- **Given** the delete loop is running on the main task
- **When** each per-day unlink completes
- **Then** the loop calls `yield()` and the overlay redraws before the
  next unlink starts, so a slow SD does not hide the animation

### Scenario 3: the indeterminate mode does not regress determinate uses

- **Given** an existing caller of `ProgressBar::setProgress(float)`
- **When** that caller runs after this slice
- **Then** the rendered output is pixel-identical to the pre-slice
  snapshot (determinate mode is untouched; the bool defaults to the old
  behaviour)

## Design

### What already exists, what gets reused, what deliberately does not

Searched for:

- `src/ui/components/progress_bar.*` — exists, determinate only. Reused:
  this slice extends it rather than adding a sibling. The rule-of-three
  point is explicit: no second caller wants a plain spinner today, so we
  do not pre-build one.
- `src/ui/components/confirm_dialog.*` — exists. **Deliberately not
  reused as the busy surface**: ConfirmDialog is single-purpose
  (Y/N prompt), growing a third "working" state would couple two
  responsibilities. BusyOverlay is a new, narrow component.
- `yield()` / `vTaskDelay(0)` — the Arduino / FreeRTOS idiom already used
  elsewhere in the firmware (e.g. handshake capture, scanner). Reused.
- `SessionStore::delete(id)` — exists; today it is a single blocking
  call. This slice splits it into an iterator (`deleteNextStep()`) the
  screen drives, so the overlay sits in the screen, not in the store.

### Indeterminate rendering

The sliding segment is ~25% of the bar's inner width, position advances
by one step per overlay redraw, wraps at the right edge back to the left.
Step size picked so a full traversal takes ~800 ms at the overlay's
redraw cadence (~40 ms per `update()`). The animation parameters live as
`constexpr` in the component; no magic values at the call site.

No tween, no easing: a cardputer frame is 240 px wide and the human eye
cannot pick out a linear vs. eased segment at this size. KISS.

### Heap footprint

Trivial. The indeterminate mode is a bool, a position byte, and a step
constant on the existing ProgressBar instance (~4 B added). BusyOverlay
is a small screen-stack-allocated struct (~200 B: title + status line
char buffers + the owned ProgressBar). No dynamic allocation. No
contiguous-slab ask. Falls below the ADR-0246 §3.5 "non-trivial"
threshold; recorded here for form.

### Status line

Char-array (`char statusLine[48]`) following the "char arrays over
String in hot paths" rule. Updated via `snprintf` once per unlink step.
No per-frame formatting.

### What this slice does NOT do

- Does not generalize to every long op. The ledger UX-sweep line tracks
  the sibling screens; each lands in its own slice.
- Does not switch the delete to a FreeRTOS task. Cooperative yielding
  on the main task is enough at the measured latency; a background task
  would add synchronization surface for no visible user win.
- Does not touch the destructive-action verb table (CLAUDE.md "UI copy:
  destructive-action verbs"). Delete remains "Delete".

## Verification

Native tests in `test/test_progress_bar_indeterminate/` (new):

- `test_indeterminate_mode_advances_position_each_tick`
- `test_indeterminate_mode_wraps_at_right_edge`
- `test_determinate_mode_unchanged_after_setProgress`
- `test_indeterminate_step_constant_bounds`

Session delete iterator in `test/test_session_store_delete_steps/` (new):

- `test_delete_iterator_reports_total_day_count_up_front`
- `test_delete_iterator_each_step_removes_one_file`
- `test_delete_iterator_last_step_removes_meta_and_dir`
- `test_delete_iterator_idempotent_on_missing_file`

On-device hardware verify (run during the fresh multi-event-type
engagement test that is driving this epic):

1. Create a session, log several event types across two calendar days
   (force a day roll).
2. Stop the session, confirm Delete from the Sessions screen.
3. Observe the BusyOverlay appears within ~1 frame, the indeterminate
   bar animates visibly, the status line counts days.
4. Confirm the session is gone from the list on return.
5. Pull the SD, verify `/adversary/sessions/<id>/` is removed.

## As built

(Filled in at merge.)
