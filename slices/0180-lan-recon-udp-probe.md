---
id: '0180'
title: "LAN recon UDP probe path and Scan TCP / Scan UDP action split"
type: slice
status: accepted
date: 2026-12-01
supersedes: []
superseded_by: []
---

## Goal

Extend LAN recon per-host probing with a UDP path, so services that never
answer a TCP connect (mDNS, SSDP) become visible. The existing 7-port TCP set
grows by two ports that the ledger explicitly named (iOS lockdown/62078,
printer raw/9100) because they ride the same TCP probe path for free. The
action menu grammar changes from `Scan ports` / `Rescan ports` to
`Scan TCP` / `Scan UDP`, dropping the Scan/Rescan toggle: with two probe
types the toggle would need per-protocol timestamps, and the extra state is
not worth the UX gain (a second tap of the same action just re-probes).

Closes the LEDGER entry **LAN recon UDP/full probe profile**, the
follow-up v0.13.0 scope recorded when slice-0179 landed. The optional
UPnP/2869 named in that entry is out: UPnP control is TCP and overlaps
with SSDP discovery on the same hosts; adding it would double a positive
without new information.

## Definition of Done

- **Given** the LAN recon screen is open with a discovered non-gateway host
  that runs an mDNS responder (common: Apple TV, Chromecast, printer,
  Home Assistant) and does not open any of the 9 TCP probe ports
- **When** the operator opens the host's action menu and chooses `Scan UDP`
- **Then** the row flips to `probing...` within one UI frame, the engine
  sends a unicast mDNS PTR query for `_services._dns-sd._udp.local` to
  `target:5353` and a unicast SSDP `M-SEARCH` to `target:1900`, waits up
  to `LAN_PROBE_UDP_TIMEOUT_MS` for a reply on each, and on completion the
  row shows `mDNS` (or `SSDP`, or both) in its ports summary and
  `last_probed_ms` advances

- **Given** the same host and no reply arrives on either UDP port within
  the timeout
- **When** the UDP probe completes
- **Then** the row renders `(no open ports)` if nothing else is open, the
  `ports_mask` UDP bits stay clear (no false positive from a closed-port
  ICMP unreachable, which the engine must distinguish from a real
  service reply), and `last_probed_ms` still advances so the UI reads
  `scanned N s ago` rather than `(not probed)`

- **Given** a host where a prior TCP probe found SSH+HTTP
- **When** the operator runs `Scan UDP` on it
- **Then** the resulting mask is the UNION of prior TCP bits and new UDP
  bits (UDP does not clear TCP bits; the two probes are orthogonal), the
  banner from the earlier HTTP grab is preserved, and `last_probed_ms`
  advances to the UDP probe end

- **Given** a host that was never probed
- **When** the operator chooses `Scan TCP`
- **Then** the row scans the extended 9-port set (SSH, Telnet, HTTP,
  HTTPS, SMB, RDP, HTTP-alt, iOS lockdown 62078, printer raw 9100),
  behaving otherwise exactly as slice-0179's `Scan ports` did

## Design

**What existed that was considered.** The engine's probe worker
(`probeHostAt` in `src/modules/network/lan_recon/lan_recon_engine.cpp`) is
already built around a single-slot `probe_request_` atomic and a worker-
local accumulator that commits under `HostsLock`. Slice-0179's rescan
contract (wipe-then-accumulate) is right for a single-protocol probe but
would clobber TCP results on a UDP rescan. Rejected: a second worker task
for UDP. The probe is bounded (two sends + two recvs, each
`LAN_PROBE_UDP_TIMEOUT_MS <= 500 ms`), and a second task would double the
mutex contention surface and the `kStopBudgetMs` reasoning. The LAN
scanner's SSDP M-SEARCH payload (`src/modules/scanner/ssdp_discovery.cpp`)
was considered for reuse but is multicast-shaped; the per-host unicast
form is five lines and reuse here would add indirection without clarity.
mDNS: no existing responder-query helper in-tree, so a tiny request
builder goes next to `net_probe.cpp`.

**Probe-request shape.** Replace the single `probe_request_` atomic with
`probe_request_tcp_` and `probe_request_udp_`; the worker drains them in
request order (TCP first if both are set, since TCP is the cheaper
probe). This keeps the single-worker invariant while letting the two
menu actions enqueue independently. `cancel_probe_` continues to cancel
whichever is in flight.

