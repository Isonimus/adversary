---
id: '0261'
title: "Scope-override wiring for Handshake manual-mode start"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Complete the ADR-0258 rollout. Add the scope-override gate to the Handshake screen's
Manual-mode start path (the Auto Hunt path already runs a per-candidate pre-gate from
slice-0256, which stays untouched). The Karma screen is explicitly out of scope: it has
no target identity to gate on, per the ADR-0258 amendment.

## Definition of Done

- **Given** the Handshake screen is in Manual mode with a target picked, and a scope
  table loaded that does NOT match the target
- **When** the operator presses ENTER on the START row
- **Then** the shared ConfirmDialog appears with the ADR-0258 copy (`TARGET OUT OF
  SCOPE. Proceed anyway?` + SSID/BSSID/`This will be logged.`)

- **Given** that dialog is visible
- **When** the operator confirms
- **Then** exactly one `SCOPE_OVERRIDE` fires with `reason =
  "manual_handshake_start"`, `kind = 1`, matching SSID/BSSID/channel, and
  `startCapture()` runs

- **Given** the operator is in Auto Hunt mode
- **When** START is pressed
- **Then** no prompt appears and `startCapture()` runs immediately (the slice-0256
  per-candidate pre-gate still filters out-of-scope targets silently)

- **Given** no scope is loaded, or the target is in scope
- **When** Manual START is pressed
- **Then** `startCapture()` runs immediately, no event fires

## Design

**Footprint.** One extra `ui::ConfirmDialog` on `HandshakeScreen`; handshake_screen
already instances one `confirmDialog_` for delete-capture — this adds a second named
`scopeOverrideDialog_` so the two states are independent (a delete prompt and a scope
prompt don't share a visible slot). ~400 B on the singleton stack. Zero heap.
Contiguous ask: none.

**Routing.** The existing Activate case at line 427 reads:

```cpp
case ui::ConfigKeyAction::Activate:  // ENTER on START
    if (isAutoHunt() || hasTarget_) startCapture();
```

Introduce `requestStartCapture()`. For Auto Hunt, delegate straight to `startCapture()`
(Auto Hunt has no single-target BSSID to gate on — it batches candidates via the
per-scan filter in `selectNextTarget`). For Manual with a target, run
`session::evaluateScopeGate(targetSsid_, targetBssid_, targetChannel_)`; on Allowed,
`startCapture()`; on NeedsPrompt, configure and show the dialog with onConfirm =
publish + startCapture, onCancel = redraw only.

**Input + render.** The scope-override dialog slots in alongside the existing
`confirmDialog_` modal: while visible it owns input and is drawn last.

**Reuse.** `session::evaluateScopeGate`, `session::publishScopeOverride`, and
`ui::ConfirmDialog` reused verbatim. `publishScopeRejected` (also reused by this
screen's autohunt path) stays unchanged.

## Verification

Build on cardputer; helper remains covered by `test_scope_pub`. The handshake screen's
Auto Hunt path already has native and on-device verification for its pre-gate
(slice-0256); Manual-mode operator verification joins the other screens on the
ADR-0246 verification queue.

## As built

Shipped as designed. `HandshakeScreen` gained `scopeOverrideDialog_` (second named
`ConfirmDialog`, independent from the existing `confirmDialog_` used for delete).
`requestStartCapture()` wraps the Activate case: Auto Hunt → straight through to
`startCapture()`; Manual with a target → evaluate gate; on NeedsPrompt, show the
dialog with onConfirm = publish `log.scope.override` (reason =
`manual_handshake_start`) + `startCapture()`. Input/render ordering mirrors deauth +
evil_twin. Cardputer build: RAM 24.0% (78768 B, unchanged); Flash 81.0% (2707927 B,
+500 B vs slice-0260). 6/6 `test_scope_pub` still green.
