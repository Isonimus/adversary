---
id: '0275'
title: "PMF tier badge, detail view, and filter in WiFi scanner"
type: slice
status: accepted
date: 2026-12-15
supersedes: []
superseded_by: []
---

## Goal

Surface the passive PMF/RSN posture of every discovered BSSID as a one-glance tier
badge (HARD / TRAN / VULN / OPEN) in the scanner row, with a detail view and a
session-local filter. Implements ADR-0271 and closes the external ask in
[Isonimus/adversary#82](https://github.com/Isonimus/adversary/issues/82). No new
TX: rides the promiscuous beacon walk that slice-0154 already runs per scan.

## Definition of Done

- **Given** a scanner result with a mix of HARD, TRAN, VULN, and OPEN BSSIDs
- **When** the operator opens the scanner screen
- **Then** each row renders its tier chip at the right of line 1 in the tier's
  theme colour, SSID truncation threshold is 28 chars, the cyan `P` and the lock
  `*` are both gone, and `W`/`C`/`H`/`S` capture-state badges appear on the right
  of line 2.

- **Given** a known WPA3-only (SAE, MFPR=1) test SSID
- **When** the scanner lists it
- **Then** its tier is `HARD` and the chip renders in `theme::SUCCESS()`.

- **Given** a WPA2/WPA3 transition (PSK+SAE, MFPC=1, MFPR=0) test SSID
- **When** the scanner lists it
- **Then** its tier is `TRAN` and the chip renders in `theme::WARNING()`.

- **Given** a WPA2-PSK (MFPC=0, MFPR=0) test SSID
- **When** the scanner lists it
- **Then** its tier is `VULN` and the chip renders in `theme::DANGER()`.

- **Given** an open test SSID
- **When** the scanner lists it
- **Then** its tier is `OPEN` and the chip renders in `theme::TEXT_SECONDARY()`.

- **Given** the scanner action menu on a highlighted row
- **When** the operator picks `Info` (hotkey `I`)
- **Then** `ApInfoScreen` opens and shows Identity (SSID, BSSID, vendor OUI,
  channel, RSSI), Security (security string, tier chip, AKM suites, MFPC/MFPR
  spelled out, one-line resistance summary), Capture state (whitelist, saved
  credential, handshake, sniffed credentials), and the surveillance-IE flag
  when present.

- **Given** the scanner action menu
- **When** the operator cycles `Filter: All` → `HARD` → `VULN` → `All`
- **Then** the visible row set filters by tier when the mode is `HARD` or `VULN`,
  and the filter resets to `All` on screen exit.

- **Given** the same five test SSIDs captured in Wireshark
- **When** we cross-check our decoded `MFPC`/`MFPR` bits and AKM list against
  Wireshark's RSN Capabilities + AKM dissector output
- **Then** every bit and every suite matches, and the same capture contains **zero**
  TX frames from our device MAC during the scan window.

- **Given** a dual-board build (`cardputer` and `cardputer_adv` once it exists; today
  `cardputer` alone)
- **When** both environments build serially
- **Then** both succeed and the native test suite is green.

## Design

See ADR-0271 for the taxonomy, parser extension, and row layout. This slice is the
implementation unit:

- **Parser extension**: `src/utils/rsn_ie_parser.h` renames `parseRsnPmfBits` →
  `parseRsnCapabilities` and emits a second output `RsnAkmMask`. Walk cost is zero
  (we already step past the AKM list). Four known AKM selectors:
  `00-0F-AC:{1,2,3,4,8,9}` → `{8021X, PSK, 8021X_FT, PSK_FT, SAE, SAE_FT}`; folded
  into a three-bit mask `{PSK, SAE, 8021X}` for classification.
- **Data**: `NetworkInfo` gains `akmMask: uint8_t` and `pmfTier: PmfTier`. Filled in
  the same promiscuous callback that already fills `pmfCapable`/`pmfRequired`.
- **Classifier**: new pure header `src/utils/pmf_classifier.h`:
  `PmfTier classifyPmfTier(WiFiSecurity, bool mfpc, bool mfpr, uint8_t akmMask)`.
  Covered end-to-end by native tests.
- **Row renderer**: `ScannerScreen::drawNetworkEntry` is rewritten per ADR-0271 §3.
  `drawTierChip(canvas, x, y, tier)` is a small helper on the same translation unit
  (no reuse justified yet — rule of three).
- **AP info screen**: `src/ui/screens/ap_info_screen.{h,cpp}` implements `IScreen`
  following `docs/UI-STYLE.md` (StatusBar, FooterHints, theme tokens, needsRedraw_).
  Read-only view over the `NetworkInfo` the scanner passes in via setter plus
  lookups into `CaptureRegistry` and `SettingsManager`; does no scanning. PMF is
  one section among Identity / Security / Capture state / Surveillance-IE.
- **Filter**: new `FilterMode` enum `{ALL, HARD, VULN}` on `ScannerScreen`, cycled
  by a `Filter` menu entry. The viewport feeds the filtered subset into the existing
  `ScrollableList` without changing the model shape.
- **Existing code considered and reused**:
  - `src/utils/rsn_ie_parser.h` (slice-0154) — extended, not replaced.
  - `wifi_scanner.cpp:532-574` PMF sniff pass — extended to also stash the AKM mask
    in the matched `NetworkInfo` via a sibling of `applyPmfBitsByBssid`.
  - `ScrollableList` + `ListScrollModel` — reused unchanged.
  - `theme::SUCCESS/WARNING/DANGER/TEXT_SECONDARY` — reused; no new tokens.
- **Existing code considered and not reused**:
  - `BusyOverlay` / `ConfirmDialog` — detail screen is a read-only view, no modal.
  - A global filter store on `SettingsManager` — filter is session-local per
    ADR-0271 §5.

### Heap and TX footprint

- `NetworkInfo` grows by 2 bytes/row (akmMask + pmfTier). At `MAX_NETWORKS = 50`,
  +100 bytes total. Measured peak heap unchanged within noise.
- Classifier and detail renderer are stack-only.
- **Zero extra TX**: parser extension is RX-only, inside the existing promiscuous
  pass.

## Verification

- Native unit tests:
  - `test/test_pmf_classifier.cpp` — truth table across `{security, mfpc, mfpr,
    akmMask}` for HARD/TRAN/VULN/OPEN/UNKNOWN.
  - `test/test_rsn_ie_parser.cpp` — AKM-mask extraction over fixture beacons for
    WPA3-SAE, WPA2/WPA3 transition, WPA2-PSK, enterprise.
- Hardware verify on Cardputer:
  - Five SSIDs (WPA3-only, transition, WPA2-PMF-req, WPA2-no-PMF, Open) placed in
    range; each row's tier chip is read off the device screen and recorded.
  - Wireshark capture of the same five across the scan window cross-checks
    `MFPC`/`MFPR`/AKM bits and confirms zero TX from our device MAC.
- Both board flags build: `pio run -e cardputer` (today). `cardputer_adv` build
  flag is tracked in LEDGER; this slice stays compatible by not touching anything
  below the HAL seam.

## As built

(filled in at merge)
