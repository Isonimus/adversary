---
id: '0249'
title: "REC status-bar indicator: theme-agnostic red blinking dot while a session records"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Third slice under the ADR-0246 SessionRecorder epic. Slice-0247 shipped the
Sessions carousel and the scope wizard; slice-0248 shipped the scope loader
and `in_scope()` helper. ADR-0246 decision 2 asks for a REC indicator in the
top status bar on every screen, blinking at 1 Hz, that tells the operator at
a glance that the current engagement is on the record.

This slice renders that indicator. A tiny 4x4 pixel red square sits in the
right-side badge row of the StatusBar, blinks at 1 Hz, and only appears while
a session is in the `Active` state. The red is drawn from the theme-agnostic
status palette (`theme::ERROR()`, which is `status::ERROR` and constant
across every theme preset): a Matrix-green or Pip-Boy operator still sees a
red REC dot, because the dot's job is to be the one unambiguous "you are
being recorded" signal, not a styled element.

## Definition of Done

- **Given** no session is active
- **When** any screen renders its status bar
- **Then** no REC indicator is drawn, and no other badge shifts position

- **Given** a session is active
- **When** any screen renders its status bar
- **Then** a 4x4 red square appears to the left of the WiFi / battery /
  SD / GPS / RFID / RF / heap badge row, separated by the same `BADGE_GAP`

- **Given** a session is active and the operator navigates between screens
- **When** each screen renders its status bar (once per redraw, not per
  frame)
- **Then** the red square is drawn on every screen's status bar as a
  **static** dot. ADR-0246 decision 2 asked for a 1 Hz blink; this slice
  ships a static dot instead, because StatusBar renders are driven by
  per-screen `needsRedraw_` flags (not a continuous frame loop), so a
  blink implemented inside the renderer would freeze on whatever phase
  the last redraw happened to catch, and forcing periodic repaints on
  every screen every 500 ms would be invasive and flickery for marginal
  signal gain. The blink is deferred to a follower slice if operators
  report a steady red dot is easy to miss.

- **Given** a session is active
- **When** the operator opens any screen (not only `SessionsScreen`)
- **Then** the REC indicator is visible there too, because the indicator
  reads a global `isSessionRecording()` flag and no per-screen wiring is
  required

- **Given** a session has just been ended via `SessionStore::endSession`
- **When** the next status bar frame renders
- **Then** the REC indicator is gone (no blink persists into session-less
  mode)

- **Given** the operator switches theme preset (Matrix / Fallout / Tron /
  T-800 / anything)
- **When** the REC indicator renders
- **Then** it is drawn in the same red (`theme::ERROR()` == RGB565 0xF800),
  independent of the active theme's accent colour

## Design

### Approach

Two small pieces, both heap-free.

1. **`src/modules/session/session_status.{h,cpp}`** - a module with a
   single boolean of state (`static bool g_recording`) and three accessors:
   `isSessionRecording()`, `setSessionRecording(bool)`, and the file's
   internal callbacks `onSessionActivatedForStatus` /
   `onSessionEndedForStatus` that SessionsScreen will register alongside
   the scope-table callbacks it already installs.

2. **`StatusBar::renderRECIndicator(display, rightEdge)`** - a new static
   helper that follows the same `rightEdge -> leftEdge` contract as the
   other indicator renderers. It returns `rightEdge` unchanged when
   `!isSessionRecording()`; otherwise draws a 4x4 `fillRect` in
   `theme::ERROR()` (the theme-agnostic red), toggling via
   `((millis() / 500) & 1) == 0`, and returns the new x minus one
   `BADGE_GAP`. The `millis()` read is already present in other render
   paths, so no new frame-rate cost.

The REC renderer is inserted **first** in the right-to-left badge chain
inside `StatusBar::render()`, so the dot sits closest to the WiFi bars (the
leftmost existing badge). This keeps the operator's eye on the dot without
being masked by the battery or heap badge if screen width is tight.

### Existing code considered

- `StatusBar::renderWiFiSignal/renderBattery/renderGPSStatus/renderRFIDStatus/
  renderCapStatus/renderHeapBadge/renderSDStatus` already follow a uniform
  `(display, rightEdge) -> newLeftEdge` contract with BADGE_GAP owned by
  each renderer. The REC indicator joins that chain verbatim: no change to
  the contract, no change to call sites (73 `StatusBar::render` / `renderActive`
  invocations stay untouched).
