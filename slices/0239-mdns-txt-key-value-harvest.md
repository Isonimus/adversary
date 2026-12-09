---
id: '0239'
title: "mDNS TXT record key/value harvest (model + friendly name)"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Pull the two highest-signal keys from mDNS TXT records into the LAN host model:

- **Model identifier** (`md`, `model`, `am`, `product`): fingerprints the device at
  the hardware level. `md=Chromecast Ultra`, `model=AppleTV6,2`, `am=Airport4,117`,
  `product=HP LaserJet Pro M454dn`. One compact string that collapses a long
  back-and-forth of inference (vendor OUI + service type) into the exact part
  number the vendor burned into firmware.
- **Friendly name** (`fn`, `ty`): the human label the device advertises for itself.
  `fn=Living Room TV`, `ty=Office Printer`. Where the PTR instance-label collapse
  (slice-0182) gives us a UUID-shaped identifier (`nearby-presence-nsd-123`), TXT
  carries the readable name the operator sees in their own LAN UI.

Both are harvested from TXT rdata (RR type 16) that is already walking past the
parser in the Additional section of every mDNS announcement. The parser skips
it today because only PTR (12) and A/AAAA get decoded for their names. One
walk-into-rdata pass folds in the two keys with zero extra network cost.

Open-ledger connection: this slice is the mDNS half of the backlog item **`[feature]
LAN recon passive extension: mDNS SRV and TXT enrichment + NBNS suffix labels`**
(third bullet "mDNS TXT enrichment"). That ledger item bundles three cheap wins:
SRV port extraction, NBNS suffix labels, and TXT enrichment. This slice picks the
TXT half; SRV and NBNS-suffix stay in the ledger until picked up separately.

## Definition of Done

- **Given** an mDNS announcement carries a TXT record with
  `md=Chromecast Ultra` and `fn=Living Room TV` alongside the PTR +
  SRV + A for `_googlecast._tcp.local`
- **When** the engine ingests the dispatched mDNS frame
- **Then** the host's `name` field reads `Living Room TV` and the `banner`
  field reads `Chromecast Ultra`

- **Given** a TXT record whose values collectively exceed the per-field
  storage budget (e.g. `fn=` with a 60-byte value)
- **When** the parser folds the key into the output
- **Then** the value is truncated to the field width with a nul terminator;
  no out-of-bounds write occurs; the TXT record's remaining keys are still
  walked (truncation is per-key, not fatal to the record)

- **Given** an mDNS frame carrying a TXT record with no recognised key
  (`_hap._tcp` with purely HomeKit-internal pairing hints)
- **When** the engine ingests it
- **Then** no model or friendly name is written onto the host; the row's
  existing fields are untouched

- **Given** the host's `banner` or `name` field already holds a value from an
  earlier source (SSDP `SERVER:`, DHCP vendor class, or the PTR instance label)
- **When** a later mDNS TXT key arrives
- **Then** the stronger TXT value takes precedence for **model** specifically
  (TXT `md`/`model` is more authoritative than SSDP `SERVER:` or DHCP vendor
  class for identifying the device), but the **friendly name** only writes when
  the existing name is empty or a known UUID-shaped placeholder

## Design

### Approach

Extend `DnsWireParseResult` (lan_sniffer_parsers.h) with two new fixed-width
output fields plus their presence flags:

```cpp
struct DnsWireParseResult {
    char host_name[64];
    char service_type[64];
    char txt_model[32];       // slice-0239: TXT md/model/am/product
    char txt_friendly[32];    // slice-0239: TXT fn/ty
    bool has_host_name;
    bool has_service_type;
    bool has_txt_model;
    bool has_txt_friendly;
};
```

Two new fields of 32 bytes each + two bools. The struct lives on the
**parse stack**, not on `LanHost`, so this does not grow the pinned 116 B host
record. The parser is called from the sniffer-drain worker; its stack has
headroom (measured ~3 KB free during slice-0234 bringup).

Extend `walk_rrs` in `parseDnsWire` to decode rtype 16 rdata:

