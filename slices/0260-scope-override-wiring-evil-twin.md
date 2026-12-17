---
id: '0260'
title: "Scope-override wiring for Evil Twin screen"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Extend the ADR-0258 override gate to the Evil Twin manual-start path, routing every
`startWithConfig()` through `session::evaluateScopeGate` and publishing
`log.scope.override` with `reason = "manual_evil_twin_start"` on operator accept.
Mirrors slice-0259's deauth wiring; same helper, same prompt copy, no new primitives.

## Definition of Done

- **Given** a scope table loaded with one BSSID that does NOT match the configured
  twin target
- **When** the operator presses ENTER on the terminal START TWIN row
- **Then** the shared ConfirmDialog appears with `TARGET OUT OF SCOPE. Proceed anyway?`
  and detail lines naming SSID, BSSID, and "This will be logged."

- **Given** that dialog is visible
- **When** the operator confirms
- **Then** exactly one `SCOPE_OVERRIDE` event fires with `reason = "manual_evil_twin_start"`,
  `kind = 1 (Bssid)`, matching SSID/BSSID/channel, and `startWithConfig` proceeds

- **Given** that dialog is visible
- **When** the operator cancels
- **Then** no event fires, the attack does not start, screen stays in CONFIG

- **Given** the scope table is empty or matches the target
- **When** the operator presses ENTER on START TWIN
- **Then** the attack starts immediately with no prompt and no event

## Design

**Footprint.** One extra `ui::ConfirmDialog` on `EvilTwinScreen` (~400 B stack of the
screen singleton, already paid for in sibling screens). Zero heap. Contiguous ask: none.

**Target identity extraction.** `startWithConfig` already computes `ssid` (fixed vs.
scanner-picked) at the top of the function; the scope gate check hooks in at that
point. For the BSSID, `attack::EvilTwin` gains a public `getTargetBSSID()` accessor
(symmetry with the existing `getTargetSSID` / `getTargetChannel`). When the operator
chose Fixed SSID, the twin uses a synthetic BSSID (DEADBEEFCAFE) which will never
match a real-scope BSSID; the gate still succeeds through the SSID-match path, which
is what an operator scoped by SSID expects.

**Refactor shape.** Split `startWithConfig` into two:
- `startWithConfig()` (public) — validates SSID, extracts identity, runs the gate; on
  Allowed, calls `finalizeStart()` straight through; on NeedsPrompt, configures +
  shows `scopeOverrideDialog_` and returns false.
- `finalizeStart()` (private) — the existing body from the point after the SSID
  check; unchanged.

The dialog's `onConfirm` calls `publishScopeOverride(..., "manual_evil_twin_start")`
followed by `finalizeStart()`. `onCancel` leaves the screen in CONFIG.

**Input + render ordering.** The dialog overlay slots in alongside the existing
`clientActionMenu_` modal gate: while visible, it owns input before anything else;
render is drawn last so it overlays every CONFIG row.

**Reuse / did not reuse.** Reuses `session::evaluateScopeGate` /
`publishScopeOverride` (slice-0259) verbatim and `ui::ConfirmDialog` (slice-0085).
Did not reuse the `ActionMenu` because the choice is binary (proceed / cancel), which
is exactly the `ConfirmDialog` niche.

## Verification

No new native tests this slice: the helper is covered by `test_scope_pub` (slice-0259)
and the Evil Twin wiring is a trivial captureless-lambda chain through the helper,
same shape as deauth. Build verification on cardputer confirms the integration
compiles; on-device operator verification is tracked as an ADR-0246 item.

## As built

Shipped as designed. `attack::EvilTwin` gained `getTargetBSSID()` + `hasTargetBSSID()`
getters (symmetry with the existing SSID/channel accessors). `EvilTwinScreen` split
`startWithConfig` into a gate front-half + a `finalizeStart` body; the dialog overlay
drops in alongside `clientActionMenu_` for both input ownership and render order. The
onConfirm lambda captures `(ssid, bssid, channel)` by value so the async accept
publishes the gated identity, not whatever the screen fields hold at that moment.
Native tests: 6/6 in `test_scope_pub` (helper unchanged, no new tests this slice per
Verification). Cardputer build: RAM 24.0% (78768 B, unchanged); Flash 81.0% (2707427 B,
+1644 B vs slice-0259).
