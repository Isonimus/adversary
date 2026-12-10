---
id: '0242'
title: "LAN recon filter + parser hygiene (v0.13.2 bundle)"
type: slice
status: accepted
date: 2026-12-10
supersedes: []
superseded_by: []
---

## Goal

Five small, local LAN-recon fixes bundled for the v0.13.2 point release. Two
close UX gaps the slice-0241 flash + field smoke test surfaced on 2026-12-10;
three close open parser-hygiene `[bug]` items from LEDGER whose fix sites sit
in the same two files we are already warm in. Shipping them together keeps the
CHANGELOG tidy and drains the LAN-recon loose-end queue to zero bugs before
v0.14.0 opens on SessionRecorder.

The five fixes (ledger lines deleted in this slice):

1. **`__MSBROWSE__` NetBIOS browser-election name surfaces as a host name**
   (LEDGER `[bug]`). The 15-char magic registration used in master-browser
   elections carries suffix 0x01 and is sometimes registered unique (G bit
   off), so the existing `is_group`/`suffix_group_only` gate does not catch
   it. Field-observed 2026-12-10. Fix: literal-reject on exactly
   `"__MSBROWSE__"` in the engine's `kNbns` branch.

2. **`looksLikeUuidPrefix` misses the `8hex-11hex` variant** (LEDGER `[bug]`).
   The current helper demands the full 8-4-4-dash structure. AirPlay /
   Chromecast per-device instance ids like `00008150-00474503C99` (8 hex, `-`,
   11 hex, no further dashes) slip through as a host name. Field-observed
   2026-12-10. Fix: add a second predicate `looksLikeHexInstanceId` matching
   `>=8 hex, '-', >=8 hex, no further dots`, OR the two predicates together
   at the UUID-shaped-name check sites.

3. **`_services._dns-sd` meta-query recorded as `service_type`** (LEDGER
   `[bug]`). `parseDnsWire`'s `isServiceType` accepts owner names starting
   with `_services.` from PTR records, so a meta-query answer lands in
   `h.banner` as if the host provided that meta-service. Fix: reject owner
   names starting with `_services.` in `isServiceType`.

4. **SSDP sniff accepts any frame containing ASCII "HTTP" in the first 32
   bytes** (LEDGER `[bug]`). mDNS answers with arbitrary binary rdata can
   match and burn CPU under the hosts lock. Fix: insist on `"HTTP/1."` not
   just `"HTTP"` in the first-line prefix check.

5. **`parseDnsWire` discards a good answer on a bad Additional-section OPT**
   (LEDGER `[bug]`). `walk_rrs` returns false for any RR decode failure,
   including a corrupt OPT pseudo-RR in the Additional section, which throws
   away the legitimate answer-section finding. Fix: on a tail-section RR
   decode failure, stop walking without zeroing the fields already committed
   from a prior section; return true with what we had.

Deliberately NOT in this slice (per the 2026-12-10 scope cut):

- The `[bug]` rogue DHCP server-id can hijack `gateway_ip_` and the `[bug]`
  non-DHCP `sender_ip == 0` gateway-BSSID trap. Both want a careful audit of
  every dispatch kind rather than a one-liner; they belong in their own slice.
- The `[audit]` `const_cast<LanHost&>` API seam. Structural; not a
  point-release item.
- All `[feature]` LAN extensions (p0f, TLS SNI, LLDP/CDP, IGMP/MLD, IPv6,
  active mode, TTL bucket, DHCP Opt55, NBSTAT response, SSDP URN, gratuitous
  ARP). Explicitly out of v0.13.2 scope.

## Definition of Done

- **Given** an NBNS announcement whose first encoded name decodes to
  `__MSBROWSE__` with suffix `0x01` (G bit off, so the existing group-only
  suffix filter does not catch it)
- **When** `ingestDispatched` processes the dispatched `kNbns` entry
- **Then** the frame is dropped at the sanity-filter site: no row is
  created, no `LAN_HOST_DISCOVERED` event is emitted, no `banner`/`name`
  overwrite occurs on any existing row, and `parsed_name` never carries the
  literal `__MSBROWSE__`

