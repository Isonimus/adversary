---
id: '0213'
title: "LAN recon UX + docs cleanups: destructive-verb compliance, IPv4-only caveat, ADR-0176 supersede"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close the three UX/docs items left in the v0.13.0 cleanup ledger after the
safety bundle (slice-0212) shipped. None of these affect behaviour at
runtime; they're the "the code works but someone reading it or looking at
it would be misled" layer.

From the ledger's `[cleanup-v0.13.0]` section, items a / b / c:

- **a.** `LanReconScreen` action menu reads "Remove from whitelist", which
  violates the destructive-verb table in `CLAUDE.md` (a whitelist entry is a
  *stored* item, so the verb is "Delete"). The sibling action "Remove from
  session" is not covered by the table at all because it's a non-destructive
  in-memory hide; current wording hides that distinction and reads like a
  twin of the whitelist action.

- **b.** The LAN recon sweep is strictly IPv4 over ARP on the local /24.
  Hosts that only speak IPv6 (home IoT, some Apple kit at idle, routed v6
  prefixes) are invisible to it. A sparse real LAN can therefore read as
  "clean" in the UI, with no caveat anywhere on-screen to say "you only saw
  the IPv4 ARP responders". This is a real operator trap in the field.

- **c.** ADR-0176 ("LAN recon Phase 1") locks in `esp_vfs_l2tap` for the L2
  ARP path and names a handful of files (`net_arp_tx`, `net_tcp_open`,
  `net_http_get`) that do not exist in the shipped tree. slice-0186 replaced
  the L2TAP RX with a promiscuous-mode sniffer; slice-0182 split the files
  into `lan_probe.*`, `lan_arp_frame.*`, and `lan_whitelist_sd.*`. The ADR
  claim-at-time-of-decision remains true, but a reader hitting the repo
  cold today reads it as current design and chases missing files. Needs a
  superseding ADR that records both changes without rewriting history.

## Definition of Done

- **Given** an operator opens the action menu on a whitelisted host
- **When** they read the whitelist row
- **Then** the label reads "Delete from whitelist" (destructive-verb table
  compliance); the complement when not whitelisted still reads "Add to
  whitelist"

- **Given** an operator opens the action menu on any host
- **When** they read the row that hides it from the current session
- **Then** the label reads "Hide from list" and the `LAN_HOST_FLAG_HIDDEN`
  header comment explains the operation is a session-scoped hide, not a
  stored delete

- **Given** a LAN recon sweep has settled with zero hosts (or an operator
  looks at a sparse result)
- **When** the list body would otherwise show only the state line
- **Then** a dim second line reads "ARP /24 IPv4 only" so an IPv6-only host
  invisibility is explicit

- **Given** a contributor reads `adr/0176-lan-recon-phase-1.md`
- **When** the frontmatter is parsed
- **Then** status is `superseded` and `superseded_by` points to ADR-0214;
  the new ADR records the L2TAP->sniffer swap (slice-0186) and the file
  layout drift so the reader does not chase absent `net_arp_tx` /
  `net_tcp_open` / `net_http_get` entry points

## Design

Three small, independent edits:

1. **Rename action-menu labels** in `src/ui/screens/lan_recon_screen.cpp`:
   "Remove from whitelist" -> "Delete from whitelist" (destructive-verb
   compliance; "Add to whitelist" complement stays as-is). "Remove from
   session" -> "Hide from list": "hide" is the natural non-destructive verb
   for toggling a session-only flag, and matches the rebuildVisible()
   implementation (skip rows with `LAN_HOST_FLAG_HIDDEN`). Toast text
   "hidden from session" after the action already uses "hidden", so this
   aligns the verb across the menu + toast + flag name. No behaviour
   change: the action dispatch is still keyed on `'W'` and `'X'` keys.

