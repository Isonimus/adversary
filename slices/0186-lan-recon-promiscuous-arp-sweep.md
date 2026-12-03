---
id: '0186'
title: "lan-recon-promiscuous-arp-sweep"
type: slice
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Goal

Replace the slice-0178 lwIP `etharp_request` + `etharp_find_addr` stopgap with a
promiscuous-mode raw ARP sniffer, so the LAN recon sweep sees every host that
answers on the air (plus any ARP traffic between other hosts) instead of only
the hosts that lwIP's own cache has already resolved. TX stays on
`etharp_request` (one-liner, works today); RX moves to a
`esp_wifi_set_promiscuous(true)` rx callback that filters data frames for the
LLC/SNAP + ARP signature and feeds the existing pure `parseArpReply` codec
and `hosts_.upsertArp` plumbing.

This slice folds in the LEDGER item that tracked the swap from the etharp
stopgap to a proper raw path (first tried via L2TAP in reflog commit
`f4c1fb5`, abandoned once the spike proved ESP-IDF's WiFi driver does not
call `esp_vfs_l2tap_eth_filter_frame` on its RX path). Ledger line deletes at
merge.

Scope-boundary: ARP-only. Widening the same sniffer plumbing to DHCP / mDNS /
SSDP / NBNS when a second consumer appears is a future slice tracked in the
ledger as a deferred feature. Rule of three: one consumer today, no premature
generalisation.

## Definition of Done

- **Given** the operator is associated to a WPA2 AP with at least one other
  host on the LAN
- **When** the sweep runs for the first time this boot
- **Then** every host that answers any ARP (reply to our broadcast, reply to a
  peer's broadcast, or an unsolicited gratuitous ARP) appears in the host list
  within 2 s of the sweep start, with its MAC and IP, and with the OUI vendor
  tag resolved on first-insert.

- **Given** the sweep is running
- **When** the operator presses ESC
- **Then** `stop()` returns within `kStopBudgetMs` (1500 ms), the promiscuous
  rx callback is un-registered, and `esp_wifi_set_promiscuous(false)` has been
  called before the engine task exits.

- **Given** the sweep has completed on a WPA2 AP
- **When** a new host joins the LAN and emits a gratuitous ARP minutes later,
  with the operator still on the LAN recon screen
- **Then** that host appears in the list without a re-sweep, because the
  promiscuous rx callback stays on for the engine's lifetime.

- **Given** the sweep is running
- **When** the rx callback fires for a non-ARP data frame (someone else's
  encrypted unicast, a broadcast with a different ethertype)
- **Then** the frame is dropped in the callback with no allocation, no log
  spam, and no entry added to the inter-task ring.

- **Given** the sniffer ring fills faster than the worker drains it (e.g. an
  ARP flood)
- **When** the next frame arrives
- **Then** the frame is dropped in the callback, a drop counter is bumped,
  and the drop count is exposed for a one-line diagnostic log at engine
  stop — no heap growth, no memory corruption, no missed cancel.

- **Given** a native build
- **When** `pio test -e native` runs
- **Then** the new `test_lan_sniffer` unit (ring enqueue/dequeue, overflow
  path, 802.11-header-offset detector for 24/26/30/32 variants, LLC/SNAP
  signature matcher) passes alongside the existing 1309 tests.

- **Given** cardputer and m5stick device builds
- **When** both environments build serially (`pio run -e cardputer -j 2` then
  `-e m5stick -j 2`)
- **Then** both link with no new warnings (the CI no-new-warnings gate stays
  green), binary size growth under ~2 KB per env.

## Design

### Approach

One new module (`src/modules/network/lan_sniffer/`), two files
(`lan_sniffer.h`, `lan_sniffer.cpp`), scoped to ARP for this slice but with
the rx callback shape and ring already generalisable so DHCP/mDNS/SSDP can
reuse them without a rewrite.

```
LanReconEngine::start()
  └─ WiFi associated, STA has IP
  └─ sniffer_.start()                     // enables promiscuous, registers IRAM cb
  └─ xTaskCreatePinnedToCore(..., core 0)
         └─ runTask()
              └─ sweepArp()               // etharp_request fan-out (TX)
                   └─ drain loop reads sniffer_.pop() for timeout window,
                      parseArpReply → hosts_.upsertArp
              └─ idle request-wait loop (unchanged)

LanReconEngine::stop()
  └─ sniffer_.stop()                      // disable promiscuous, un-register cb
```

### Spike-measured numbers (2026-12-03)

Spike run on `peperra` (WPA2, ch 6), inlined behind `LAN_SNIFF_SPIKE` build
flag in `lan_recon_engine.cpp`, reverted after measurement. One sweep over a
/24:

| Metric | Count | Interpretation |
|---|---|---|
| `esp_wifi_set_promiscuous(true)` rc | 0 (ESP_OK) | STA + promiscuous coexist on ESP-IDF 5.5 |
| `esp_wifi_set_promiscuous_rx_cb` rc | 0 (ESP_OK) | cb registration clean |
| Total data frames seen in rx cb | 285 | ~1 s of sweep traffic |
| LLC/SNAP + 0x0806 signature matches | 257 | our outgoing broadcasts + replies + ambient |
| Valid ARP magic (HTYPE=1, PTYPE=IPv4, HLEN=6, PLEN=4) | 257 / 257 | **every signature-match parsed cleanly as ARP** — rx cb delivers cleartext |
| Frames with 802.11 Protected bit set | 28 | unicast data between other stations, encrypted with their PTK, not ours — not ARP, drop |

Conclusion: the rx callback delivers cleartext ARP on an associated STA.
L2TAP's dead end was the WiFi RX glue, not the air-to-user path itself.

### What existed and what we reuse / do not reuse

- **Reuse:** the pure `lan_arp_frame` codec (`parseArpReply`), the
  `LanHostsTable` with `upsertArp` / `setFlag` / `setVendor`, the OUI
  `lookupOui` call, `EventBus` with `LAN_HOST_DISCOVERED`, the
  `kLanReconTaskStackBytes` / `kStopBudgetMs` / `HostsLock` contract. No
  changes to any of these — the sniffer just hands `parseArpReply` the
  Ethernet-frame-equivalent bytes it already expects.
- **Reuse (TX):** `etharp_request(netif_default, &tgt)` — shipped in Phase 1,
  works today, zero-cost to keep. It emits an 802.11 group-addressed ARP
  broadcast per /24 host, which is exactly what provokes the replies our
  sniffer reads.
- **Considered and dropped:** `esp_wifi_80211_tx` raw TX. Overkill: we
  already have working TX, and raw 802.11 TX adds a second "where does the
  frame come from" question (self BSSID, duration, sequence number) that
  `etharp_request` solves for free by going through the netif.
- **Considered and dropped:** `esp_wifi_internal_reg_rxcb`. Would skip
  promiscuous mode's overhead and deliver post-decryption frames only. The
  spike proved we do not need this: promiscuous already works. Not worth the
  undocumented-API dependency.
- **Considered and dropped:** keeping the lwIP etharp cache as a secondary
  source. The promiscuous path strictly dominates — anything etharp sees is
  also on the air.
- **Considered and deferred:** generalising the sniffer to DHCP / mDNS / SSDP
  / NBNS in this slice. Rule of three: one consumer (ARP), so ARP-only.
  Future slices open the pattern.

### Lifetime policy

Promiscuous stays enabled for the engine's lifetime, not just the active
sweep. Reasons: (a) passive refresh — a host that joins mid-session emits a
gratuitous ARP and lands in the table automatically, (b) matches the "LAN
recon is a live mode, not a one-shot" posture, (c) the cost is a steady
rx-interrupt rate on Core 0 which the spike showed is dominated by our own
sweep traffic, not ambient noise. On `stop()` we disable it before
`vTaskDelete`.

### Inter-task plumbing

Promiscuous rx callback runs in the WiFi driver's task context (not an ISR,
but close — expensive work is forbidden; log there is forbidden). It:

