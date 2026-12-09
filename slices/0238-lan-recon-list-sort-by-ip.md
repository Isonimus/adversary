---
id: '0238'
title: "LAN recon host list sorted ascending by IP"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Render the LAN recon host list ordered by IP address (ascending), not by discovery
chronology. The current `rebuildVisible` pass pushes `visibleIndex_[]` entries in
insertion order, which means a /24 scan produces a list that reads as a shuffled bag
of hosts: `.42`, `.1`, `.17`, `.254`, `.5` ... the operator has to hunt for the gateway
(usually `.1`) and cannot eyeball clusters (printers at `.10-.19`, DHCP pool starting
at `.100`, static servers at the low end).

Sorting on IP is the standard LAN-recon list shape (nmap, arp-scan, Bruce, Marauder
all render ascending). Low cost, high everyday-use payoff.

## Definition of Done

- **Given** a LAN scan has discovered hosts at `192.168.1.254`, `192.168.1.1`,
  `192.168.1.17`, `192.168.1.42` in that chronological order
- **When** the LAN recon screen rebuilds its visible list
- **Then** the list renders as `.1`, `.17`, `.42`, `.254` (ascending by IP)

- **Given** the operator has selected the host at `.42` and a new host at `.5`
  arrives mid-scan
- **When** the list rebuilds
- **Then** the `.42` row stays selected (selection follows MAC per slice-0217) and
  `.5` is inserted in its sorted position above it

- **Given** a row has IP `0.0.0.0` (an IP-seed row whose MAC has not yet been learned,
  or a slice-0237 edge case that left `ip == 0`)
- **When** the list rebuilds
- **Then** the zero-IP row sorts to the bottom (or top; either stable end is
  acceptable, but it must never splinter the ascending run of real IPs)

## Design

### Approach

Add one insertion-sort pass over `visibleIndex_[]` at the end of
`LanReconScreen::rebuildVisible()`. The array holds at most
`LAN_HOST_TABLE_CAPACITY == 64` entries, almost always already-sorted or near-sorted
from frame to frame (new hosts arrive one at a time), which is exactly the input shape
insertion sort is best at: O(n) on a sorted input, O(k·n) when k new elements land out
of place since the last rebuild.

Comparison key: the row's `ip` field read as a host-order 32-bit integer for the
compare. The table stores `ip` in network byte order (big-endian); on the ESP32 (little
endian) a raw `uint32_t` compare would order by the low-byte-first byte, giving the
wrong result. Convert with `ntohl` at the compare site. Zero IPs sort to the end
(treated as `UINT32_MAX` in the compare).

```cpp
// end of rebuildVisible, after the existing push loop:
for (int i = 1; i < visibleCount_; ++i) {
    int cur = visibleIndex_[i];
    uint32_t cur_key = sortKey(hosts.at(cur).ip);
    int j = i - 1;
    while (j >= 0 && sortKey(hosts.at(visibleIndex_[j]).ip) > cur_key) {
        visibleIndex_[j + 1] = visibleIndex_[j];
        --j;
    }
    visibleIndex_[j + 1] = cur;
}
```

`sortKey(ip)` returns `ntohl(ip)` for non-zero IPs and `UINT32_MAX` for zero so
zero-IP rows (IP-seed rows awaiting MAC backfill) land at the bottom of the list,
below any real IP, so they do not splinter the ascending run.

### Why not re-sort the underlying table

The table is MAC-keyed and slot indices are load-bearing: `backfillMacByIp` locates
rows by linear scan, in-flight probes captured a row index at dispatch time (slice-0237
pinned this invariant explicitly), the tombstone bit for `mergeRow` sits on the row
itself. Reordering the table would invalidate every captured index. The sort belongs at
the presentation layer, where it is cheap and index-stable.

### Selection stability

The screen already tracks the operator's selection by MAC (slice-0217, see
`LanReconScreen::selectedMac_`), re-resolving to a display row after each
`rebuildVisible`. Sorting the visible list does not disturb this: the selected MAC's
new position is picked up on the next lookup. Confirm by inspection in the slice's
verification, no code change needed to the selection path.

### Existing code considered

- `LanReconScreen::rebuildVisible` (lan_recon_screen.cpp:178): the only callsite that
  builds `visibleIndex_[]`. The sort pass lives at the bottom of this function.
- `LanHostTable::data()` / `at()` iteration: unchanged. The table still returns rows
  in insertion order; only the screen's presentation view is sorted.
- Deliberately NOT reused: `std::sort`. Pulls `<algorithm>` into a hot UI path for a
  64-element array; the explicit insertion-sort is ~15 lines, allocates nothing, and
  is faster on the near-sorted input shape the UI produces.

### Heap footprint

- Steady state: **0 B**. The sort runs in place on the existing `visibleIndex_[]`
  array (already allocated at `LanReconScreen` construction, same size as the table
  capacity).
- Peak: **0 B**. No scratch array, no `std::sort` trampoline.
- Contiguous ask: none.

Per ADR-0005 review gate: 0 B / 0 B / none.

## Verification

Unit tests in `test/test_list_sort_by_ip/test_list_sort_by_ip.cpp` (new): the sort
itself is a pure function of `visibleIndex_` + the underlying table, so it tests
cleanly on native. Extract the sort into a free function
`sortVisibleByIp(int* indices, int count, const LanHostTable&)` so the screen's
`rebuildVisible` becomes `push ... then call sortVisibleByIp(...)` and the test can
drive the free function directly.

Tests:

- `test_sorts_ascending_by_ip` — seed 4 hosts in reverse IP order, sort, assert the
  resulting `visibleIndex_[]` reads them `.1, .17, .42, .254`.
- `test_already_sorted_is_stable` — seed 4 hosts in already-ascending order, sort,
  assert indices are unchanged (and insertion sort does zero swaps).
- `test_zero_ip_rows_sort_to_bottom` — seed one zero-IP row interleaved with real IPs,
  assert the zero-IP row ends at the end of the visible list.
- `test_sort_handles_empty_and_single` — `count == 0` and `count == 1` are no-ops.
- `test_sort_preserves_insertion_order_for_duplicate_ips` — two rows at the same IP
  (DHCP race) keep their original relative order (stability).

No device-side scenario is blocking: the behaviour is deterministic on native.
Spot-check on the next field session that the gateway is at the top.

## As built

Shipped as specified. `sortVisibleByIp(indices, count, table)` landed as a free
inline function in `lan_host.h`, placed next to the table so native tests can include
one header. `LanReconScreen::rebuildVisible` calls it once at the end of the push
loop; no other callsite changed. The sort runs in place on the existing
`visibleIndex_[]` member array (zero allocation, zero scratch). Zero-IP rows sort to
the bottom via a `0xFFFFFFFF` sentinel key, so an IP-seed row waiting on ARP backfill
no longer splinters the ascending run. Byte-order compare is explicit (big-endian
unpack of the 4 IP bytes), guarded by `test_sort_respects_byte_order` so a future
change on a platform whose `in_addr` storage flips never silently inverts the sort.

Native tests: **1511/1511 pass** (1505 pre-slice + 6 new cases in
`test/test_lan_list_sort_by_ip/`). Cardputer build: **SUCCESS, 21.6% RAM
(70896 B), 79.4% Flash (2654855 B)** — RAM unchanged vs. the slice-0237 baseline
(0 B footprint confirmed), Flash +172 B (the sort helper).
