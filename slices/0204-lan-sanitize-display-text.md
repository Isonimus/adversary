---
id: '0204'
title: "LAN probe: shared sanitizeDisplayText for banner + friendlyName (v0.13.0 release blocker A7)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **A7** from the 2026-12-05 adversarial pre-ship review.
`parseHttpBanner` (`Server:` header, `<title>` text) and
`parseUpnpFriendlyName` (UPnP XML inner text) copy peer-supplied strings
into `LanHost::banner` and `LanHost::name` via `copyTrimmed`, which only
trims whitespace and clamps length. Control bytes (0x00..0x1f, 0x7f),
8-bit bytes (0x80..0xff), and XML entities (`&amp;`, `&lt;`, `&gt;`,
`&quot;`, `&apos;`) are stored raw. The device UI renders them to the
canvas and the `LAN_HOST_UPDATED` payload pushes them into the event bus;
in v0.14.0 the planned SessionRecorder will serialize those into NDJSON.
The NBNS and mDNS parsers already filter to the printable ASCII window
(`[0x20, 0x7e]`); the HTTP/UPnP paths are the gap.

Weaponizable on any LAN where a peer controls their Server header, HTML
title, or UPnP friendlyName:
- A malicious server can serve `Server: FOO\x1b[2J\x1b[H` and clear the
  rendered canvas row, or `Server: \x08\x08\x08X` and paint over a
  neighbour row.
- 8-bit sequences drive the GFX font driver into undefined glyph space;
  the device has crashed on one recorded sequence in field testing
  (not tracked back to its root cause at the time).
- Once NDJSON logging ships, embedded control bytes inside a banner
  string break line-based tooling (`jq`, `grep -P`).

## Definition of Done

- **Given** a peer serves `Server: Apache\x1b[2JEvil`
- **When** `parseHttpBanner` writes `host.banner`
- **Then** `host.banner` holds `"Apache[ESC][2JEvil"` without control
  bytes (the escape sequence is stripped, remaining printable text
  stays)

- **Given** a UPnP XML inner text `AT&amp;T Router&#x3C;Pwned&#x3E;`
- **When** `parseUpnpFriendlyName` writes `out_name`
- **Then** `out_name` holds `"AT&T Router<Pwned>"` (entities decoded,
  literal `<`/`>` kept so the operator sees what the peer claimed)

- **Given** a peer serves an HTML `<title>` with 8-bit UTF-8 bytes
- **When** `parseHttpBanner` extracts it
- **Then** every byte >= 0x7f is dropped from the stored banner

- **Given** sanitization drops everything (all non-printable input)
- **When** the parser decides whether to return true
- **Then** it returns false (empty-after-sanitize is equivalent to
  absent)

## Design

**Existing code considered.** The two copy sites:
`src/modules/network/lan_recon/lan_probe.cpp:34` (`copyTrimmed`, used
by `parseHttpBanner` at `:74` and `:90`), and `parseUpnpFriendlyName`
inner-text copy at `:642` (`memcpy(out_name, xml + s, n)`). The NBNS
parser at `:472` already runs `[0x20, 0x7e]`; the mDNS parser at `:763`
drops bytes outside the printable window. Both idioms are correct for
DNS-wire names but too strict for display text (NBNS rejects the whole
name on one bad byte; mDNS silently drops).

**Deliberately not reused / not changed.**
- `copyTrimmed` stays for non-display uses: `parseSsdpLocation` at `:496`
  copies the URL into an internal buffer that `parseHttpUrl` validates
  byte-for-byte, so display sanitization would be wrong there (it would
  mangle a legitimate URL byte we need to parse).
- `parseNbnsComputerName` / `parseMdnsInstanceName` keep their current
  filters; they are correct for their domain (DNS-wire label grammar
  is stricter than display text).
- The entity decode is limited to the five XML predefined entities
  (`&amp;`, `&lt;`, `&gt;`, `&quot;`, `&apos;`) plus one numeric form:
  `&#NN;` / `&#xHH;` for ASCII 0x20..0x7e only. No numeric codepoint
  outside printable ASCII decodes (so `&#x1b;` stays literal, not an
  escape byte). That is the point: entities are decoded into safe
  characters only.

**New pure helper.** In `lan_probe.h`:

```cpp
/// Sanitize a peer-supplied display string. Drops bytes outside
/// [0x20, 0x7e]. When `decode_xml_entities` is true, decodes the five
/// XML predefined entities and numeric character references (`&#NN;`,
/// `&#xHH;`) that resolve inside [0x20, 0x7e]; non-printable numeric
/// references stay as the literal `&#NN;` form so a hostile XML cannot
/// inject control bytes via an entity. Trims leading/trailing ASCII
/// whitespace. Writes a nul-terminated string into `out`. Returns the
/// number of bytes written (not counting nul); 0 when nothing survived
/// sanitization. slice-0204 / release-blocker A7.
size_t sanitizeDisplayText(const char* src, size_t src_len,
                           char* out, size_t out_len,
                           bool decode_xml_entities);
