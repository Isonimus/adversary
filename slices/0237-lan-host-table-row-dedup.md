---
id: '0237'
title: "LanHostTable row dedup across IP-seed and CHADDR codepaths"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Close the duplicate-row seam that opened when slices 0234/0235/0236 split LAN host
creation across three independent codepaths that each call into `LanHostTable`:

- **IP-seed** (slice-0234): a bridged DHCP/mDNS/SSDP/NBNS/LLMNR frame with no reliable
  L2 attribution lands via `upsertArp(zeroMac, sender_ip)`, creating a `(0-MAC, IP=X)`
  row.
- **CHADDR-bind** (slice-0236): a DHCP OFFER/ACK with yiaddr arrives and lands via
  `upsertArp(CHADDR, yiaddr)`.
- **ARP backfill** (slice-0235): an ARP reply later resolves MAC Y for IP X via
  `backfillMacByIp(mac, ip)`.

When the CHADDR-bind path fires before the backfill path (DHCP ACK arrives before any
subsequent ARP reply for the same client), `findByMac(CHADDR)` misses the zero-MAC
IP-seeded row and `upsertArp` **inserts a second row** keyed by the real MAC. The table
now holds two rows for one host: `(0-MAC, X)` and `(CHADDR, X)`. The UI shows both; the
banner/name harvested on the IP-seeded row sits orphaned; the CHADDR row has no banner.
The existing `backfillMacByIp` cannot fix this because it only writes a MAC onto a
zero-MAC row, it does not merge two existing rows.

This is the same bus-factor-1 class of bug as slice-0236's gateway-BSSID trap, but one
step downstream: slice-0236 kept bad rows from being created; slice-0237 reconciles
rows that are each individually valid but refer to the same host.

Folds in the open ledger item:

- `[bug] LAN recon: LAN_HOST_DISCOVERED double-emitted on bridged hosts` — same root
  cause. The IP-seed path emits one `DISCOVERED` with zero MAC; the CHADDR-bind path
  emits a second `DISCOVERED` when it inserts the real-MAC row (or the ARP backfill
  does, when it fires first). Dedup collapses the two into one host, so the second
  emission becomes a `LAN_HOST_UPDATED` naturally.

Folds in the open ledger item:

- `[bug] LAN recon: LAN_HOST_UPDATED not emitted when OFFER/ACK fills IP on a MAC-only
  row` — the "was zero-IP, now non-zero-IP" transition is one specific case of the
  merge this slice introduces, handled uniformly by the new merge seam.

## Definition of Done

- **Given** a bridged DHCP exchange where the IP-seed path has already created a
  `(0-MAC, 192.168.1.42)` row carrying a harvested mDNS `name`
- **When** the matching DHCP OFFER arrives with `CHADDR = AA:BB:CC:DD:EE:FF` and
  `yiaddr = 192.168.1.42`
- **Then** the table ends with exactly one row `(AA:BB:CC:DD:EE:FF, 192.168.1.42)` that
  still carries the mDNS `name`, and one `LAN_HOST_DISCOVERED` + one `LAN_HOST_UPDATED`
  event have fired (never two `DISCOVERED`)

- **Given** a `(AA:BB:CC:DD:EE:FF, 192.168.1.42)` row created by CHADDR-bind without a
  name
- **When** an mDNS frame later arrives for `192.168.1.42` carrying a name, through the
  IP-seed path
- **Then** the name lands on the existing CHADDR-bound row (via the same merge seam used
  in the opposite order), no second row is inserted, and one `LAN_HOST_UPDATED` fires

- **Given** the table holds a tombstoned row at index 3 (merged into another slot)
- **When** the UI iterates `0..size()-1` to render the host list
- **Then** the tombstoned row is skipped in the visible list and in `findByMac` /
  `findByIp` lookups, and a probe already in flight that captured index 3 before the
  merge discards its result cleanly rather than painting the tombstone

## Design

### Approach

Introduce one new seam on `LanHostTable`:

```cpp
// Merge src into dst, then tombstone src. Caller holds HostsLock.
// Returns true on success; false if either index is out of range, already
// tombstoned, or src == dst.
bool mergeRow(int dst_idx, int src_idx);
```

`mergeRow` folds src's state into dst with a fixed precedence:

- `ip`: dst's non-zero wins; fall back to src.
- `mac`: dst's non-zero wins; fall back to src.
- `vendor_tag`, `banner`, `name`: non-empty takes precedence; if both non-empty, dst
  keeps its value (last-arrival wins at the normal `mergeProbe` layer, not here).
