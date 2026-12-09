---
id: '0234'
title: "LanSniffer passive widening: DHCP + mDNS + SSDP + NBNS + LLMNR via static dispatch table"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Implement ADR-0233: widen `LanSniffer` from ARP-only to five passive discovery protocols
behind one static dispatch table and one SPSC ring of tagged variant entries. ISR path
stays zero-heap; all parsing happens in the worker. Closes the long-standing LEDGER
line about the LanSniffer rx widening.

## Definition of Done

- **Given** the `LanSniffer` rx callback dispatches on ethertype + UDP destination port
  via a `constexpr` table
- **When** a frame arrives at any of the five target ports (67/68, 137, 1900, 5353, 5355)
  or carries an ARP body
- **Then** the callback pushes one tagged `LanSniffEntry` into the ring with the raw
  L4 payload copied, and the worker's protocol-specific parser updates the matching
  `LanHost` record (hostname, services list, OS hint, vendor hint) depending on the
  protocol.

- **Given** native unit tests for the five parsers
- **When** `pio test -e native` runs
- **Then** the test count rises by at least 10 (two per protocol: a happy-path parse and
  an edge case), and every test passes.

- **Given** both device envs build serially with the new 17 KB `.bss` ring (32 slots x
  ~534 B)
- **When** `pio run -e cardputer -j 2` then `pio run -e m5stick -j 2`
- **Then** both succeed; RAM report grows by the measured ring size relative to
  slice-0231 baseline; flash grows by the parser code (expected ~3-5 KB).

## Design

### What existing code was considered

Searched for existing DNS, DHCP, and HTTP parsers in the tree:

- `src/modules/sniffer/traffic_proxy.cpp` has a DNS-query parser used by the captive
  portal path, but it works on the server side (synthetic responses) and parses only
  the query name section. The mDNS/LLMNR handler here needs PTR/SRV/TXT response
  decoding, which is more. Considered sharing a wire-format reader; deferred to the
  rule-of-three trigger (a third DNS consumer).
- `src/modules/ap/arduino_captive.cpp` has HTTP request parsing for the portal endpoint.
  SSDP is HTTP-over-UDP so the header-grep is similar, but the portal parser is
  WebServer-coupled. SSDP needs a bare header scanner over a UDP payload; wrote one
  inline.
- No existing DHCP or NBNS parsers. Both are small; wrote inline.

### Types

`LanSniffKind` enum tags the frame class. `LanSniffEntry` is the single ring entry type,
sized to the 512 B payload ceiling plus header. `LanSniffArpEntry` stays for the old
ARP-only test hook as a convenience view, populated only when `kind == kArp`.

### Dispatch

`constexpr` port-to-kind table in the anonymous namespace of `lan_sniffer.cpp`. The rx
callback:

1. Confirms LLC/SNAP (unchanged).
2. Reads ethertype:
   - 0x0806 (ARP) -> existing path, tag `kArp`, enqueue.
   - 0x0800 (IPv4) -> read IHL + protocol byte. For protocol 17 (UDP), read src+dst
     ports. Look up the dst port in the table; on a hit, copy up to `kMaxPayload`
     bytes of UDP payload into the ring entry with the tag; on a miss, drop.
3. Anything else: drop (count in existing `dropped_` counter).

`kMaxPayload` = 512 B (ADR-0233 heap analysis).

### Parsers (worker)

- **DHCP**: scan option TLVs. Extract Option 12 (Host Name), Option 60 (Vendor Class
  Identifier), Option 55 (Parameter Request List, hashed into a small OS-fingerprint
  table: order and identity of the list identifies the DHCP client stack and so the
  OS family). Also pull the DHCP server IP from the Server Identifier option (54) on
  OFFER/ACK for gateway identification.
- **mDNS / LLMNR**: both are DNS wire. One shared decoder reads the answer section's
  first PTR record (for `_services._dns-sd._udp.local` replies: the service type is
  the rdata; for host records: the owner name is the host). Clamp the pointer-chase
  loop depth at 8 to avoid pathological recursion.
- **SSDP**: linear scan for `USER-AGENT:` and `SERVER:` headers up to the first blank
  line. Case-insensitive on the header name. Copy the first ~63 bytes of the value
  into a small buffer for the LanHost vendor-hint slot.
