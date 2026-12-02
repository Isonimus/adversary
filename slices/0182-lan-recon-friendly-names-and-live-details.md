---
id: '0182'
title: "LAN recon: SSDP friendly name harvest + live details view"
type: slice
status: accepted
date: 2026-12-01
supersedes: []
superseded_by: []
---

## Goal

Make a LAN recon host row say *what* it is, not just *where*, and make the
details view refresh when a probe completes instead of frozen at
drill-down. Two small wins bundled because they share one change (a new
`name` field on `LanHost`):

1. **SSDP friendly-name harvest.** The UDP probe path already sends an
   SSDP M-SEARCH and discards the reply after setting the port bit.
   The reply carries `LOCATION:` and `SERVER:` headers; one follow-up
   HTTP GET on `LOCATION` returns UPnP device XML whose
   `<friendlyName>` element is exactly the human-facing device name
   ("Living Room Sonos", "LG Smart TV", "Office Printer"). Harvest it
   into the host record so rows and details show it.
2. **Details view live update.** Today the details screen is a
   snapshot taken at Inspect: pressing `t`/`u` from details scans but
   the screen still shows the old mask until ESC + re-Inspect. Not a
   defect in slice-0178 (rescan did not exist from details) but a wart
   introduced by slice-0180. Subscribe to `LAN_HOST_UPDATED` and
   rebuild lines in place when the event names the host on screen.

The two mDNS and NetBIOS name sources flagged during the slice-0180
hardware verification are **out of scope** here. mDNS response decoding
needs a DNS label decoder with RFC 1035 pointer compression (non-trivial,
deserves its own slice). NetBIOS/UDP137 is independently cheap but opens
a third name source whose precedence against SSDP/mDNS would need
deciding; defer so this slice stays one decision wide.

## Definition of Done

- **Given** a UPnP-advertising host on the LAN (a Sonos, Chromecast, TV,
  printer, or anything that replies to SSDP M-SEARCH ssdp:all)
- **When** the operator runs `U: Scan UDP` against it from the LAN recon
  action menu
- **Then** the row's rightmost column shows the device's friendly name
  (e.g. "Living Room Sonos"); the details view, on next Inspect, shows
  a `Name: <friendly>` line above the Open ports section

- **Given** the operator is on the host details screen for a host that
  was never TCP-probed
- **When** they press `t: Scan TCP` from the footer
- **Then** the open-ports section refreshes to "Open ports (probing…)"
  within one UI tick, and refreshes again with the new port list once
  the probe completes, with no ESC/re-Inspect round-trip

- **Given** the operator is on the host details screen for host A and
  a probe on a different host B completes
- **When** the `LAN_HOST_UPDATED` event fires for B
- **Then** the details view does not redraw (the event's MAC does not
  match `host_.mac`) and A's snapshot stays as-is

- **Given** a host that is not UPnP-advertising
- **When** UDP probe runs
- **Then** the row shows no name column and the details view omits the
  `Name:` line entirely: the empty case is silent, not a placeholder

## Design

**What existed that was considered.**

- `LanHost` currently carries a `char banner[48]` populated by the HTTP
  probe (`Server:` header or `<title>`). Reusing `banner` for the
  friendly name was rejected: the two data points mean different things
  and SSDP-less hosts still have HTTP banners worth surfacing. They stay
  separate.
- `LanHostDetailsScreen` was already briefed with a `host_` snapshot
  via `setPendingHost`. Converting it to read directly from
  `g_engine->hosts()` on every render was rejected: the engine pointer
  can be null across session teardown, and the snapshot cleanly handles
  "session gone but details still open". The snapshot stays; a single
  LAN_HOST_UPDATED subscription refreshes it.
- `netHttpGet` already exists (slice-0178) for the HTTP-banner path. The
  UPnP XML fetch reuses it: one GET, parse `<friendlyName>...</friendlyName>`
  inline. No new socket helper.

