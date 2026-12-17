---
id: '0269'
title: "Scope-override dialog severity: Warning -> Destructive"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Flip the shared scope-override `ConfirmDialog` from severity Warning to severity
Destructive, so the three manual attack screens (deauth, evil_twin, handshake) land
on safe-default No rather than safe-default Yes when the operator is asked to override
a scope denial. Closes the LEDGER severity-debate item left open at slice-0268; see
ADR-0258 Amendment 2026-12-14 for the policy rationale.

The override creates a permanent `log.scope.override` NDJSON row with chain-of-custody
weight; a fast Enter on auto-pilot should not sign it. ADR-0085 chose No as the
safe-default for Destructive precisely so muscle memory protects destructive moves. The
"Logged to session journal." detail line already surfaces the stake at the prompt, so
the cue the UX relies on is already in place. This is a one-line severity flip plus a
test-assertion flip; no new code paths, no new events, no new copy.

## Definition of Done

- **Given** a session with a scope CSV loaded (at least one entry, none matching the
  target)
- **When** the operator starts a manual attack on an out-of-scope target
- **Then** the `TARGET OUT OF SCOPE. Proceed anyway?` dialog opens with the Destructive
  severity treatment (red title band per `ConfirmDialog`'s Destructive theme) and the
  No button pre-selected, so an accidental Enter cancels the start

- **Given** the same prompt is open
- **When** the operator deliberately moves to Yes and confirms
- **Then** the attack starts and one `log.scope.override` row is written, unchanged
  from slice-0260/0261/0263 behaviour (the severity change is UI-only; the publisher
  side of the gate is untouched)

## Design

Single-point change in `src/modules/session/scope_pub.h::configureScopeOverrideDialog`:
flip `Severity::Warning` to `Severity::Destructive`. The three screens (deauth,
evil_twin, handshake) all route through this helper (slice-0268), so the change reaches
every manual override site at once; no screen-level edit is needed and the three
screens stay in lockstep by construction.

`ConfirmDialog` already encodes the Destructive treatment: `showsUndoWarning()` returns
true for Destructive and false for Warning (`confirm_dialog.h:91`), and the component's
render path already paints the red title band and pre-selects No for Destructive. No
`ConfirmDialog` changes needed.

Existing code considered: the only other callers of `configureScopeOverrideDialog` are
the three screens; nothing else touches the helper. The `ConfirmDialog` severity enum
has only Warning and Destructive today, so there is no third option to weigh. The
"Logged to session journal." detail line, already present from slice-0268, is kept as-is:
it is the honesty-at-prompt that makes Destructive-with-No defensible rather than
scare-theatre.

Heap-footprint posture (CLAUDE.md §3.5): zero delta. The severity is a one-byte enum on
the existing `ConfirmDialog` instance each screen already owns; no allocation, no new
buffer, no new container. Flash delta is one changed enum constant in the helper.

Why this is a slice and not a comment-only fix: the policy flip is recorded as an ADR
Amendment (ADR-0258 Amendment 2026-12-14), so the code change ships in a named unit so
the ADR cites a shipped slice rather than a loose commit.

## Verification

- `test_scope_pub::test_configure_override_dialog_formats_four_detail_lines` — the
  existing slice-0268 test, updated to assert `showsUndoWarning()` is now true. This
  is the direct severity-flip proof: fails before the flip (Warning → false), passes
  after (Destructive → true).
- `test_confirm_dialog` suite — unchanged; confirms Destructive still implies the No
  pre-selection and the red-band treatment (`showsUndoWarning()` + the severity
  accessor), so the UI behaviour this slice relies on is still covered.
- Native: `pio test -e native -f test_scope_pub -f test_confirm_dialog`.
- Device: `pio run -e cardputer -j 2` (serial per CLAUDE.md) to confirm flash/RAM
  delta.
- On-device operator verification stays tracked under ADR-0246 (the field-feedback
  item the severity debate waited on).

## As built

Shipped on 2026-12-14. One-line severity flip in
`src/modules/session/scope_pub.h:128` (`Warning` -> `Destructive`); one test assertion
flipped in `test/test_scope_pub/test_scope_pub.cpp` (line 204); helper docblock
updated to cite the ADR amendment.

Verification results:
- `pio test -e native -f test_scope_pub -f test_confirm_dialog`: 24/24 PASS.
- `pio run -e cardputer -j 2`: SUCCESS. RAM 24.1% (78,920 B, +-0 B vs slice-0268);
  Flash 81.2% (2,713,855 B, -8 B vs slice-0268; one enum constant changed in a
  header-only helper inlined at three call sites).
- `node scripts/lint-docs.mjs`: 0 errors, 0 warnings.
- Definition-of-Done scenario 1 (Destructive severity + No pre-selected): native test
  `test_configure_override_dialog_formats_four_detail_lines` asserts
  `showsUndoWarning()` is true, which is the `ConfirmDialog`'s own gate for the
  Destructive treatment. Scenario 2 (unchanged `log.scope.override` semantics):
  publisher code untouched in this slice; the four slice-0268 override-publish tests
  continue to pass.

LEDGER severity-debate item closed by deletion in the same change.