- **NBNS**: name-service replies carry the 32-byte first-level-encoded NetBIOS name,
  which decodes to a 16-char uppercase name (last byte is the suffix type).

Each parser is <~80 lines and lives in `lan_sniffer_parsers.{h,cpp}` to keep the
sniffer file focused on the dispatch path.

### Engine integration

`LanReconEngine` grows one `ingestX` for each kind. Each `ingestX` updates the matching
`LanHost` field in place:

- DHCP hostname -> `LanHost.name` if currently empty (DHCP hostname beats synthetic
  names, loses to an SSDP `friendlyName` already present).
- mDNS/LLMNR hostname -> same precedence as DHCP.
- SSDP USER-AGENT -> `LanHost.vendor_hint`.
- NBNS name -> `LanHost.nbns_name` (new field, 17-byte array, padded to 20 B on struct
  to keep the alignment).
- Service strings (`_airplay._tcp`, etc.) -> append to `LanHost.services` (existing
  list), de-duped.

The engine's `drainSnifferOnce` switches on `entry.kind` and routes to the right
`ingestX`; the ARP path's behaviour is unchanged.

### Heap and contiguous-ask posture (per CLAUDE.md §5)

- Ring: 32 slots x `sizeof(LanSniffEntry) == 528 B` = **~16.9 KB heap** (not `.bss`:
  the `LanSniffer` lives as a member of a `std::unique_ptr<LanReconEngine>` owned by
  the screen, so the ring is heap-allocated at engine construction, released at screen
  close). Contiguous ask: ~17 KB against the post-WiFi-init ~43 KB ceiling; safe.
- Parsers: zero-heap; all work in a stack buffer the size of the payload slot and in
  the `LanHost` record that already exists.
- ISR: callback never allocates. Only memcpy + atomic push.

### Considered and rejected

- **Full p0f / TLS SNI in this slice**: out of scope per ADR-0233; those live under
  their own LEDGER entries and need TCP-flag filtering in the callback.
- **Full DHCP option parse**: only the four options named above are extracted.
  Expanding later is additive (new switch case in the TLV loop).
- **Dynamic ring sizing**: 32 fixed slots. The 64-slot knob mentioned in ADR-0233 stays
  a constant, not a Settings knob, until a measured overflow justifies it.

## Verification

- `pio test -e native`: 1480 baseline + >=10 new parser tests = >=1490 green.
- `pio run -e cardputer -j 2`: SUCCESS. RAM grows by the static ring delta
  (~16 KB on top of slice-0231's 70,896 B).
- `pio run -e m5stick -j 2`: SUCCESS. Same RAM delta on m5stick.
- `grep -rn "LanSniffArpEntry" src/ test/`: still present (back-compat view); zero
  behavioural regressions in the ARP path (existing LAN recon ARP tests pass
  unchanged).

## As built

Shipped as designed with one correction to ADR-0233's heap posture claim (see
Amendment below).

### Code landed

- `src/modules/network/lan_sniffer/lan_sniffer.{h,cpp}`: rx callback rewritten.
  Two dispatch paths from one classifier:
  - **ARP** (ethertype 0x0806): existing SHA/SPA extraction, now tagged `kArp`.
  - **IPv4 UDP** (ethertype 0x0800, protocol 17): looks up destination port in
    the `constexpr kUdpDispatch` table and copies up to 512 B of UDP payload
    into the tagged entry.
  Ring entry type changed from `LanSniffArpEntry` (12 B) to `LanSniffEntry`
  (528 B). Capacity dropped 64 -> 32 slots per ADR-0233 heap analysis.
- `src/modules/network/lan_sniffer/lan_sniffer_parsers.{h,cpp}` (new): five
  zero-heap parsers:
  - `parseDhcp` — Options 12 / 53 / 54 / 60.
  - `parseDnsWire` (shared mDNS + LLMNR) — PTR / A / AAAA walk, pointer-chase
    depth capped at 8.
  - `parseSsdp` — HTTP header grep for USER-AGENT / SERVER / LOCATION.
  - `parseNbns` — first-level NetBIOS name decode (16 B -> 15 char + suffix).
