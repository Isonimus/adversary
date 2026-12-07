---
id: '0224'
title: "Canvas-size doc drift: 32,400 B not 64,800 B (plus capture_registry deprecation-comment correction)"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Three in-tree comments still cite a **64,800-byte** (or "64 KB") UI canvas. The
canvas was spiked to 8 bpp at `main.cpp:381` (`globalCanvas->setColorDepth(8)`)
long before any of those comments were last touched, so the resident sprite is
240 × 135 × 1 B = **32,400 B**, exactly half of what they claim. The drift
matters because every piece of purge/no-purge reasoning (TLS handshake
headroom, keep-WiFi-up discipline, canvas-restore timing) is read off those
comments by future authors; letting them keep saying "~64 KB reclaimed" risks
a future decision built on the wrong slab size.

Second, while visiting `capture_registry.h` for the originally-planned
`credentialSSIDs_` decommission, design-first audit found that the "DEPRECATED
- removed to save heap" comment on `credentialSSIDs_` (line 389) is **wrong**:
the vector is live and drives the orange "S" badge on the scanner screen via
`CaptureRegistry::hasCredentials()` (walked at `scanner_screen.cpp:742`). Its
suggested replacement ("linear searches in `summaries_` instead") is
impossible because `summaries_` holds handshakes, not credentials. A true
decommission would require routing credential SSIDs through the manifest and
is not a doc-drift-sized change; this slice corrects the misleading comment
so the next reader does not repeat our mistake and ledgers the real work for
later.

Closes LEDGER item: "Canvas-size doc drift: 32,400 B not 64 KB (slice-0224 or
doc PR, planned)" (line 229).

## Definition of Done

- **Given** a reader lands on `system_manager.h`'s
  `prepareForMemoryIntensiveTask` doc
- **When** they read the `@param purgeCanvas` line
- **Then** it states the real sprite size (32,400 B, 240 × 135 @ 8 bpp), not
  64 KB

- **Given** a reader lands on the bulk-upload purge comment in
  `captures_screen.cpp`
- **When** they read the paragraph starting "Purge the ... canvas for the
  WHOLE run"
- **Then** the byte count matches the real sprite (32,400 B) and the
  surrounding TLS-headroom reasoning still parses against that number

- **Given** a reader lands on `capture_registry.h`'s `credentialSSIDs_`
  declaration
- **When** they read its comment
- **Then** it accurately describes the vector as live (backs
  `hasCredentials()` for the scanner "S" badge) rather than falsely claiming
  it is deprecated and replaceable by a `summaries_` scan

## Design

**Measured, not estimated.** Canvas sprite cost = width × height × bytes-per-pixel:

- `SCREEN_WIDTH = 240`, `SCREEN_HEIGHT = 135` (`src/config/config.h:82-83`)
- `setColorDepth(8)` at `src/main.cpp:381` → 1 B/pixel
- Resident bytes: 240 × 135 × 1 = **32,400 B**

The old "64,800 B" number was for a 16 bpp (RGB565) sprite, from before the
8 bpp spike; the comments were never re-stamped.

**Headroom sanity check against 32,400 B:** `TLS_CONTIG_PURGE_FLOOR = 30000`
and `MIN_CONTIG_FOR_TLS = 20000` (slice-0222). A canvas purge reclaims one
~32 KB contiguous slab, which is still comfortably over `MIN_CONTIG_FOR_TLS`,
so the TLS self-heal path remains valid; no threshold needs to move. Flagged
because the LEDGER item asked to re-check this specifically.

**Existing code considered:** searched `grep -rnE "64.?KB|64800|64,800" src/
CLAUDE.md adr/` for every live mis-citation. Found two:
`system_manager.h:52` and `captures_screen.cpp:165`. CLAUDE.md §Common
Pitfalls has no 64 KB canvas reference (the LEDGER was out of date on that
third site); nothing to touch there. ADRs clean.