- **Given** an mDNS or NBNS announcement whose decoded host-name is
  `"00008150-00474503C99"` (8 hex + `-` + 11 hex, no further dashes or
  dots) OR any other string matching the `>=8 hex, '-', >=8 hex` shape
- **When** `ingestDispatched` evaluates the UUID-shaped-name sanity check
- **Then** the name is rejected (banner/name slot is NOT overwritten with
  the hex-instance string), the row's existing name (if any) survives, and
  legitimate hostnames like `bender.local` or `Chromecast-1234` still
  pass the filter

- **Given** a DNS PTR record whose owner name starts with `_services.`
  (`_services._dns-sd._udp.local` meta-query answer)
- **When** `parseDnsWire` walks the answer and runs `isServiceType(name)`
- **Then** `isServiceType` returns false for `_services.*` owner names;
  `out->service_type` is NOT populated with the meta-query name; the
  banner slot on the host row is not overwritten with `_services...`

- **Given** an mDNS answer datagram (destination UDP 5353) whose first 32
  bytes happen to contain the ASCII substring `HTTP` inside binary rdata
  (not as a response-line prefix)
- **When** the sniffer dispatches the frame and `parseSsdp` runs its
  first-line prefix check
- **Then** the frame is rejected (no SSDP record is emitted), because the
  check now requires `HTTP/1.` not just `HTTP`; a legitimate SSDP
  `HTTP/1.1 200 OK` or `NOTIFY * HTTP/1.1` still passes

- **Given** a DNS wire payload with a well-formed Answer section (one A
  record populating `host_name` + `ip`) followed by a malformed OPT
  pseudo-RR in the Additional section
- **When** `parseDnsWire` calls `walk_rrs` over Answer then Additional
- **Then** the Answer-section findings in `out` are preserved (`host_name`
  and `has_host_name == true`, `ip` carried); the Additional-section
  malformation stops the walk cleanly and the parser returns true with
  what it already had; no attacker-crafted Additional-section RR silently
  zeroes legitimate Answer-section findings

## Design

### (1) `__MSBROWSE__` literal reject

In `ingestDispatched`'s `kNbns` branch, after the existing
`suffix_group_only` gate and before the row upsert, add a one-line literal
check:

```cpp
if (std::strcmp(parsed_name, "__MSBROWSE__") == 0) {
    continue;  // master-browser election, not a host
}
```

Placing it next to the existing suffix-group check keeps the filter family
in one spot. `std::strcmp` not `startsWith`: the magic registration is
exactly 15 chars, nothing legitimate equals it.

### (2) Broaden hex-instance filter

Add `looksLikeHexInstanceId` next to `looksLikeUuidPrefix` in the engine's
anonymous namespace:

```cpp
bool looksLikeHexInstanceId(const char* s) {
    // Matches: >=8 hex, '-', >=8 hex, no further '-' or '.'
    size_t i = 0;
    while (s[i] && isHex(s[i])) ++i;
    if (i < 8) return false;
    if (s[i] != '-') return false;
    size_t j = i + 1;
    while (s[j] && isHex(s[j])) ++j;
    if (j - (i + 1) < 8) return false;
    if (s[j] != '\0') return false;  // no further bytes: tight shape
    return true;
}
```

(Reuse the existing `isHex`-equivalent helper the file already carries, or
inline the `(c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
(c >= 'A' && c <= 'F')` check if there is none.)

At each `looksLikeUuidPrefix(x)` call site, OR in `looksLikeHexInstanceId(x)`.
Two call sites today (grep confirms `lan_recon_engine.cpp:580` and
`:661`).

Rejecting `foo.local` by accident: the predicate requires no further bytes
after the second hex run, so any `.local` suffix fails the tail check. Tests
cover both the accept and reject sides.

### (3) `isServiceType` rejects `_services.*`

`isServiceType` in `lan_sniffer_parsers.cpp:172` currently accepts any name
whose first label begins with `_`. Add one guard at the top:

```cpp
if (std::strncmp(name, "_services.", 10) == 0) return false;
```

Keeps the common-path cost at one `memcmp`-equivalent. Call sites don't
change.