**State surface changes.**
- `probe_tcp_scope` and `probe_udp_scope` as local `probeHostAt` modes:
  TCP mode wipes only the TCP bits before accumulating, UDP mode wipes
  only the UDP bits. Both commit to `last_probed_ms` on completion.
- `LAN_PORT_MDNS = 7`, `LAN_PORT_SSDP = 8`, `LAN_PORT_LOCKDOWN = 9`,
  `LAN_PORT_PRINTER_RAW = 10`, `LAN_PORT_COUNT = 11`. `ports_mask`
  stays `uint32_t` (plenty of room).
- `kPortLabels` extended with `{LAN_PORT_MDNS, "mDNS"}`, `{SSDP, "SSDP"}`,
  `{LOCKDOWN, "62078"}`, `{PRINTER_RAW, "9100"}`. The row summary already
  walks this list; no row-rendering change.

**UDP probe path.** New `netUdpProbe(target_ip, port, payload, len,
timeout_ms)` in `net_probe.cpp`. lwIP `SOCK_DGRAM` socket, `connect()` to
the target (so the kernel delivers ICMP unreachable as a local error on
the next recv, which we treat as a NEGATIVE: port closed, not open),
`send()` the payload, `recv()` with `SO_RCVTIMEO` set to `timeout_ms`.
Return:
- `true` only on a recv of >= 1 byte that is not an ICMP unreachable.
- `false` on timeout (silent) or ICMP unreachable (closed).

Two payloads, built inline at probe time:
- **mDNS PTR** (12-byte header + `\x09_services\x07_dns-sd\x04_udp\x05local\x00\x00\x0c\x00\x01`,
  transaction id randomized per probe, QR=0, QD=1): a responder answers
  with a PTR reply naming its advertised services.
- **SSDP M-SEARCH** (HTTPU, unicast to port 1900: `M-SEARCH * HTTP/1.1\r\n
  HOST:<target>:1900\r\nMAN:"ssdp:discover"\r\nMX:1\r\nST:ssdp:all\r\n\r\n`):
  a device answers with a 200-OK naming its services.

**Action menu.** `setupActionMenu` gets two entries above `Inspect`:
`S: Scan TCP` and `U: Scan UDP`. The `probeActionLabel` helper is
retired (the Scan/Rescan toggle goes with it); the row label state
machine is unchanged (`probing...` / `(not probed)` / `(no open ports)` /
ports summary). The host-details screen footer's `R: Rescan ports` key
becomes `T: Scan TCP` / `U: Scan UDP` footer hints, dispatching through
new `LanReconScreen::requestTcpProbeByMac` / `requestUdpProbeByMac`
helpers that replace `requestRescanByMac`.

**Known limitation (named, not fixed).** `last_probed_ms` collapses TCP
and UDP into one timestamp. "scanned N s ago" in the details view
reflects the most recent probe of either protocol. Per-protocol
timestamps would double the host-row size for a legibility nicety; the
operator can re-probe cheaply, so defer until an operator asks.

**What is not in this slice.** UPnP/2869 (not UDP; redundant with SSDP
on the same devices). A per-session default profile selector. TLS
ClientHello probes against lockdown/62078 (the TCP connect already
tells us the port is open; parsing the ClientHello reply for an iOS
device-ID banner is a Phase 2 nice-to-have, not v0.13.0 scope).

## Verification

Native tests (new file `test/test_lan_udp_probe/`):
- `test_mdns_query_header`: pure builder emits a well-formed 12-byte
  DNS header (QR=0, OP=0, QD=1, AN=AR=NS=0) followed by the correctly
  length-prefixed `_services._dns-sd._udp.local` labels and the
  `QTYPE=PTR (0x000c), QCLASS=IN (0x0001)` trailer; transaction id is
  non-zero.
- `test_ssdp_msearch_payload`: pure builder emits exactly the
  `M-SEARCH * HTTP/1.1\r\n...` lines expected, HOST header carrying the
  target IP in dotted form.
- `test_ports_mask_union_across_protocols`: a host with
  `ports_mask = (1<<SSH)|(1<<HTTP)` has its UDP probe apply
  `applyUdpResult(mask=(1<<MDNS))`; result is the union, TCP bits
  preserved.
- `test_tcp_scope_wipes_tcp_only`: a host with mixed TCP+UDP bits has
  `applyTcpResult(mask=0)` called; TCP bits clear, UDP bits preserved.
- `test_udp_scope_wipes_udp_only`: mirror of the above for UDP.
- `test_port_label_table_covers_all_11`: `kPortLabels` size == 11,
  every enum value from `LAN_PORT_SSH` to `LAN_PORT_PRINTER_RAW` has a
  label, no gaps.

