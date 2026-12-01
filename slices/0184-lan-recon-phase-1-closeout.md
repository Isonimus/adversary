---
id: '0184'
title: "LAN recon Phase 1 close-out: OUI vendor lookup + parked integrations"
type: slice
status: accepted
date: 2026-12-01
supersedes: []
superseded_by: []
---

## Goal

Close the LAN recon Phase 1 epic (LEDGER / ADR-0176) by wiring the one
scope item still unimplemented from the epic contract and formally
parking the two integration points that depend on sibling features not
yet shipped. The epic said Phase 1 would surface `IP, MAC, vendor,
hostname (if mDNS), observed services, status` per row; every column is
populated today except `vendor`, which has lived as a zero field on
`LanHost` since slice-0177. This slice flips `vendor_tag` from dead
code to live data by shipping a small in-flash placeholder table (~40
common consumer / IoT vendor OUIs) and running a pure bsearch on every
ARP-discovered host at insert time.

The slice does NOT ship the full ~200-entry SD-backed OUI database; that
file arrives with the surveillance-device-detector epic
(LEDGER `Surveillance-device detector`), because its OUI corpus and the
generic vendor corpus share the same schema and loader. Shipping a
placeholder now gets the pipeline live and the UI row stable; swapping
the data source is a one-call replacement later.

Two Phase 1 scope items on the epic remain intentionally parked, both
blocked by their other-side feature:

- **"Open in dashboard" action**: UI button and action-menu wiring are
  present in slice-0178; the handler at
  `lan_recon_screen.cpp` is a toast stub ("dashboard push: pending")
  because the dashboard-side LAN host table has not shipped. Will land
  with the dashboard LAN view slice (post-v0.13.0 roadmap).
- **SD-backed OUI table** (~200 entries, derived from Wireshark
  `manuf`): schema shared with surveillance-detector OUI data; ships
  with that epic to avoid parallel loader designs.

Closes the LEDGER entry **Post-association offensive LAN suite Phase 1**
to the "functionally complete, two integration points parked behind
sibling features" state; the epic stays open because Phase 2 and Phase 3
are its remaining tracks.

## Definition of Done

- **Given** the LAN recon screen with a freshly-swept /24 that includes
  a host whose MAC prefix matches an entry in the Phase-1 placeholder
  OUI table (e.g. `B8:27:EB:xx:xx:xx` for a Raspberry Pi)
- **When** the ARP sweep inserts that host into the engine's table
- **Then** the row's `vendor_tag` is populated with the short vendor
  tag (`RaspberryPi`), the host-details screen renders `Vendor:
  RaspberryPi` on its own line between the MAC and the flags block,
  and the LAN RECON row's optional vendor column (if displayed) shows
  the same tag

- **Given** a host whose MAC prefix is NOT in the placeholder table
- **When** the ARP sweep inserts that host
- **Then** `vendor_tag` remains empty, the host-details view omits the
  `Vendor:` line entirely (no `Vendor: (unknown)` or `Vendor: ?`
  clutter), and the scanner row renders without a vendor column

- **Given** a host that was inserted on a previous sweep (round-trip
  back into LAN recon) and a new ARP reply confirms its MAC
- **When** `upsertArp` runs on the existing row
- **Then** `vendor_tag` is NOT re-written: the lookup is first-insert
  only, so operator renames via a future UI path are not clobbered
  (today there is no rename UI, so this is a forward guarantee)

- **Given** the operator presses the "Open in dashboard" action from
  the host-details ActionMenu
- **When** the handler runs
- **Then** a toast "dashboard push: pending" shows and the engine
  state is unchanged (unchanged from slice-0178; documented here as
  the formal Phase 1 close-out of this action)

- **Given** the OUI table is modified (entry added, removed, or
  reordered)
- **When** the native test suite runs
- **Then** the sort-invariant test fails if entries are not strictly
  ascending by prefix, and the field-fit test fails if any tag is
  longer than 11 characters (the `LanHost::vendor_tag` capacity)

## Design

### What was considered

- **Linear scan vs. binary search.** At ~40 entries, linear is ~10 µs
  per host on this core, bsearch is ~1 µs; both are well below the
  per-host ARP-reply round-trip (~150 ms). Chose bsearch because the
  table will grow to ~200 entries with the real data file and the
  bsearch keeps the code shape the same across the swap.
- **Where the table lives.** Options: `src/utils/oui_lookup.{h,cpp}`
  (data+code); `src/modules/network/lan_recon/lan_oui.{h,cpp}`
  (module-local); SD only. Picked `src/utils/` because OUI lookup is
  not LAN-recon-specific (surveillance detector will share it, and the
  scanner-row enrichment slices in v0.13.0 will consume it too). The
  SD-only option was rejected for Phase-1 closure: it couples the
  "vendor column lights up" visible slice to the SD loader design,
  which belongs with the surveillance-detector epic.
- **Where the lookup fires.** Options: inline inside `upsertArp` on
  `inserted=true`; immediately after `upsertArp` returns in the engine
  code path. Picked the latter: `lan_host.h` stays data-only and
  native-build-safe (no `oui_lookup.h` dependency dragged into the
  pure header), and the engine already holds `HostsLock` where the
  write goes.
- **Re-lookup on every sweep vs. first-insert only.** Chose
  first-insert only: a stable OUI mapping does not change between
  sweeps, re-running the lookup wastes cycles, and it preserves a
  forward option for operator rename.

### What was NOT reused and why