- `ports_mask`: ORed.
- `first_seen_ms`: `min(dst, src)` (treating 0 as "unseen").
- `last_seen_ms`: `max(dst, src)`.
- `last_probed_ms`: `max(dst, src)`.
- `flags`: ORed, then `LAN_HOST_FLAG_HIDDEN` is preserved from whichever row held it
  (sticky-hidden, matches the existing invariant).
- `probing`: if either side is probing, the merged row stays probing — `ingestProbeResult`
  already handles stale completion by checking the row still exists under the same MAC.

After merge, src is tombstoned by setting a new `LAN_HOST_FLAG_DELETED` bit (reusing the
free slot in the existing `flags` byte — no new field, no heap growth, no `static_assert`
change to `sizeof(LanHost) == 116`). `count_` is **not** decremented and no compaction
runs: slot indices are stable, which keeps in-flight probe `host_index` references valid
(they land on a tombstoned row, which the completion path skips).

### Why tombstone, not compact

Two in-flight probes may hold a `host_index` captured before the merge. Compacting would
shift unrelated rows down and silently redirect those probes onto the wrong host. A
tombstone is a sentinel visible to the probe-completion path (`mergeProbe` skips it) and
to the UI (iteration filters it). The cost is 0 bytes (reused flag bit) and one extra
condition in the row lookup loops. ADR-0005 heap-footprint line: this slice adds no
heap allocation, grows no container, and reuses an unused bit in the existing 1-byte
`flags` field. Total resident growth: **0 B**.

### Merge callsite: what gets added to `upsertArp` and `backfillMacByIp`

The merge seam itself is neutral; the two existing entry points become dedup-aware:

- **`upsertArp(mac, ip, now_ms)`**: when `findByMac(mac)` misses but `findByIp(ip)` hits
  a zero-MAC tombstone-free row, write MAC onto that row (same effect as
  `backfillMacByIp`) and return `{idx, inserted=false}` instead of inserting. The
  current `findByMac → not found → insert` path still fires for the genuinely-new case
  where no IP-seeded row exists.

- **`backfillMacByIp(mac, ip, now_ms)`**: when the IP-seeded row and a MAC-bound row
  both exist (the two-rows-for-one-host case), call `mergeRow(dst=MAC row, src=IP row)`
  so the MAC row absorbs the IP row's name/banner/vendor, and the IP row is tombstoned.
  Return the surviving index.

### Alternatives considered

- **Compact on delete** (shift rows down, decrement count_): rejected because it
  invalidates stable indices held by in-flight probes and by the details-screen's
  subscription key. The UI tracks selection by MAC, but the probe queue stores the
  index at dispatch time; a compaction between dispatch and completion would land a
  probe's banner on the wrong host.

- **Primary-key-by-IP + macs_seen[] set** (the deferred item in LEDGER.md): the cleaner
  long-term shape, but larger: touches `lan_host.h`, every `findByMac` caller, the
  details screen, and the probe/merge paths. This slice is the tactical fix that holds
  the current MAC-primary shape in place. Keeping the deferred item open; it survives
  intact as the next-step refactor if a second symptom surfaces.

- **Prevent the duplicate at insert time only** (reject `upsertArp` when `findByIp`
  hits): symmetrical to the chosen approach but leaves the inverse case (CHADDR arrives
  first, then IP-seed path on the same IP) unhandled. Dedup needs to run in both
  orders, so the merge seam is the single point that owns it.

### Existing code considered

- `LanHostTable::upsertArp` (lan_host.h:150): the current insert path. Extended, not
  replaced: the common "genuine first sighting" branch stays unchanged; a new branch is
  added before the "full / insert" path.
- `LanHostTable::backfillMacByIp` (lan_host.h:183): refactored to delegate to the merge
  seam when both rows exist, and to keep its existing zero-MAC-on-same-row write path
  when only the IP-seeded row exists.
- `LanReconEngine::ingestDispatched` / `ingestProbeResult` (lan_recon_engine.cpp): no
  structural change. The probe-completion path already re-finds the row by MAC before
  writing; merging into the MAC row keeps this working.
- `LanReconScreen` iteration (lan_recon_screen.cpp): the row loop learns a single
  `hasFlag(i, LAN_HOST_FLAG_DELETED)` skip. No selection-index change: the UI tracks
  selection by MAC already (slice-0217).
- Deliberately NOT reused: `std::vector::erase`-style compaction patterns. The table is
  a bounded fixed array, not a growable container, and the index-stability argument
  above rules compaction out.

### Heap footprint

- Steady state: **0 B** added. `LAN_HOST_FLAG_DELETED` reuses an unused bit in the
  existing `uint8_t flags` field. `sizeof(LanHost)` remains 116 B; the capacity (64) is
  unchanged.
- Peak: **0 B** added. No new buffer, no new container, no new allocation.
- Contiguous ask: none. The seam lives entirely inside the existing array.