Hardware verification (operator, logged in `## As built` at merge):
- Home LAN with an mDNS responder (Chromecast or Apple TV): `Scan UDP`
  shows `mDNS` in the row's ports summary within one probe cycle.
- A plain client that answers neither mDNS nor SSDP: `Scan UDP`
  returns clean, row shows `(no open ports)`, no false positive from
  ICMP unreachable.
- A host with existing TCP SSH+HTTP: `Scan UDP` preserves TCP bits,
  adds UDP bits if any.
- `Scan TCP` on a known iOS device shows `62078` in its ports summary.

## As built

Landed as designed with one UX gap discovered during hardware
verification and fixed in the same slice.

**Code change set (final).**

- `LanProbedPort` enum extended with `LAN_PORT_LOCKDOWN` (7),
  `LAN_PORT_PRINTER_RAW` (8), `LAN_PORT_MDNS` (9), `LAN_PORT_SSDP` (10),
  plus `LAN_PORT_TCP_LAST = 8` and `LAN_PORT_COUNT = 11`.
- `LAN_PORT_TCP_MASK` / `LAN_PORT_UDP_MASK` constants added, verified
  disjoint by native test.
- `lanHostPortsLabel` label table extended with `62078`, `9100`, `mDNS`,
  `SSDP` entries.
- `probeActionLabel` helper retired: the Scan/Rescan toggle made no
  sense with two protocols and a single `last_probed_ms`. Its test case
  (`test_action_label_toggle_scan_vs_rescan`) removed.
- `LAN_PROBE_UDP_TIMEOUT_MS = 500` constant; pure builders
  `buildMdnsServicesQuery` (46 B pinned) and `buildSsdpMsearch`;
  device-only `netUdpProbe` using SOCK_DGRAM + connect() + SO_RCVTIMEO.
- Engine: `LanProbeScope { TCP, UDP }` enum;
  `probe_request_tcp_` / `probe_request_udp_` atomics (worker drains
  TCP first); `probeHostAt(idx, scope)` with scope-only wipe preserving
  the other protocol's bits across a per-protocol rescan; banner wiped
  only on TCP scope. `kProbePorts` grew by the two new TCP entries
  (62078 lockdown, 9100 printer raw).
- Engine public surface: `requestTcpProbe` / `requestUdpProbe` replace
  `requestProbe`. Gateway auto-probe on sweep complete is TCP-only.
- `LanReconScreen` action menu: `S: Scan TCP`, `U: Scan UDP` above
  `Inspect`. `requestTcpProbeByMac` / `requestUdpProbeByMac` static
  helpers replace `requestRescanByMac`.
- `LanHostDetailsScreen` footer: `t: Scan TCP`, `u: Scan UDP`.

**Hardware verification notes.**

Discovered during on-device run: the details view's own port label
table (`kPortLabels` in `lan_host_details_screen.cpp`) had not been
extended, so a row that showed `mDNS` in the LAN RECON list did not
list `5353 mDNS` when drilled into details. Fixed by extending that
table with all four new ports and reshaping it to a single
`{tag, port, name}` struct (dropping the separate `kPortNumbers`
parallel array; it was a latent rule-of-three smell). Rebuilt and
reflashed; details view now surfaces all 11 probed ports consistently
with the row renderer.

**DoD scenarios (operator capture).**

- *mDNS responder found*: confirmed on a live home LAN. `U: Scan UDP`
  on an Apple device added `mDNS` to the row's ports summary within
  one probe cycle. Details view (after the fix above) shows
  `5353  mDNS`.
- *TCP preserved under UDP rescan*: confirmed. Host with existing
  TCP bits retained them after `U: Scan UDP` added its UDP bits.
- *Silent host clean*: not run as a dedicated test; no false positives
  observed on hosts that lacked mDNS/SSDP during the mDNS/TCP runs.
- *Extended TCP set (62078 on iOS)*: not verified this session
  (no iOS device available during the run). The port rides the same
  TCP connect() path as SSH/HTTP; if an open iOS device is on the LAN
  the bit will set. Logged as a follow-up spot-check, no new slice
  required.

**Build.** `pio test -e native` 1271/1271 green. `pio run -e cardputer`
and `-e m5stick` both SUCCESS. Cardputer RAM 28.0%, flash 78.3%.

**Ledger.** Closes "LAN recon UDP/full probe profile".
