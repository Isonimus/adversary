---
id: '0263'
title: "SessionRecorder epic correctness fixes (adversarial-review Tier 1)"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Close three epic-introduced correctness defects surfaced by the 2026-12-13 adversarial
review (LEDGER section "ADR-0246 SessionRecorder epic — adversarial review 2026-12-13"):

1. `SessionStore::deleteSession` of the currently active session skips `onEnded_`.
2. Scope-override dialog's `onConfirm` lambdas capture target fields by reference.
3. Evil Twin fixed-SSID mode uses a hardcoded synthetic BSSID in both the gate and
   the dialog.

## Definition of Done

- **Given** the operator has an active session with a scope CSV loaded and a
  handshake pending in the capture registry
- **When** they delete the active session from SessionsScreen
- **Then** `onEnded_()` fires before `onDeleted_()`: SessionRecorder emits
  `session.end`, drops its writer, `ScopeTable` clears, and
  `CaptureRegistry::activeSessionTag_` is cleared before `clearSessionTag(id)`
  runs against the manifest

- **Given** the scope-override dialog is visible on deauth or handshake
- **When** the operator confirms the override
- **Then** the `SCOPE_OVERRIDE` event carries the SSID/BSSID/channel values that
  were current at show-time, regardless of any mutation to the screen fields
  between show and accept (snapshotted by value in the lambda)

- **Given** the operator is on EvilTwinScreen in Fixed-SSID mode
- **When** they press START TWIN and the configured SSID is out of scope
- **Then** `evaluateScopeGate` is called with `kind=Ssid` only (no synthetic
  BSSID is checked against the scope table) and the dialog body shows
  `BSSID: (fixed-SSID mode, no BSSID)` instead of a fake 6-byte value

- **Given** an operator scope CSV happens to contain the sentinel
  `DE:AD:BE:EF:CA:FE`
- **When** Fixed-SSID evil twin starts with any SSID out of that scope
- **Then** the gate does NOT silently pass (previous behavior); it still
  prompts if the SSID doesn't match

## Design

**Footprint.** Zero heap. Fix 1 adds one callback invocation. Fix 2 copies 33+6+1
= ~40 B of stack per lambda capture (vs. the current 8 B `this` capture). Fix 3
removes a hardcoded 6-byte array and introduces a `ScopeGateResult` return that
carries the gate shape (SSID-only vs. BSSID-and-SSID). No union changes. Contiguous
ask: none.

**Fix 1 (deleteSession cascade).** In `SessionStore::deleteSession`, when
`wasCurrent` is true, invoke `onEnded_()` AFTER the backend remove succeeds and
BEFORE clearing `hasCurrent_` + resetting `current_` — so the recorder's
`emitEnd_` sees a still-valid `writer_` and the directory removal lands before
any stamp cascade. Order of operations:
1. `io_.removeSession(id)` — the SD-level delete (unchanged).
2. If `wasCurrent`, fire `onEnded_()` (new line) — SessionRecorder emits
   `session.end`, drops writer; SessionManager chains to `ScopeTable::clear()`
   and `CaptureRegistry::setActiveSessionTag(nullptr)`.
3. Clear `hasCurrent_` + reset `current_` (unchanged).
4. Fire `onDeleted_(id)` — CaptureRegistry's `clearSessionTag(id)` (unchanged).

The subtle ordering: `onEnded_` fires with `current_` still valid so the recorder
has the session id for its end line. `onDeleted_` fires after `current_` has been
reset so the cascade cannot re-tag anything mid-flight.

**Fix 2 (dialog capture-by-value).** Both `DeauthScreen::handleStartRequest` and
`HandshakeScreen::requestStartCapture` snapshot target fields into stack locals
before configuring the dialog, same pattern already in place at
`evil_twin_screen.cpp:188-200`:

```cpp
uint8_t capturedBssid[6];
std::memcpy(capturedBssid, targetBssid_, 6);
char capturedSsid[33];
std::snprintf(capturedSsid, sizeof(capturedSsid), "%s", targetSsid_);
const uint8_t capturedChannel = targetChannel_;
scopeOverrideDialog_.setOnConfirm(
    [this, capturedBssid, capturedSsid, capturedChannel]() {
        session::publishScopeOverride(capturedSsid, capturedBssid,
                                      capturedChannel,
                                      "manual_deauth_start");
        startAttack();
        needsRedraw_ = true;
    });
```

Defensive hardening (modal input already blocks mid-dialog mutation of the
screen fields today) — matches the evil_twin pattern so the three screens stay
in lockstep.

**Fix 3 (evil_twin fixed-SSID BSSID exposure).** Two sub-changes:

a. `session::evaluateScopeGate` gains an `include_bssid` bool (or splits into
`evaluateScopeGateBssid` vs `evaluateScopeGateSsidOnly`). Fixed-SSID evil twin
calls the SSID-only variant; the BSSID check is skipped entirely. Rejected
alternative: passing a zeroed BSSID — that would silently match any scope row
happening to contain `00:00:00:00:00:00`.

Chosen API: add a defaulted `check_bssid = true` parameter. Callers that have
a real BSSID pass the default; fixed-SSID evil_twin passes `false`.

b. `evil_twin_screen.cpp::startWithConfig` stops synthesizing `DE:AD:BE:EF:CA:FE`
for the gate call. The synthetic value stays only at the `evilTwin_.setTarget`
call (unchanged: the attack still needs *some* AP MAC to broadcast as). Dialog
body shows `BSSID: (fixed-SSID mode, no BSSID)` in that branch.

c. `publishScopeOverride` gains an optional `include_bssid` so the NDJSON payload
can render `bssid: ""` + `kind: "ssid"` instead of a fake six-byte value. Also
cleans the autohunt dedupe story (Tier-2 LEDGER entry) later.

## Verification

Native unit tests:
- `test_session_store`: new test — delete currently-active session fires onEnded
  before onDeleted (verify callback order via captured invocation log).
- `test_scope_pub`: new tests — `evaluateScopeGate(..., check_bssid=false)` skips
  the BSSID path, `publishScopeOverride(..., include_bssid=false)` emits empty
  bssid + `kind=ssid`.

Device build on cardputer verifies the three screens still compile; dialog
rendering stays runtime-only per the slice-0259 norm.

## As built

Shipped as designed. Three fixes land in one commit:
1. `SessionStore::deleteSession` fires `onEnded_()` before clearing `current_` when
   the deleted session is the active one.
2. `DeauthScreen::handleStartRequest` and `HandshakeScreen::requestStartCapture`
   snapshot target fields into stack locals captured by value, matching the
   evil_twin pattern.
3. `scope_pub.h::evaluateScopeGate` gained a `check_bssid` parameter
   (default true); `publishScopeDecision` gained `include_bssid`.
   Evil Twin fixed-SSID mode now calls the SSID-only variants; the dialog
   renders `BSSID: (fixed-SSID mode, no BSSID)`.

Native tests: 3 new (`test_evaluate_gate_check_bssid_false_ignores_bssid_match`,
`test_evaluate_gate_check_bssid_false_still_matches_ssid`,
`test_publish_scope_override_ssid_only_emits_kind_ssid_and_zero_bssid`) in
`test_scope_pub` (9/9 total); 2 new in `test_session_meta_store`
(`test_deleteSession_of_active_fires_onEnded_before_onDeleted`,
`test_deleteSession_of_already_ended_does_not_fire_onEnded`, 10/10 total).

Cardputer build: RAM 24.0% (78776 B, unchanged); Flash 81.1% (2710491 B,
+572 B vs slice-0262).