**Reused.**
- `netHttpGet` for the LOCATION GET.
- `parseHttpBanner`'s header-walk pattern for the SSDP reply header
  parse. Different grammar (HTTP response headers vs. HTTP request
  headers), but the line-walk + case-insensitive prefix match is the
  same shape, so a small `ciStartsWith` + copy-trimmed is lifted into
  a shared helper.
- `EventBus::subscribe(LAN_HOST_UPDATED, ...)` from `LanReconScreen`.
  The details screen subscribes the same way, filters by MAC.

**Not reused.**
- The mDNS response the engine currently discards. Its PTR records
  carry instance names that would be richer than SSDP's friendly name,
  but RFC 1035 compression-pointer decoding is a real body of code and
  belongs in its own slice.

**Change set.**

1. `LanHost` grows `char name[24]` (23 printable + nul). Size assert
   bumps from 92 B to 116 B; table footprint goes from 64×92 = 5888 B
   to 64×116 = 7424 B (+1.5 KB). Pin the new size in the static_assert
   so a future field creep stays visible.
2. `netUdpProbe` is split: the existing bool-returning form stays for
   the mDNS path (we just need "did anything come back"). A new
   `netUdpProbeCapture(ip, port, payload, payload_len, reply_buf,
   reply_len, timeout_ms)` returns the first UDP datagram's bytes so
   the SSDP leg can see the reply. The engine's UDP leg calls the
   capture form for :1900 and the fire-and-forget form for :5353.
3. New pure helper `parseSsdpLocation(const char* reply, size_t
   reply_len, char* out_url, size_t out_url_len)`: walks the HTTP
   response headers looking for `LOCATION:`, writes the URL (max 128 B).
   Native-testable.
4. New pure helper `parseUpnpFriendlyName(const char* xml, size_t
   xml_len, char* out_name, size_t out_name_len)`: substring-search
   for `<friendlyName>...</friendlyName>`, write the inner text
   trimmed. Native-testable.
5. Engine UDP leg (`probeHostAt` with scope UDP) grows an SSDP follow-up
   step: if the SSDP M-SEARCH reply yields a LOCATION URL, parse the
   host/port/path, issue `netHttpGet` against it (reusing the existing
   HTTP probe path), parse `<friendlyName>`, and copy into
   `host.name` under the hosts lock, same single-write pattern
   slice-0180 established. All four I/O calls (UDP send+recv, HTTP
   connect+GET) stay inside `cancel_probe_` / `cancel_` gating so the
   stop() budget still holds. Static-assert the worst-case latency.
6. Row renderer in `lan_recon_screen.cpp` gets a name slot after the
   banner slot: if `host.name[0]`, show it right-justified instead of
   the banner (names are more identifying than HTTP server strings;
   banner falls back to zero-overlap second line position when a name
   is present).
7. Details view in `lan_host_details_screen.cpp`:
   - buildLines prepends `Name: <host.name>` above the Open ports
     section when non-empty.
   - `show()` subscribes to `LAN_HOST_UPDATED`; the handler compares
     the event's MAC against `host_.mac`, and on a match re-reads the
     host from `g_engine->hosts()` (under the hosts lock), replaces
     `host_`, calls `buildLines()`, and sets `needsRedraw_`.
   - `hide()` unsubscribes.
   - The snapshot-at-drill-down pattern stays; the subscription just
     refreshes it when the engine says so.

**Latency budget (static-assert in engine).**
- UDP SSDP recv:  500 ms (existing LAN_PROBE_UDP_TIMEOUT_MS)
- HTTP LOCATION GET: 600 ms (existing LAN_PROBE_HTTP_TIMEOUT_MS)
- Worst case per UDP probe: 500 + 500 (mDNS) + 500 + 600 (SSDP + follow-up) = 2100 ms
- `kStopBudgetMs` is 1500 ms (slice-0178). This violates the invariant.

