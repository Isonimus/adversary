---
id: '0268'
title: "Scope-override dialog polish (context line + helper + reason constants)"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Close four of the five "UX polish of the override prompt (slice-0258)" ledger items:
scope-context line in the dialog, extract a one-call helper to end the hidden-SSID copy
drift across the three attack screens, centralize the three `manual_*_start` reason
strings, and sharpen the dialog's "This will be logged." copy.

The fifth ledger item (severity debate: Warning vs Destructive) stays open: it is a
decision that wants field feedback, not a code change.

Context:

- `src/modules/session/scope_pub.h` already owns `evaluateScopeGate` and the two
  `publishScope*` emitters (slice-0259, revised in 0263/0265). The dialog setup block is
  the one piece that was never pulled in, which is why the three screens drifted on
  "(hidden)" vs blank SSID rendering and will drift again when a fourth screen is added.
- `src/ui/components/confirm_dialog.h` caps details at 3 lines. Room for a fourth line
  fits the ~135 px display: 1 question + 4 details + ~32 px button area + padding stays
  inside the modal shell.

## Definition of Done

- **Given** an engagement scope with N entries loaded and a manual Deauth / Evil Twin /
  Handshake target that matches neither BSSID nor SSID
- **When** the operator triggers the attack start
- **Then** the override dialog shows four details: the SSID (with `(hidden)` when empty),
  the BSSID (or `(fixed-SSID mode, no BSSID)` for Fixed-SSID evil twin), the scope
  summary `Scope: N entries, no match`, and the audit note `Logged to session journal.`

- **Given** the three attack screens
- **When** a reader greps for `TARGET OUT OF SCOPE` or the three `manual_*_start` reason
  strings
- **Then** each appears exactly once, at `scope_pub.h`, and each screen's start path
  calls `session::configureScopeOverrideDialog(...)` + a reason constant from the same
  header

## Design

**Helper.** Add `session::configureScopeOverrideDialog(ui::ConfirmDialog&, ssid, bssid,
channel, fixed_ssid)` to `scope_pub.h`. It sets severity Warning, the question, clears
details, and appends the four lines above. Callback wiring (confirm/cancel) stays at
the call site so each screen keeps its own async capture semantics. The helper formats
all four detail lines through `std::snprintf` into local `char[48]` buffers and feeds
them into `addDetail`: the dialog copies into its own storage, so the locals can
expire.

**Dialog cap.** `ConfirmDialog::DETAIL_MAX_LINES` bumps 3 → 4. Storage grows by one
40 B row (120 B → 160 B total, per-instance, stack or embedded member only); no heap
footprint change. Render height grows by one `LINE_HEIGHT = 14 px` row when all four
lines are present, so the worst-case dialog (question + 4 details + "undone." for
Destructive + button row + padding) still fits the 135 px screen: `14 + 4*14 + 14 + 6 +
18 + 16 = 124 px` <= 135. No new buttons, no scroll.

**Footprint.** ConfirmDialog is used by 7 screens today (deauth, evil_twin, handshake,
settings, sd_scan, pcap_mgmt, sync_recap). All instantiate it as a direct member of
the screen class (checked by grep for `ConfirmDialog ` field declarations). Each gains
40 B. Total aggregate cost: ~280 B of flash/SRAM, well inside the ~43 KB post-WiFi
heap ceiling (CLAUDE.md §3.5); none of these are hot-path or allocated on demand, so
the fragmentation posture is unchanged.

**Reason constants.** Three `constexpr const char*` in `scope_pub.h` under the
`session` namespace: `kReasonManualDeauthStart`, `kReasonManualEvilTwinStart`,
`kReasonManualHandshakeStart`. String literals previously inlined at each screen site
move here; each screen passes the constant to `publishScopeOverride`.

**Dialog accessors for tests.** Add `detailCount()` and `detailAt(int)` getters to
`ConfirmDialog`. Trivial inline reads; they let `test_scope_pub` assert the exact four
lines the helper produced without exercising the render template. No production code
needs them.

**Existing code considered.** The three screens' override blocks (deauth_screen.cpp
line ~640, evil_twin_screen.cpp line ~160, handshake_screen.cpp line ~635) carried the
drift identified in the ledger item (hidden-SSID rendering differed). All three
consume the same helper after this slice. Not reused: `scope::ScopeTable::size()` is
read inside the helper (one call) rather than passed in, so callers do not have to
re-fetch the singleton; no third instance of that pattern exists that would justify a
`ScopeView` parameter object (rule of three, CLAUDE.md §3).

## Verification

- `test/test_confirm_dialog/test_confirm_dialog.cpp`:
  - `test_four_details_fit_and_read_back` — add four detail lines and assert
    `detailCount() == 4` and `detailAt(3)` returns the fourth.
- `test/test_scope_pub/test_scope_pub.cpp`:
  - `test_configure_override_dialog_formats_four_detail_lines` — load a 2-entry
    scope, build a dialog via the helper with a normal SSID + BSSID, and assert the
    four lines: `SSID: TargetAp`, `BSSID: aa:bb:cc:dd:ee:ff`, `Scope: 2 entries, no
    match`, `Logged to session journal.` Also assert question text and severity.
  - `test_configure_override_dialog_hidden_ssid_label` — empty SSID renders as
    `SSID: (hidden)`.
  - `test_configure_override_dialog_fixed_ssid_bssid_line` — `fixed_ssid=true`
    renders `BSSID: (fixed-SSID mode, no BSSID)`.
  - `test_reason_constants_match_audit_log_vocabulary` — assert the three
    `constexpr const char*` values against their expected strings.
- Build: `pio test -e native -f test_scope_pub -f test_confirm_dialog` green,
  `pio run -e cardputer -j 2` green with footprint delta recorded under As built.

## As built

Shipped as designed. The helper `session::configureScopeOverrideDialog` and three
`kReasonManual*Start` constants live in `scope_pub.h`; `ConfirmDialog::DETAIL_MAX_LINES`
rose 3 to 4 with new `detailCount()` + `detailAt(int)` test accessors. The three
screens (`deauth_screen.cpp`, `evil_twin_screen.cpp`, `handshake_screen.cpp`) each
dropped their inline dialog setup block and reason string literal; evil_twin keeps
its `fixed_ssid` branch by passing the flag into the helper.

Each Definition-of-Done scenario was met: the four details land in order (SSID or
`(hidden)`, BSSID or `(fixed-SSID mode, no BSSID)`, `Scope: N entries, no match`
with singular/plural handled, `Logged to session journal.`); `TARGET OUT OF SCOPE`
and the three reason strings appear exactly once in the tree, all at `scope_pub.h`.

Footprint, Cardputer: RAM 24.1% (78,920 B, delta 0 vs slice-0267 at 78,920 B); Flash
81.2% (2,713,863 B, delta +292 B vs slice-0267 at 2,713,571 B). Verification:
`pio test -e native -f test_scope_pub -f test_confirm_dialog` 24/24 PASS in 2.07 s
(scope_pub 14/14, confirm_dialog 10/10); `pio run -e cardputer -j 2` SUCCESS in
57.87 s.