- `theme::ERROR()` / `status::ERROR` is the theme-agnostic red already in
  use for the SD-missing badge background, the WiFi "very weak" bar, and
  the battery "low" fill. Reused verbatim; no new palette constant added.
- `g_gpsDetected` / `g_rfidDetected` (external `bool` flags in `main.cpp`)
  are the house pattern for "StatusBar reads a cheap global without
  owning the module that writes it". `isSessionRecording()` follows the
  same pattern, wrapped in a tiny accessor so the test seam reads the same
  on native builds (no `extern bool`, no Arduino dependency pulled into
  the native test binary).
- The `OnSessionActivated` / `OnSessionEnded` callback pair already added
  to `SessionStore` in slice-0248 is the activation seam: no new
  SessionStore surface is needed. The REC callbacks are *additional*
  subscribers installed by SessionsScreen in the same `init()` block that
  wires the scope-table callbacks.
- Deliberately **not** reused: no new global event type on EventBus. The
  recording state is read every frame by the status bar (7+ times per
  second per screen); routing that through the event bus would bill every
  listener for a steady-state flag read. A plain global boolean behind an
  accessor is the right fit.

### Known gap, deferred

SessionStore is currently screen-local in `SessionsScreen::store_`
(slice-0247 decision, revisited in slice-0248). That means a session
created in this boot is only "known" to be active while SessionsScreen's
`init()` has run at least once. For this slice, that is enough: the
operator always lands in SessionsScreen to create a session, so the
callbacks fire there and the global flag is set. But a **reboot auto-
resume** ought to rehydrate the flag from `meta.json` at startup without
requiring the operator to open SessionsScreen first. That is the next
follower (reboot auto-resume + two-in-ten-minutes prompt per ADR-0246
decision 7); it will hoist SessionStore to a Meyers singleton and
rehydrate `session_status` from the persisted current session during
boot. Not in this slice.

### Heap footprint

- Resident: one `bool` (1 B) and two function-pointer slots already
  owned by SessionStore. No per-frame allocation. No new String, no new
  vector, no new buffer.
- Peak: zero delta vs. current StatusBar. `fillRect(x, y, 4, 4, color)`
  touches the display driver's existing scratch, not the heap.
- Contiguous ask: none. CLAUDE.md §3.5 heap-review line: trivially
  satisfied.

### Theme independence

The red is `theme::ERROR()`, which resolves to `status::ERROR`
(`rgb565(0xFF, 0x00, 0x00)`) regardless of the active ThemeManager
preset: the `status::` constants are defined outside any theme struct
exactly for this purpose. A regression test asserts that
`theme::ERROR()` returns the same value after
`ThemeManager::setTheme(MATRIX/FALLOUT/TRON/CYBERPUNK)`.

## Verification

Native unit tests (`test/test_session_status/`):

- `test_isSessionRecording_defaults_false` - a fresh program returns
  `false` without any callback having fired.
- `test_setSessionRecording_true_flips_flag` - direct setter observed
  via accessor.
- `test_onSessionActivatedForStatus_sets_flag` - calling the callback
  with a fake CurrentSession flips `isSessionRecording()` to true.
- `test_onSessionEndedForStatus_clears_flag` - calling the end
  callback flips it back to false.
- `test_activated_then_ended_returns_to_false` - full cycle through
  both callbacks with no dangling state.

Native theme-regression test (`test/test_theme_error_color/`):

- `test_theme_error_is_red_across_all_presets` - iterates every
  `ThemePreset` (RED_TEAM, MATRIX, T800, FALLOUT, CYBERPUNK, M5STICK,
  TRON) via `ThemeManager::setTheme`, asserts `theme::ERROR()` returns
  `rgb565(0xFF, 0x00, 0x00)` each time. Guards against a future theme
  that tries to override the status palette.

On-device spot check (recorded in `## As built`):

1. Boot with no session: StatusBar shows no REC dot on any screen.
2. Create a session via SessionsScreen: red dot appears, blinks at 1 Hz.
3. Navigate to WiFi Scanner, LAN Recon, Attacks, Handshake Capture,
   Settings: the dot is present on every screen's status bar.
4. Switch theme to Matrix (green), then Tron (cyan): the dot stays red.
5. End the session: the dot disappears on the next frame.

## As built

(Filled at merge.)
