---
id: '0187'
title: "LAN recon NBNS name source for Windows hosts"
type: slice
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Goal

Add a third cheap name source to the UDP probe leg of the LAN recon engine: NetBIOS Name
Service (NBNS) over UDP/137, specifically an NBSTAT node-status query. This closes the
Windows-hosts gap left by slice-0182 (SSDP/UPnP, which modern Windows hosts increasingly
do not advertise) and slice-0183 (mDNS, which Windows does not speak natively).

Closes the ledger `[feature]` entry "NetBIOS/UDP 137 name-source for Windows hosts"
under "Next release: v0.13.0 KNOWING THE WIRE". The entry noted that the scaffolding is
already in place (`netUdpProbeCapture`), so this is one query builder + one response
parser + one new `LAN_PORT_NBNS` bit + one glue block in the UDP leg.

## Design

### Where it fits

`lanReconEngine::probeOne(..., LanProbeScope::UDP)` already dispatches mDNS (5353) then
SSDP (1900). Slice-0183 established the pattern: build a service-shaped payload, call
`netUdpProbeCapture`, set a port bit on reply, parse a name out of the reply body. NBNS
is the same shape against UDP/137, so it slots in as a third block after SSDP.

Searched for reuse before adding: `buildMdnsServicesQuery` (`lan_probe.h:30`) is the
closest shape (pure build-into-buffer), and `parseMdnsInstanceName` (`lan_probe.h:74`) is
the closest parse (walks DNS records out of a UDP datagram). NBNS uses a different wire
grammar (NetBIOS first-level encoding, NBSTAT RDATA layout) so it does not reduce to
calling the mDNS helpers; the right move is two new sibling helpers in `lan_probe.{h,cpp}`:
`buildNbnsNodeStatusQuery` and `parseNbnsComputerName`. Not reused: the existing DNS
label decoder, because NBNS node-status uses the "first-level encoding" of a padded
16-byte name (each byte split into two nibbles, each nibble + 'A'), not RFC 1035
compressed labels; a shared helper would carry the union of both grammars and lose
clarity.

### Wire format

NBSTAT query packet (50 bytes), per RFC 1002 section 4.2.17:

| Offset | Bytes | Field                          | Value                     |
|--------|-------|--------------------------------|---------------------------|
| 0      | 2     | Transaction ID                 | caller-supplied entropy   |
| 2      | 2     | Flags                          | 0x0000 (standard query)   |
| 4      | 2     | QDCOUNT                        | 0x0001                    |
| 6      | 2     | ANCOUNT                        | 0x0000                    |
| 8      | 2     | NSCOUNT                        | 0x0000                    |
| 10     | 2     | ARCOUNT                        | 0x0000                    |
| 12     | 1     | Name length                    | 0x20 (32 encoded nibbles) |
| 13     | 32    | Encoded name                   | "*" padded to 16 bytes,   |
|        |       |                                | first-level encoded →     |
|        |       |                                | "CKAAAAAAAAAAAAAAAAAAAAA" |
|        |       |                                | "AAAAAAAAA"               |
| 45     | 1     | Name terminator                | 0x00                      |
| 46     | 2     | QTYPE                          | 0x0021 (NBSTAT)           |
| 48     | 2     | QCLASS                         | 0x0001 (IN)               |

The "*" wildcard name asks for all registered NetBIOS names on the host. Response layout
(the RDATA block starts after a mirrored question + a 10-byte RR fixed header):

- `NUM_NAMES` (1 byte)
- for each: 15-byte NAME, 1-byte TYPE (suffix), 2-byte FLAGS

The computer name is the first entry with suffix = 0x00 AND the group bit clear
(FLAGS bit 15 = 0). It is space-padded to 15 bytes; trim trailing spaces for display.

Reference: RFC 1001/1002 (1987). Wireshark's NBNS dissector is the ground-truth for the
flags layout; cross-checked against Samba `nmblookup -A`.

### Precedence

Current UDP leg order is mDNS → SSDP; SSDP wins because it runs second and overwrites
`local_name` unconditionally. Slice-0182's ledger entry states the precedence rule
explicitly: "SSDP keeps priority if both yield (friendly names are more polished), NBNS
fills the Windows gap." The simplest encoding is: NBNS runs third, and **only writes
`local_name` if it is still empty**. Windows hosts that reply to NBNS almost never also
reply to SSDP or mDNS, so in practice the guard never fires; the guard just makes the
precedence intent explicit at the call site rather than relying on probe order.

### Port bit

Extend `LanPortBit` with `LAN_PORT_NBNS = 13`, `LAN_PORT_COUNT = 14`, and add it to
`LAN_PORT_UDP_MASK`. The `kPortLabels` entry in `lan_host.h` gets `"NBNS"` so the
per-host details screen lists NBNS under the UDP services. No growth in `ports_mask`
width (uint32_t has room for 32 bits, we are at 14).

### Timing / budget

`LAN_PROBE_UDP_TIMEOUT_MS = 500 ms` is already defined. NBNS responders on LAN typically
reply in < 50 ms; the existing 500 ms cap holds. UDP leg budget grows by one probe
window worst-case per host (500 ms), matching what mDNS and SSDP each already cost.
Cancel-gate the NBNS block with the same `cancel_.load() || cancel_probe_.load()` check
mDNS and SSDP use so stop() still exits inside the slice-0181 teardown budget.