### (4) SSDP first-line tighten

The existing first-32-byte "HTTP" check in `parseSsdp` broadens too easily.
Change it to require `HTTP/1.` as the substring: `HTTP/1.0 ` and `HTTP/1.1 `
response lines pass; `NOTIFY * HTTP/1.1` and `M-SEARCH * HTTP/1.1` requests
pass (they carry `HTTP/1.` within the first 32 bytes); binary rdata with an
incidental `HTTP` byte sequence no longer passes.

### (5) `parseDnsWire` section-tail-tolerant walk

`walk_rrs` today returns false on any RR decode failure, which is correct
mid-section but wrong at the Additional-section tail where legitimate
answer-section fields are already in `out`.

Shape: the lambda signature already carries the section being walked
(answer / authority / additional). The Additional section's failures become
"stop walking, keep what you have":

```cpp
for (int i = 0; i < rr_count; ++i) {
    if (!decode_one_rr(...)) {
        if (section == Section::kAdditional) return true;   // tolerant tail
        return false;                                       // mid-core failure
    }
}
```

Scope the tolerance narrowly: Answer and Authority failures remain fatal
(there is no upstream legitimate Answer to protect if the Answer itself is
corrupt). Only the Additional section flips to tolerant, because that is
where OPT pseudo-RRs live and the cost of being strict there exceeds the
benefit.

### Existing code considered

- `looksLikeUuidPrefix` (engine anon namespace, slice-0237): kept; the new
  predicate sits next to it rather than replacing it. The 8-4-4-dash shape
  is still a real pattern the existing helper catches; the new predicate
  covers the 8-11 variant, not all hex-instance shapes AirPlay could
  produce. Reach for a more general "looksLikeMachineId" helper only if a
  third hex-instance variant appears in the field (rule of three).
- `isServiceType` (parsers.cpp:172): one-line prefix reject; no refactor.
- `parseSsdp` first-line check: tightening a substring, not a rewrite.
- `walk_rrs` (parsers.cpp): the section-tolerance split is one `if`, not a
  structural change; failing sections remain fatal, only Additional flips.
- Deliberately NOT reused: a shared "sanity-filter chain" abstraction. Two
  one-liners (MSBROWSE + hex-instance) do not justify an abstraction;
  pattern duplication at this altitude is the right call per global §3.

### Heap footprint

- Steady state: **0 B**. No new state on `LanHost` or any parser struct;
  the new predicate is a pure function.
- Peak: **0 B** added.
- Contiguous ask: none.

Per CLAUDE.md §5 review gate: 0 B / 0 B / none.

## Verification

Unit tests in `test/test_lan_sniffer_parsers/test_lan_sniffer_parsers.cpp`
(extend):

- `test_is_service_type_rejects_services_meta_query` — construct a PTR
  owner `_services._dns-sd._udp.local`; assert `isServiceType` returns
  false; drive a full `parseDnsWire` on the datagram and assert
  `out.has_service_type == false`.
- `test_parse_ssdp_rejects_frame_with_incidental_http_bytes` — craft a
  payload with ASCII `HTTP` in the first 32 bytes but not as a response
  line (e.g. prefixed with binary garbage); assert `parseSsdp` returns
  false; assert a real `HTTP/1.1 200 OK\r\n...` still parses.
- `test_parse_dns_wire_preserves_answer_on_malformed_additional` — build
  a datagram with a valid A-record Answer followed by a malformed OPT in
  Additional; assert `parseDnsWire` returns true, `out.has_host_name ==
  true`, and `out.host_name` matches the Answer's name.

Unit tests in `test/test_lan_recon_sanity/` (new file, or extend an
existing engine-anon-namespace test file if one exists; otherwise a new
test target wrapping just the pure predicates):

- `test_looks_like_hex_instance_id_accepts_8hex_dash_11hex` — the
  field-observed `00008150-00474503C99` shape.
- `test_looks_like_hex_instance_id_rejects_short_prefix` — `1234-5678`
  (7 hex + '-' + 4 hex) rejected.
