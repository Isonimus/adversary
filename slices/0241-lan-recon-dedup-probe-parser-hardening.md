---
id: '0241'
title: "LAN recon dedup + probe + parser hardening (adversarial-pass findings)"
type: slice
status: accepted
date: 2026-12-10
supersedes: []
superseded_by: []
---

## Goal

Close the four live bugs the slice-0234..0240 adversarial pass surfaced on
2026-12-09. Each is a real-traffic failure, not a theoretical one; all four
are small, local fixes whose scope is covered by existing unit-test
scaffolding, so they ride together in one slice rather than splintering
across four.

The four bugs (reviewer language preserved so the mapping is auditable):

1. **`mergeRow` keeps `dst.ip` on DHCP re-lease** — when a MAC-bound row at
   old IP A gets merged with a zero-MAC IP-seed row at new IP B (because the
   client's OFFER/ACK for a new lease arrives while an earlier mDNS/SSDP from
   the new address already seeded a row), `mergeRow` leaves `dst.ip == A`
   because it only overwrites when `dst.ip == 0`. The event-emission payload
   uses `yiaddr_bind_be` (the new IP B), so the UI's event stream and the
   table disagree until the next ARP reply re-syncs them. (Agent A finding
   #1.)

2. **Tombstones count against `full()` forever** — `mergeRow` sets
   `LAN_HOST_FLAG_DELETED` on src but never decrements `count_`. `upsertArp`
   hits `full()` without checking for tombstoned slots. Effective 64-host
   cap shrinks over a session with no recovery short of `clear()`. (Agent A
   finding #2.)

3. **`probeHostAt` has no tombstone check + stale `target_ip`** — a probe
   dispatched on index `i` can complete after `i` was tombstoned by a merge;
   the probe's commit paints the tombstone and the result is lost. Separately,
   `target_ip` is snapshotted at dispatch and the slow path runs for seconds;
   if the row's IP changes (DHCP re-lease), the mask is attributed to the
   old IP. (Agent A finding #3.)

4. **`decodeDnsName` leaves `*consumed` stale on failure** — the DNS name
   decoder's early-returns don't zero `*consumed`. `parseDnsWire`'s question
   and RR loops share one `consumed` local via lambda capture, so a prior
   successful decode's value masks a later malformed-decode failure. Silent
   attribution leak: attacker-controlled bytes land in `host_name` /
   `service_type` / `txt_model` / `srv_ports_mask` for a victim host row on
   a crafted mDNS datagram. Not a crash; pre-existing bug predating
   slice-0234. (Agent B finding #1.)

Deliberately NOT in this slice: Agent A finding #4 (non-DHCP
`sender_ip == 0` gateway trap) is already an open ledger `[bug]` item; it
stays logged there until picked up on its own. Agent A finding #5 was a
false positive (`upsertArp`'s absorb branch cannot fire when
`backfillMacByIp` returns -1 under the same `HostsLock`). Nits — label-byte
sanitisation, `setFlag`/`setVendor`/`hasFlag` tombstone skip — are not
load-bearing today; adding them would be churn without a live payoff.

## Definition of Done

- **Given** a client-hosted row with `(MAC=Y, IP=A)` and a separate zero-MAC
  IP-seed row at `IP=B` (an mDNS frame from the new lease landed before
  the OFFER/ACK)
- **When** a DHCP OFFER for `(CHADDR=Y, yiaddr=B)` arrives and triggers
  `backfillMacByIp(Y, B)`
- **Then** the surviving row holds `(MAC=Y, IP=B)` (authoritative DHCP IP
  wins), the IP-seed row is tombstoned, and the emitted `LAN_HOST_UPDATED`
  event payload matches the stored row's IP

- **Given** a table that has merged N rows during a session (tombstones
  occupy slots in the slot array; `count_ >= LAN_HOST_TABLE_CAPACITY`)
- **When** a new host's ARP reply fires `upsertArp(new_mac, new_ip)` while
  the real host count is below capacity
- **Then** the upsert reuses the tombstoned slot in place rather than
  returning `-1`; the return value is `{index=<old tombstone slot>,
  inserted=true, absorbed=false}`; the slot's state is reset to the
  insert defaults; `sat_dropped_` does NOT increment

- **Given** an in-flight probe on row index `i`, captured at dispatch time
- **When** `backfillMacByIp` merges `i` into another slot before the probe
  completes
- **Then** the probe's commit path detects the tombstone (or a MAC change
  on the row) and discards the result cleanly; `probing` and `last_probed_ms`
  on the tombstoned slot are not updated; the real surviving row's state is
  unchanged by the stale probe

- **Given** a crafted mDNS datagram carrying two names where the first
  decodes cleanly (sets `consumed = K > 0`) and the second starts with a
  reserved length byte (`0x40` or `0x80`)
- **When** `parseDnsWire` walks the question and RR sections
- **Then** the second decode fails and the parser returns `false` (or exits
  the loop without committing any string); no attacker-controlled bytes land
  in `out->host_name` / `out->service_type` / `out->txt_model` /
  `out->srv_ports_mask`; the pre-existing successful decodes stay in `out`
  only if they were legitimate separate RRs

## Design

### (1) `mergeRow` IP precedence

The authoritative-IP choice depends on the caller. Today `mergeRow` is only
called from `backfillMacByIp`'s merge arm, where the `ip_be` argument is the
authoritative IP (either the ARP reply's `reply_ip_be` or the DHCP
`yiaddr`). The simplest shape: `backfillMacByIp` writes the authoritative
IP onto dst after `mergeRow` returns, same way it already writes
`last_seen_ms`:

```cpp
if (seed_idx >= 0 && mac_idx >= 0 && seed_idx != mac_idx) {
    mergeRow(mac_idx, seed_idx);
    hosts_[mac_idx].ip           = ip_be;       // slice-0241 fix
    hosts_[mac_idx].last_seen_ms = now_ms;
    return mac_idx;
}
```

`mergeRow` itself keeps its current "dst wins unless empty" semantics for
the ip field: that's the right policy when `mergeRow` is called from a
context where neither row's IP is authoritative. This keeps the fix local.

### (2) Tombstone slot reuse in `upsertArp`

Walk `hosts_[0..count_)` for a tombstoned slot before returning -1 on
`full()`. If found, treat the slot like a fresh insert (reset all fields,
clear `LAN_HOST_FLAG_DELETED`). Slot stability is preserved for probes that
captured a *different* index; a probe that captured the specific tombstoned
slot already lost its result when the tombstone was set, so repurposing
the slot is no regression. The slot index is unchanged.

```cpp
if (full()) {
    for (size_t i = 0; i < count_; ++i) {
        if (hosts_[i].flags & LAN_HOST_FLAG_DELETED) {
            // Reuse this slot; wipe + insert in place.
            std::memset(&hosts_[i], 0, sizeof(LanHost));
            memcpy(hosts_[i].mac, mac, 6);
            hosts_[i].ip = ip;
            hosts_[i].first_seen_ms = now_ms;
            hosts_[i].last_seen_ms  = now_ms;
            return { static_cast<int>(i), true, false };
        }
    }
    return { -1, false, false };
}
```

No behaviour change when there are no tombstones (the loop does one pass
over the 64-slot array, ~a few hundred ns under the hosts lock, called only
on the already-expensive `full()` path).

### (3) `probeHostAt` tombstone + MAC-stability guards

Two guards on the existing probe flow:

- At probe start (`probeHostAt` entry, just after the `index` range check):
  bail if the row is tombstoned.
- Snapshot the row's MAC into a local alongside `target_ip` at probe
  dispatch. At commit, before writing `ports_mask` / `banner` / `name` /
  `last_probed_ms`, re-check: if the row is tombstoned OR its MAC differs
  from the snapshot, discard the result. The probe never re-routes to the
  new row — mask routing by MAC would be a bigger design change; discarding
  the stale result is the conservative, correct fix.

### (4) `decodeDnsName` consumed-sentinel

`*consumed = 0;` written at the top of `decodeDnsName` (before any early
return) so every failure path naturally leaves it zeroed. Then every return
0 implicitly promises consumed = 0. Caller guard `if (n == 0 && consumed == 0)
return false;` works as advertised. One-line defensive addition at the top,
plus confirming no success path silently writes 0 to `*consumed` without
returning a non-zero name length (it doesn't today).

### Existing code considered

- `mergeRow` (lan_host.h slice-0237): its "dst wins unless empty" policy for
  `ip` stays correct for callers that have no authoritative IP source; the
  fix lives in `backfillMacByIp`'s merge arm.
- `probeHostAt` (lan_recon_engine.cpp ~line 889): the snapshot-at-dispatch /
  commit-under-lock pattern is already there for `target_ip`; we extend it
  with one more local (`target_mac`) and two more flag checks. No structural
  rework.
- `decodeDnsName` (lan_sniffer_parsers.cpp): one-line fix. API docstring
  already implies `*consumed = 0` on failure; the implementation just has
  to honour it.
- Deliberately NOT reused: a `std::vector<int> free_slots_` free-list for
  tombstones. 64-slot linear scan on `full()` is simpler, allocates nothing,
  and only runs when the table is saturated.

### Heap footprint

- Steady state: **0 B**. No new fields on `LanHost`; all new state is
  stack-local (`target_mac[6]` on the probe).
- Peak: **0 B** added.
- Contiguous ask: none.

Per ADR-0005 review gate: 0 B / 0 B / none.

## Verification

Unit tests in `test/test_lan_host_table/test_lan_host_table.cpp` (extend):

- `test_backfill_merge_picks_authoritative_ip` — reproduce the DoD
  scenario: MAC-bound row at IP A, zero-MAC seed at IP B, call
  `backfillMacByIp(MAC, B)`, assert surviving row holds IP B.
- `test_upsert_reuses_tombstoned_slot_at_capacity` — fill table to cap,
  tombstone one row via `mergeRow`, call `upsertArp(new_mac, new_ip)`,
  assert the return is `{index=<tombstone slot>, inserted=true}` and the
  slot's state matches a fresh insert.
- `test_upsert_returns_negative_only_when_no_tombstone_available` — fill
  table to cap with NO tombstones, call `upsertArp(new_mac)`, assert
  return `{-1, false, false}` (regression guard for the pre-slice behaviour).

Unit tests in `test/test_lan_sniffer_parsers/test_lan_sniffer_parsers.cpp`
(extend):

- `test_dns_wire_rejects_crafted_reserved_length_byte` — datagram with one
  clean question then an answer whose owner name starts with `0x40`;
  assert no fields populated on the output struct (no silent attribution
  from the prior-consumed offset).

Engine-level test (new or extend existing): the probe-lifecycle test is
hard to drive on native because `probeHostAt` touches sockets. Instead,
cover the two guards with a lower-level test in
`test/test_lan_host_table/`:

- `test_merge_probe_rejects_stale_mac` — set a row's MAC, snapshot it, change
  the MAC in place, call a (new) `probeCommitUnderMac(idx, snapshot_mac, ...)`
  helper or equivalent; assert the commit is discarded. The helper doesn't
  need to live in the table itself — it can be a free function alongside
  `mergeProbe` that bundles the MAC-stability check.

If the probe-commit helper feels like too much seam for one slice, fall
back to a code-review assertion: the engine's `probeHostAt` carries the
snapshot MAC + tombstone guards and the native-reachable parts of the
commit path assert correctness. Decide which shape at implementation
time.

## As built

All four fixes landed as specified.

- **`backfillMacByIp` authoritative IP**: in the merge arm, the caller's
  `ip_be` is written onto dst unconditionally after `mergeRow` returns. The
  DHCP re-lease scenario (old row at IP A + zero-MAC IP-seed at new IP B)
  now ends with the surviving row at IP B, and the `LAN_HOST_UPDATED` event
  payload matches the stored row. `mergeRow` itself keeps its "dst wins
  unless empty" policy for callers without an authoritative IP source.
- **`upsertArp` tombstone reuse**: before returning `-1` on `full()`, the
  table walks `hosts_[0..count_)` for a slot carrying
  `LAN_HOST_FLAG_DELETED` and reuses the first match in place. Slot index
  is stable; the specific slot a prior probe might have captured already
  lost its result when the tombstone was set. Pre-existing saturation
  callers that rely on `{-1, false, false}` still see it when no tombstone
  is available.
- **`probeHostAt` guards**: a 6-byte `target_mac` is snapshotted alongside
  `target_ip` at dispatch. The dispatch block early-returns if the row is
  already tombstoned. At commit, the probe re-checks `LAN_HOST_FLAG_DELETED`
  and compares the row's current MAC against the snapshot: on tombstone or
  MAC drift, the stale result is discarded cleanly (and `probing=1` is
  cleared on the MAC-drift path so the UI doesn't show "probing..." on the
  new occupant forever).
- **`decodeDnsName` consumed sentinel**: `*consumed = 0;` on entry so every
  failure path leaves it zeroed. Closes the silent-attribution leak where
  a prior successful decode's `consumed` masked a later malformed-decode
  failure, letting an attacker-crafted mDNS datagram step the parser into
  chosen bytes.

Native tests: **1531/1531 pass** (1527 pre-slice + 4 new cases: three in
`test/test_lan_host_table/` for the dedup fixes and one in
`test/test_lan_sniffer_parsers/` for the decodeDnsName fix). Cardputer
build: **SUCCESS, 21.6% RAM (70896 B), 79.5% Flash (2656095 B)** — RAM
unchanged vs. the slice-0240 baseline (0 B persistent footprint
confirmed), Flash +232 B.

Not in this slice (per the design): Agent A finding #4 (non-DHCP
`sender_ip == 0` gateway trap) remains as its own open ledger `[bug]`
entry; Agent A finding #5 was a false positive; nits (label-byte
sanitisation, `setFlag`/`setVendor`/`hasFlag` tombstone skip) are not
load-bearing today.