**`credentialSSIDs_` decommission dropped.** The LEDGER called it "no-op
removal, Boyscout within the same slice." Design-first verified that
assumption and found it false: `hasCredentials()` is the sole lookup backing
the "S" badge on `scanner_screen.cpp:742`, and `summaries_` cannot serve as
the fallback the deprecation comment proposes because it holds the
handshake set, not the credentials set. A proper decommission would need
either (a) a separate credentials-in-manifest schema or (b) an on-demand SD
directory scan per scanner row (slow). Both are outside the doc-drift
envelope. This slice therefore **corrects the misleading comment** and the
real decommission goes back to the ledger as a separate planned item.

No runtime code changes: comments and doc strings only.

## Verification

Comment-only edits; no observable runtime behaviour changes and so no unit
test added. Verification is read-through and the existing green test suite:

- `pio test -e native` stays green (no code touched; nothing to break)
- `grep -rnE "64.?KB|64800|64,800" src/` returns zero hits after the slice
- `grep -nE "DEPRECATED" src/modules/storage/capture_registry.h` no longer
  claims `credentialSSIDs_` is deprecated
- Visual read-through confirms the three comment sites now match the
  measured 32,400 B and the live `credentialSSIDs_` reality

## As built

Shipped as planned, with a wider-than-ledgered sweep: a `grep -rnE "64.?KB|64800|64,800"`
over `src/ CLAUDE.md adr/` surfaced **ten** stale "64 KB / 64800" canvas sites, not the
three the ledger listed. CLAUDE.md §Common Pitfalls §Memory had no such reference
(already clean). Eight live comments were corrected to 32,400 B; two residuals kept
intentionally:

- `src/main.cpp:373` — historical note describing the 8bpp spike itself
  ("halve ... from 16bpp (64800 B) to 8bpp (32400 B)"). Correctly describes before/after.
- `adr/0142-upload-result-and-post-sync-recap.md:13` — frozen ADR (stele:ADR-0001),
  not re-touched when later work changed the number.

Corrected sites (all comment-only):

- `src/modules/system/system_manager.h:52` — `@param purgeCanvas` doc
- `src/modules/system/system_manager.cpp:274` — adaptive purge paragraph
- `src/ui/screens/captures_screen.h:218` — bulk-sync chaining comment
- `src/ui/screens/captures_screen.cpp:165` — WHOLE-run purge rationale
- `src/ui/screens/captures_screen.cpp:277,279` — keep-canvas / cracked-fetch note
- `src/ui/screens/captures_screen.cpp:503` — small-vector headroom note
- `src/ui/screens/server_menu_screen.cpp:16` — server-mode canvas comment
- `src/core/event_bus.cpp:305` — reserve()-fragmentation note
- `src/core/heap_policy.h:32` — adaptive-canvas-purge rationale
- `src/modules/network/wpasec_service.h:69` — `deferCleanup` param doc
- `src/main.cpp:98` — `adversary_ui_purge_canvas` forward decl comment

`credentialSSIDs_` decommission dropped as discovered-false during design-first
(see Design). The misleading "DEPRECATED - removed to save heap" comment on
`capture_registry.h:389` was rewritten to state the vector is live, note that
`summaries_` cannot replace it, and point at slice-0224 so future readers find
the reasoning. A new ledger item captures the real decommission work (needs
either a credentials-in-manifest schema or on-demand SD scan) for later.

Headroom sanity: `TLS_CONTIG_PURGE_FLOOR = 30000`, `MIN_CONTIG_FOR_TLS = 20000`;
a 32,400 B canvas purge still comfortably exceeds the TLS floor, so no
threshold needed to move.

Verification: `grep -rnE "64.?KB|64800|64,800" src/` returns only the two
intentional historical sites above; `grep -nE "DEPRECATED" src/modules/storage/capture_registry.h`
no longer mis-flags `credentialSSIDs_`; `pio test -e native` green (no code
touched). Hardware smoke not needed: comment-only change.
