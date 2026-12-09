---
id: '0235'
title: "LAN recon: targeted ARP backfill on first IP-seed"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Close the symptom surfaced during slice-0234 smoke test: a host whose L3 traffic
(DHCP/mDNS/SSDP/NBNS) lands in the dispatch ring but whose MAC we never learn stays
on-screen as a zero-MAC row forever. Root cause is well-understood: `ingestDispatched`
IP-seeds rows with a zeroed MAC (we only have `addr2`, which is the gateway bridge for
wired-host traffic) and the MAC is backfilled by `ingestArpReply::backfillMacByIp` only
when a matching ARP reply happens to arrive. ARP sweep fires once at session start, so a
host whose dispatch frame lands after the sweep window closes keeps a zero MAC until the
next (manual) sweep.

Fix is one targeted ARP request per newly IP-seeded row. Bounded (small queue, drained by
the worker task on each sniffer-drain pass), cheap (one 42-byte frame per new row), and
matches the existing ARP usage in `sweepArp`. Hosts that refuse ARP (hardened Windows,
some printers) still show zero MAC, which is honest.

## Definition of Done

- **Given** a host whose first observed frame on-air is passive (DHCP/mDNS/SSDP/NBNS) and
  that answers broadcast ARP
- **When** `LanReconEngine::ingestDispatched` creates a fresh IP-seeded row for that host
- **Then** the worker task fires exactly one `etharp_request` for that IP on the next
  drain pass, and the row's MAC is populated by `ingestArpReply::backfillMacByIp` on the
  reply, without duplicating the row

- **Given** a host whose first observed frame is passive AND the host refuses ARP
- **When** the row is IP-seeded and one targeted ARP is fired
- **Then** the row stays in the table with its zero MAC and whatever enrichment the
  passive parser produced; no retry loop, no repeated queue pushes for the same row

- **Given** a burst of N > `kBackfillArpQueueCap` new IP-seeded rows within one drain pass
- **When** the queue reaches capacity
- **Then** additional pushes are dropped silently (the next drain cycle still sees the row
  as zero-MAC and the next matching passive frame does not re-queue it, because `inserted`
  is false on the second hit); no unbounded growth, no crash

## Design

Footprint: `uint32_t backfill_arp_queue_[kBackfillArpQueueCap] + head + tail`, with
`kBackfillArpQueueCap = 8`. That is 32 B of queue data + 8 B head/tail = 40 B of engine
state. The engine lives behind `std::unique_ptr<LanReconEngine>` on the heap; the queue is
inside that allocation (no new heap ask). Contiguous ask: none. All work happens on the
worker task, same context as `ingestDispatched` and the drain callers, so no atomics or
mutex needed for the queue itself.

Approach:

1. New private members on `LanReconEngine`:
   - `static constexpr size_t kBackfillArpQueueCap = 8;`
   - `uint32_t backfill_arp_queue_[kBackfillArpQueueCap] = {};`
   - `uint8_t backfill_arp_head_ = 0;`
   - `uint8_t backfill_arp_tail_ = 0;`
2. New private method `void queueBackfillArp(uint32_t ip_be)` — single-producer push,
   drop on full.
3. New private method `void flushBackfillArpQueue(void* netif_handle)` — drain the queue,
   call `sendArpRequest` per IP. Called from `drainSnifferOnce` and from the end of
   `drainSnifferWindow` after the ring is empty for this tick.
4. In `ingestDispatched`, when the IP-seeded path hits `res.inserted == true` (new row,
   not an existing match), push `entry.sender_ip_be` to the queue.
5. The existing `ingestArpReply::backfillMacByIp` already closes the loop: the reply lands
   on the IP-seeded row and writes the MAC.

Considered alternatives, rejected:

- **Fire from inside `ingestDispatched` under the hosts lock.** `sendArpRequest` calls
  `etharp_request` which touches lwIP's netif state; not safe under our hosts spinlock.
- **Periodic /24 re-sweep every N seconds.** Too much bandwidth for the symptom size;
  catches late joiners but costs ~254 broadcasts per cycle.
- **Store a "wants backfill" flag on the `LanHost` record and sweep for flagged rows at
  drain time.** Larger footprint (one byte per host × 128 hosts = 128 B vs 40 B) and worse
  locality (walk the whole table to find 1-2 flagged rows).
- **Fire a unicast ARP (not broadcast request).** The lwIP `etharp_request` primitive
  always broadcasts; unicast ARP is unusual and adds code for no measurable benefit.