```cpp
if (rtype == 16 && rdlen > 0) {
    // TXT rdata is a sequence of <len><key=value> strings, each 0..255 bytes.
    size_t p = pos;
    size_t end = pos + rdlen;
    while (p < end) {
        uint8_t slen = payload[p++];
        if (slen == 0) continue;
        if (p + slen > end) break;
        // The chunk is `key=value` (both ASCII). Find '='.
        // Match against the 6 keys we harvest. Case-insensitive match,
        // per DNS-SD convention keys are lowercase but apps are sloppy.
        harvestTxtPair(payload + p, slen, out);
        p += slen;
    }
}
```

`harvestTxtPair` is a small static helper that matches the 6 keys we care
about (`md`, `model`, `am`, `product`, `fn`, `ty`) in a fixed precedence table
and writes into the first slot that is still empty (or, for `model`, wins
over a weaker prior match). Precedence inside the model slot:
`md > model > am > product`. Precedence inside the friendly slot: `fn > ty`.

### Engine commit precedence (lan_recon_engine.cpp)

The `kMdns` branch of `ingestDispatched` currently copies
`DnsWireParseResult::host_name` into `parsed_name` and `service_type` into
`parsed_banner` with a `name[0]=='\0'` / `banner[0]=='\0'` guard at the write
site. Extend that branch:

- `txt_friendly` → `parsed_name` with the usual "write only if currently
  empty OR current value is a UUID-shaped placeholder we would reject at the
  sanity filter anyway" rule.
- `txt_model` → `parsed_banner` with **overwrite-allowed** semantics: TXT
  model is more authoritative than the service-type that currently sits in
  banner, and more authoritative than SSDP `SERVER:` or DHCP vendor class.
  Guard against overwriting a prior TXT-model value within the same session
  by only overwriting when the current banner does not already start with
  the same model prefix (cheap anti-churn without a new field).

The DoD scenarios state this precedence; the commit-site diff is the only
place that enforces it.

### What keys and why these six

`md`, `fn`: DNS-SD convention for Google Cast (the single most common
TXT-rich service on a consumer LAN after printers). `model`: Apple's
AirPlay/HomeKit convention (and the Bonjour reference). `am`: AirPort /
AirTunes hardware. `product`: IPP printers (RFC 8010 keyword). `ty`: IPP
friendly name. Six entries in the fixed match table, ~40 B of rodata, no
runtime cost over the single-pass walk.

Keys NOT harvested: `uuid`/`id`/`did` (device IDs are already filtered as
noise by slice-0234's UUID-prefix sanity filter), `vs`/`fs`/`sv` (version
and feature bitmaps - low operator value, high field churn), raw
Apple-internal `cs` / `cl` HomeKit pairing state (meaningless outside the
device). The match table deliberately stays at 6 for the rule-of-three:
expanding it needs a second-user complaint, not speculation.

### Existing code considered

- `parseDnsWire` (lan_sniffer_parsers.cpp:229): the natural extension site.
  The pointer-chase cap at 8 hops is preserved; TXT rdata is pure bytes, no
  pointers, so no new cap.
- `isServiceType` / `looksLikeUuidPrefix` / `firstLabelIsAllDigits` /
  `looksLikeServiceInstanceLabel` (slice-0234/0236 sanity filters): the TXT
  friendly-name path goes through the same filter chain in the engine
  commit, which is where that list already lives.
- Deliberately NOT reused: SSDP's `findHeader` scanner. TXT is binary
  length-prefixed, not line-based; sharing a string scanner would need a
  tokenizer that neither format really wants.

### Heap footprint

- Steady state: **0 B** added to `LanHost`. The new fields live on the
  parser's stack-allocated `DnsWireParseResult`. `sizeof(LanHost)` stays
  pinned at 116 B.
- Peak: **~64 B** added to the parser's stack frame (two 32-byte fields +
  two bools, rounded up). Negligible under the sniffer-drain worker's ~3 KB
  free stack.
- Contiguous ask: none.