- The scanner row's vendor plumbing (WiFi scanner has an OUI-ish
  column via `oui_detector.cpp`) was considered for shared reuse. Not
  reused: `oui_detector` is a signature matcher that returns a
  classification tag ("Apple device"), not a vendor name, and its data
  shape is purpose-built for scanner-row badges. Shared base likely
  on the third consumer (rule of three, CLAUDE.md §3); deferred.

### Table shape

```cpp
struct OuiEntry { uint8_t prefix[3]; const char* tag; };
constexpr OuiEntry kOuiTable[] = { ... };  // sorted by prefix
```

~40 entries covering: Apple (x4), Samsung (x2), Google (x3),
Amazon (x1), Espressif (x3), LG (x2), Sony (x2), Raspberry Pi (x3),
Ubiquiti (x2), TP-Link (x3), Netgear (x2), Xiaomi (x3), Intel (x2),
Huawei (x3), HP (x2), Dell (x2). Per-vendor multi-OUI entries are
real IEEE assignments, not aliases; Apple alone holds > 500 OUIs so
Phase 1 picks the most common four on Cardputer-adjacent hardware
and accepts the long tail will miss until the SD table ships.

### Vendor tag capacity

`LanHost::vendor_tag` is 12 bytes including nul = 11 printable chars.
Table tags are capped at 11 chars at test time
(`test_table_tags_fit_vendor_tag_field`). Longest current tag is
`RaspberryPi` (11 chars, exact fit); adding `Panasonic` later would
also fit; `Rockwell Automation` (vendor OUI exists) would NOT fit
and either gets abbreviated or dropped.

### Future data-file source (recorded for the follow-up slice)

- **Preferred**: Wireshark `manuf`
  (<https://gitlab.com/wireshark/wireshark/-/raw/master/manuf>),
  GPL-2.0, hand-curated, ~30K entries. A build-time script at
  `scripts/oui-subset.mjs` (to be added with the surveillance-detector
  epic) subsets to ~200 entries we actually see in the field and
  binary-sorts them into `/adversary/lan/oui.db` on SD. The script
  pins the upstream snapshot in-tree so the subset is reproducible.
- **Alternate**: IEEE official OUI registry
  (<https://standards-oui.ieee.org/oui/oui.csv>), public, authoritative.
  Also fine; Wireshark is preferred because the deduping is already
  done.
- **Surveillance-specific OUIs** (Flock ALPR, ShotSpotter Raven) are
  hand-curated from Evil0ctopus/poseidon_adv and ship in the same
  schema. Attribution block to add with that epic.

## Verification

Native tests in `test/test_oui_lookup/test_oui_lookup.cpp`:

- `test_table_non_empty` — the table has at least one entry.
- `test_table_sorted_ascending` — invariant check so a mis-sorted
  insert fails CI before hardware ever sees it.
- `test_table_tags_fit_vendor_tag_field` — guards against tags > 11
  chars overflowing `LanHost::vendor_tag`.
- `test_lookup_apple_mac_hits` — known-OUI happy path.
- `test_lookup_raspberry_pi_hits` — another known OUI, exercises a
  different partition of the bsearch.
- `test_lookup_espressif_hits` — covers a third partition.
- `test_lookup_unknown_prefix_misses` — out-of-table prefix returns
  false and leaves the output buffer untouched (contract).
- `test_lookup_all_zero_mac_misses` — the sentinel MAC does not match.
- `test_lookup_small_buffer_truncates_safely` — 4-byte buffer with an
  11-byte tag fits and nul-terminates; no overflow.
- `test_lookup_rejects_null_buffer` — null output buffer returns false.
- `test_lookup_rejects_zero_len_buffer` — zero-length buffer returns
  false.

The end-to-end wire-in (ARP commit → vendor lookup →
`LanHost.vendor_tag` populated) is covered by the existing engine's
ARP commit path; the inline test is the one assertion inside the
`inserted=true` block. Hardware spot-check (operator): run LAN recon
on a home LAN, confirm at least one row shows a vendor tag.

## As built

Shipped as designed. The OUI lookup landed as a pure helper in
`src/utils/oui_lookup.{h,cpp}` with a 40-entry sorted table (Apple x4,
Samsung x2, Google x3, Amazon x1, Espressif x3, LG x2, Sony x2,
Raspberry Pi x3, Ubiquiti x2, TP-Link x3, Netgear x2, Xiaomi x3, Intel
x2, Huawei x3, HP x2, Dell x2) and a bsearch lookup. `LanHostTable`
gained a `setVendor` helper so the engine can write the tag under the
existing `HostsLock` without the header pulling in `oui_lookup.h`
(keeps `lan_host.h` data-only and native-safe).

Engine wires the lookup inside the `inserted=true` branch of the ARP
commit path, immediately after `upsertArp` under `HostsLock`. Miss
leaves the field empty; details view already omits the `Vendor:` line
when the field is empty (slice-0178 behavior preserved), so no UI
change needed.

11 native tests in `test_oui_lookup` cover table invariants (non-empty,
strictly ascending, tag field-fit), three happy-path lookups (Apple,
RaspberryPi, Espressif, different bsearch partitions), two misses
(unknown prefix leaves buffer untouched per contract, all-zero MAC),
and three edge cases (small buffer truncation, null buffer, zero-len
buffer).

The two Phase-1 integration points stay parked exactly as the Goal
described: "Open in dashboard" remains a toast stub until the
dashboard LAN view slice lands, and the SD-backed OUI table ships with
the surveillance-device-detector epic. No new ADR needed: ADR-0176
already named "OUI → vendor lookup" in Phase 1 scope and this slice
implements it; the data-source and loader design belong with the
epic that introduces them.

Full native suite 1309/1309 green; cardputer build RAM 25.5% /
flash 78.4% with no regression (the 40-entry table is ~700 B flash).