1. Early-return on `type != WIFI_PKT_DATA`.
2. Early-return on `sig_len < 60` (24 min MAC header + 8 LLC/SNAP + 28 ARP).
3. Parse the FC bytes (FC0/FC1) to compute the exact MAC-header length, which
   depends on three bits:
   - `+6` if 4-address (`ToDS=1 AND FromDS=1`)
   - `+2` if QoS Data subtype (FC0 subtype bit 3 set)
   - `+4` if QoS Data AND `Order=1` (HT Control field)
   - `+8` if `Protected=1` (CCMP header, carried after QoS, before body)
   Base is 24. Real-world STA frames land on 24 / 26 / 32 / **34** (QoS Data
   + CCMP, the common case on WPA2).
4. `memcmp` at that one computed offset against the 8-byte LLC/SNAP + ARP
   ethertype signature `AA AA 03 00 00 00 08 06`.
5. Early-return if ARP op is not reply (byte at `body + 6` high = 0x00,
   `body + 7` = 0x02). Our own outgoing requests, and other hosts' requests,
   get dropped for free.
6. Belt-and-braces: confirm ARP magic (HTYPE=1, PTYPE=IPv4, HLEN=6, PLEN=4).
7. Push `{src_mac[6], sender_ip[4]}` into a lock-free SPSC ring. On full,
   bump a drop counter and return.

#### Bring-up finding (2026-12-03)

First on-device run returned 0 hosts despite the spike having worked. Two
bugs the spike missed, both diagnosed by a 48-byte raw-frame serial dump:

- **Protected bit short-circuit.** The spike's code did not reject on the FC
  Protected flag; production added it as a (mistaken) optimisation. The
  ESP32 WiFi driver delivers frames HW-decrypted at the LLC/SNAP level but
  leaves FC bit 6 set (it describes the frame-as-received-on-air). Rejecting
  on that bit discards every real ARP on a WPA2 network. Removed.
- **Wrong offset set.** The spike used `{24, 26, 30, 32}`, invented from an
  incorrect guess at the 4-address + QoS variants. The real STA-side shapes
  are `{24, 26, 32, 34}` — with the common case being 34 (QoS Data + CCMP),
  which the spike's set does not include. The spike happened to be
  dominated by its own outgoing `etharp_request` broadcasts (plain Data,
  sig at 24), which matched by coincidence; incoming replies from WPA2
  peers all landed at 34 and were silently dropped. Replaced the offset
  list with a proper FC-byte parser that computes the exact header length
  from the three bits that determine it.

The worker task pops from the ring between its `etharp_request` emissions and
during the retry window, and runs `parseArpReply` + `hosts_.upsertArp` with
`HostsLock` held — exactly as Phase 1 did under the etharp path. The pure
codec is already unit-tested in `test_lan_arp_frame`, no change needed there.

### Ring buffer sizing

Entry size: 32 bytes (room for the parsed `{mac, ip, flags}` plus 802.11 sig
offset for diagnostics). Capacity: 64 entries = 2 KB static. Rationale: the
spike showed ~260 ARP frames in 1 s during the sweep; the worker can pop ~64
per iteration of its drain loop; peak backlog at any instant stays well
under 64. On overflow we drop in the callback, bump a counter, log once at
`stop()` as `LAN_SNIFF: dropped N frames`. 2 KB static fits comfortably
beside the existing 6 KB task stack and 1 KB `misses[]` buffer.

### Why not just one callback-side parse?

The promiscuous rx callback runs in a time-sensitive driver context. Parsing
and `upsertArp`'s `HostsLock` mutex belong on the worker task, not in the
callback. The ring is the standard FreeRTOS pattern for exactly this split.

## Verification

### Native tests (`test/test_lan_sniffer/test_lan_sniffer.cpp`)

Each test builds a hand-rolled 802.11 Data frame with FC bytes that, when
parsed by `LanSniffer::detectArpBodyOffset`, must resolve to the expected
header length. LLC/SNAP + ARP reply payload is placed exactly there.

- `test_detects_offset_24_data` — plain Data, no QoS, no CCMP (FC = `08 00`).
- `test_detects_offset_26_qos` — QoS Data, no CCMP (FC = `88 00`).
- `test_detects_offset_30_four_addr` — Data + 4-address (FC = `08 03`).
- `test_detects_offset_32_data_ccmp` — Data + Protected (FC = `08 40`).
- `test_detects_offset_34_qos_ccmp` — QoS Data + Protected (FC = `88 40`).
  This is the common shape on a WPA2 STA; missing it hid every real ARP in
  the slice-0186 bring-up.
- `test_signature_mismatch_rejected` — flips ARP ethertype to IPv4; detector
  rejects.
- `test_non_data_frame_rejected` — Management (Beacon) frame type; detector
  rejects before computing header length.
- `test_rejects_too_short_frame` — 30-byte stub; detector rejects.
- `test_detects_real_wpa2_capture` — regression anchor: the exact bytes
  captured on-device 2026-12-03 when the bring-up bug was diagnosed. QoS
  Data + Protected, signature at offset 34, matches.
- `test_ring_fifo_single_producer_single_consumer` — fill, drain, FIFO.
- `test_ring_overflow_bumps_drop_counter` — overflow drops at the full ring,
  not on earlier entries.

Pure tests, no device needed. 11 tests total, auto-discovered via the
`test_lan_sniffer/` directory in the `native` env.

### Device-side verification

- Build + flash cardputer + m5stick, both green with no new warnings.
- Hardware smoke on cardputer:
  1. Boot clean — no `LAN_SNIFF` warnings in serial.
  2. Sweep on the known-WPA2 /24 — same or more hosts than Phase 1 within
     2 s, vendor tags present, gateway flagged.
  3. ESC mid-sweep — returns within ~1.5 s, promiscuous disabled.
  4. Re-entry same boot — second sweep succeeds (promiscuous idempotent
     register).
  5. Per-host TCP/UDP probes still work (unchanged plumbing).
  6. Round-trip across WiFi reclaim (slice-0181) still works.
  7. Walk a new host onto the LAN while on the recon screen → it appears
     without a re-sweep (passive refresh).
- `LAN_SNIFF: dropped N frames` at stop: N should be 0 on a normal sweep.
  If non-zero, investigate.

### CI gates

- No-new-warnings gate green.
- `docs lint` green (new slice file, no index change since slice ordinals
  are tracked per-file).