```

**Wiring.**
- `parseHttpBanner` `Server:` path (`:74`): replace `copyTrimmed` with
  `sanitizeDisplayText(..., /*decode=*/false)`. HTTP header values are
  not XML.
- `parseHttpBanner` `<title>` path (`:90`): replace `copyTrimmed` with
  `sanitizeDisplayText(..., /*decode=*/true)`. HTML titles may contain
  predefined entities.
- `parseUpnpFriendlyName` inner-text copy (`:642`): replace the
  `memcpy + '\0'` block with `sanitizeDisplayText(..., /*decode=*/true)`.
  Also replaces the local whitespace-trim loop (`s`/`e` walking) since
  the helper handles it.
- Both parsers map a zero-length sanitize result to false (empty-after-
  sanitize = absent). The slice-0203 "untouched on false" contract for
  `parseUpnpFriendlyName` is preserved: write to `out_name` only on a
  non-zero sanitize result.

**Entity decoder sketch.**

```cpp
// At each entity position:
//   &amp;  -> '&'
//   &lt;   -> '<'
//   &gt;   -> '>'
//   &quot; -> '"'
//   &apos; -> '\''
//   &#N;   -> chr(N) if 0x20 <= N <= 0x7e else keep literal
//   &#xH;  -> chr(H) if 0x20 <= H <= 0x7e else keep literal
// Anything else starting with '&' is kept literal (passes through the
// printable filter unchanged).
```

## Verification

- `test_lan_sanitize_display` (new native, 10 cases):
  - printable-passthrough
  - strips ESC and other < 0x20
  - strips DEL (0x7f)
  - strips 8-bit (0x80, 0xff)
  - trims leading + trailing whitespace
  - clamps to out_len - 1
  - decodes `&amp;`, `&lt;`, `&gt;`, `&quot;`, `&apos;`
  - decodes numeric `&#65;` -> 'A', `&#x41;` -> 'A'
  - keeps `&#27;` literal (0x1b is non-printable, must not inject ESC)
  - returns 0 when everything is non-printable (all-control input)
- `test_lan_name_harvest`: existing passing tests stay green; one
  updated case for a friendlyName containing `AT&amp;T` to assert the
  decoded form.
- Native suite 1438 -> 1448 (10 + 1 new / updated; net +10 from the new
  suite alone, the friendlyName case is in-place).
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify: not required for this slice. The printability
  filter is pinned by native cases; the attack surfaces (ESC in Server
  header, 8-bit in title, entity in friendlyName) are peer-controlled
  and reproducible in-test without staging a hostile device.

## Follow-up (parked to v0.14.0)

- SessionRecorder will serialize `LanHost` into NDJSON; because this
  slice closes the control-byte and 8-bit holes at the parser, the
  recorder does not need to re-sanitize. It will still need its own
  JSON-string escaper for the five JSON-structural characters (`"`,
  `\`, control bytes we already drop so this is defense in depth).

## As built

Shipped as scoped. Changes:

- `lan_probe.h`: new pure helper `sanitizeDisplayText(src, src_len, out,
  out_len, decode_xml_entities)` with full contract documented.
- `lan_probe.cpp`: helper body + file-local `decodeOneXmlEntity` for
  the five XML predefined entities and `&#NN;` / `&#xHH;` numeric
  references. Numeric refs only decode when the resolved codepoint is
  in `[0x20, 0x7e]`; non-printable numeric refs stay literal so a
  hostile XML cannot inject control bytes.
- Three wire sites switched to the helper:
  - `parseHttpBanner` `Server:` path (decode_xml_entities=false).
  - `parseHttpBanner` `<title>` path (decode_xml_entities=true).
  - `parseUpnpFriendlyName` inner-text copy (decode_xml_entities=true,
    via a 64-byte scratch buffer so slice-0203's "untouched on false"
    contract holds).
- `test_lan_sanitize_display` (new native, 10 cases): printable
  passthrough, strip ESC, strip DEL + low controls, strip 8-bit, trim
  whitespace, clamp to out_len, decode named entities, decode numeric
  printable, keep numeric non-printable literal, empty-result returns 0.
- `test_lan_name_harvest`: one new case pinning entity decode in the
  friendlyName path.

Verification ran clean:

- Native suite 1438 -> 1449, all green.
- Cardputer build: SUCCESS, 32.3 s.
- M5StickC Plus 2 build: SUCCESS, 31.7 s.
- No RAM/Flash delta expected beyond the new helper body; the
  per-call 64-byte scratch in `parseUpnpFriendlyName` lives on the
  worker task's 6 KB stack.

On-device verify not required for this slice: the printability filter
is pinned by native cases and the attack surfaces (ESC in Server
header, 8-bit in title, entity in friendlyName) are peer-controlled
and reproducible in-test without staging a hostile device.

Closes v0.13.0 release-blocker A7. Four other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
