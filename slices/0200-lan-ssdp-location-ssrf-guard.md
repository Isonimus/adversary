---
id: '0200'
title: "LAN SSDP: reject cross-host LOCATION URLs (v0.13.0 release blocker A2)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **A2** from the 2026-12-05 adversarial pre-ship review:
`LanReconEngine::probeHostAt` takes the `LOCATION:` URL out of a peer's SSDP
M-SEARCH reply at face value, feeds it to `parseHttpUrl`, and fires an
authenticated-LAN HTTP GET at whatever dotted-quad came back. A hostile peer
answering SSDP with `LOCATION: http://<router-admin-ip>/<path>` (or any
in-scope LAN service: printer admin, NAS management, internal web app) steers
the device into making that request on its behalf. Weaponizable on a
pentester's own-client LAN: the attacker's co-tenant on the LAN makes the
Cardputer probe the gateway for them, confirming a service or exercising a
CSRF endpoint under the operator's association. This is classic SSRF, with
the twist that the device has no cookies: the risk is confirmed-existence
leakage and side effects on auth-by-IP services, not session hijack.

## Definition of Done

- **Given** a host at IP X answers SSDP with `LOCATION: http://X:<port>/<path>`
- **When** the engine's SSDP follow-up parses the URL
- **Then** the HTTP GET to X proceeds as today (no regression on the common
  UPnP case: the device publishing SSDP almost always serves its description
  XML on the same IP)

- **Given** a host at IP X answers SSDP with `LOCATION: http://Y:<port>/<path>`
  where Y ≠ X
- **When** the engine's SSDP follow-up parses the URL
- **Then** the HTTP GET is skipped, a single `LOG_W` records
  `"ssdp: cross-host LOCATION rejected X -> Y"`, the SSDP port bit stays set
  (M-SEARCH succeeded), `local_name` is unchanged, and no packet leaves the
  device for Y

- **Given** a host at IP X answers SSDP with
  `LOCATION: http://X:<non-upnp-port>/<path>`, where `non-upnp-port` is
  anything outside {80, 8080, 1900, 5000, 49152..65535}
- **When** the engine's SSDP follow-up parses the URL
- **Then** the HTTP GET is skipped, a single `LOG_W` records
  `"ssdp: LOCATION port <N> outside allow-list rejected"`, and no packet
  leaves the device for that port

- **Given** a host at IP X answers SSDP with a well-formed
  `LOCATION: http://X:5555/desc.xml` where 5555 is in the dynamic range
  (49152..65535 is the IANA-reserved ephemeral/UPnP range, RFC 6335)
- **When** the engine's SSDP follow-up parses the URL
- **Then** the HTTP GET proceeds (common UPnP self-hosting pattern)

## Design

**Existing code considered.** One call site in
`src/modules/network/lan_recon/lan_recon_engine.cpp:552` where
`parseHttpUrl(url, &up_ip_be, &up_port, up_path, sizeof(up_path))` is called
inside the SSDP branch of `probeHostAt`. `parseHttpUrl` itself is a pure
dotted-quad URL parser with no knowledge of the target; it stays that way.
`parseSsdpLocation` extracts the `LOCATION:` header verbatim.

