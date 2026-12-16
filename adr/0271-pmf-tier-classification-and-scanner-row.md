---
id: '0271'
title: "Passive PMF tier classification and scanner row layout"
type: architecture
status: accepted
date: 2026-12-15
supersedes: []
superseded_by: []
---

## Context

Issue #82 (external contributor, 2026-12) asks for a passive PMF-resistance badge on
the WiFi scanner. The proposal is a four-tier classification (HARD / TRAN / VULN /
OPEN) driven off the RSN Information Element that beacons already carry, plus an AKM
suite hint to distinguish WPA3-only (SAE) from transition (SAE+PSK).

The data side is already in place on `main`:

- `src/modules/wifi/wifi_scanner.h:57-58` declares `NetworkInfo.pmfCapable` and
  `NetworkInfo.pmfRequired` (slice-0154).
- `src/modules/wifi/wifi_scanner.cpp:532-574` runs a promiscuous beacon/probe-response
  pass per scan and walks the RSN IE out of the raw frame.
- `src/utils/rsn_ie_parser.h:42-90` decodes the two PMF bits and already steps over
  the AKM suite list to find the RSN Capabilities field.
- ADR-0153 already consumes `pmfRequired` to suppress deauth under MFPR=1 in
  autohunt; the field is operationally live.

What is missing for the full issue-#82 badge:

1. The AKM suite list is walked but not retained, so the TRAN tier (PSK+SAE,
   MFPC=1/MFPR=0) cannot be told apart from WPA2-PMF-optional-only.
2. The scanner row currently renders a single cyan `P` for MFPR=1 and nothing else.
   An operator cannot tell HARD from VULN from OPEN at a glance.
3. There is no detail view; selecting a row opens the attack action menu.

This ADR records the classification taxonomy, the parser extension, the scanner row
layout, and the detail-view shape so the implementation slice is a mechanical
translation of a decided design.

## Decision

### 1. Four-tier classification

Each `NetworkInfo` carries a derived `PmfTier` enum with the following truth table:

| Tier     | Required state                                                   |
|----------|------------------------------------------------------------------|
| `HARD`   | RSN IE present, `MFPR=1` (WPA3-only, or WPA2 with PMF required). |
| `TRAN`   | RSN IE present, `MFPC=1`, `MFPR=0`, AKM list contains both PSK and SAE. |
| `VULN`   | RSN IE present, `MFPC=0`, `MFPR=0` (WPA2-PSK without PMF).       |
| `OPEN`   | No RSN IE (OPEN, WEP, WPA1).                                     |

The decision is a pure function `classifyPmfTier(security, pmfCapable, pmfRequired, akmMask)`
in `src/utils/pmf_classifier.h`. Pure so the native test harness owns it.

Rows that are RSN-protected but fail every triad above fall into a `PMF_UNKNOWN`
fifth value (RSN IE present, MFPC=1 but no PSK and no SAE enterprise-only AKMs,
or MFPC=0 with an SAE AKM). It renders as `?` with no badge colour and is not an
operational classification: it marks a beacon that advertises a shape we did not
expect, worth surfacing rather than silently rounding to one of the four tiers.

### 2. AKM suite tracking

`parseRsnPmfBits` is renamed `parseRsnCapabilities` and extended to emit a
`RsnAkmMask`: one bit per AKM OUI/type pair we recognise:

- `AKM_PSK` (00-0F-AC:2)
- `AKM_SAE` (00-0F-AC:8)
- `AKM_FT_PSK` (00-0F-AC:4) and `AKM_FT_SAE` (00-0F-AC:9) fold into PSK/SAE respectively.
- `AKM_8021X` (00-0F-AC:1 and :3): enterprise variants; tracked but does not
  participate in the TRAN triad.

The walk cost is zero: the existing parser already steps past the AKM list to find
the capabilities field. The change is a second output parameter.

### 3. Scanner row layout (240×135, 24 px rows)

Four rows fit on screen. The new layout:

```
Line 1: [bars(20px)]  SSID (up to ~28 chars)              [TIER chip 26x10]
Line 2:                CH:XX WPA2 -XXdBm        W  C  H  S
```

Rules:

- Tier chip: filled rounded rectangle `theme::<tier>()` with white 4-char text on it.
  HARD = `theme::SUCCESS()`, TRAN = `theme::WARNING()` (yellow), VULN =
  `theme::DANGER()` (red), OPEN = `theme::TEXT_SECONDARY()` (grey). `PMF_UNKNOWN`
  draws a thin outlined `?` chip with no fill.
- The pre-existing cyan `P` badge is retired: `pmfRequired` is now encoded by tier
  colour (`HARD` is the `MFPR=1` universe).