Code considered: `sweepArp` already has the `sendArpRequest(nif, target_be)` primitive and
grabs `netif_default` once per sweep. Reuse that pattern verbatim; do not duplicate the
netif-null guard — `flushBackfillArpQueue` is called with the netif pointer the caller
already holds.

Code **not** reused: the old slice-0185 `misses[]` buffer. Its sizing was per-/24 and it
tracked sweep retries, not IP-seeded dispatch rows. Reusing it would conflate two concerns
and reopen the slice-0199 clamp work.

## Verification

The queue and both helpers live inside `#ifdef ESP32` (same as the rest of the engine)
because `sendArpRequest` and `netif_default` are lwIP-only. A standalone native test would
require extracting the queue into its own class for 30 LOC of trivially-correct ring
arithmetic, which is more scaffolding than the symptom warrants (CLAUDE.md §3: no
abstraction without a present need). Verification is therefore on-device:

- `pio test -e native` (existing suite, `test_lan_sniffer_parsers` untouched): still
  1490/1490; confirms the passive parsers producing the IP that drives the push remain
  correct.
- `pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` succeed with no RAM regression
  and no new WARN at INFO log level.
- Hardware re-smoke on the same mixed /24 the slice-0234 smoke used: a host whose first
  on-air frame is passive (DHCP/mDNS/SSDP/NBNS) and that answers ARP backfills the MAC
  within one drain tick (visible as the MAC column populating within ~1 s of the row
  appearing). A host that refuses ARP (hardened Windows, printer) keeps zero MAC: honest.

## As built

Implemented as designed. Four changes to `src/modules/network/lan_recon/lan_recon_engine.{h,cpp}`:

1. `queueBackfillArp(ip_be)` and `flushBackfillArpQueue(netif_handle)` added to
   `LanReconEngine`, both inside the existing `#ifdef ESP32` block.
2. 40 B of queue state (`kBackfillArpQueueCap=8` × 4 B IPs + 2 head/tail bytes) added to
   the engine, no new heap allocation (the engine is already heap-owned via
   `std::unique_ptr`).
3. `ingestDispatched` calls `queueBackfillArp(entry.sender_ip_be)` on the IP-seeded
   insertion branch.
4. `drainSnifferOnce` and `drainSnifferWindow` call `flushBackfillArpQueue(netif_default)`
   at the end of the drain; `drainSnifferWindow` also flushes before each sleep so the
   ARP request goes out during the reply window.

Also folded in (adjacent noise cleanup, not a separate slice):

- Demoted the slice-0200 SSRF-guard log
  `ssdp: LOCATION port %u outside allow-list rejected` from `LOG_W` to `LOG_D`. The
  rejection is working as designed (Webmin / admin-console ports deliberately not on the
  allow-list) and should not appear at WARN in the field.

Verification:

- `pio test -e native`: 1490 / 1490 passed.
- `pio run -e cardputer -j 2`: SUCCESS, RAM 70,896 B unchanged, Flash 2,652,031 B
  (+100 B over the slice-0234 hotfix build).
- `pio run -e m5stick -j 2`: SUCCESS, RAM 72,280 B unchanged.
- Hardware smoke (to follow at commit time): zero-MAC rows that answer ARP backfill the
  MAC column within one drain tick on the same /24 the slice-0234 smoke used.

### Hotfix amendments pre-ship (adversarial correctness pass, 2026-12-09)

Two corrections before the first commit:

1. **Re-queue on every passive frame for a still-zero-MAC row** (adversarial-pass
   finding #5). The original DoD scenario claimed a row "recovers on the next passive
   frame" when the first backfill ARP was dropped past queue cap, but `ingestDispatched`
   only queued on the insert path (`inserted == true`). A second passive frame for the
   same IP returned via the existing-row branch with no queue push, so a host whose
   initial burst saturated the 8-slot queue stayed zero-MAC forever. The existing-row
   branch now peeks at the row's MAC and re-queues the targeted ARP whenever the MAC is
   still zero. `queueBackfillArp` drops on full, so re-entry is bounded.
2. **Skip the final flush on cancel** (adversarial-pass finding #10).
   `drainSnifferWindow` unconditionally called `flushBackfillArpQueue(netif_default)`
   after its loop, even on cancel. `stop()` runs during WiFi teardown; firing
   `etharp_request` against a tearing-down netif is the slice-0215 shape. The final
   flush now runs only when `cancel_` is clear. Per-tick flushes inside the loop are
   unchanged.
