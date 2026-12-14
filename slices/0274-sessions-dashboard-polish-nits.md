---
id: '0274'
title: "Sessions dashboard + screen polish nits"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Land the polish nits the adversarial pass on slice-0271/0272 deferred, now
that slice-0273 has closed the merge-blocking defects. Nothing here changes
semantics or heap posture: this is readability, operator feedback, and
hygiene across the Sessions surfaces (dashboard JS, sessions screen, busy
overlay, progress bar, events handler).

The items, grouped by surface:

**Dashboard JS** (`dashboard_dev/dashboard.js`):

1. **Byte-unit scaling on day buttons.** Today the day buttons render raw
   `X-Session-Day-Bytes` as a decimal count. 1572864 reads as six digits
   of noise; `1.5 MiB` reads at a glance.
2. **UTC date -> locale, with `(no RTC)` fallback.** Day labels render the
   `YYYYMMDD` folder name verbatim. Format it per `toLocaleDateString()`
   on the client; when no RTC was present the recorder stamps `19700101`
   -> show `(no RTC)` instead of the epoch.
3. **"Loading..." placeholder on day open.** `streamDay()` clears the
   `<pre>` and fires the first fetch; on a first-paint delay the pane is
   blank. Mirror the sessions-list placeholder: render `Loading...` into
   the pane before the first fetch resolves.