- `src/modules/network/lan_recon/lan_recon_engine.{h,cpp}`: `drainSnifferOnce`
  and `drainSnifferWindow` now pop `LanSniffEntry`. New `ingestSniffEntry`
  switches on kind: `kArp` -> existing `ingestArpReply` via `extractArp`;
  everything else -> new `ingestDispatched` that upserts the host by sender
  MAC, applies the OUI tag on first-insert (same as ARP), and routes the
  payload to the matching parser. Parser outputs fold into the host record's
  existing `name` and `banner` fields with "first non-empty wins" semantics so
  ARP-discovered hosts enriched later by DHCP/mDNS get their row populated
  without clobbering an earlier, likely-truer source.
- `test/test_lan_sniffer/test_lan_sniffer.cpp`: migrated to `popArp()` for the
  legacy ARP-only assertions (two-line sed).
- `test/test_lan_sniffer_parsers/test_lan_sniffer_parsers.cpp` (new): 10 tests
  across the 4 parsers, two per protocol (happy path + edge/malformed).

### Verified

- `pio test -e native`: **1490/1490** green (1480 baseline + 10 new parser tests).
- `pio run -e cardputer -j 2`: SUCCESS. RAM 70,896 B (unchanged), Flash
  2,651,703 B (+3,412 B vs slice-0231 baseline for the parser code + dispatch
  logic).
- `pio run -e m5stick -j 2`: SUCCESS. RAM 72,280 B (unchanged), Flash
  2,620,439 B (+3,488 B).

### Memory posture (confirms ADR-0233 heap analysis)

ADR-0233's heap analysis was corrected before ship: the ring is heap, not
`.bss`. The LanSniffer is a member of `LanReconEngine` and the engine is
`std::unique_ptr`-owned by `lan_recon_screen.cpp`, so the ~17 KB (32 slots
× 528 B) ring is allocated at engine construction and released at screen
close. Measured steady-state delta against slice-0231: 0 B RAM on both envs.
The §5-governed constraint is now the contiguous ask at engine construction,
~17 KB against the ~43 KB post-WiFi-init ceiling.

LAN recon's ARP-only behaviour is unchanged on the device; the new parsers
are latent until a frame of their kind is sniffed, which happens from the
first beacon-adjacent DHCP/mDNS/SSDP/NBNS/LLMNR broadcast after the sniffer
starts.

### Hotfix amendments pre-ship (hardware smoke on cardputer, 2026-12-09)

Four defects surfaced during device smoke + an adversarial correctness pass.
All folded in before the first commit:

1. **Bridged-host attribution.** The 802.11 `addr2` TX MAC is the gateway's
   BSSID for any wired-host frame the AP bridges onto WiFi, so MAC-keyed
   enrichment collapsed every wired device onto the gateway row.
   `ingestDispatched` now keys by L3 source IP when present and seeds rows
   with a zeroed MAC; `ingestArpReply` backfills the real MAC on the matching
   ARP reply via a new `LanHostTable::backfillMacByIp` helper. The emitted
   `LAN_HOST_DISCOVERED` payload reports the row's stored MAC (zero until
   backfill), not `addr2`.