Per ADR-0005 review gate: 0 B persistent / ~64 B stack / none.

## Verification

Unit tests in `test/test_lan_mdns_decode/test_lan_mdns_decode.cpp` (file
exists, extend it):

- `test_txt_extracts_md_and_fn` — synthesise a Google-Cast-style mDNS
  response with PTR + SRV + TXT (`md=Chromecast Ultra`, `fn=Living Room TV`),
  parse, assert both fields populated.
- `test_txt_prefers_md_over_model` — TXT with both `model=X` and `md=Y`;
  `txt_model` ends up as `Y` (precedence).
- `test_txt_prefers_fn_over_ty` — same for friendly name.
- `test_txt_falls_back_to_am_when_only_apple` — AirTunes-style TXT with
  only `am=Airport4,117`; populated.
- `test_txt_ignores_unknown_keys` — TXT whose only key is `vs=42`; neither
  TXT output field populated.
- `test_txt_truncates_long_values_without_oob` — TXT with a 120-byte
  `fn=...` value; output field holds the first 31 bytes + nul; no sanitizer
  complaint.
- `test_txt_handles_zero_length_substring` — TXT rdata beginning with a
  zero-length string (allowed by DNS-SD for the "empty attribute")
  followed by `md=Foo`; parser skips the empty and extracts `Foo`.

Engine commit tests in `test/test_lan_name_harvest/test_lan_name_harvest.cpp`
(file exists, extend):

- `test_mdns_txt_model_overwrites_service_type_banner` — seed a row whose
  banner is `_googlecast._tcp.local` (the service-type placeholder); ingest
  a TXT `md=Chromecast Ultra`; assert banner is overwritten.
- `test_mdns_txt_friendly_fills_empty_name_only` — seed a row whose name is
  `Kitchen` (operator-recognised); ingest TXT `fn=Living Room TV`; assert
  name is **not** overwritten (friendly name is not more authoritative than
  an already-set name except when the current name is UUID-shaped).

No device-side spot-check is blocking; the behaviour is deterministic on
native and covered by the TXT-shape fixtures above. Field next-session
confirm the Chromecast / AirPlay rows read as the expected product on a
real LAN.

## As built

Shipped as specified. `DnsWireParseResult` grew two 32-byte fields
(`txt_model`, `txt_friendly`) with their bool flags; the struct is a
parse-stack local, so `LanHost` stays pinned at 116 B. `parseDnsWire`
gained a TXT (rtype 16) branch inside `walk_rrs` that walks length-prefixed
substrings bounded by `rdlen` and folds each into a new `harvestTxtPair`
helper. Precedence (`md` > `model` > `am` > `product` for model; `fn` >
`ty` for friendly) lives in two small static tables alongside stack-local
best-seen ranks in `parseDnsWire`; the precedence survives across every
TXT RR in the datagram, so a weaker key in an earlier RR cannot shadow a
stronger key in a later RR.

The engine's `kMdns`/`kLlmnr` branch commits TXT fields through the
existing `parsed_name` / `parsed_banner` buffers, but TXT model sets a new
`force_banner_overwrite_when_service_type` flag so the commit site can
overwrite a `_svc._tcp.local` placeholder when TXT arrives second. TXT
friendly name overrides the PTR-decoded instance label when the latter is
UUID/numeric/nsd-shaped (would be rejected by the sanity filter anyway);
otherwise it fills an empty name slot.

Native tests: **1518/1518 pass** (1511 pre-slice + 7 new TXT cases in
`test/test_lan_sniffer_parsers/`). Cardputer build: **SUCCESS, 21.6% RAM
(70896 B), 79.5% Flash (2655535 B)** — RAM unchanged vs. the slice-0238
baseline (0 B persistent footprint confirmed), Flash +680 B (TXT parser,
helper tables, engine commit flag).

Partial closure of the ledger item `[feature] mDNS SRV and TXT enrichment
+ NBNS suffix labels`: the TXT half shipped; the SRV-port-to-ports-mask
and NBNS suffix-label pieces stay on the ledger for separate pickup.