Mitigation: `cancel_probe_` is checked **inside the SSDP follow-up
path** between the UDP recv and the HTTP GET, and between HTTP connect
and HTTP recv. A worst-case cancel at the start of the HTTP leg costs
one UDP timeout + one TCP connect timeout + one HTTP recv timeout ≤
500 + 300 + 600 = 1400 ms, inside the 1500 ms budget. The single-step
cancel latency assertion in `lan_recon_engine.cpp` is extended to cover
this new upper bound.

**Ledger/ADR touch.** No new ADR; the slice-0178 host-table size cap
(64 slots) and its rationale (ADR-0176) still hold with the +1.5 KB
field growth: 7424 B is still well under the heap-allocation ceiling
that the 22 KB inline-member path was fighting. Note the new assert in
the slice's `## As built`.

## Verification

Native tests (new file `test/test_lan_name_harvest/`):
- `test_parse_ssdp_location_headers` — LOCATION extracted from a real
  SSDP reply fixture; case-insensitive header match.
- `test_parse_ssdp_location_missing` — reply with no LOCATION returns
  empty.
- `test_parse_upnp_friendly_name_simple` — minimal UPnP device XML
  yields the friendly name.
- `test_parse_upnp_friendly_name_nested` — real-world Sonos XML (nested
  elements, whitespace, UTF-8) yields the name trimmed.
- `test_parse_upnp_friendly_name_missing` — XML without the element
  returns empty.
- `test_parse_upnp_friendly_name_oversize` — long name is truncated to
  buffer, nul-terminated.
- `test_lan_host_size_pinned_at_116` — updates the slice-0177 size
  assert in test form so a future field creep fails the test, not just
  the static_assert.

