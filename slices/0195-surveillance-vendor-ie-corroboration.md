---
id: '0195'
title: "SURVEILLANCE classifier: vendor-IE corroboration from the beacon sniff pass"
type: slice
status: accepted
date: 2026-12-04
supersedes: []
superseded_by: []
---

## Goal

Promote `SURVEILLANCE` verdicts on silicon-noisy OUIs from `LIKELY` /
`POSSIBLE` to `CONFIRMED` by consulting a second signal: the vendor-IE
TLV fingerprint `colonelpanichacks/flock-you` uses upstream. Today the
WiFi classifier matches on OUI and SSID substrings only
(`surveillance_classifier.cpp`), so a Flock camera that happens to sit
behind Qualcomm Atheros silicon (`00:03:7f`, POSSIBLE) or a
locally-administered MAC (`82:6b:f2`, LIKELY) reports a tentative verdict
even when the beacon carries the exact Flock vendor-IE sequence.

The LEDGER entry names the signal:

> wildcard-probe vendor-IE TLV sequence
> `"2,12,127,221:506f9a16030103,45,191,221:0050f208000000"`
> (LiteON vendor OUI inside IE 221)

Picking it up needs `wifi_scanner` to inspect the beacon's tagged
parameters. The existing PMF sniff pass (slice-0154) already walks every
beacon and probe-response during a one-shot promiscuous pass; this slice
piggybacks on that pass, adds one predicate against vendor IEs (tag 221),
and sets a bit on the row the classifier then consults.

Closes the LEDGER entry **"Add raw-IE retention + vendor-IE TLV match to
`SURVEILLANCE` WiFi classifier"**. The precondition the entry names
("`wifi_scanner` needs to retain the raw beacon/probe IE buffer per-row")
is **deliberately not met**: see Design below for why the pre-digest
shape is better than raw retention.

## Definition of Done

- **Given** a WiFi scan on a LAN with a Flock camera behind a
  silicon-noisy OUI (e.g. a `00:03:7f` POSSIBLE match today)
- **When** the beacon carries a vendor IE sequence starting with
  `221 .. 50 6f 9a 16 03 01 03` AND a vendor IE starting with
  `221 .. 00 50 f2 08`
- **Then** the row's `surveillance_ie` bit is set during the PMF sniff
  pass, and `classifyWifiRowForSurveillance` returns
  `{kind=SURVEILLANCE, tier=CONFIRMED}` instead of the OUI-tier default

- **Given** a WiFi scan on a LAN where NO beacon carries the Flock
  vendor-IE sequence
- **When** the sniff pass completes
- **Then** no row has `surveillance_ie` set, and the classifier's verdicts
  are unchanged from slice-0190 behaviour (OUI + SSID only)

- **Given** a beacon that carries only one of the two vendor IEs in the
  sequence (partial match)
- **When** the sniff pass parses the tagged parameters
- **Then** `surveillance_ie` is NOT set: the predicate requires both
  vendor IEs to appear in the same beacon

- **Given** a malformed beacon whose tagged-parameter length byte would
  walk past the frame end
- **When** the predicate walks the IE list
- **Then** the walk stops at the overflow and does not read past
  `pkt->rx_ctrl.sig_len` (same bound-check shape as the existing RSN
  parse at `wifi_scanner.cpp:528-531`)

- **Given** the native test suite
- **When** `test_surveillance_classifier` runs
- **Then** at least one test exercises the new corroboration path:
  OUI=POSSIBLE + `surveillance_ie`=true promotes to CONFIRMED;
  OUI=POSSIBLE + `surveillance_ie`=false stays POSSIBLE

## Design

### What was considered

- **Full raw-IE retention per row (what the LEDGER entry named).**
  Rejected on RAM. A beacon's tagged section is typically 100-250 B;
  retaining it per row across a 20-40 row scan is 2-10 KB in the
  post-WiFi-init SRAM budget (~43 KB contiguous per CLAUDE.md measured
  floor). `NetworkInfo` is already the biggest per-row struct in the
  scanner (BadgeVerdict alone is 66 B). Adding a bounded raw buffer
  plus a length also means every consumer (scanner screen, wardriving,
  Evil Twin pivot) now has to decide what to do with IE bytes it does
  not understand. Not a shape change we need.
