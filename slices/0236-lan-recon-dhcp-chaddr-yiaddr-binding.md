---
id: '0236'
title: "LAN recon: authoritative (MAC, IP) binding from BOOTP CHADDR + yiaddr"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Lift the client MAC and IP out of the BOOTP header of server-sent DHCP messages
(OFFER=2, ACK=5) rather than inferring them from the on-air sender fields.
slice-0234's bridged-host attribution fix routes around the 802.11 addr2 TX MAC
by seeding IP-keyed rows with a zero MAC and backfilling via ARP; slice-0235
adds a targeted ARP probe to accelerate that backfill. Both still depend on an
ARP round-trip. A DHCP OFFER/ACK already carries the authoritative pair in its
BOOTP header: CHADDR (offset 28, 16 B) is the client hardware address and
yiaddr (offset 16, 4 B) is the IP the server is assigning. Reading those binds
the real (MAC, IP) on the first DHCP reply, before any ARP, and unblocks
trusting Option 12 hostnames and Option 60 vendor-class on server-echoed ACKs
(slice-0234 currently skips both on server-sent messages exactly because the
sender IP is the gateway's, not the client's).

Closes the LEDGER-tracked follow-up `[feature] LAN recon passive extension:
DHCP CHADDR + yiaddr (opportunity #1 from the slice-0234 adversarial pass)`.

## Definition of Done

- **Given** a DHCP OFFER or ACK sniffed from the gateway on an already-joined
  STA
- **When** the parser sees `htype == 1` (Ethernet), `hlen == 6`, a non-zero
  CHADDR, and a non-zero yiaddr
- **Then** the engine commits the (CHADDR, yiaddr) pair to the LanHost table as
  if ARP had just resolved it: an IP-seeded zero-MAC row is backfilled with
  CHADDR; a brand-new (MAC, IP) pair inserts a new row and emits
  `LAN_HOST_DISCOVERED`; an existing MAC-matching row refreshes `last_seen`.

- **Given** a DHCP ACK whose Option 12 hostname field is populated by the server
  echo path
- **When** the engine binds via CHADDR per the rule above
- **Then** the client's hostname is written to that row's `name` field,
  replacing the slice-0234 server-message skip that currently drops it on the
  floor.

- **Given** native unit tests for the extended `parseDhcp`
- **When** `pio test -e native -f test_lan_sniffer_parsers` runs
- **Then** the suite rises by at least two tests: a BOOTP header happy-path
  decode (CHADDR + yiaddr round-trip) and an edge case (`htype != 1` or
  `hlen != 6` must leave `has_chaddr == false`).

- **Given** both device envs
- **When** `pio run -e cardputer -j 2` then `pio run -e m5stick -j 2`
- **Then** both succeed serially; cardputer flash grows by less than 1 KB; RAM
  does not grow.

## Design

**Parser extension.** `DhcpParseResult` grows four fields: `uint8_t chaddr[6]`,
`uint32_t yiaddr_be`, `bool has_chaddr`, `bool has_yiaddr`. `parseDhcp` reads
them from the BOOTP header at offsets 16 (yiaddr, 4 B BE) and 28 (CHADDR, first
6 B of the 16 B field). Trusted only when `htype` at offset 1 equals `1`
(Ethernet) and `hlen` at offset 2 equals `6`: other link types pad CHADDR
differently, and relayed responses can have `htype == 0` with a sentinel
payload. Zero yiaddr (DISCOVER, DECLINE, RELEASE) leaves `has_yiaddr == false`
so the engine does not create a (real-MAC, 0.0.0.0) row.

Footprint: struct grows by 11 bytes (`chaddr[6]` + `yiaddr_be` padded + two
bools). The struct lives on the worker stack inside `ingestDispatched`, not in
the ring entry or any long-lived allocation: zero `.bss`, zero heap, zero peak.
Contiguous ask: none (no allocation of any size).

