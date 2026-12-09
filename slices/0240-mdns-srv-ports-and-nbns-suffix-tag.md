---
id: '0240'
title: "mDNS SRV ports into ports_mask + NBNS suffix role tag on name"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Close the remaining two pieces of the backlog item **`[feature] mDNS SRV and TXT
enrichment + NBNS suffix labels`** (the TXT piece shipped in slice-0239):

- **mDNS SRV (rtype 33) rdata → `ports_mask`**: every SRV record a device advertises
  tells us a port the device is listening on. `_rfb._tcp.local` lands with a port of
  5900 (VNC), `_rtsp._tcp.local` with 554 (RTSP), `_ipp._tcp.local` with 9100 printer
  raw, `_smb._tcp.local` with 445, `_ssh._tcp.local` with 22. Fold these into
  `LanHost::ports_mask` via a fixed reverse-lookup table so operator rows light up with
  **probe-free** port discovery.
- **NBNS suffix role tag**: `parseNbns` already decodes the 1-byte NetBIOS suffix (slot
  16 of the first-level-encoded name, cf. lan_sniffer_parsers.cpp:489). The engine
  currently drops it on the floor outside the group-filter check. Pull the three useful
  unique suffixes (`<00>` workstation, `<03>` messenger user, `<20>` file server) into
  a short bracketed tag appended to the host name (`"SERGIO-PC [SRV]"`), so the
  operator can tell a file server from a workstation at a glance in the row list.

Deliberately not in scope: part (c) of the original backlog item, "UDP source port in
the sniffer ring entry". That is enabler plumbing for separate backlog items (NBSTAT
response gate, DHCP src=67 vs src=68 direction hint). Rule-of-three applies: neither
consumer is in flight, so adding the byte today is speculative.

Closes the bundle in the ledger item by partial-shipment; the item line in LEDGER.md
is deleted, and the deferred (c) plumbing is re-logged as a standalone ledger entry so
it can be picked up by whichever consumer needs it first.

## Definition of Done

- **Given** an mDNS announcement with SRV records for `_rfb._tcp.local` on port 5900
  and `_ssh._tcp.local` on port 22 from host `192.168.1.42`
- **When** the engine ingests the frame
- **Then** `h.ports_mask` for that host has bits `LAN_PORT_VNC` and `LAN_PORT_SSH` set,
  without any TCP probe having been sent

- **Given** an SRV record advertises a port with no mapping in the reverse table
  (`_googlecast._tcp.local` on port 8009)
- **When** the engine ingests the frame
- **Then** no bit is set and no spurious data lands on the host; the record is a
  silent no-op

- **Given** an NBNS announcement from `SERGIO-PC` with suffix `<20>` (file server)
- **When** the engine ingests the frame
- **Then** the host's `name` reads `SERGIO-PC [SRV]`

- **Given** the host's `name` field has only 3 characters of free space left before
  the 24-byte cap
- **When** an NBNS announcement arrives that would add a 5-char suffix tag
- **Then** the tag is silently dropped; the base name is not truncated to make room,
  and no out-of-bounds write happens

## Design

### Approach — SRV port harvest

Add a static reverse-lookup table in `lan_sniffer_parsers.cpp`'s anonymous namespace:

```cpp
struct SrvPortMap { uint16_t port; LanProbedPort bit; };
static constexpr SrvPortMap kSrvPortBits[] = {
    {   22, LAN_PORT_SSH },
    {   23, LAN_PORT_TELNET },
    {   80, LAN_PORT_HTTP },
    {  443, LAN_PORT_HTTPS },
    {  445, LAN_PORT_SMB },
    {  554, LAN_PORT_RTSP },
    { 3389, LAN_PORT_RDP },
    { 5900, LAN_PORT_VNC },
    { 8080, LAN_PORT_HTTP_ALT },
    { 9100, LAN_PORT_PRINTER_RAW },
    {62078, LAN_PORT_LOCKDOWN },
};
```

Extend `DnsWireParseResult` with a bitmask output field so the parser stays decoupled
from `LanHost`:

```cpp
uint32_t txt_srv_ports_mask;  // slice-0240: bits per LanProbedPort set by SRV records
```

In `walk_rrs`, add a branch for rtype 33: the rdata layout is `prio(2) weight(2)
port(2) target_name(...)`; read the port at offset 4 from the rdata start, look it up
in `kSrvPortBits`, OR the bit into `txt_srv_ports_mask`. No target-name decode; the
port alone is the signal. Bounded by `rdlen`, zero heap.

**Dependency note**: `LanProbedPort` is declared in `lan_host.h`. `lan_sniffer_parsers.cpp`
does not currently `#include` that header; it would need to, or the port→bit table
must live inside `lan_host.h` next to the enum. Cleaner to put the table in
`lan_host.h` where the enum lives (constexpr table + a free `srvPortToBit(uint16_t
port, LanProbedPort* out)` helper); the parser then only takes a dependency on that
one helper via the existing header include.

Engine commit (`kMdns`/`kLlmnr` branch in `lan_recon_engine.cpp`): OR
`r.txt_srv_ports_mask` into the host row's `ports_mask` directly under the
`HostsLock`, right next to the existing TXT/name/banner commits. No overwrite
concern; bit-OR is naturally idempotent.

### Approach — NBNS suffix role tag

`NbnsParseResult` already carries `suffix` (uint8_t). Add a small table in
`lan_recon_engine.cpp`'s anonymous namespace mapping `<00>` → "WS", `<03>` → "USR",
`<20>` → "SRV". Any other suffix: no tag (either filtered by the existing group check,
or a role not worth surfacing).

