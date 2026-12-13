---
id: '0259'
title: "Scope-override helper and deauth-screen wiring"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Ship ADR-0258's shared scope-override primitive and wire the first of the four manual
attack screens (deauth) through it. The helper carries the gate check + the two publishers
(SCOPE_REJECTED, already used by handshake autohunt from slice-0256; SCOPE_OVERRIDE, new).
The deauth screen gains a `ConfirmDialog` sub-state that prompts the operator on an
out-of-scope start and, on accept, publishes `log.scope.override` before the attack
begins. Refactor removes handshake_screen.cpp's file-local `publishScopeRejected`
(rule-of-three) so there is one audit code path across the firmware.

Follow-up slices will extend the wiring to evil_twin (0260), karma (0261), and
handshake_manual (0262), each small and independently reviewable. The helper's audit
shape is the invariant; one commit per screen is a safer ratchet than four at once and
preserves consistency since every site routes through the same helper.

## Definition of Done

- **Given** a scope table loaded with one BSSID that does NOT match the deauth target
- **When** the operator selects "Start Attack" on the deauth screen
- **Then** the `ConfirmDialog` appears with title `TARGET OUT OF SCOPE` and body
  `Proceed anyway? This will be logged.`

- **Given** that dialog is visible
- **When** the operator confirms (Y or Enter on the Confirm button)
- **Then** one `SCOPE_OVERRIDE` event is published with `reason = "manual_deauth_start"`,
  `kind = 1 (Bssid)`, matching SSID/BSSID/channel, and the deauth attack starts

- **Given** that dialog is visible
- **When** the operator cancels (N, ESC, backtick)
- **Then** no event fires, the deauth attack does not start, and the screen returns to
  the CONFIG state

- **Given** the scope table is empty (no active session scope)
- **When** the operator selects "Start Attack"
- **Then** the attack starts immediately without a prompt and no event is published

- **Given** the scope table contains the target's BSSID
- **When** the operator selects "Start Attack"
- **Then** the attack starts immediately and no event is published

## Design

**Footprint.** Zero heap. Helper lives in a new `src/modules/session/scope_pub.h`
(header-only, inline), reusing `ScopeTable::instance()` + `EventBus::getInstance()`
singletons already paid for. Deauth screen gains one `ui::ConfirmDialog` member (~400 B
on the stack of the screen singleton, already the pattern in handshake_screen,
captures_screen, radio_screen). Contiguous ask: none.

**Helper API.**

```cpp
namespace adversary::session {

enum class ScopeGateResult : uint8_t { Allowed, NeedsPrompt };

// Pure predicate: no side effects. Returns Allowed when scope is empty or the
// target matches on BSSID or SSID. Mirrors the autohunt pre-gate (slice-0256).
inline ScopeGateResult evaluateScopeGate(const char* ssid, const uint8_t bssid[6],
                                         uint8_t channel);

inline void publishScopeRejected(const char* ssid, const uint8_t bssid[6],
                                 uint8_t channel, const char* reason);

inline void publishScopeOverride(const char* ssid, const uint8_t bssid[6],
                                 uint8_t channel, const char* reason);
}
```

The two `publish*` helpers share one internal implementation parameterised on
`EventType`; prior art in `session_recorder.cpp:logScopeDecision_` already proved the
one-impl-serves-both shape works.

**Rule of three.** Rejected moving the helper into `session_recorder.cpp` or
`scope_table.h`: the recorder is a subscriber (logging), not a publisher, and
`scope_table.h` is pure data (deliberately no EventBus knowledge). A new
`scope_pub.h` is the cleanest spot. The refactor removes handshake_screen's file-local
copy of `publishScopeRejected` — ADR-0256's third-instance trigger.

**Deauth wiring.**

`DeauthScreen` gains:
- `ui::ConfirmDialog scopeOverrideDialog_` member.
- `drawScopeOverride(Canvas&)` + a check in the input handler to route key events to
  the dialog while visible.
- `handleStartRequest()` wrapping the existing `startAttack()`: evaluates the gate; if
  Allowed, calls `startAttack()` straight through; if NeedsPrompt, configures the dialog
  (`Warning` severity, question + detail lines with SSID/BSSID/channel), sets
  `onConfirm = publishScopeOverride+startAttack` and `onCancel = nothing`, and shows it.
- All existing call sites that invoke `startAttack()` are redirected to
  `handleStartRequest()`.

**Prompt copy** (ADR-0258 §2):
- Question: `TARGET OUT OF SCOPE` + `Proceed anyway?`
- Detail line 1: `SSID: <ssid>`
- Detail line 2: `BSSID: <aa:bb:cc:dd:ee:ff>`
- Detail line 3: `This will be logged.`
Severity is `Warning` (reversible: the override itself is the consequential action, but
the attack it unlocks is already covered by the screen's existing semantics; destructive
copy is reserved for "delete capture"-class actions).

**Reuse considered.** `publishScopeRejected` already existed inline in
`handshake_screen.cpp` (slice-0256); this slice extracts and generalises. The
`ConfirmDialog` component is used verbatim (no new UI primitive). The scope-check logic
is a verbatim copy of the autohunt pre-gate's BSSID-then-SSID pattern.

**Did not reuse.** Did not add a dedicated "dangerous-action" severity: the existing
`Warning` severity's copy posture (the question + detail lines) matches the audit
wording this prompt needs, and a new severity would fragment the destructive-dialog
language established by ADR-0085.

## Verification

Native unit tests in `test/test_scope_pub/test_scope_pub.cpp` (new):
- `test_evaluate_gate_empty_table_allows` — no scope loaded → Allowed.
- `test_evaluate_gate_bssid_match_allows` — table has BSSID → Allowed.
- `test_evaluate_gate_ssid_match_allows` — table has SSID string → Allowed.
- `test_evaluate_gate_no_match_prompts` — target matches neither → NeedsPrompt.
- `test_publish_scope_rejected_shapes_event` — payload kind=1, SSID/BSSID/channel/reason
  all set, event type is SCOPE_REJECTED.
- `test_publish_scope_override_shapes_event` — same payload shape, type is
  SCOPE_OVERRIDE.

Device wiring verified at build only this slice (no `ConfirmDialog` host harness). The
four-screen behaviour (slice-0260/0261/0262) will land its own build + a shared bus
test that asserts `handleStartRequest` publishes exactly once per operator accept.

## As built

Shipped as designed. `src/modules/session/scope_pub.h` lands header-only with
`evaluateScopeGate`, `publishScopeRejected`, `publishScopeOverride` (one impl serves
both publishers, parameterised on `EventType`). `handshake_screen.cpp` migrated its
file-local `publishScopeRejected` to `session::publishScopeRejected` (rule-of-three
extraction). `DeauthScreen` gained `scopeOverrideDialog_` + `handleStartRequest()`;
all three `startAttack()` call sites redirect through it. Prompt copy matches ADR-0258
(TARGET OUT OF SCOPE / three detail lines ending in "This will be logged."). Native
tests: 6/6 in new `test_scope_pub`; 15/15 in `test_session_recorder` (unchanged);
13/13 in `test_scope_table` (unchanged). Cardputer build: RAM 24.0% (78768 B,
unchanged); Flash 81.0% (2705783 B, +1348 B vs slice-0257).