- **Pre-digest at sniff time into a per-row bitfield (chosen).** The
  only consumer today is the surveillance classifier, and it only cares
  about one yes/no signal: "did this beacon carry the Flock vendor-IE
  sequence". One bit on `NetworkInfo`, decided inline in the existing
  PMF sniff callback, costs ~0 B of extra RAM (packs into existing
  bool padding) and keeps the raw bytes out of every downstream
  consumer. If a second signature family lands later (Raven's own
  vendor IE, for example), add a second bit and a second predicate in
  the same callback: rule of three defers the shared "IE match
  registry" refactor until the third consumer.
- **A separate sniff pass dedicated to vendor-IE matching.** Rejected:
  the PMF pass already dwells on each distinct channel for
  `PMF_SNIFF_DWELL_MS`, which is long enough to see at least one
  beacon per AP on that channel (slice-0154 verified). Walking vendor
  IEs in the same callback costs one extra IE-list traversal per
  frame; a separate pass would double the dwell time, which is the
  visible cost in the scanner UI.
- **Running the predicate on scan results AFTER the PMF pass, via a
  stored IE blob.** Same as the raw-retention option; rejected for the
  same RAM reason.

### Where the bit lives

Add one `bool` to `NetworkInfo` in `src/modules/wifi/wifi_scanner.h`
next to the existing PMF bool pair:

```cpp
bool surveillance_ie = false;  // Flock vendor-IE sequence seen in beacon/probe-resp (slice-0195).
```

Default false, set to true by the PMF sniff callback when the predicate
matches. Never re-cleared within a scan; `processResults()` rebuilds
`m_networks` each pass so staleness is bounded to one scan.

### Predicate shape

The signature is two vendor IEs (tag 221, length >= 7) with specific
OUI+subtype payload prefixes:

- Vendor IE 1: `221 .. 50 6f 9a 16 03 01 03` (OUI `50:6f:9a` = Wi-Fi
  Alliance; subtype `16`; payload head `03 01 03`)
- Vendor IE 2: `221 .. 00 50 f2 08 ..` (OUI `00:50:f2` = Microsoft WPS;
  subtype `08`)

Both must appear in the same beacon/probe-response to count. Order is
not enforced: the upstream TLV string lists them in order but a
beacon's IE order is vendor-dependent.

Implementation: extend the existing `while (off + 2 <= len)` loop in
`pmfSniffRxCallback` (`wifi_scanner.cpp:528-542`) with two local flags
`sawFlockA` / `sawFlockB`; on tag 221 with matching OUI+subtype+prefix,
set the flag; on loop exit, if both are set, mark the row by BSSID via
a small helper mirroring `applyPmfBitsByBssid`.

Pure constants for the OUI/subtype bytes, named in the cpp:

```cpp
constexpr uint8_t kFlockVendorIeA_Prefix[7] = {0x50,0x6f,0x9a,0x16,0x03,0x01,0x03};
constexpr uint8_t kFlockVendorIeB_Prefix[4] = {0x00,0x50,0xf2,0x08};
```

### Classifier wire-in

`classifyWifiRowForSurveillance(const NetworkInfo& net)` in
`surveillance_classifier.cpp` gets one promotion rule at the end of the
WiFi path:

> If a non-CONFIRMED verdict was already decided (POSSIBLE / LIKELY) AND
> `net.surveillance_ie == true`, promote to CONFIRMED with rationale
> "Flock vendor-IE sequence".

The verdict's existing `kind` stays `SURVEILLANCE`; only the tier
field moves. If no OUI/SSID rule fired (the row is a complete
non-match), `surveillance_ie` alone does NOT create a verdict: the
signature overlaps enough OUIs that a lone IE match without an OUI
corroboration would false-positive on unrelated Wi-Fi-Alliance-tagged
APs. (Design choice: two signals minimum for CONFIRMED, one for an
initial verdict.)

### Why only WiFi, not BLE

The LEDGER entry names a WiFi-side signal. The BLE classifier
(`classifyBleRowForSurveillance`) already has manufacturerId +
GATT-UUID corroboration today, so its LIKELY→CONFIRMED path exists.
Out of scope.

## Verification

Native tests in `test/test_surveillance_classifier/` (existing file,
add cases):

