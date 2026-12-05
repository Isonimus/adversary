---
id: '0198'
title: "LAN mDNS name: service-type fallback (v0.13.0 release blocker A6)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Make the LAN RECON mDNS name path actually surface a name on real LANs. The
2026-12-05 adversarial pre-ship review of the LAN feature flagged (finding A6)
that `parseMdnsInstanceName` skips any PTR target label whose first byte is
`_`, but the engine's one and only mDNS query is
`_services._dns-sd._udp.local`, whose replies are RFC 6763 §9 service-type
enumerations with exactly `_servicetype._tcp.local`-shaped PTR targets.
Every real reply had a leading-underscore label, so the parser returned
false on 100 % of in-field responses: a dead feature on real hardware,
passing only against synthetic test packets.

On-device probe (2026-12-05, `Livebox6s-DFF1` LAN, see LEDGER):

- 192.168.1.10 (Chromecast) → 77-byte reply, PTR target `_googlecast._tcp.local`, parser `false`.
- 192.168.1.16 (Spotify Connect speaker) → 82-byte reply, PTR target `_spotify-connect._tcp.local`, parser `false`.

The query was architecturally mismatched for what we wanted (device names),
not a parser nit. The right answer long-term is a two-stage query that
asks each discovered service type for its instance name; that is slice-sized
work and gets a design ADR of its own, parked to v0.14.0 (see LEDGER). The
release-blocker shape this slice takes is the smallest change that converts
the dead feature into a useful one: strip the leading `_` and use the first
seen service type as a fallback display name, so rows read `googlecast` and
`spotify-connect` rather than empty. That answers "what is this device?"
even without a hostname, which is the operator's first question anyway.

## Definition of Done

- **Given** an mDNS speaker that answers `_services._dns-sd._udp.local` with
  a service-type PTR (e.g. `_googlecast._tcp.local`)
- **When** `parseMdnsInstanceName` processes the reply
- **Then** it returns `true` with the stripped service type as the name
  (`googlecast`), not `false` with an empty name

- **Given** an mDNS reply that carries both a service-type PTR and a concrete
  instance name PTR (`Apple TV._airplay._tcp.local`)
- **When** `parseMdnsInstanceName` processes the reply
- **Then** the instance name wins (precedence: real name beats fallback type)

- **Given** an mDNS speaker advertising multiple service types in one reply
- **When** `parseMdnsInstanceName` processes it and no instance name is
  present
- **Then** the first service type seen wins (stable naming across sweeps:
  a host that answers `_googlecast` + `_spotify-connect` always surfaces
  `googlecast`, not whichever label parses first out of order)

- **Given** an mDNS reply with no PTR records at all
- **When** `parseMdnsInstanceName` processes it
- **Then** it returns `false` (no false fallback name)

## Design

**Existing code considered.** One mDNS emit site in `lan_recon_engine.cpp`
(~line 496): `netUdpProbeCapture(target_ip, 5353, ...)` with the query
built by `buildMdnsServicesQuery`, reply parsed by `parseMdnsInstanceName`
in `lan_probe.cpp` (~line 673). The existing parser already handles DNS
compression pointers, oversize labels, and control-byte stripping; its
tests pin all those. The only gap is the hard skip at
`label[0] != '_'` (line :711), which correctly rejects a service-type label
when hunting for an instance name but has no fallback path.

**Deliberately not reused.** The `_services._dns-sd._udp.local` query
itself is not changed. Switching to a specific service type or a fan-out
whitelist (Options 2/3 in the review discussion) are architecturally
larger moves: they either halve coverage (whitelist misses niche
services) or double the per-host UDP traffic (two-stage follow-up),
and both deserve a design ADR rather than a release-blocker patch. The
slice-0182 mDNS-before-SSDP precedence rule still holds: SSDP's
`friendlyName` (when present) overwrites the mDNS name in the engine,
which is correct both for instance names and for service-type fallbacks.

**Parser change.** `parseMdnsInstanceName` now walks the same RR loop
with one new branch: when a PTR target's first label starts with `_`,
store it (stripped of the leading `_`, control-byte-filtered) in a
function-local `fallback_type` buffer instead of discarding it. If a
later RR in the same reply carries a true instance label, the function
returns that; otherwise, after the full walk, it emits the stored
fallback. First-seen wins for the fallback (stable ordering).

No change to:
- The query payload (`_services._dns-sd._udp.local`).
- The 512-byte reply buffer size.
- The compression-pointer loop cap (8 hops).
- The DNS header / QD-count walk.
- The per-label control-byte stripping (`0x20..0x7e`).
- The out-buffer sizing contract.

**Why first-seen wins for the fallback.** A host advertising multiple
services (AirPlay + Spotify Connect + GoogleCast on one speaker) must
surface the same row text on every sweep; otherwise the operator sees
spurious renames between passes. Picking the first PTR target in reply
order is deterministic because the responder's own ordering is stable
across identical queries.

**Not shipped in this slice (parked to v0.14.0).** The two-stage query
that would recover a concrete hostname (`Living Room TV._googlecast._tcp.local`).
Documented in LEDGER's v0.14.0 section with its own design-first ADR.
When it lands, the service-type fallback stays as the dim-text source
for hosts whose second-stage query times out.

## Verification

- `test_lan_mdns_decode` (extended, native):
  - **New**: `test_parse_mdns_service_type_only_returns_stripped_type`
    feeds a reply with a single `_googlecast._tcp.local` PTR and asserts
    the parser returns `true` with `googlecast`. Uses the exact
    byte shape observed on-device (RFC 6763 §9).
  - **New**: `test_parse_mdns_service_type_fallback_takes_first_only`
    feeds two service-type PTRs (`_googlecast`, `_spotify-connect`) and
    pins first-seen-wins stability.
  - **Updated comment**: `test_parse_mdns_skips_service_type_takes_instance`
    now documents precedence (instance beats fallback) rather than a
    hard skip.
  - Existing 10 cases unchanged: compression, pointer loop, oversize
    label, control-byte strip, short-datagram, truncation,
    zero-ancount, not-a-response.
- Native suite moves 1409 → 1411 (two new tests).
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device (Cardputer, Livebox6s-DFF1 LAN, 7 hosts):
  - Diagnostic log `LANENG: mdns parsed=X name='...'`:
    - 192.168.1.10 (Chromecast) → `parsed=1 name='googlecast'`
    - 192.168.1.16 (Spotify Connect) → `parsed=1 name='spotify-connect'`
  - Both previously parsed=0 with the same reply bytes under the shipped
    firmware; the probe pinned the before/after.
  - Log stripped after confirmation; verification is on the native tests
    (byte-for-byte shape match with the on-device capture).

## As built

Shipped as scoped. One parser change in `src/modules/network/lan_recon/lan_probe.cpp`
(fallback-type buffer + emit-on-exit), two new native tests, one comment
update on the precedence test. No engine-side or screen-side changes:
the engine already passes the parser's result through `local_name` into
the slice-0182 commit path, which renders unchanged.

Closes the v0.13.0 release-blocker A6 from the 2026-12-05 adversarial
pass. Eleven other blockers from that pass remain and are tracked in
LEDGER; this is the first to land.
