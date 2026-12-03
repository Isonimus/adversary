---
id: '0191'
title: "ROGUE_AP scanner-badge: SSID on unexpected BSSID/OUI"
type: slice
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Goal

Second classifier riding ADR-0189's plumbing: a `ROGUE_AP` scanner-row
badge that flags likely-impersonator access points. The signal is a known
SSID appearing on a BSSID or OUI that does not match prior observations
of that SSID in this session.

The operator value is "someone just spun up a clone of this network"
answered on the scanner list in seconds, without a second tool. Combined
with slice-0190's SURVEILLANCE badge, the two cover both the "known-hostile
hardware" and "unknown-hostile behaviour" halves of passive scanner
enrichment.

This closes the v0.13.0 "KNOWING THE WIRE" roadmap item "a `ROGUE AP`
badge for likely-rogue APs (known SSID on unexpected BSSID/OUI,
impersonator signal patterns)".

## Design

### Where the code lives

Per ADR-0189 Decision 1:

```
src/utils/
  rogue_ap_classifier.h       // pure classifier + RogueApHistory state struct
  rogue_ap_classifier.cpp
  rogue_ap_classifier.md      // policy + false-positive stance
```

API:

```cpp
// Session history. Scanner owns one instance; classifier reads it.
struct RogueApHistory { /* ... */ };
void rogueApObserve(RogueApHistory& h, const char* ssid, const uint8_t bssid[6]);
void rogueApReset(RogueApHistory& h);
BadgeVerdict classifyWifiRowForRogueAp(const NetworkInfo& net,
                                       const RogueApHistory& h);
```

`RogueApHistory` is a plain POD table of up to `kMaxTrackedSsids = 48`
entries. Each entry stores an SSID (33 B) and up to `kMaxBssidsPerSsid = 6`
distinct BSSIDs (36 B) plus the first-seen OUI (3 B) and a count. Total
~72 B per entry, ~3.4 KB for the full table. On overflow the oldest
entry is evicted. `rogueApReset` clears the table (called on scanner
re-init, not between scans, because cross-scan evidence is the whole
point of this classifier).

Signatures and prior-art considered for reuse: none. This is the first
behavioural classifier in the firmware; OUI reads use the same first-3-byte
convention as `surveillance_classifier.cpp` but the data model is
fundamentally different (behavioural state vs. frozen signature table).
Deliberate duplication over premature abstraction.

### Classifier rules

For each row with a non-empty SSID (hidden/null SSIDs are skipped: we
cannot compare a null to anything):

1. Look up the row's SSID in history. If the SSID has never been seen,
   the row cannot be rogue — observation is up to the scanner's pre-pass.
2. Count distinct BSSIDs and distinct OUIs seen under this SSID across
   the session.
3. Apply the rule table:

| Distinct BSSIDs | Distinct OUIs | Tier | Label | Rationale |
|---|---|---|---|---|
| 1 | 1 | NONE | — | Single AP, nothing to compare |
| ≥2 | 1 | POSSIBLE | `rogue: mesh?` | Same vendor, likely mesh/repeater; still worth seeing in details |
| ≥2 | 2 | LIKELY | `rogue: clone` | Vendor mismatch is a strong impersonator signal |
| ≥2 | ≥3 | NONE | — | Noise filter: three+ vendors sharing an SSID is carrier/guest (xfinitywifi, attwifi, etc.) |

No `CONFIRMED` tier in this slice: cross-scan state alone is not strong
enough to CONFIRM, and we do not yet have a sticky SD-backed canonical
table. Opening that door is a follow-up slice.

### Within-scan ordering

The scanner's pre-pass observes **every row's (SSID, BSSID) pair** before
any row is classified. This way, two rows with the same SSID on two
OUIs in the same scan both see the full distinct-OUI count when they are
classified and both badge. The alternative (classify as we go) would
badge only the second of the pair.

### Precedence with SURVEILLANCE

A row carries one `BadgeVerdict` (ADR-0189). SURVEILLANCE is a positive
identification over frozen signatures; ROGUE_AP is a behavioural read.
Precedence: SURVEILLANCE wins if it fires. If SURVEILLANCE returned
NONE, ROGUE_AP runs.

When a third badge family lands (karma suspect, pwn-box OUI, etc.) a
proper precedence table lands with it. Today two classifiers do not need
one: the ordering below is unambiguous in the hook code and worth no more
than a comment.

### Scanner integration

In `src/modules/wifi/wifi_scanner.cpp`, inside the
result-assembly / post-PMF pass added in slice-0190:

```cpp
// Pre-pass: feed every row into the rogue-ap history before classifying,
// so within-scan clones see each other.
for (auto& net : m_networks) {
    rogueApObserve(m_rogueHistory, net.ssid.c_str(), net.bssid);
}

for (auto& net : m_networks) {
    BadgeVerdict v = classifyWifiRowForSurveillance(net);
    if (v.kind == BadgeKind::NONE) {
        v = classifyWifiRowForRogueAp(net, m_rogueHistory);
    }
    if (v.kind == BadgeKind::NONE) continue;
    net.badges = v;
    publishBadgeHit(net, v, BadgeTargetKind::WIFI);
}
```

`m_rogueHistory` is a `RogueApHistory` member on `WiFiScanner`. Lives
across scans, cleared on scanner `init()` (not on each scan start).

### BLE

ROGUE_AP does not apply: SSIDs are WiFi-only. No `classifyBleRowForRogueAp`,
no BLE scanner change.

### Memory

`RogueApHistory` = ~3.4 KB on `WiFiScanner`. Well under slice-0184's
heap floor. No additional per-row growth (reuses `NetworkInfo::badges`
from slice-0190).

## Definition of Done