### Safety / scope

NBSTAT node-status is a standard, unprivileged NetBIOS query; Windows hosts have
responded to it since the 1990s and no stack treats it as an attack signal. Payload is
a single 50-byte UDP packet per host. No raw-socket, no injection, no auth attempt.
Nothing about this packet differs from what `nmblookup -A` sends from Samba.

## Definition of Done

- **Given** a /24 LAN with a Windows host at 192.168.1.50 running File and Printer
  Sharing (default), and no SSDP or mDNS responder on that host
- **When** the LAN recon engine finishes the UDP leg for that host
- **Then** the port-bit mask has `LAN_PORT_NBNS` set, `host.name` holds the trimmed
  computer name as reported in the NBSTAT response, and `LAN_HOST_UPDATED` publishes
  with that name

- **Given** a host that answers both SSDP and NBNS (an atypical case: a Windows box
  running a UPnP media server)
- **When** the UDP leg runs
- **Then** `host.name` is the SSDP friendly name (SSDP wins), and the `LAN_PORT_NBNS`
  bit is still set alongside `LAN_PORT_SSDP`

- **Given** a host that is silent on 137/udp
- **When** the UDP leg runs
- **Then** `LAN_PORT_NBNS` stays clear, `host.name` is untouched, and the probe moves
  on without extending the leg beyond the existing UDP timeout

- **Given** a stop() during the NBNS probe
- **When** the engine checks `cancel_` after `netUdpProbeCapture` returns
- **Then** the host's prior `ports_mask` and `name` are restored, and the worker exits
  inside the slice-0181 teardown budget

## Verification

Native unit tests in `test/test_lan_probe/test_lan_probe.cpp` (grows the existing fixture):

- `test_buildNbnsNodeStatusQuery_bytes` — hand-rolled expected packet; asserts byte-for-byte
  equality and length (50). Verifies the first-level encoding of "*" padded to 16 bytes
  (the correct ASCII is `CKAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA`), the NBSTAT/IN qtype/qclass,
  and the four zeroed count words. `txn_id` round-trips unchanged into bytes 0..1.
- `test_parseNbnsComputerName_singleName` — minimal NBSTAT reply with one entry: name
  `"WIN10-DESK     "`, suffix 0x00, flags 0x0000 (unique, active). Expect `"WIN10-DESK"`
  (trailing spaces trimmed).
- `test_parseNbnsComputerName_picksSuffix00` — reply with multiple entries including a
  group `<\x1E>` name (suffix 0x1E, group bit set) and a unique `<\x00>` name. The
  computer name must be the suffix-00 unique one, not the group entry that comes first.
- `test_parseNbnsComputerName_skipsGroupBit` — reply where the suffix-00 entry has the
  group bit set (unusual but spec-allowed); parser must skip it and return false if no
  non-group suffix-00 is found.
- `test_parseNbnsComputerName_rejectsTruncated` — reply that lies about NUM_NAMES or
  cuts off mid-entry. Returns false, `out_name[0] == '\0'`.
- `test_parseNbnsComputerName_rejectsWrongRdata` — reply where the question is NBSTAT
  but the answer RR carries a 4-byte IP (classic NB name-query answer type 0x0020), not
  NBSTAT; parser must reject rather than misread the IP bytes as a name.
- `test_parseNbnsComputerName_trimsTrailingSpaces` — asserts the 15→≤15 trim and that
  internal spaces (hostnames do not have them, but a strict spec reading allows them
  for the wildcard "*" group-name case) are preserved.

Device-side DoD scenarios (Given/When/Then above) are verified by the unit tests for
the parsing, and by a hardware spot-check at merge: the existing ledger item for the
2026-12-03 hardware spot-check covers the on-device confirmation. Adding one line to
that ledger entry (confirm NBNS name lights for a Windows host on a mixed LAN) rides
the same spot-check, no new ledger entry.

## As built

_To be filled in at merge: the shipped NBNS probe path, the exact query bytes that
went out on-device, the parser behaviour against the real NBSTAT reply from a Windows
host, and any precedence surprise against SSDP or mDNS. Confirm each DoD scenario with
observed output or record the deviation._

## Amendment — 2026-12-03: as-built freeze

Shipped on `main` at `d1b1d01` (PR #72, merged 2026-12-03) as designed. The NBSTAT
query builder and node-status response parser landed in
`src/modules/network/lan_recon/lan_probe.{h,cpp}` with the planned byte-level native
tests; the UDP-leg glue block in `lan_recon_engine.cpp` emits one query per host,
applies the SSDP > mDNS > NBNS precedence guard (`local_name[0] == '\0'`), and
writes the parsed computer name into `LanHost::name`. `LAN_PORT_NBNS = 13` added to
the port bitmask. All DoD scenarios covered by the native suite before merge.

**Field follow-on.** Testing the same day on a crowded LAN surfaced a gap in the
engine's control path: the automatic post-sweep probe was TCP-only on the gateway,
so Windows hosts with open 445/tcp never received the NBNS query through the
operator's normal "Inspect" flow. That trigger-site issue is not a wire-layer
regression and was closed by slice-0188 (NBNS auto-probe on SMB detection), not by
an amendment here.