- The lock asterisk is retired too: tier colour encodes encryption state (`OPEN` is
  grey; anything else is RSN-protected).
- `W`, `C`, `H`, `S` capture-state badges move from the right of line 1 (shared with
  the lock + `P` cluster) to the right of line 2, 8 px per char, right-justified.
  Line 2 currently uses ~102 px of the 216 px available after the x=24 indent, so
  32 px of badges on the right end leaves a visible gap.
- SSID truncation threshold rises from 18 to 28 chars. At 6 px/char and a chip at
  x=214, SSID runs x=24..x=212 = 188 px = 31 chars; a 28-char cap keeps a
  2-character safety margin for proportional glyphs and selection chrome.

### 4. AP info screen

New screen `ApInfoScreen` reachable via an `Info` entry (hotkey `I`, avoiding the
`D`/Deauth collision) at the top of the scanner action menu. PMF is one section;
the screen is a general per-AP read-only view. Sections:

- **Identity**: SSID (or `<Hidden>`), BSSID, vendor OUI lookup when available,
  channel, RSSI, first-seen/last-seen (if tracked).
- **Security**: `security.getSecurityString()`, tier badge (same chip as the row),
  AKM suites (`PSK, SAE` or `802.1X`), `PMF capable: yes/no`, `PMF required:
  yes/no`, one-line resistance summary (the "Detail View Reason" column from
  issue #82).
- **Capture state**: whitelist, saved credential, known handshake, sniffed
  credentials (the same badges the row shows, spelled out).
- **Vendor-IE surveillance flag** when the Flock IE walk (slice-0195) has tagged
  this BSSID.

The screen is a pure renderer over the `NetworkInfo` fields the scanner (and its
sibling callbacks) already fill. No new IE parsing and no new I/O.

### 5. Optional filter toggle

The scanner action menu grows one new entry: `Filter: All` / `HARD` / `VULN`.
Cycles through the three modes; the list filters by tier when non-`All`. Filter
state is session-local (not persisted via `SettingsManager`): the operator sets it
for the engagement, not forever. Added to the action menu rather than a top-level
hotkey because the Cardputer keyboard is matrix-scanned and we are not spending a
scarce key on a view-filter toggle.

### 6. Board compat

The original Cardputer (74HC138 matrix, StampS3) and the Cardputer-Adv (TCA8418
I2C) both compile against the same `ScannerScreen`. The matrix/I2C split is below
the HAL seam (`IKeyboardReader`); the screen does not care. Verified by building
both board flags before the slice closes.

## Heap and TX footprint

- `NetworkInfo` grows by `uint8_t akmMask` + `uint8_t pmfTier` = 2 bytes per row.
  At 50 rows (MAX_NETWORKS) that is 100 bytes, negligible.
- The classifier is a pure 20-line function; no allocations.
- The detail screen reuses the single canvas; no persistent heap.
- **Zero extra TX.** The PMF sniff pass is already running per scan; the AKM mask
  is computed inside the same walk.

Post-WiFi-init contiguous ceiling (~43 KB) is untouched.

## Alternatives considered

- **Keep the `P` badge, add nothing else.** Fails issue #82's ask: operator cannot
  tell OPEN from VULN from HARD. Rejected.
- **Row grows to 28 px with a three-line layout showing `1/1 SAE+PSK` explicitly.**
  Loses one row of screen density (4 → 3 visible). Rejected: the detail view is
  the right home for the bit-level readout.
- **Prepend a single colored letter (H/T/V/O) before the SSID.** Cheaper (no chip
  draw) but much less legible on the 240×135 panel. Rejected on UX grounds.
- **Make the filter toggle a top-level hotkey.** The matrix keyboard has no spare
  key that does not already conflict with the shared expansion-header pins.
  Rejected.

## Verification

- `src/utils/pmf_classifier.h` is covered by native unit tests over the 2^3 PMF-bit
  × AKM-mask truth space (20-ish cases).
- `parseRsnCapabilities` keeps its existing tests and adds AKM-mask coverage over
  real beacon captures.
- Row rendering is verified by hand on a Cardputer against five test SSIDs: WPA3-only,
  WPA2/WPA3 transition, WPA2-PMF-required, WPA2-no-PMF, Open.
- A Wireshark capture of the same five SSIDs cross-checks our MFPC/MFPR/AKM decode
  against Wireshark's RSN Capabilities + AKM dissector output (zero additional TX
  from the device is confirmed in the same capture).

## Consequences

- Operators get a one-glance deauth-resistance read in the scanner.
- The action menu gains one row (`Details`) and one toggle (`Filter`), both in the
  existing menu — no new screens on the main carousel.
- A future WPA-Enterprise ADR can key off `AKM_8021X` without re-parsing.