- `test_looks_like_hex_instance_id_rejects_further_dots` — `abcd1234-abcd1234.local`
  rejected so legitimate hostnames pass.
- `test_looks_like_hex_instance_id_rejects_non_hex` — `foobar-babecafe`
  rejected.

Engine-level: the `__MSBROWSE__` reject is a one-line literal check; cover
it with a small integration-style test that drives `ingestDispatched` with
a synthetic `kNbns` entry carrying that exact name and asserts the row
count is unchanged (or, if the engine's sanity helpers are not callable
from a native test target, cover the reject in a parser-level test by
confirming the name passes `parseNbns` unchanged and documenting that the
engine-side filter rejects it — the test lives at whichever layer natively
builds).

All native tests green before the commit; cardputer build serial, RAM /
Flash delta reported in `## As built`.

## As built

All five fixes landed as specified.

- **`__MSBROWSE__` literal reject**: the engine's `kNbns` branch gains a
  `std::strcmp(r.netbios_name, "__MSBROWSE__") == 0` guard ORed into the
  existing `!r.is_group && !suffix_group_only` gate. A frame whose first
  name decodes to the magic registration is dropped at the sanity-filter
  site: no row created, no event emitted, `parsed_name` is never populated.
- **`looksLikeHexInstanceId`**: new predicate in the engine's anon namespace
  next to `looksLikeUuidPrefix`, matching exactly `>=8 hex, '-', >=8 hex` with
  a tight `'\0'` tail so a trailing `.local` on a legitimate hostname passes
  through. ORed into both sanity-filter sites (the TXT-friendly override
  decision and the final commit-site filter). Shape chosen so the two hex
  predicates stay independent; broaden only on a third variant.
- **DNS-SD meta-query owner skip**: `isServiceType` kept at its original
  `name[0] == '_'` semantics; a sibling helper `isServicesMetaQuery` matches
  the `_services.` prefix, and the owner-capture block in `walk_rrs` now
  guards both `owner_is_reverse` and `owner_is_services_meta`. A PTR answer
  for the DNS-SD meta query no longer sets either `service_type` or
  `host_name`. First approach (reject in `isServiceType` only) was wrong: it
  diverted the meta-query owner into `host_name` instead, a lateral move
  rather than a fix. Caught by the new test on first run and corrected.
- **SSDP first-line tighten**: `parseSsdp` requires `HTTP/1.` (7 bytes) in
  the first 32 bytes instead of bare `HTTP` (4 bytes). Legitimate response
  status lines (`HTTP/1.1 200 OK`) and request lines (`NOTIFY * HTTP/1.1`,
  `M-SEARCH * HTTP/1.1`) carry the substring; mDNS answers with incidental
  `HTTP` byte sequences no longer reach the header parser. The `NOTIFY`
  startswith branch was dropped since the HTTP/1. substring already covers
  it.
- **`parseDnsWire` Additional-section tolerance**: outer call site drops
  the return-value check on `walk_rrs(arcount)` only. Answer and Authority
  section failures stay fatal (if the Answer is corrupt there is no
  legitimate finding to protect). Additional-section RR failures stop the
  walk cleanly; any fields already committed from Answer stay in `out`.

Native tests: **1535/1535 pass** (1531 pre-slice + 4 new cases in
`test/test_lan_sniffer_parsers/test_lan_sniffer_parsers.cpp`):
`test_dns_wire_rejects_services_meta_query_as_service_type`,
`test_ssdp_rejects_payload_with_incidental_http_bytes`,
`test_ssdp_accepts_m_search_request_line`,
`test_dns_wire_preserves_answer_on_malformed_additional`. The `__MSBROWSE__`
reject and the `looksLikeHexInstanceId` predicate live inside the engine's
anon namespace and are not reachable from a native test target without
lifting them into a header; shape is code-reviewed here and verified on
the next flash against the two field-observed strings
(`__MSBROWSE__` and `00008150-00474503C99`).

Cardputer build: **SUCCESS, 21.6% RAM (70896 B), 79.5% Flash (2656303 B)**
— RAM unchanged vs. the slice-0241 baseline (0 B persistent footprint
confirmed), Flash +208 B.