2. **Empty-state IPv4 caveat** in `drawList` of the same screen. The
   current empty branch prints one line (sweeping / lost / associating /
   done-0). Add a second dim line directly below reading `ARP /24 IPv4
   only` so that whenever an operator sees "sweep done, 0 hosts" (or a
   sparse list that landed in the empty branch during the window between
   boot and first reply) the scope is explicit. Short enough to fit the
   240 px row even on the smallest font we use.

3. **ADR-0214 supersedes ADR-0176.** New file
   `adr/0214-lan-recon-promiscuous-l2-and-file-layout.md`, frontmatter
   `supersedes: ['0176']`. ADR-0176's frontmatter flips to
   `status: superseded` + `superseded_by: ['0214']` so the linter's R6
   check is satisfied (an `accepted` ADR cannot carry `superseded_by`).
   The new ADR's Context section is explicit that only the L2 path and
   file layout are replaced; the engine shape, whitelist contract, and
   Phase 2/3 boundary from 0176 all shipped as described and remain the
   current record. First-free id above the existing 0190 slice
   (surveillance badge) and the newly minted 0212/0213 slices. The new ADR records:
   - RX is `esp_wifi_set_promiscuous` + a signature-filter RX callback in
     `lan_sniffer.cpp` (slice-0186). TX stays on lwIP's `etharp_request`
     (not L2TAP either; the original plan did not survive contact).
   - Engine helpers in the shipped tree live under `lan_probe.{h,cpp}` and
     `lan_arp_frame.{h,cpp}`, not the `net_arp_tx` / `net_tcp_open` /
     `net_http_get` entry-point names ADR-0176 sketched. The whitelist
     persistence file split out as `lan_whitelist_sd.*` after slice-0208.

Nothing is rewritten in ADR-0176 itself: the `Context` and `Decision` of
that ADR remain true as of its date. The superseded_by pointer directs
readers to what shipped instead.

Reuse considered:
- The existing `ToastManager::show("hidden from session")` string is
  intentionally left alone; it describes what happened, not the menu verb
  that triggered it, so a mismatch-after-rename is not confusing (the
  toast aligns if read as "the row is now hidden" rather than as an echo
  of the menu label).
- A single consolidated ADR amending everything at once was considered
  for item c and rejected: ADR-0176 is 150+ lines and most of it (engine
  shape, whitelist contract, Phase 2/3 boundary) is still exactly what
  shipped; a full rewrite would be destructive to history.

## Verification

- `pio test -e native` green at 1455/1455 (no native-reachable behaviour
  changes; action-menu string tests are integration-level and not in the
  native suite).
- Both device builds (cardputer, m5stick) link clean.
- `node scripts/build-index.mjs` regenerates `adr/INDEX.md` with the new
  ADR entry and the supersede cross-link intact; the linter's
  supersede-cycle check (R06) passes.

## As built

Shipped as a single commit with the slice doc, the three edits, and the
new ADR. All three UX/docs items closed as designed:

- **a.** `LanReconScreen` action menu now reads "Delete from whitelist"
  (destructive-verb table compliance) and "Hide from list" (non-destructive
  session hide); action dispatch keys `'W'` / `'X'` unchanged. Short code
  comments above both lines name slice-0213 and cite the rationale.

- **b.** `drawList` empty-state body now prints a second dim line "ARP /24
  IPv4 only" under the state message, so a sweep that settles at zero
  hosts or lands in the empty branch names its own scope.

- **c.** New `adr/0214-lan-recon-promiscuous-l2-and-file-layout.md`
  records the shipped RX (promiscuous) + TX (lwIP etharp_request) +
  file layout (`lan_probe` / `lan_arp_frame` / `lan_sniffer` /
  `lan_whitelist*`). ADR-0176 flipped to `status: superseded` +
  `superseded_by: ['0214']`; its engine/whitelist/Phase 2/3 content is
  still cited by the new ADR as "remains current". Doc linter clean.

Verification: native suite 1455/1455 green; both device builds link
clean; doc linter 212 documents, 0 errors / 0 warnings; ADR index
regenerated with the supersede cross-link intact.