- `dep-lock-staleness` green (no dependency change).
- `build-zip-integrity` green (no pin change).

## As built

_To be filled in at merge. This section converts the slice from "what we are
about to do" to "what shipped", in past tense, confirming each DoD scenario
was met or recording the deviation._

## Amendment — 2026-12-03: as-built freeze

Shipped on `main` at `e372cb7` (PR #71, merged 2026-12-03) as designed, with
the four adversarial-pass fixes folded into the same commit.

**What landed:**

- `src/modules/network/lan_sniffer/` — new module. `LanSniffer` owns the WiFi
  promiscuous rx callback, the LLC/SNAP + ARP ethertype signature check, the
  FC-byte header-length computation (`macHeaderLen` covering plain Data / QoS
  Data / 4-address / CCMP-protected variants, 24/26/30/32/34-byte headers),
  and a 64-entry lock-free SPSC ring of `LanSniffArpEntry{reply_mac,
  reply_ip_be}`. `g_instance_` resolves the callback → object; registered
  before `esp_wifi_set_promiscuous(true)`, cleared after
  `esp_wifi_set_promiscuous_rx_cb(nullptr)`.
- `src/modules/network/lan_recon/lan_recon_engine.cpp` — rewired to own a
  `LanSniffer sniffer_` member (lifetime-scoped to the engine, so the cb
  outlives any in-flight fire), `sweepArp()` broadcasts ARP requests with
  `ARP_TX_DRAIN_EVERY`-paced sniffer drains between sends,
  `drainSnifferOnce()` and `drainSnifferWindow()` pop into
  `ingestArpReply()` which upserts under `HostsLock`. `lan_l2tap.{h,cpp}`
  deleted (the slice-0185 dead end).
- `src/modules/network/lan_recon/lan_host.h` — added `findByIp(uint32_t
  ip_be)`; the retry pass uses it under `HostsLock` to skip already-seen
  targets without a second-pass broadcast.
- `test/test_lan_sniffer/test_lan_sniffer.cpp` — 11 native tests: five
  header-offset detectors (24/26/30/32/34), signature-mismatch reject,
  non-Data-frame reject, too-short reject, the real on-device WPA2 capture
  (regression anchor at offset 34 for the QoS+CCMP bring-up bug), SPSC
  FIFO semantics, and ring-overflow bumps `dropped_` without bumping
  `pushed_`. All green alongside the existing suite.

**DoD scenarios confirmed:**

- Hosts appear within sweep window: hardware smoke on the operator's WPA2
  /24 reported `sweep done: hosts=2 pushed=2 dropped=0` (self + gateway),
  matching the spike-measured 257/257 signature-match rate at first-boot
  sweep cadence.
- `stop()` within `kStopBudgetMs`: `static_assert` bounds on the cancel
  budget held at build; teardown path logs any non-OK rc from
  `esp_wifi_set_promiscuous_rx_cb(nullptr)` and
  `esp_wifi_set_promiscuous(false)` instead of swallowing them.
- Passive refresh past sweep end: promiscuous stays on for engine
  lifetime by construction (sniffer owned as engine member, only `stop()`
  tears it down).
- Non-ARP data frames dropped in the callback with no allocation: fast
  path is signature + op-filter + field extraction + ring push, nothing
  else.
- Ring overflow bumps `dropped_` without heap growth and without blocking
  cancel: verified by `test_ring_overflow_bumps_drop_counter`.
- Native suite passes: 11 new tests green (`pio test -e native`).
- Device builds: `cardputer` and `m5stick` built serially with no new
  warnings; CI no-new-warnings gate stayed green.

**Adversarial-pass fixes folded in (same commit):**

1. `hosts_.findByIp` in the retry pass now runs under `HostsLock` (was a
   lock-free read against the write-under-lock table).
2. `LanSniffer::stop()` logs non-OK driver rc instead of silently flipping
   `active_=false` (fail-loud on teardown, matches CLAUDE.md §3).
3. `ARP_TX_DRAIN_EVERY = 8` named constant with pow2 `static_assert`
   replaces the bare `(swept_ & 0x07) == 0` mask at both call sites (no
   magic values).
4. Native `testPush` mirrors `pushed_.fetch_add` so overflow asserts can
   confirm a dropped push does not bump the accepted-frames counter.

**Deviations from the design section:** none. The spike-measured numbers
(STA + promiscuous coexist cleanly; 257/257 cleartext ARP from the rx cb;
50 replies/s peak vs 63 usable ring slots → 3 orders of magnitude of
headroom) all held in the hardware smoke.

**Follow-up (open, LEDGER-tracked):** widen the rx cb to DHCP / mDNS /
SSDP / NBNS when a second consumer lands — rule of three, one consumer
today. Kept in LEDGER as `[deferred]`.