**Engine binding path.** `ingestDispatched`'s DHCP branch checks
`r.has_chaddr && r.has_yiaddr`. When true:

1. Call `hosts_.backfillMacByIp(r.chaddr, r.yiaddr_be, millis())`. Semantics
   already in place for slice-0234's ARP-reply backfill: finds a row by IP, if
   its MAC is zero writes the new one and returns the index; else returns -1.
2. If backfill returns -1, call `hosts_.upsertArp(r.chaddr, r.yiaddr_be,
   millis())`. If `inserted`, emit `LAN_HOST_DISCOVERED` with OUI vendor tag.
3. Trust `r.host_name` and `r.vendor_class` for the committed row index,
   regardless of DHCP `message_type`. The slice-0234 message-type gate that
   skipped server-sent hostnames was a workaround for the sender-IP
   misattribution the CHADDR path now fixes; the gate is lifted for messages
   that pass the CHADDR trust check, and kept for those that don't (defensive
   default).

The CHADDR path runs **instead of** the slice-0234 IP-keyed seeding path for
the same frame: once we know the real MAC, there is no reason to insert a
zero-MAC placeholder or queue an ARP probe. Removes one ARP round-trip per
DHCP-leased host from the slice-0235 backfill queue.

**MAC mismatch posture.** `backfillMacByIp` only writes when the existing row's
MAC is zero, so a row already carrying a different MAC for the same IP is
untouched by the CHADDR path. That is the correct conservative stance: a MAC
change for the same IP could be (a) a legitimate DHCP lease transfer, (b) ARP
spoof mid-session, or (c) our own earlier zero-MAC row having been backfilled
with the wrong MAC. The upsertArp path handles cases where the IP is new; it
does not clobber a different MAC either. No additional conflict handling is
part of this slice; a dedicated MAC-conflict audit would be a separate item.

**Relay / BOOTP server ID.** When `giaddr` (offset 24) is non-zero, the DHCP
reply has crossed a relay and the gateway on this subnet is not the DHCP
server. slice-0234 already uses Option 54 (server identifier) rather than the
IP header's src IP to adopt `gateway_ip_`; that stays. CHADDR is still valid in
the relayed case, so the (MAC, IP) binding is independent of relay topology.

**Considered alternatives, rejected.**

- Keeping the IP-keyed zero-MAC + ARP-backfill path and ignoring CHADDR:
  slice-0235 already accelerates that, but each host still costs a probe +
  reply RTT on the air. CHADDR costs zero round-trips and is the authoritative
  record.
- Parsing CHADDR but not yiaddr, binding (CHADDR, sender_ip): would write the
  gateway's IP as the client's IP on server-sent frames, which is the exact
  misattribution we are trying to fix.
- Lifting the slice-0234 message-type gate unconditionally without CHADDR
  trust: brings the "iPhone on gateway row" regression back on the first
  server-sent ACK that echoes Option 12.

**What existing code was considered.** Reused `LanHostTable::backfillMacByIp`
(slice-0234) and `LanHostTable::upsertArp` (slice-0183). Reused the
OUI-on-insert tagging already in `ingestArpReply`. Reused the
`LAN_HOST_DISCOVERED` event payload shape. Deliberately did not reuse the
IP-keyed zero-MAC seed path for CHADDR-trusted frames: inserting a placeholder
and then overwriting it is more operations for no gain. Parser hygiene filters
(UUID, numeric-leading, DHCP message-type gate) stay in place and still apply
to the hostname when the CHADDR trust check fails.

## Verification

- `pio test -e native -f test_lan_sniffer_parsers`: existing 14 tests plus two
  new ones (`test_dhcp_parses_chaddr_and_yiaddr_from_bootp_header`,
  `test_dhcp_skips_chaddr_for_non_ethernet_htype`).
- `pio run -e cardputer -j 2` then `pio run -e m5stick -j 2`: both green
  serially; flash delta under 1 KB on cardputer.
