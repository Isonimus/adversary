---
id: '0214'
title: "LAN recon: promiscuous ARP RX + shipped file layout (supersedes 0176's L2 path)"
type: architecture
status: accepted
date: 2026-12-06
supersedes: ['0176']
superseded_by: []
---

## Context

ADR-0176 ("LAN recon Phase 1", 2026-11-30) committed two things that this ADR
replaces for the shipped v0.13.0 feature:

1. The L2 ARP path: ARP requests go out as raw 802.3 frames on
   `esp_vfs_l2tap`, and ARP replies feed the host table via the same L2TAP
   socket. "We do not promisc-sniff while associated" was called out as a
   load-bearing caveat.
2. The engine entry-point names: `net_arp_tx`, `net_tcp_open`,
   `net_http_get`, each sketched as a top-level helper.

Neither survived implementation intact. slice-0178 landed a lwIP-based
`etharp_request` TX plus `etharp_find_addr` RX as a stopgap (the IDF L2TAP
path was more code than it bought us for TX, and the RX side only saw hosts
that lwIP had already resolved itself, which defeated the point of the
sweep). slice-0186 then finished the RX fix by moving to
`esp_wifi_set_promiscuous(true)` with a signature-filter RX callback that
parses ARP replies out of 802.11 data frames directly, including replies
between other hosts. The "no promisc while associated" caveat was dropped:
the WiFi driver happily sits in promisc mode while a STA association is up,
and the extra visibility was the whole point.

The engine file layout also drifted. The helpers live under:
- `src/modules/network/lan_recon/lan_probe.{h,cpp}` - all socket-level
  probes (TCP connect, HTTP banner, SSDP, mDNS, NBNS, UPnP name parse).
- `src/modules/network/lan_recon/lan_arp_frame.{h,cpp}` - pure parsers for
  ARP packet bodies (used by both the sniffer RX cb and native tests).
- `src/modules/network/lan_sniffer/lan_sniffer.{h,cpp}` - the promiscuous
  RX callback plus its lock-free ring buffer.
- `src/modules/network/lan_recon/lan_whitelist.{h,cpp}` +
  `lan_whitelist_sd.{h,cpp}` - whitelist codec (pure, native-tested) split
  from its SD persistence shim (ESP32-only), split out during slice-0208
  when the load path grew a five-state result enum.

None of the sketched `net_arp_tx` / `net_tcp_open` / `net_http_get` names
survived to v0.13.0; they live under `LanReconEngine` member methods or the
`netXxx` namespaced helpers inside `lan_probe.cpp`.

ADR-0176's engine shape, whitelist contract, Phase 2/3 boundary, and
action-menu grammar all shipped as described and remain current. This ADR
replaces only the L2 path and the sketched file layout; it does not
invalidate the rest.

## Decision

Record the shipped state so future readers of ADR-0176 land here instead
of chasing absent files:

1. **RX: promiscuous-mode ARP sniff.** `LanSniffer::start()` installs a
   `WIFI_PROMIS_FILTER_MASK_DATA` filter and an RX callback,
   `LanSniffer::rxTrampoline`. The callback validates frame length,
   computes the 802.11 MAC header length from the FC field via
   `macHeaderLen` (handles ToDS/FromDS, QoS, HT-Control, CCMP), confirms
   the LLC/SNAP + 0x0806 ARP signature at that offset, and pushes parsed
   replies into a lock-free SPSC ring consumed by the LAN recon worker
   on core 0. All three helpers are `IRAM_ATTR` (slice-0212) so the RX
   path survives SD/NVS writes that pull the flash cache off.

2. **TX: lwIP `etharp_request`.** The engine's sweep posts broadcast ARP
   requests through `etharp_request` on the default `struct netif`. The
   L2TAP RX path envisioned in ADR-0176 is not used; promiscuous RX
   makes it unnecessary.

3. **File layout as shipped.** Engine helpers live under:
   - `lan_probe.*` for socket-level probes (TCP connect, HTTP banner,
     SSDP/mDNS/NBNS passive capture, UPnP friendly-name parse).
   - `lan_arp_frame.*` for pure ARP body parsers (reused by
     `LanSniffer::rxTrampoline` and by native tests).
   - `lan_sniffer.*` under `src/modules/network/lan_sniffer/` for the
     promiscuous RX cb + SPSC ring.
   - `lan_whitelist.*` for the pure codec, `lan_whitelist_sd.*` for the
     SD persistence shim with its five-state `LoadWhitelistResult` enum.

4. **Scope caveat for the sweep: IPv4 over ARP on the local /24.** This
   is a property of the mechanism, not an incidental limit: the sniffer
   filters on the 0x0806 ethertype and parses IPv4-over-Ethernet ARP
   bodies. IPv6-only hosts are invisible, as are hosts on a different
   L2 segment. The LAN recon screen surfaces this in its empty-state
   caveat line (slice-0213). Phase 2 (responders) and Phase 3 (ARP MITM)
   inherit the same scope.

## Consequences

Readers of ADR-0176 who hit `superseded_by: ['0214']` land here and see
the shipped shape. ADR-0176 remains the correct "what we decided at
Phase 1 kickoff" record; this ADR is the "what shipped after two in-flight
corrections" record.

The IPv4-only scope is now documented in two places (this ADR + the UI
caveat), closing the final v0.13.0 cleanup-ledger UX/doc item.