- **Given** a WiFi scan with two rows carrying SSID `HomeNet` on BSSIDs
  `AA:BB:CC:11:22:33` and `DD:EE:FF:44:55:66` (different OUIs)
  **When** the scan completes
  **Then** both rows carry `BadgeKind::ROGUE_AP` at tier `LIKELY`,
  label `"rogue: clone"`, and two `BADGE_HIT` events fire.

- **Given** a WiFi scan with two rows carrying SSID `MeshNet` on two
  BSSIDs with the same OUI
  **When** the scan completes
  **Then** both rows carry tier `POSSIBLE`, label `"rogue: mesh?"`,
  and the badges stay off the compact row gutter (POSSIBLE only).

- **Given** a WiFi scan with three or more rows of SSID `attwifi` on
  distinct-OUI BSSIDs (carrier/guest noise)
  **When** the scan completes
  **Then** no row carries a badge (noise filter).

- **Given** a WiFi scan whose only row is a single SSID on a single
  BSSID
  **When** the scan completes
  **Then** no row carries a badge.

- **Given** two sequential WiFi scans where scan-1 saw SSID `X` on
  OUI `A` and scan-2 sees SSID `X` on OUI `B`
  **When** scan-2 completes
  **Then** the scan-2 row for OUI `B` carries tier `LIKELY` (session
  history survives across scans).

- **Given** a row where SURVEILLANCE already classified as
  `CONFIRMED` (e.g. BSSID `b4:1e:52:...`) AND the SSID is also a
  rogue-ap candidate
  **When** the scan completes
  **Then** the row's verdict is the SURVEILLANCE one (precedence rule).

- **Given** a WiFi row with an empty SSID (hidden network)
  **When** the scan completes
  **Then** the row never carries a ROGUE_AP badge.

## Verification

Native unit tests in `test/test_rogue_ap_classifier/`:

- `test_classifyRogue_singleBssidIsNone`
- `test_classifyRogue_twoBssidsSameOuiPossible`
- `test_classifyRogue_twoBssidsDifferentOuiLikely`
- `test_classifyRogue_threeOuisNoiseFilter` — asserts NONE
- `test_classifyRogue_hiddenSsidIsNone`
- `test_classifyRogue_crossScanAccumulates` — observe scan-1 pair, then
  scan-2 pair, assert scan-2 row flags
- `test_classifyRogue_historyEvictsOldestOnOverflow` — fill past
  `kMaxTrackedSsids`, assert oldest entry gone
- `test_rogueHistoryReset_clearsAllEntries`
- `test_labelDrift_rogueStableUiCopy` — pins `"rogue: clone"`,
  `"rogue: mesh?"`

Precedence is covered by one inline check in `wifi_scanner.cpp`; a
small native test in the surveillance suite already pins the
"SURVEILLANCE wins" ordering by running both classifiers on a
pre-constructed row. Added as
`test_surveillance_classifier::test_surveillancePrecedesRogue`.

Hardware spot-check at merge: run a scan near an open-SSID crowded
location (airport, coffee shop) and confirm no ROGUE_AP badges appear on
carrier/guest networks (noise filter effective in the field).

## As built

(Filled in at merge.)

## Amendment — 2026-12-03: as-built freeze

Shipped on `main` at `987a69a` (PR #73, merged 2026-12-03) as designed, with
the same-day dim-shrink recorded in the amendment below folded into the merged
commits. Classifier landed in `src/utils/rogue_ap_classifier.{h,cpp,md}` as a
pure function over a plain-POD `RogueApHistory` table owned by `WiFiScanner`.
Scanner wiring: pre-pass calls `rogueApObserve` on every row's (SSID, BSSID)
before the classifier loop so two within-scan clones see each other in the
distinct-OUI count; classifier runs only when SURVEILLANCE returned NONE
(precedence rule inline in the hook, no formal table until a third badge
family needs one); `scan_seq` increments once per scan so LRU eviction is
cross-scan, not cross-observation. History cleared on `WiFiScanner::init()`,
not between scans (cross-scan evidence is the whole point).

Rules shipped as spec: 1 OUI → mesh POSSIBLE off-gutter, 2 OUIs → clone LIKELY,
≥3 OUIs → noise-filter NONE. Labels shipped `rogue: clone` (12 chars) and
`rogue: mesh?` (12 chars), both 15-char-safe. 11 native tests cover the rule
table, within-scan ordering, cross-scan accumulation, idempotence on duplicate
pairs, LRU eviction past the cap, reset, and label-drift. Native total moved
1354 → 1365. ROGUE_AP does not apply to BLE (SSIDs are a WiFi concept); no BLE
path added.

**Field.** Flashed on Cardputer against a home network: no false ROGUE_AP
badges, no regressions in the scanner / BLE / LAN recon flows. All DoD
scenarios met.

## Amendment — 2026-12-03: RogueApHistory dim shrink

Cardputer field testing (same day) showed free heap on boot drop by ~7 KB
versus the pre-v0.13.0 image. Biggest static contributor was the slice's
own `m_rogueHistory` at ~3.4 KB BSS (48 SSIDs × ~93 B/entry).

Shrunk the dims to the real-world upper bound of a dense WiFi scan, with
margin:

- `kMaxTrackedSsids: 48 → 32` (dense scan surfaces ~20 SSIDs; 32 leaves
  12 slots of headroom).
- `kMaxBssidsPerSsid: 6 → 4` (the classifier distinguishes 1 vs ≥2
  BSSIDs/OUIs and trips a noise filter at ≥3 OUIs; 4 covers both).

New footprint ~2.4 KB. No verdict changes in the native suite. On a long
session the LRU eviction fires sooner, which is the intended behaviour
(old SSIDs recycle out of the compare window naturally).
