---
id: '0183'
title: "LAN recon mDNS response decoder + RTSP/VNC TCP probes"
type: slice
status: accepted
date: 2026-12-01
supersedes: []
superseded_by: []
---

## Goal

Second name source on the LAN probe path for devices that answer mDNS but
have no UPnP: decode the PTR response the engine already asks for on
`_services._dns-sd._udp.local`, pull the first instance name, and write it
into `LanHost.name` with the same precedence rule slice-0182 set up
(SSDP/UPnP keeps priority if both yield, mDNS fills the gap on Apple
devices that don't speak UPnP). The slice ships as one additive helper
in `lan_probe.{h,cpp}` (`parseMdnsInstanceName`) and one call site in
`LanReconEngine::probeHostAt` next to the existing SSDP follow-up, both
guarded by `cancel_probe_` between sub-steps like the SSDP path. No new
UDP bit, no new mask, no new timeout.

Two TCP probe ports ride along in the same slice because they are
one-line additions on the proven TCP probe path and the ledger just
named them (slice-0182 reply):
- **554/tcp RTSP** (IP cameras)
- **5900/tcp VNC** (remote control)

Each gets a new `LanProbedPort` bit, one `kProbePorts` row, and one row
in the details-view label table. No new code shape, no new design
decision. The 11-port TCP sweep stays inside the per-port cancel budget
(`LAN_PROBE_TCP_TIMEOUT_MS + LAN_PROBE_HTTP_TIMEOUT_MS < kStopBudgetMs`,
asserted at compile time).

Closes the LEDGER entry **NetBIOS/UDP 137 name-source for Windows
hosts** is NOT closed here: NetBIOS lives on UDP and is its own query
shape (NBSTAT), kept as a follow-up slice so the mDNS decoder lands
unmixed. Same for per-protocol `last_probed_ms` splitting; stays in the
ledger as the minor UX gap it is.

## Definition of Done

- **Given** the LAN recon screen with an Apple device (e.g. an iPhone or
  Apple TV) that replies to the mDNS `_services._dns-sd._udp.local`
  PTR query but does not advertise over SSDP/UPnP
- **When** the operator opens the host's action menu and chooses `Scan UDP`
- **Then** within one UDP probe timeout the row's name column shows the
  first mDNS instance label (e.g. `Iker's MacBook`, truncated to the
  24-byte `LanHost::name` field), the `LAN_PORT_MDNS` bit is set, and
  the details screen (if open on the same MAC, slice-0182 live update
  path) re-renders with the new `Name:` line

- **Given** a host that replies to BOTH SSDP (UPnP friendly name harvested
  in slice-0182) and the mDNS PTR query
- **When** the UDP probe completes
- **Then** the host's `name` field retains the SSDP friendly name;
  the mDNS instance name does NOT overwrite it (SSDP precedence),
  but `LAN_PORT_MDNS` is still set so the port badge renders

- **Given** a host that replies to mDNS with a response whose answer
  section uses DNS message compression pointers (RFC 1035 §4.1.4)
  pointing back into the question section
- **When** `parseMdnsInstanceName` decodes it
- **Then** it follows the pointer, assembles the instance label
  correctly, and rejects a pointer loop (compressed name that points to
  itself or into a cycle) by returning `false` instead of looping

- **Given** a malformed mDNS reply (truncated header, invalid rdlength,
  label length byte > 63 that is not a compression pointer, or an empty
  answer section)
- **When** `parseMdnsInstanceName` runs
- **Then** it returns `false`, leaves the output buffer nul-terminated
  at index 0, and the engine proceeds without writing to `host.name`

- **Given** the LAN recon screen with a non-gateway host whose /24 answers
  on 554/tcp (a plausible IP camera) and another host that answers on
  5900/tcp (a VNC-exposed desktop)
- **When** the operator runs `Scan TCP` on each
- **Then** each row lights the corresponding new port badge (`554`,
  `5900`), the details view lists `RTSP` and `VNC` by name, and the
  cardputer build still fits (no SRAM or flash regression beyond the
  one new `kProbePorts` row each adds)

- **Given** a rescan path
- **When** the operator presses `Scan TCP` on a host that previously had
  only HTTP open
- **Then** the full 11-port set is re-swept and the ports_mask reflects
  the fresh snapshot (TCP bits wiped per the slice-0180 scope rule, UDP
  bits preserved)

## Design

### What was considered

Grepped `src/modules/network/lan_recon/` for existing mDNS plumbing:
`buildMdnsServicesQuery` (slice-0180) already crafts the PTR query at
`lan_probe.cpp`, and `netUdpProbeCapture` (slice-0182) already returns
the first datagram's bytes to the caller. The slice-0180 engine
discards the reply bytes after checking `n > 0`; we keep that
`n > 0` → set bit path for presence and add one more call on the same
buffer to extract the name. No new socket helper, no new timeout, no
new scope.

Considered reusing the public `ESPmDNS` library the Arduino-ESP32 fork
ships: it binds a responder on `5353/udp`, which fights our single-radio
STA budget and the existing engine's socket; it also depends on
`AsyncUDP` which drags more bytes than the ~200 LOC decoder the three
response shapes we care about need. Rejected.

Considered extending the slice-0180 mDNS PTR to additionally send per
instance resolution queries (`PTR` → `SRV` → `TXT`): richer data but
3× the on-wire traffic and 3× the latency per host, with no existing
UI slot for `SRV`/`TXT` content. Deferred as a future "mDNS deep
resolve" feature behind an explicit toggle.

### Decoder shape

`parseMdnsInstanceName(const uint8_t* dgram, size_t n, char* out, size_t out_len) -> bool`
lives in `lan_probe.{h,cpp}`. Pure, no sockets: takes the datagram
bytes the caller already captured, writes the first instance label,
returns true on success. Native-testable alongside the slice-0182
name-harvest tests.

Steps:
1. Validate the 12-byte DNS header (QR=1, ANCOUNT >= 1). A reply with
   ANCOUNT=0 is a legitimate "I have no services" and returns false.
2. Skip the question section by walking each question's QNAME
   (compressed or literal) + 4 bytes of QTYPE+QCLASS.
3. For the first answer RR:
   - Parse NAME (may be compressed).
   - If TYPE != PTR (12) or CLASS not IN (1), return false. (We asked
     for PTR only; non-PTR answers are either badly formed replies or
     Google Cast's piggyback, which has no instance label in the shape
     we expect.)
   - Read RDLENGTH, then decode the RDATA as a DNS name. The instance
     name is the FIRST label of the resulting FQDN; we copy only
     that label (printable 7-bit ASCII only, drop anything else) into
     `out`, nul-terminate, clamp to `out_len`.
4. Guard every label walk against:
   - Pointer loops: track the number of hops and bail at 8 hops (a
     real response has depth 1 or 2; 8 is a conservative ceiling).
   - Out-of-range offsets: a compression pointer whose offset is past
     `n` returns false.
   - Length byte > 63 that is not a compression pointer (top 2 bits
     != `11`) returns false.

The decoder treats the datagram as untrusted network data: no
`memcpy`/`strcpy` without bounds, no unchecked offset arithmetic,
nothing writes past `out_len - 1`.

### Engine wiring

Inside `probeHostAt` the UDP leg already calls
`netUdpProbeCapture` with the mDNS query and its reply buffer. We add
one line right after the existing `local_mask |= (1u << LAN_PORT_MDNS)`
setting path:

```cpp
if (!cancel_.load() && !cancel_probe_.load() && local_name[0] == '\0') {
    char mdns_name[24];
    if (parseMdnsInstanceName(mdns_reply, n, mdns_name, sizeof(mdns_name))) {
        strncpy(local_name, mdns_name, sizeof(local_name) - 1);
        local_name[sizeof(local_name) - 1] = '\0';
    }
}
```

The `local_name[0] == '\0'` guard enforces SSDP precedence: if the
earlier SSDP follow-up already filled a friendly name, mDNS does not
overwrite. If the operator later re-probes UDP on a host that had both,
the UDP scope wipes `name` to empty first (slice-0182 symmetry rule), so
whichever reply arrives first in the next sweep wins; we keep SSDP's
reply first in the engine order so SSDP still typically wins.

### TCP additions

`LanProbedPort` gains `LAN_PORT_RTSP = 9` and `LAN_PORT_VNC = 10`. Bits
11/12 become MDNS/SSDP (shifted up by 2). The mask is in-memory only, so
the shift is free; the enum is the only external reference. `LAN_PORT_TCP_LAST`
becomes 10, `LAN_PORT_COUNT` becomes 13. `LAN_PORT_TCP_MASK` grows by the
two new bits; `LAN_PORT_UDP_MASK` unchanged. `kProbePorts` in the engine
gains `{554, LAN_PORT_RTSP, false}` and `{5900, LAN_PORT_VNC, false}`;
neither does banner grab (RTSP would need a crafted OPTIONS request,
and VNC's handshake is binary, both out of scope). The details-view
label table in `lan_host_details_screen.cpp` gains `RTSP`/`VNC` rows;
the inline label table in `lanHostPortsLabel` (lan_host.h) gains
`"554"`/`"5900"`.

The 11-port sweep per host adds ~1.8 s to worst-case TCP probe time
(2 ports × 900 ms per-port budget), but the single-port cancel budget
stays unchanged, so `kStopBudgetMs = 1500` and the existing
`static_assert` still hold.

### Precedence rule, written down

For `LanHost.name` the priority order, highest first:
1. SSDP `friendlyName` (slice-0182)
2. mDNS PTR first-instance label (this slice)
3. (empty)

If the engine wants to add NetBIOS later it slots between 2 and 3 for
Windows hosts: SSDP first because UPnP friendly names are
user-configured, mDNS second because Apple's defaults are polished,
NetBIOS last because its name is often the raw hostname and least
curated. We encode this by writing in reverse order (NetBIOS first,
mDNS over, SSDP last) with no overwrite-if-nonempty guard, OR by
writing in forward order with the `name[0] == '\0'` guard this slice
uses. Both work; the forward-with-guard approach makes the precedence
visible at the call site, which we prefer.

## Verification

Unit tests in `test/test_lan_mdns_decode/test_lan_mdns_decode.cpp`:

- `test_parse_mdns_valid_literal_ptr` — a hand-crafted reply with an
  uncompressed PTR answer of
  `_airplay._tcp.local → Iker's MacBook._airplay._tcp.local`;
  expect `Iker's MacBook` in the output buffer.
- `test_parse_mdns_with_compression_pointer` — same reply but the
  answer's NAME uses a 0xC00C pointer to the question section; expect
  the same instance name extracted.
- `test_parse_mdns_pointer_loop_rejected` — crafted reply where the
  pointer at offset X targets itself; expect `false`, empty buffer.
- `test_parse_mdns_out_of_range_pointer_rejected` — pointer offset
  past `n`; expect `false`.
- `test_parse_mdns_zero_ancount_returns_false` — valid header but
  ANCOUNT=0; expect `false`.
- `test_parse_mdns_oversize_label_rejected` — a label length byte of
  128 (not a valid pointer, not a valid length); expect `false`.
- `test_parse_mdns_truncates_long_instance_name` — instance label of
  48 bytes, output buffer 16; expect nul-terminated 15-char prefix.
- `test_parse_mdns_strips_control_bytes` — instance label containing
  0x00..0x1F bytes other than the terminating nul; expect those bytes
  dropped from the output.

The 554/5900 TCP additions are covered by the existing
`test_lan_probe_state` ports-label tests once the label tables are
extended; one new row in `test_ports_label_renders_new_ports_in_order`
asserts `554` and `5900` render together.

Device verification (operator spot-check, logged in As built):
- An iPhone or Apple TV on the LAN that does NOT speak UPnP: run
  `Scan UDP` and see the Name column fill with the device's user-set
  name.
- Any device that speaks BOTH SSDP and mDNS (common: Chromecast,
  Sonos): run `Scan UDP` and confirm the SSDP friendly name shows,
  not the mDNS instance label.
- An IP camera on the LAN: run `Scan TCP` and confirm the 554 bit
  lights in the row AND the details view.
- A desktop with VNC exposed: same for 5900.

## As built

Shipped as designed. One deviation from the Design section: the engine does
NOT need the `local_name[0] == '\0'` guard around the mDNS write, because
the UDP leg's record order already encodes the precedence rule: mDNS runs
first, SSDP runs second and overwrites `local_name` on a hit via
`parseUpnpFriendlyName`. If SSDP yields a friendly name, it wins; if SSDP
is silent (or the port is closed), the mDNS instance name stays. This is
the forward-order-with-no-guard variant mentioned in the Design precedence
section and is cheaper by one branch per probe.

The `parseMdnsInstanceName` helper lives in `lan_probe.{h,cpp}` next to
the slice-0180 `buildMdnsServicesQuery`. The datagram walker
(`walkDnsName` in an anonymous namespace) is the one piece of new
machinery: hop-capped at 8 (real responses have hop depth 1-2), rejects
self-pointing loops, out-of-range offsets, and the reserved 0x80 /
0x40-prefixed length byte. Instance labels starting with `_` are skipped
so service-type PTRs (e.g. `_airplay._tcp.local`) do not leak into the
`name` field; the first non-underscore first-label wins.

11 native tests in `test_lan_mdns_decode` cover: valid literal PTR,
compression pointer through the question section, self-pointing loop
rejection, out-of-range pointer, zero ancount, QR=0 (not a response),
oversize label byte (0x80 prefix), long-label truncation to the output
buffer, non-printable byte stripping, service-type-skipped +
instance-taken from a two-record reply, and short-datagram guard.
Combined with the slice-0180/0182 tests the LAN recon suite is at 56
native assertions.

TCP additions: `LAN_PORT_RTSP = 9` (554) and `LAN_PORT_VNC = 10` (5900)
added to the enum, `LAN_PORT_MDNS`/`LAN_PORT_SSDP` shifted to 11/12
(mask is in-memory only so the shift is free), `LAN_PORT_TCP_LAST`
bumped to 10, `LAN_PORT_COUNT` to 13, both bits added to
`LAN_PORT_TCP_MASK` and to the three label tables
(`lanHostPortsLabel`, `kProbePorts`, details-screen `kPortLabels`).
Full cardputer build still fits (RAM 25.5%, flash 78.4%); no change
vs. the pre-slice baseline since the decoder is ~1.6 KB flash and the
TCP additions are two kProbePorts rows.

Operator spot-check deferred to live run on a mixed-device LAN (Apple
TV, non-UPnP device, IP camera, VNC desktop); recorded in LEDGER as a
sibling of the slice-0182 operator-verify item.

The static_assert on per-port cancel budget
(`LAN_PROBE_TCP_TIMEOUT_MS + LAN_PROBE_HTTP_TIMEOUT_MS < kStopBudgetMs`)
was NOT touched: the 11-port sweep grows total TCP probe time but the
single-port cancel latency is unchanged, which is what the budget
protects. Worst-case total TCP sweep now ~9.9 s; stop() still exits in
<= 900 ms.