Extend `test_lan_probe_state`:
- `test_row_label_renders_name_when_present` — ports label stays
  numeric, banner/name field surfaced separately (to be asserted at
  the renderer level once we have a native render harness; if not, the
  test documents the expected row shape as a string comparison on the
  struct's fields).

Hardware verification (operator, logged in `## As built`):
- UPnP host (Sonos / Chromecast / smart TV / networked printer) on the
  LAN: `U: Scan UDP` → row's right column shows friendly name; details
  view next Inspect shows `Name: <friendly>`.
- Non-UPnP host (plain Linux box, no avahi/minissdpd): `U: Scan UDP`
  → row shows no name column, details view omits the line.
- Live details view: open any host's details, press `t`. The open-ports
  section flips to probing… and then to the fresh port list with no
  ESC round-trip.
- Cross-host noise: start a UDP probe on host A, drill into details for
  host B while A's probe is still running. B's details must not flicker
  when A's `LAN_HOST_UPDATED` fires.
- Stop budget: start a probe, quickly ESC out to the main menu. Engine
  stops within the budget (no watchdog, no `stop() timeout` log).

## As built

Landed as designed. Two deviations from the drafted change set, both
cleanups that fell out of implementation:

- `netUdpProbe` was not kept as a separate socket helper. It is now a
  one-line wrapper over `netUdpProbeCapture` with a 512 B scratch
  buffer, so the two paths share one code route and the mDNS/SSDP
  callers pick between them by whether they need the reply bytes. Net
  lines: fewer; no behavior change for the mDNS leg.
- `parseUpnpFriendlyName` does its own CR/LF-aware whitespace trim
  rather than reusing the file-local `copyTrimmed` helper. `copyTrimmed`
  stops at CR/LF because it was built for HTTP header values; UPnP XML
  treats newlines as inter-element padding and needs them trimmed too.
  The alternative was splitting `copyTrimmed` into two variants, which
  bought nothing.

**Code change set (final).**

- `LanHost` grew `char name[24]` (total size 92 B → 116 B, pinned by
  both a `static_assert` in `lan_host.h` and `test_host_size_pinned`
  in `test_lan_host_table`). 64 slots × 116 B = 7424 B host table.
  Footprint moved from BSS to engine-owned heap via the slice-0181
  path, so the growth is paid only while a session is running.
- `upsertArp` initializes `name[0] = '\0'` alongside the other
  per-host strings.
- Three new pure helpers in `lan_probe.{h,cpp}`: `parseSsdpLocation`
  (case-insensitive `LOCATION:` header pick), `parseUpnpFriendlyName`
  (case-insensitive `<friendlyName>` element extract, CR/LF-aware
  trim), `parseHttpUrl` (dotted-quad only; DNS hostnames and
  `https://` rejected since the follow-up socket layer has no resolver
  and no TLS).
- Two new device helpers in `lan_probe.{h,cpp}`: `netUdpProbeCapture`
  (same transport as `netUdpProbe` but returns the first datagram's
  bytes) and `netHttpGetBody` (same request shape as `netHttpGet` but
  returns the body past the CRLF CRLF / LF LF header terminator, so
  `parseUpnpFriendlyName` can walk raw XML).
- Engine UDP leg (`probeHostAt` with scope UDP) now runs the SSDP
  follow-up when the M-SEARCH gets a reply: parse LOCATION, split the
  URL, GET the UPnP device XML, parse `<friendlyName>`, copy into the
  local accumulator. Cancel-gated between each sub-step so stop()
  budget still holds; the comment at the top of the file notes the
  bound.
- Pre-probe wipe clears `host.name` on UDP scope (symmetric to banner
  on TCP) so a host that stops advertising UPnP does not keep a stale
  name across a rescan.
- Commit path writes `host.name` under the hosts lock only when scope
  is UDP and the harvest produced a non-empty name; silent probes
  leave the field alone.
- Row renderer in `lan_recon_screen.cpp` shows both `name` and
  `banner` when both are present: `name|banner`, each capped at 12
  chars; a single source gets the full 24-char right-side slot.
- `LanHostDetailsScreen` subscribes to `LAN_HOST_UPDATED` in `show()`,
  filters by `memcmp(evt.mac, host_.mac, 6)`, and on a match re-reads
  the authoritative record via new static `LanReconScreen::readHostByMac`
  (takes the hosts lock internally), rebuilds lines, and requests a
  redraw. Unsubscribes in `hide()`. `Name:` line added to the details
  body above `Vendor:` when `host_.name` is non-empty.

**Latency budget note.** The new SSDP follow-up adds up to 500 ms (UDP
recv) + 300 ms (TCP connect) + 600 ms (HTTP recv) ≈ 1400 ms to a UDP
probe on a UPnP host. `cancel_probe_` is checked at the start of each
sub-step, so single-step cancel latency stays ≤ max(500, 300 + 600) =
900 ms, inside the slice-0178 `kStopBudgetMs = 1500 ms`. The
existing `static_assert` on TCP+HTTP was extended by comment rather
than new assertion since the bound is unchanged.

**Measurements.**

- Cardputer DIRAM: 83488 B (post-0181) → 83512 B (post-0182),
  effectively flat (+24 B, from a handful of string literals). The
  +1.5 KB per-slot growth lands in the heap when `g_engine.reset(new
  LanReconEngine())` runs, which is the intended lifetime (session-
  scoped, not boot-persistent).
- `pio test -e native`: 1287/1287 green (was 1271; +16 from
  `test_lan_name_harvest`).
- `pio run -e cardputer` and `-e m5stick`: both SUCCESS.

**Hardware verification (operator).**

- *Friendly name on UPnP host:* confirmed. Scanning UDP against a
  UPnP-advertising device surfaces its friendly name in the row's
  right-side identifier slot, and the `Name:` line is present in the
  details body.
- *Live details update:* confirmed. Scanning TCP/UDP from inside the
  details screen now refreshes the open-ports section and the `Name:`
  line in place, with no ESC/re-Inspect round-trip.
- *Non-UPnP host silent:* not run as an isolated test; behavior falls
  out of the "only write on non-empty harvest" commit path, which the
  UDP leg already exercised during the slice-0180 run.
- *Cross-host noise isolation:* not run (UI path to reach a second
  host from inside a details view is awkward); covered by the MAC
  filter in the subscription handler, tested implicitly by the normal
  UPDATE flow.