2. **Sniffer ring never drained outside the sweep window** (adversarial-pass
   finding #1). `runTask`'s idle request-wait loop called `vTaskDelay(50)`
   with no drain, so the SPSC ring overflowed within seconds on any live LAN
   and the dispatch path never fired post-sweep. Added `drainSnifferOnce()`
   at the head of the idle sleep. This is the fix that makes the slice's
   value prop actually land on-device, not just during the ~2 s sweep.
3. **Parsers moved out of `HostsLock`** (adversarial-pass finding #3). Full
   DHCP TLV walk + DNS pointer chase + SSDP header grep used to run under
   the hosts spinlock, stalling the UI task on core 1. Parsers now write
   into stack-locals first; the lock is taken only for the LanHost field
   commit at the end.
4. **Details screen filter for zero-MAC rows** (adversarial-pass finding #2).
   `LanHostDetailsScreen`'s `LAN_HOST_UPDATED` subscription keyed on `mac`,
   which matched every zero-MAC row and never matched after ARP backfilled
   the real MAC on the engine side. The handler now falls back to IP-keyed
   matching when its own `host_.mac` is zero, re-reading through a new
   `LanReconScreen::readHostByIp` helper so the snapshot picks up the
   backfilled MAC on the next tick.

Also demoted the slice-0200 SSRF-guard log
`ssdp: LOCATION port %u outside allow-list rejected` from `LOG_W` to `LOG_D`
(works-as-designed Webmin / admin-console reject, not a warning).

Smaller items surfaced by the same adversarial pass are ledgered rather than
folded: rogue-DHCP server-id gate on `gateway_ip_`, double-emission of
`LAN_HOST_DISCOVERED` on the IP-seed + ARP-backfill path, `_services._dns-sd`
meta-query false-positive as service_type, `parseDnsWire` discard on a bad
Additional-section OPT, `sniffer_.pushed_` not reset in start(), the
`const_cast<LanHost&>` API seam, and the `LanSniffer` header's "static" wording
that this amendment already corrects in the Design section.

### Hotfix amendments pre-ship, round 2 (hardware smoke on cardputer, 2026-12-09)

Round 1 unblocked real device names populating rows. Smoke-testing them
surfaced five parser-hygiene leaks and one gateway mis-flag that let noise
into `h.name`. All folded in before the first commit:

5. **NBNS group-name leak (WORKGROUP).** `parseNbns` extracted the first
   question's name regardless of whether it was a workstation (unique) or a
   workgroup/browser-election (group). Suffix alone disambiguates `<1B>`,
   `<1C>`, `<1D>`, `<1E>` (always group) but not `<00>` (workstation OR
   workgroup). Added NB_FLAGS G-bit scan over the answer/authority/additional
   RRs and a new `NbnsParseResult::is_group`; engine skips both the
   group-only suffixes and `is_group == true`.
6. **Reverse-DNS PTR leak ("192").** `parseDnsWire` treated any non-underscore
   owner name as a host name, so a `5.1.168.192.in-addr.arpa` query produced
   "192" (first label). Added `.in-addr.arpa` / `.ip6.arpa` suffix check on
   both owner and PTR rdata; those names never land in `host_name`.
7. **mDNS service PTR as hostname ("bender._nfs._tcp.local").** A PTR answer
   for `_nfs._tcp.local` targeting `bender._nfs._tcp.local` dropped the full
   instance string into `h.name`. Now split at the first `._` boundary:
   instance label → `host_name`, service suffix → `service_type`.
8. **Bare-UUID instance labels.** mDNS Sonos / Spotify Connect and SSDP USN
   payloads deliver 8-4-4-4-12 hex instance names that pass the hostname
   shape check. Engine rejects any `parsed_name` whose first 19 chars match
   the UUID prefix pattern before committing to `h.name`.
9. **Gateway mis-flag on 0.0.0.0.** `reply.reply_ip_be == gateway_ip_` with
   both equal to 0 (STA never learned a gateway + ARP probe per RFC 5227
   carrying SPA=0) falsely badged a laptop row as the gateway. Guarded with
   `gateway_ip_ != 0`.
10. **DHCP server-echoed client hostname painted onto the gateway row
    ("iPhone" on a non-tethered network).** DHCP OFFER/ACK/NAK are sent by
    the server (the gateway), so `sender_ip == gateway_ip`. If the server
    echoes the client's Option 12 hostname back in the ACK, our IP-keyed
    ingest path writes that hostname onto the gateway row. Now gated by
    DHCP `message_type`: Option 12 and Option 60 are only trusted on
    client-sent messages (1 DISCOVER, 3 REQUEST, 4 DECLINE, 7 RELEASE, 8
    INFORM). Server-sent types 2/5/6 still drive the `server_ip` adoption
    for `gateway_ip_`, but no hostname attribution. Proper key-by-CHADDR
    handling is slice-0236.

### Re-verified after amendments (round 1 + round 2)

- `pio test -e native -f test_lan_sniffer_parsers`: **14/14** green
  (added 4 regression tests: NBNS group-bit on/off, reverse-DNS owner
  rejection, PTR instance/service split).
- `pio run -e cardputer -j 2`: SUCCESS, RAM 70,896 B unchanged, Flash
  2,653,251 B (+1,320 B over round-1 for the NB_FLAGS scan, reverse-DNS
  check, PTR split, UUID filter, gateway guard, and DHCP message-type gate).
- `pio run -e m5stick -j 2`: SUCCESS, RAM 72,280 B unchanged.