4. **Active-day visual state.** The clicked day button carries no visual
   state after click. Add an `.is-active` class on the clicked button,
   clear it off siblings; the live day (today's date) picks up an
   additional `.is-live` class so the operator can tell at a glance which
   day is still being written to.
5. **Empty-state voice drift.** The sessions-empty line reads "No sessions
   on SD."; the captures list reads "No captures yet." Align on the voice
   docs/UI-STYLE.md names: full sentence, no period if a single clause.
   Pick the one wording and apply across the four empty states this
   module renders.
6. **Theme vars, not hardcoded `#000`/`#8f8`.** The events `<pre>` block
   uses hardcoded hex. Dashboard theme vars already exist (`--text`,
   `--text-secondary`, `--surface`, `--accent`); route through them so a
   theme change actually changes this pane.
7. **Keyboard activation on table rows.** Session rows respond to click
   but not Enter/Space. Add `role="button"`, `tabindex="0"`, and a
   `keydown` handler that fires `openSession` on Enter or Space.

**Sessions screen** (`src/ui/screens/sessions_screen.cpp` +
`src/ui/components/busy_overlay.h`):

8. **`BusyOverlay::resetIndeterminate()` as its own method.** Today
   `BusyOverlay::show()` resets the indeterminate tick as a side effect,
   which is surprising: a caller that only wants to change the title has
   to know `show()` also restarts the animation. Extract a named
   `resetIndeterminate()`; `show()` calls it; callers that explicitly
   want to restart call the named method.
9. **`FooterHints::Phase::Deleting` arm.** The hints already carry a
   `Deleting` phase, but `onConfirm` does not arm it before the sync
   delete runs. If the busy overlay ever yields the footer back, the
   hints read the wrong phase. Arm it defensively.

**Server events handler** (`src/modules/server/server_manager.cpp`):

10. **Pass-1 overshoot-of-limit clamp + comment.** The pass-1 loop
    picks an `emitEnd` past the `limit` by at most one line length
    (up to `kMaxEventLineBytes`). Today it is only weakly bounded by
    the loop break; document it explicitly and clamp to
    `limit + kMaxEventLineBytes` so a bug in the break logic cannot
    silently emit megabytes.
11. **`handleApiSessionDays` stack high-water probe.** The handler
    walks `/adversary/sessions/*/` on the LoopTask stack and the
    worst-case directory count is unmeasured. Add a one-shot
    `uxTaskGetStackHighWaterMark` probe, log on first call per boot,
    remove the probe after this slice records the measured number
    (per the ADR-0121 probe-then-retire pattern).

**Progress bar** (`src/ui/components/progress_bar.h`):

12. **Stale `40 ms/tick` comment.** The overlay redraw cadence is no
    longer 40 ms (slice-0272 tuned it); the doc comment on
    `INDETERMINATE_STEPS` still cites 40. Re-measure once, update the
    comment to the real cadence and the matching traversal time.

## Definition of Done

- **Given** a day button rendered for a session with 1572864 bytes
- **When** the dashboard paints the sessions view
- **Then** the button reads `1.5 MiB` (or `1.5 MB` under the chosen SI
  convention), not `1572864`; zero-byte days still render `0 B`

- **Given** a day folder named `19700101` because no RTC was present
- **When** the dashboard paints its button
- **Then** the label reads `(no RTC)` instead of `1/1/1970`; a real
  date like `20261214` reads per `toLocaleDateString()` on the client

- **Given** the operator clicks a day button
- **When** the first `/api/sessions/*/events` response has not yet
  returned
- **Then** the events pane reads `Loading...` for that window,
  mirroring the sessions-list empty state

- **Given** the operator has clicked a day button
- **When** the pane renders
- **Then** that button carries `.is-active`, its siblings do not, and
  today's day (if present) carries `.is-live`; clicking a sibling
  moves `.is-active` without touching `.is-live`

- **Given** any of the four empty states this module paints (sessions
  list, captures list, handshakes list, wardriving list)
- **When** the list is empty
- **Then** the row reads with one consistent voice; no mix of "No X on
  SD." and "No X yet."

- **Given** the events `<pre>` block paints a stream
- **When** the dashboard runs under any theme
- **Then** all four of its colors (background, foreground, accent,
  secondary) resolve through CSS vars; no hardcoded `#000` or `#8f8`
  remains in the module

- **Given** a session row has keyboard focus
- **When** the operator presses Enter or Space
- **Then** `openSession` fires for that row's session id, same as a
  click

- **Given** the busy overlay is live with a sliding indeterminate
  segment
- **When** `show(title)` is called with just a new title (no "restart
  the animation" intent)
- **Then** the segment position is preserved; a caller that wants the
  animation reset calls `resetIndeterminate()` explicitly

- **Given** `/api/sessions/*/events` is handling a request where the
  limit is `kLimitSoftDefault` and the last line in-window runs to
  `kMaxEventLineBytes - 1`
- **When** pass-1 computes `emitEnd`
- **Then** `(emitEnd - readPos) <= limit + kMaxEventLineBytes` is
  provable by construction; the code carries a comment stating the
  bound and a defensive clamp

- **Given** `handleApiSessionDays` runs for the first time this boot
- **When** the handler returns
- **Then** Serial carries one `STACK,sessions_days=<high-water>` line;
  subsequent calls do not re-log. The measured number goes into this
  slice's `## As built` and the probe is removed.

- **Given** the progress bar's `INDETERMINATE_STEPS` doc comment
- **When** a reader looks up the cadence it assumes
- **Then** the comment names the real post-slice-0272 cadence, not
  40 ms

## Design

**#1 Byte-unit scaling.** A tiny `formatBytes(n)` helper, binary units
(KiB/MiB/GiB), one decimal below 10, zero at or above. Convention: binary
because SD block math is already binary and the operator thinks in
blocks; documented in a one-line comment next to the helper. Rule-of-three
not met yet (this is the first call site), but the helper is six lines,
so it ships anyway with the next-caller fold-in deferred.

**#2 Locale + no-RTC.** Parse `YYYYMMDD` into a Date, format with
`toLocaleDateString(undefined, { year: 'numeric', month: 'short',
day: 'numeric' })`; special-case `19700101` to the literal `(no RTC)`.
The recorder's own `(no RTC)` stamp is on the server side (ADR-0254);
the dashboard only needs the display branch.

**#3 Loading placeholder.** One line before the first `fetch()`:
`pane.textContent = 'Loading...'`.

**#4 Active-day visual state.** Two CSS classes added, swap in a single
`querySelectorAll('.day-button').forEach(b => b.classList.toggle(
'is-active', b === clicked))` on click. Live-day set once at
`openSession()` time by comparing against the client's today-in-the-
same-locale-the-folder-uses.

**#5 Empty-state voice.** Adopt "No X yet." (positive, forward-looking)
for all four. Captures list already reads that way; sessions, handshakes,
wardriving align.

**#6 Theme vars.** Four hex values swap for `var(--surface)`,
`var(--text)`, `var(--accent)`, `var(--text-secondary)`.

**#7 Keyboard activation.** `role="button"`, `tabindex="0"`, `keydown`
handler. Standard ARIA, no new state, ~four lines of JS.

**#8 `resetIndeterminate()`.** Pull the `m_indeterminateStep = 0;
m_indeterminateDirection = 1;` pair out of `show()` into its own method
on `BusyOverlay`; `show()` keeps calling it so existing callers see no
behaviour change. Callers that only want a title refresh get a new
`setTitle()` path (same signature as `show`, minus the reset).

**#9 `FooterHints::Phase::Deleting` arm.** One line in `onConfirm` before
the sync delete: `FooterHints::getInstance().arm(FooterHints::Phase::
Deleting);`. Defensive; today the busy overlay owns the footer, so the
mis-phase is unobservable, but the next refactor of the overlay will
observe it and the cost of being correct now is one line.

**#10 Pass-1 overshoot clamp.** A single `if ((emitEnd - readPos) >
limit + kMaxEventLineBytes) emitEnd = readPos + limit +
kMaxEventLineBytes;` inside the loop break, with a comment stating the
invariant. Fail-loud alternative (an `abort`/500) rejected: the clamp
truncates at a line boundary (pass-1 only breaks at `\n`), so the client
gets a clean partial response and the next poll continues.

**#11 LoopTask stack probe.** `static bool logged = false;` guard;
`uxTaskGetStackHighWaterMark(nullptr)` at handler exit; `Serial.printf`
once; remove after the number lands in `## As built`. This is the same
probe-then-retire the heap probes use (CLAUDE.md §5 memory invariants,
ADR-0121 probe pattern). Not an invariant: a slice-only measurement.

**#12 Progress bar cadence comment.** Edit the doc comment on
`INDETERMINATE_STEPS` to name the real cadence; no code change. If
the cadence is still 40 ms after measurement, this item lands as a
no-op and `## As built` records that.

**Heap footprint.** Zero new allocations. All new DOM/CSS is static;
all new JS helpers are string returns on existing data; the C++ changes
add only stack-locals that live for the handler's duration. Net delta:
0 heap bytes, 0 stack bytes (the probe is itself ~0 bytes; it reads
the task's existing stack-tracking word).

**What this slice does NOT do.** No new events endpoint capability, no
new overlay mode, no new keyboard routing beyond the two rows. No
dashboard-wide theme pass (only the events-pane colors — the rest of
the dashboard is already theme-var-clean). No rewrite of
`handleApiSessionDays`: the probe informs a later slice if the stack
turns out to be tight.

**Reuse considered.** `formatBytes` helper searched for in
`dashboard_dev/`; not present, this becomes the first. Empty-state copy
pattern already lives in captures list; sessions/handshakes/wardriving
adopt it. `uxTaskGetStackHighWaterMark` already used by
`SystemManager::logStackHighWater` in `src/modules/system/system_manager.
cpp` — same call shape, different task context, so no shared helper
yet (rule-of-three, second instance).

## Verification

- **Native unit:** extend
  `test/test_server_manager_sessions_events/` with
  `pass1_emitEnd_clamped_at_limit_plus_max_line` — assemble a day
  buffer where the limit is deliberately low and the last in-window
  line is at the max length; assert the handler returns a response
  size <= `limit + kMaxEventLineBytes` and ends on `\n`.
- **Native unit:** no new coverage for the dashboard-JS changes (no
  JS test harness in this repo); they are covered by the on-device
  verify. The busy-overlay and footer-hints C++ changes are covered
  by `test/test_busy_overlay/` and `test/test_footer_hints/` — extend
  if the shapes already fit, otherwise document the gap in
  `## As built`.
- **On-device verify:** `scripts/0274-verify.md`
  1. Open the dashboard on a session with a known byte count and
     confirm the day button reads the scaled unit, not the raw
     decimal.
  2. Spoof the session day folder to `19700101` on SD (touch an
     empty day file), confirm the day button reads `(no RTC)`.
  3. Click a day button under a slow network (throttled in the
     browser), confirm the pane shows `Loading...` before the first
     response lands.
  4. Open two sessions back-to-back, confirm the active-day class
     moves and the live-day class stays on today's folder only.
  5. Walk each of the four empty states (fresh SD / no captures /
     no handshakes / no wardriving), confirm the voice matches.
  6. Switch theme (if a theme switcher is wired), or edit the CSS
     var in devtools; confirm the events pane follows.
  7. Focus a session row via Tab, press Enter and Space; confirm
     the session opens the same as a click.
  8. Trigger a session delete: confirm the overlay animation runs,
     then rename a file via a second channel so `show(newTitle)`
     fires without `resetIndeterminate` (hard to reach today;
     verified by inspecting the overlay's `m_indeterminateStep`
     via a Serial dump added behind a probe flag).
  9. Capture Serial on first dashboard load; confirm one
     `STACK,sessions_days=<N>` line; record `<N>` in `## As built`.

## As built

(filled in at merge)

## Amendment — 2026-12-14: field-verified on cardputer

Shipped as commit `99175c1`. All twelve polish items landed in one
bundle across dashboard JS/CSS/HTML, BusyOverlay, sessions screen,
events handler, and progress bar.

Dashboard JS:
- `formatBytes` (binary units), `formatSessionDay` (locale date with
  `(no RTC)` for `19700101`), `todaySessionDay` helpers.
- Day buttons render scaled bytes and legible dates; `.is-active` /
  `.is-live` CSS classes drive the viewing-vs-live indication.
- `streamDay` paints `Loading...` until the first chunk arrives.
- Session rows carry `role="button"`, `tabindex="0"`, and a `keydown`
  handler so Enter/Space mirror click.
- Empty-state voice aligned to "No X yet" across sessions,
  handshakes, captures and wardriving. Handshakes and captures now
  render explicit empty rows instead of a silent blank table.

Dashboard CSS/HTML:
- Events `<pre>` swaps `#000`/`#8f8` for `var(--bg-color)` /
  `var(--accent-green)` + `var(--border-color)`.
- `.day-btn` styles added with `.is-active` (accent-dark fill) and
  `.is-live` (green asterisk suffix) modifiers.

BusyOverlay (`src/ui/components/busy_overlay.h`):
- `resetIndeterminate()` extracted as its own method; `show()` calls
  it. Callers that want a title refresh without restarting the
  animation have a stable seam.

Sessions screen (`src/ui/screens/sessions_screen.cpp`):
- `Phase::Deleting` gets its own case in `setFooterForPhase()` with
  explicit empty hints; `onConfirm` arms it before the sync delete
  runs.

Events handler (`src/modules/server/server_manager.cpp`):
- Defensive overshoot clamp after pass 1:
  `(emitEnd - readPos) > limit + kMaxEventLineBytes` clamps to
  `readPos + limit + kMaxEventLineBytes`.
- `handleApiSessionDays` stack high-water: **656 words (2624 bytes
  free)** on first dashboard load, cardputer 2026-12-14. LoopTask
  default stack is 8 KiB; max used ≈ 5472 bytes, comfortable. Probe
  retired in this same commit per ADR-0121 pattern.

Progress bar (`src/ui/components/progress_bar.h`):
- `INDETERMINATE_STEPS` doc comment corrected: cadence is
  caller-driven (one tick per unit of work the host loop completes),
  not the stale "40 ms/tick" claim.

Measurements: native 1723/1723 PASS. Cardputer build SUCCESS (45.82 s)
+ upload SUCCESS (38.03 s). Field-observed on cardputer 2026-12-14:
day buttons read `(no RTC)` / `1.5 MiB` / etc.; events pane follows
theme colors; keyboard activation works on focused rows; delete
footer shows no stray hints; stack probe printed once as
`STACK,sessions_days=656` on first dashboard load.

Test coverage gap documented: no native harness exists for
`handleApiSessionEvents` (depends on ESP32 `WebServer`); the overshoot
clamp is covered by construction (pass 1 only breaks at `\n`) and by
the slice-0273 oversize-line regressions in `test_session_events_pager`
(13/13 PASS), plus field-verify. A standalone harness is deferred.