Per ADR-0005 review gate: this slice does not cross the heap-footprint-review line, but
the line is stated explicitly anyway: 0 B / 0 B / none.

## Verification

Unit tests in `test/test_lan_host_table/test_lan_host_table.cpp` (the file exists; this
slice adds the dedup cases):

- `test_upsertArp_absorbsZeroMacRowOnSameIp` — insert `(0-MAC, X)`, then
  `upsertArp(Y, X)`; asserts single row `(Y, X)`, `inserted == false`, count unchanged.
- `test_backfillMacByIp_mergesTwoExistingRows` — insert `(0-MAC, X)` with a name,
  separately insert `(Y, X_other)` with a vendor (so neither finds the other via
  `findByMac`/`findByIp` initially), then rewrite the `(Y, _)` row's IP to X to force
  the two-rows-one-host state and call `backfillMacByIp(Y, X)`; asserts the surviving
  row carries both name and vendor, and the merged-out row is tombstoned.
- `test_mergeRow_preservesStickyHidden` — merge a hidden row into a visible row;
  asserts `LAN_HOST_FLAG_HIDDEN` survives on the merged row.
- `test_mergeRow_portsMaskOredFirstSeenMin` — src ports_mask=0b0001, dst=0b0100,
  src.first_seen=5, dst.first_seen=10; merged row has mask=0b0101, first_seen=5.
- `test_findByMac_skipsTombstone` — tombstone a row; `findByMac` on its MAC returns -1.
- `test_findByIp_skipsTombstone` — same, for `findByIp`.
- `test_mergeProbe_skipsTombstone` — dispatch probe-index-3, tombstone index 3, call
  `mergeProbe(3, ...)`; asserts no write to the tombstoned slot and no crash.
- `test_doubleDiscoveredNotEmitted` — engine-level test in
  `test/test_lan_recon_engine/`: inject IP-seed then CHADDR-bind for the same host;
  assert exactly one `LAN_HOST_DISCOVERED` + one `LAN_HOST_UPDATED` event.

Device-side spot check (not blocking merge, folds into the next field session): on the
bridged iPhone + wired-laptop LAN that produced the original double-emission, confirm
the host list ends with one row per device (no `(0-MAC, X)` + `(Y, X)` pair).

## As built

Shipped as specified. `LanHostTable` gained a `LAN_HOST_FLAG_DELETED` tombstone bit
(reused from the free bits of the existing 1-byte `flags` field, so `sizeof(LanHost)`
stayed pinned at 116 B) and a new `mergeRow(dst, src)` seam that folds src into dst and
tombstones src with no array compaction. `findByMac`, `findByIp`, and `mergeProbe` all
skip tombstoned rows; the UI's `rebuildVisible` picks up the same skip. `upsertArp`
grew an absorb branch: when `findByMac` misses but a zero-MAC IP-seed row exists at the
same IP, the MAC is written onto that row in place and the result carries a new
`absorbed=true` flag so callers can emit `LAN_HOST_UPDATED` instead of
`LAN_HOST_DISCOVERED`. `backfillMacByIp` was extended to detect the two-rows-one-host
case (a MAC-bound row and a separate zero-MAC IP-seed row at the same IP) and call
`mergeRow`; the IP-seed scan now ignores MAC-bound rows at the same IP so the merge
case is not shadowed. Engine callsites (`ingestArpReply`, `ingestDispatched`) emit
`LAN_HOST_UPDATED` on backfill/absorb and `LAN_HOST_DISCOVERED` only on genuine insert,
collapsing the double-emission on bridged hosts. OUI vendor lookup now fires on both
insert and backfill (when `vendor_tag` is still empty), so hosts first seen via an
IP-seed path get their OUI as soon as ARP later confirms their MAC.

Native tests: **1505/1505 pass** (1496 pre-slice + 9 new dedup cases in
`test/test_lan_host_table/`). Cardputer build: **SUCCESS, 21.6% RAM (70896 B), 79.4%
Flash (2654683 B)** — bit-for-bit the same RAM figure as the pre-slice baseline (0 B
footprint confirmed) and Flash grew by 860 B (the merge helper + the absorb branch).

Folded in and closed in the same commit:

- `[bug] LAN recon: LAN_HOST_DISCOVERED double-emitted on bridged hosts` — collapsed by
  the backfill/absorb path now emitting `UPDATED`.
- `[bug] LAN recon: LAN_HOST_UPDATED not emitted when OFFER/ACK fills IP on a MAC-only
  row` — stale after slice-0236 round-3 (the `(CHADDR, 0.0.0.0)` row no longer gets
  created), and the uniform merge/absorb semantics this slice introduced would cover
  it anyway.