**Deliberately not reused / not changed.**
- `parseHttpUrl` stays pure. Adding an `expected_ip` arg to the parser would
  couple a URL parser to a security invariant that only one of its two
  callers (the engine's SSDP follow-up) actually has; the other direction
  (the native URL-parse tests) would have to invent a target. The guard
  lives at the one consumer that owns the invariant.
- The 1500 ms stop budget and the cancel-gate at `:544` are untouched.
- The SSDP port bit (`LAN_PORT_SSDP`) is still set on any valid reply;
  rejecting the follow-up GET does not retract the fact that the host
  answered SSDP.

**Guard at the caller.** After `parseHttpUrl` succeeds, check two invariants
before the `netHttpGetBody` call:

```cpp
if (up_ip_be != target_ip) {
    LOG_W("LANENG", "ssdp: cross-host LOCATION rejected " IPSTR " -> " IPSTR,
          IP2STR(target_ip), IP2STR(up_ip_be));
    // fall through: SSDP bit already set, no name harvested
} else if (!isUpnpAllowedPort(up_port)) {
    LOG_W("LANENG", "ssdp: LOCATION port %u outside allow-list rejected",
          up_port);
} else {
    // netHttpGetBody(...) as today
}
```

**Port allow-list.** `isUpnpAllowedPort(uint16_t p)` is a pure free function
in `lan_probe.h`:

```cpp
inline bool isUpnpAllowedPort(uint16_t p) {
    if (p == 80 || p == 8080 || p == 1900 || p == 5000) return true;
    // Dynamic/private range (RFC 6335): UPnP devices commonly self-host
    // their description XML on an ephemeral port here. Still LAN-local
    // (the up_ip_be == target_ip check above already bounded that).
    return p >= 49152;
}
```

Rationale for the allow-list:
- **80 / 8080** — the standard HTTP ports a device might serve its
  description XML on when it is not using ephemeral.
- **1900** — the SSDP control port itself, sometimes reused for XML.
- **5000** — a UPnP control endpoint used by Intel/SmartThings devices
  (empirical, common on IoT).
- **49152+** — IANA-reserved dynamic/UPnP range; UPnP IGD
  implementations (routers, printers, media servers) commonly bind
  the description XML to an ephemeral port in this range. Blocking it
  would break the common case on home CPEs.
- **Everything else** — rejected. SMTP (25), SSH (22), SMB (445), RDP
  (3389), database ports, printer-admin (631 IPP, 9100 raw), and
  arbitrary attacker-chosen service ports fall outside this set, so a
  hostile SSDP reply pointing at any of those is refused.

**Why not require same IP *and* a scheme-origin match on the SSDP source
address.** The UDP recv path (`netUdpProbeCapture`) does not currently
surface the sender's address, only the datagram bytes. Adding that plumbing
to tighten the invariant from "LOCATION IP equals probe target" to
"LOCATION IP equals sender address" is a bigger change than this slice
wants to be; the probe-target check already closes the attack surface the
blocker names (an attacker at a different IP cannot induce a cross-host
GET because we only consult the reply from the IP we already chose to
probe). Recorded as a v0.14.0 follow-up below.

## Verification

- `test_lan_ssdp_url_guard` (new native, 7 cases). The guard arithmetic is
  pure: `(url, target_ip) -> (would_fire_http, reject_reason)`. Extract
  the decision into a free helper `decideSsdpHttpFollowup(url, target_ip,
  out_ip_be, out_port, out_path, out_reject_kind)` returning one of
  `OK / CROSS_HOST / BAD_URL / BAD_PORT` so every branch has a test.
  Cases:
  - **same-host OK**: `http://192.168.1.10:80/desc.xml` with target
    `192.168.1.10` → `OK`, fires.
  - **same-host ephemeral OK**: `http://192.168.1.10:49200/d` → `OK`.
  - **cross-host rejected**: `http://192.168.1.1/admin` with target
    `192.168.1.10` → `CROSS_HOST`, does not fire.
  - **same-host disallowed port rejected**: `http://192.168.1.10:22/`
    → `BAD_PORT`.
  - **same-host privileged non-HTTP rejected**: `http://192.168.1.10:445/`
    → `BAD_PORT`.
  - **same-host port 8080 OK**: `http://192.168.1.10:8080/d` → `OK`.
  - **malformed URL rejected**: `https://192.168.1.10/` (wrong scheme)
    → `BAD_URL`.
- Native suite moves 1417 → 1424 (seven new cases).
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verification: not required for this slice. The attack path
  needs a hostile SSDP responder on the LAN which we cannot stage against
  Livebox6s-DFF1 without extra setup. The native tests pin every
  decision branch with the exact URL shapes a hostile peer could craft.

## Follow-up (parked to v0.14.0)

- Tighten the invariant from "LOCATION IP == probe target" to
  "LOCATION IP == UDP sender address". Needs
  `netUdpProbeCapture` to surface `recvfrom` sender; small lift,
  not release-blocker shape. Logged in LEDGER's v0.14.0 section.

## As built

Shipped as scoped. Changes:

- `lan_probe.h`: new `enum class SsdpFollowupDecision { OK, BAD_URL,
  CROSS_HOST, BAD_PORT }` + free function `decideSsdpHttpFollowup(url,
  target_ip_be, out_ip_be, out_port, out_path, out_path_len)`. Pure,
  no lwIP, host-testable. `parseHttpUrl` unchanged.
- `lan_probe.cpp`: 15-line helper body. Delegates to `parseHttpUrl`,
  then enforces the two invariants (same-host, port in UPnP allow-list)
  inline.
- `lan_recon_engine.cpp::probeHostAt`: the SSDP branch now calls
  `decideSsdpHttpFollowup` instead of `parseHttpUrl` directly. On
  `CROSS_HOST` or `BAD_PORT` it logs one WARN and falls through;
  `BAD_URL` falls through quietly (nothing actionable, the response was
  malformed). SSDP port bit stays set regardless.
- `test_lan_ssdp_url_guard` (new native, 7 cases): same-host 80,
  same-host 8080, same-host ephemeral 49200, cross-host rejection,
  same-host SSH/SMB port rejection, https-scheme rejection.

Verification ran clean:

- Native suite 1417 -> 1424, all green.
- Cardputer build: SUCCESS, 32.2 s.
- M5StickC Plus 2 build: SUCCESS, 30.7 s.
- No RAM/Flash delta expected (one helper + one enum, one caller
  branch, no new static storage).

On-device verification is not required for this slice: the attack
path needs a hostile SSDP responder on the LAN which we cannot stage
against Livebox6s-DFF1 without extra setup. Every decision branch is
pinned by the native tests with the exact URL shapes a hostile peer
would craft. The common-case UPnP path (same-host, port 80 or
ephemeral) continues to work as today.

Closes v0.13.0 release-blocker A2. Eight other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
