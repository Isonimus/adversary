---
id: '0258'
title: "Operator scope-override prompt and publisher for manual attack screens"
type: architecture
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Context

ADR-0246 decision 4 split scope enforcement into two paths: autohunt silently filters
out-of-scope candidates (slice-0256 landed the handshake autohunt pre-gate), and manual
attack starts prompt the operator to override a denial. The subscriber side already
exists: `EventType::SCOPE_OVERRIDE` with payload `ScopeDecisionEventData`, mapped by
`SessionRecorder` to `log.scope.override` NDJSON lines (slice-0256). What is missing is
the publisher: no manual attack screen yet checks scope at start, and the "override?"
prompt is not drawn anywhere.

Four manual attack screens are candidates: deauth, evil_twin, karma, handshake (manual
mode only — autohunt already has slice-0256's pre-gate). Each has its own start path
(`DeauthScreen::startAttack`, `EvilTwinScreen::setTarget` + start, `karma_screen` START
KARMA, `HandshakeScreen` manual-mode start). Without a shared idiom, four screens would
each invent their own prompt, and the audit log would drift.

Precedent: slice-0247 already set the destructive-action dialog convention
(`ConfirmDialog`, shared component from `src/ui/components/`), and ADR-0246 named the
prompt wording ("Target out of scope. Override?") without binding it to a screen.

## Decision

1. **Shared prompt, shared publisher.** Add `src/modules/session/scope_override_prompt.h`
   (header-only, inline) with one function:

   ```cpp
   // Returns true if the attack may proceed (scope is inactive, target is in scope,
   // or the operator accepted the override). Returns false when the operator declined.
   // On accept with an out-of-scope target, publishes SCOPE_OVERRIDE with the given
   // target fields. Does NOT draw UI itself: caller owns the ConfirmDialog instance
   // and passes the operator's Yes/No through `decision`.
   enum class ScopeGateDecision : uint8_t { NotPrompted, Accepted, Declined };
   bool resolveScopeGate(const char* ssid, const uint8_t bssid[6], uint8_t channel,
                         ScopeGateDecision decision);
   ```

   The function encodes the state machine (in-scope → pass, out-of-scope + accepted →
   publish + pass, out-of-scope + declined → block, out-of-scope + NotPrompted → tell
   the caller to draw the dialog). The screen keeps its own UI state and `ConfirmDialog`
   instance; this helper owns the scope check + the event publish so the four screens
   stay in lockstep.

2. **One prompt copy.** The dialog title is `TARGET OUT OF SCOPE` and the body is
   `Proceed anyway? This will be logged.` with Yes/No buttons, following the
   destructive-action idiom. Reason: "This will be logged" is operator truth —
   `log.scope.override` is already wired, and surfacing the audit trail at the prompt
   builds the habit that override is not a free pass.

3. **Reason field.** Published events carry `reason = "manual_<screen>_start"`, where
   `<screen>` is `deauth`, `evil_twin`, `karma`, or `handshake_manual`. Matches
   `log.scope.rejected`'s `autohunt_out_of_scope` shape so a downstream filter on
   `reason` partitions by site without parsing SSIDs.

4. **Scope kind.** Reuses `ScopeDecisionEventData::kind` (0=Ssid, 1=Bssid, 2=Channel).
   Publishers set `kind = 1 (Bssid)` because manual attacks always have a BSSID (all
   four screens set it from a scanner pick, ADR-0092). Leaves kind=0/2 for future
   SSID-only or channel-wide overrides.

5. **Gate only when scope is loaded.** Same posture as slice-0256's autohunt pre-gate:
   `ScopeTable::size() > 0` triggers the gate; an empty table means no session scope is
   active and the attack starts straight through. This keeps the UX of "no session, no
   prompts" intact for operators running one-off tests.

## Consequences

- **Four screens get the gate.** Each screen gains one `ConfirmDialog` sub-state (same
  idiom as their existing "Are you sure?" prompts) and one call to `resolveScopeGate`
  at the start path.
- **One audit row per manual override.** `log.scope.override` fires per accept; a
  decline fires nothing (the attack simply does not start).
- **Boot sequence unchanged.** `SessionRecorder` already subscribes to
  `SCOPE_OVERRIDE`; no wiring churn.
- **Heap footprint: zero.** Stack-only publisher; the `ConfirmDialog` is already paid
  for by every screen.

## Rejected alternatives

- **One screen at a time.** Would break the "slice fits one feature" rule for how
  little code each screen contributes, and would guarantee copy drift across the four.
- **Auto-publish without prompting.** The decision point is the operator's; a silent
  override turns the audit row into a lie.
- **New EventType per screen.** The source is already in the `reason` field; a new
  enum per site would bloat the switch in `event_bus.cpp:eventTypeToString`.

## Follow-ups

- The actual implementation lands as **slice-0259**, which wires the helper into all
  four screens in one commit so the audit shape stays consistent.
- On-device verification (operator flows a session with a 1-BSSID scope, starts each
  attack, confirms both decline and accept paths) remains tracked as an ADR-0246
  verification item.

## Amendment — 2026-12-14: Severity flipped from Warning to Destructive

The original decision set the override dialog severity to Warning on the reasoning
that an out-of-scope prompt is not destructive to a stored object. Field thinking
corrects that: the override's cost is not local, it is the permanent `log.scope.override`
row and its downstream weight on engagement defensibility. ADR-0085 chose No as the
safe-default button for Destructive precisely because operators tap through on auto-pilot.
Warning's safe-default Yes is the wrong muscle memory here: a fast Enter should not
sign a chain-of-custody entry. Flip the severity to Destructive; the "Logged to session
journal." detail line already surfaces the stake at the prompt. Lands in slice-0269;
closes the LEDGER severity-debate item.

## Amendment — 2026-12-13: Karma removed from the rollout

The Karma AP screen has no target identity: it answers probe requests opportunistically
and has no configured SSID / BSSID / channel, so there is no scope key to evaluate at
start. The four-screen plan is amended to three (deauth, evil_twin, handshake_manual).
A per-captured-probe gate, if ever wanted, is a distinct design and belongs in its own
ADR. The rollout also lands one screen per slice (slice-0259 helper + deauth,
slice-0260 evil_twin, slice-0261 handshake_manual) rather than one bundled commit;
every site routes through the same helper so the audit shape is preserved regardless
of commit boundary.