- `test_wifi_surveillance_ie_promotes_possible_to_confirmed` —
  `NetworkInfo` with OUI matching a POSSIBLE entry and
  `surveillance_ie=true` returns `tier=CONFIRMED`.
- `test_wifi_surveillance_ie_promotes_likely_to_confirmed` — same with
  a LIKELY OUI.
- `test_wifi_surveillance_ie_alone_does_not_match` —
  `surveillance_ie=true` with an OUI that does NOT match any
  surveillance signature returns `kind=NONE`.
- `test_wifi_surveillance_ie_false_leaves_tier_unchanged` — control:
  the existing POSSIBLE/LIKELY paths still return their original tier
  when the bit is false.

Vendor-IE parser (unit-testable in isolation) in
`test/test_wifi_scanner_vendor_ie/` (new):

- `test_parse_both_vendor_ies_present` — a crafted tagged-param buffer
  with both IEs returns true.
- `test_parse_only_one_vendor_ie_present` — buffer with only IE A, or
  only IE B, returns false.
- `test_parse_malformed_length_overflow` — buffer where a length byte
  points past the end returns false and does not read out of bounds.
- `test_parse_no_vendor_ies` — buffer with only RSN and SSID IEs
  returns false.

Hardware verification deferred (no owned Flock camera); the predicate
is covered by the parser tests, and the end-to-end path is covered by
the classifier tests that inject `surveillance_ie=true` on a
representative `NetworkInfo`.

## As built

Shipped the slice end-to-end.

- `NetworkInfo` gained one bool `surveillance_ie` (defaults false) next to
  the existing PMF booleans. Zero RAM cost: it packs into the existing
  bool/padding window on the struct.
- New pure header `src/utils/flock_vendor_ie_parser.h` with
  `scanBeaconForFlockVendorIes(tagged, taggedLen)`. Mirrors the
  `rsn_ie_parser.h` shape: bounds-safe walk, returns true only when both
  vendor-IE prefixes (`50:6f:9a` + subtype `16 03 01 03`, and
  `00:50:f2:08`) appear in the same tagged-parameter section. Order is
  not enforced.
- The PMF sniff callback (`wifi_scanner.cpp` `pmfSniffRxCallback`) now
  walks the tagged section once and runs both consumers in sequence:
  RSN PMF bits first (existing), then the Flock vendor-IE predicate on
  the full tagged buffer. Match sets the row's bit via a new
  `applySurveillanceIeByBssid` helper that mirrors `applyPmfBitsByBssid`.
- `classifyWifiRowForSurveillance` promotes `oui_tier != NONE &&
  surveillance_ie` to `CONFIRMED` with label `surv: flock+` and reason
  `flock oui + vendor-ie`. Vendor-IE alone with no OUI hit returns
  NONE (two-signal minimum, by design).
- Native tests:
  - `test_flock_vendor_ie_parser` (new): 10 tests covering both-IEs-present
    (two orderings), partial matches (A-only, B-only), two malformed-length
    overflow cases, no-vendor-IEs, null buffer, tiny buffer (0 and 1 byte),
    and vendor-IE too short for the prefix.
  - `test_surveillance_classifier` (extended): 4 new tests for the
    promotion path (POSSIBLE→CONFIRMED, LIKELY→CONFIRMED, IE-alone stays
    NONE, IE=false leaves existing tier unchanged).
- Full native suite 1383 → 1397 (+14), all passing.
- Cardputer build: RAM 26.5% (unchanged), Flash 78.8% (unchanged within
  rounding; the parser is inline and the vector-walk helper is ~20 bytes).
- M5StickC Plus 2 build: clean.

Hardware verification deferred (no owned Flock camera). The parser is
covered by unit tests with crafted beacon tagged sections; the end-to-end
promotion is covered by the classifier tests that inject
`surveillance_ie=true` on a representative `NetworkInfo`.

Closes the LEDGER entry **"Add raw-IE retention + vendor-IE TLV match to
`SURVEILLANCE` WiFi classifier"**. The entry's precondition (retain the
raw IE buffer per row) was deliberately not met: a pre-digest bit at
sniff time is 2-10 KB cheaper in post-WiFi-init SRAM and keeps the raw
bytes out of every downstream consumer. Rule of three: if a second
vendor-IE signature family lands, add a second bit and a second predicate
in the same callback.