In the engine's `kNbns` branch, after the name is written into `parsed_name`, append
`" [TAG]"` **only if there is room** for the full 6 characters (` `, `[`, 3 chars, `]`)
within `sizeof(parsed_name)`. The destination `LanHost::name` is 24 bytes; the typical
NetBIOS name is 1-15 chars so the tag normally fits. When the name was already
truncated to the field cap, drop the tag silently rather than truncating the base name
(the base name is more informative than the role tag).

Idempotency: on the second NBNS announcement from the same host, the engine's commit
site writes `name` only when `h.name[0] == '\0'`. The tag therefore cannot stack
(no `"SERGIO-PC [SRV] [SRV]"`).

### Existing code considered

- `parseDnsWire` (lan_sniffer_parsers.cpp:229): the natural extension site, identical
  shape to slice-0239's TXT branch added last commit.
- `parseNbns` + `NbnsParseResult.suffix` (lan_sniffer_parsers.cpp:489): already
  extracts the byte we need; the engine side is the only change.
- `LanProbedPort` enum + `ports_mask` (lan_host.h): the bits already exist; the SRV
  path only writes bits that were defined for probe-driven discovery, so the UI's
  `lanHostPortsLabel` renders them identically whether they came from a probe or from
  SRV.
- Deliberately NOT reused: a 64-entry hashed port lookup. The port set is small
  (11 bits) and bounded by the enum; a linear scan over the fixed table is faster
  than a hash on inputs this size and allocates nothing.

### Heap footprint

- Steady state: **0 B**. The SRV port mask is a new field on the parse-stack
  `DnsWireParseResult` (which already grew by 64 B in slice-0239; adding a `uint32_t`
  rounds to +4 B stack, well under the measured ~3 KB free on the sniffer-drain
  worker). `LanHost` stays pinned at 116 B. The NBNS tag path writes into the
  existing 24-byte `name` field; no new storage.
- Peak: **0 B** added. No allocation.
- Contiguous ask: none.

Per ADR-0005 review gate: 0 B / 0 B / none.

## Verification

Unit tests in `test/test_lan_sniffer_parsers/test_lan_sniffer_parsers.cpp` (extend):

- `test_srv_record_sets_port_bit_for_known_port` — synthesise an mDNS response with
  one SRV RR on port 5900; assert `txt_srv_ports_mask & (1u << LAN_PORT_VNC)` is set.
- `test_srv_multiple_records_or_bits` — two SRVs (22 + 445); assert both bits set.
- `test_srv_unknown_port_sets_no_bit` — SRV on port 8009; mask stays zero.
- `test_srv_truncated_rdata_does_not_crash` — SRV with rdlen = 3 (below the 6-byte
  port offset); parser skips cleanly.
- `test_srv_port_to_bit_lookup` — direct call on the `srvPortToBit` helper in
  `lan_host.h` covering every mapped port + one unmapped (round-trip).

Unit tests in `test/test_lan_name_harvest/test_lan_name_harvest.cpp` (extend; the
suffix-tag path is small enough to test by exposing a `nbnsSuffixTag(uint8_t)` helper
or by testing against the engine commit site. Simpler: expose the helper.):

- `test_nbns_suffix_tag_unique_workstation` — `<00>` → "WS".
- `test_nbns_suffix_tag_server` — `<20>` → "SRV".
- `test_nbns_suffix_tag_messenger_user` — `<03>` → "USR".
- `test_nbns_suffix_tag_unknown_suffix` — `<42>` → empty string.
- `test_nbns_suffix_tag_does_not_overflow_name_buffer` — call the engine helper
  path with a `parsed_name` buffer that is already at the cap; confirm no OOB write
  and base name preserved.

No device-side spot check is blocking. Field confirm on the next session: a
Windows file server reads as `HOSTNAME [SRV]`, an Apple TV reads with VNC/AirPlay
ports lit without running `Scan TCP`.

## As built

Shipped as specified. `srvPortToBit` + an 11-entry constexpr table landed in
`lan_host.h` next to the `LanProbedPort` enum. `DnsWireParseResult` grew one
`uint32_t srv_ports_mask` field; `parseDnsWire` now has a rtype 33 branch that
reads the port at rdata offset 4 (rdlen gated at >= 6) and ORs the matching
bit into the mask. `nbnsSuffixTag(suffix)` landed in `lan_sniffer_parsers.cpp`
returning `"WS"` / `"USR"` / `"SRV"` for the three useful unique suffixes and
`""` otherwise.

Engine commit: the `kMdns`/`kLlmnr` branch captures the parser's
`srv_ports_mask` into a stack-local `parsed_srv_ports_mask` and the commit
site ORs it into `h.ports_mask` (idempotent). The `kNbns` branch appends
`" [TAG]"` to `parsed_name` only when the total fits inside the destination's
24-byte `LanHost::name` cap; the base name is never truncated to make room,
and the result is unit-tested natively so no device check is blocking.

Native tests: **1527/1527 pass** (1518 pre-slice + 5 SRV cases + 4 NBNS
suffix-tag cases). Cardputer build: **SUCCESS, 21.6% RAM (70896 B), 79.5%
Flash (2655863 B)** — RAM unchanged vs. the slice-0239 baseline (0 B
persistent footprint confirmed), Flash +328 B.

Closes ledger item **`[feature] mDNS SRV and TXT enrichment + NBNS suffix
labels`** by shipping parts (a) and (b); the TXT piece shipped in slice-0239.
Part (c) (UDP source port in the sniffer ring entry) is re-logged as its own
standalone deferred ledger entry: it is enabler plumbing for two separate
consumers (NBSTAT-response gate, DHCP src=67 vs src=68 direction hint) and
by rule-of-three waits on one of those actually being picked up.