- On-device smoke (operator-verify): on a LAN where slice-0234's smoke showed
  the "iPhone on gateway row" regression, with CHADDR-binding in place:
  (a) the iPhone's row carries the iPhone's own MAC (OUI = Apple) and its own
  IP, without passing through a zero-MAC phase; (b) the gateway row stops
  gaining client hostnames via server-echoed Option 12; (c) new DHCP-leased
  hosts appear with full name/vendor-class on the first ACK, no ARP RTT.

## As built

Shipped exactly as designed. `parseDhcp` reads the BOOTP yiaddr (offset 16, 4 B
BE) unconditionally and the first 6 bytes of CHADDR (offset 28) only when
`htype == 1` and `hlen == 6`. A zero CHADDR leaves `has_chaddr == false` so
DISCOVER/REQUEST on the wire (where CHADDR is the client's own MAC and
non-zero) still bind authoritatively, while OFFER/ACK with `htype=0` relay
sentinels do not land garbage.

`ingestDispatched`'s DHCP branch takes the CHADDR path when both fields are
trusted: hostname + vendor class are committed regardless of DHCP message
type, since the row is keyed on the client. The commit path short-circuits
slice-0234's IP-keyed zero-MAC seed: `backfillMacByIp(chaddr, yiaddr)` picks
up any row the sniffer seeded from an earlier bridged frame; otherwise
`upsertArp(chaddr, yiaddr)` inserts, treated as a first-insert (OUI vendor
tagged, `LAN_HOST_DISCOVERED` emitted). The event payload's IP is set to
yiaddr, not `entry.sender_ip_be`, so the emitted `(mac, ip)` pair is the
client's, not the DHCP server's. slice-0234's client-only hostname gate is
retained as the fallback for messages that fail the htype/hlen trust check.

### Hotfix amendment pre-ship (smoke on cardputer, 2026-12-09)

**Probe start wiped passive content that slice-0234 made durable.**
`probeHostAt`'s pre-probe path carried a pre-slice-0234 assumption that
`host.name` and `host.banner` were exclusively active-probe-derived
(name from SSDP UPnP friendlyName, banner from HTTP GET) and wiped them so
a host that stopped answering would not keep stale values. Since slice-0234:

- `host.name` is passively populated from DHCP hostname, mDNS instance labels,
  and NBNS names. Slice-0236 adds the DHCP CHADDR path.
- `host.banner` is passively populated from DHCP Option 60 vendor-class,
  mDNS service type, and SSDP SERVER / USER-AGENT headers.

The old wipe destroyed those on every rescan. Combined with
`shouldCommitProbeName`'s first-wins semantics for name, and the commit path's
unconditional banner overwrite, this meant a probe that did not harvest a
replacement left the row name-less or banner-less. Observed smoke: opening
details for a passively-named host and running UDP flipped the display to
MAC-only until another passive frame arrived; a TCP rescan of a host that
never ran an HTTP server erased its DHCP vendor-class banner.

Fix: remove both pre-probe wipes; gate the banner commit on
`local_banner[0] != '\0'`. The existing shouldCommitProbeName handles name
precedence correctly without the wipe; the new banner gate preserves
last-writer-wins among real banners (an HTTP banner still overrides a passive
one when the probe succeeds) while refusing to clobber on failure.

### Verification results

- `pio test -e native -f test_lan_sniffer_parsers`: **16/16** green, including
  two new tests: `test_dhcp_parses_chaddr_and_yiaddr_from_bootp_header` and
  `test_dhcp_skips_chaddr_for_non_ethernet_htype`.
- `pio run -e cardputer -j 2`: SUCCESS. RAM 70,896 B unchanged. Flash
  2,653,711 B (+460 B over slice-0234; -36 B vs pre-hotfix).
- `pio run -e m5stick -j 2`: SUCCESS. RAM 72,280 B unchanged.
- On-device smoke: pending re-flash with the UDP-wipe hotfix applied.
