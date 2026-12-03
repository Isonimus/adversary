---
id: '0190'
title: "SURVEILLANCE scanner-badge: Flock ALPR + ShotSpotter Raven"
type: slice
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Goal

Ship the first classifier riding ADR-0189's plumbing: a `SURVEILLANCE`
scanner-row badge that spots **Flock Safety ALPR** cameras (and the Penguin
battery accessory) and **ShotSpotter / SoundThinking Raven** acoustic gunshot
sensors from signals the WiFi and BLE scanners already surface. Signature
discipline is the whole point: no probing, no association, no packet leaves
the device.

The operator value is "did I just drive past a Flock camera" / "is that
rooftop pole a Raven" answered on the scanner list in seconds, without
needing a laptop and a separate tool.

LEDGER-wise this closes the v0.13.0 "KNOWING THE WIRE" roadmap item "a
`SURVEILLANCE` badge for Flock ALPR / ShotSpotter Raven"; the shared
plumbing-ADR half is already landed as ADR-0189, so this slice is pure
implementation plus the signature table.

## Design

### Where the code lives

Per ADR-0189 Decision 1:

```
src/utils/
  surveillance_classifier.h       // pure classifier API, no sockets/singletons/heap
  surveillance_classifier.cpp     // inline constexpr signature tables
  surveillance_classifier.md      // upstream credit + sourcing + tier-bar policy
```

API:

```cpp
BadgeVerdict classifyWifiRowForSurveillance(const NetworkInfo& net);
BadgeVerdict classifyBleRowForSurveillance(const BLEDeviceInfo& dev);
```

Signatures and rules considered for reuse: none. This is a new classifier
family; `oui_lookup.{h,cpp}` is the nearest neighbour but its vendor-tag
table is a different shape (prefix → short string) and a different purpose
(cosmetic row annotation). Deliberate duplication over wrong abstraction
(rule of three: only one consumer of OUI classification exists today).

### Signature table (frozen inline, with upstream credit)

Sources cross-verified from `colonelpanichacks/flock-you` (`main.cpp`
`target_ouis[]` lines 164-185, BLE block 1794-1802) and
`operations-ivy/wigle-sync` (`detect.py` `RAVEN_SERVICES` /
`SHOTSPOTTER_OUI`). Full credit block lives in
`src/utils/surveillance_classifier.md`.

**WiFi OUIs — Flock (33 prefixes):**

| Prefix | Tier | Rationale |
|---|---|---|
| `b4:1e:52` | CONFIRMED | Flock Safety IEEE MA-L (HQ Atlanta) |
| `00:03:7f` | POSSIBLE | Qualcomm Atheros QCA9377; silicon-noisy |
| `82:6b:f2` | LIKELY | DeFlockJoplin; locally-administered bit set |
| 30 others | LIKELY | colonelpanichacks/flock-you target_ouis list |

**WiFi OUI — Raven:**

| Prefix | Tier | Rationale |
|---|---|---|
| `d4:11:d6` | CONFIRMED | ShotSpotter/SoundThinking IEEE MA-L |

**WiFi SSID substrings (case-insensitive) — Flock:**

| Substring | Tier | Notes |
|---|---|---|
| `flock` | LIKELY | Matches `Flock-XXXXXX`, `Flock`, `Flock Camera net.` |
| `penguin` | LIKELY | Penguin battery SoftAP |
| `fs ext battery` | LIKELY | External battery pack name |

**Tier promotion (WiFi):** OUI match + SSID substring match → CONFIRMED. A
non-CONFIRMED OUI alone stays at its own tier; an SSID substring alone
stays LIKELY.

**BLE — Flock:**

| Signal | Tier |
|---|---|
| Manufacturer ID `0x09C8` (XUNTONG) | LIKELY |
| GATT UUID `e8ccbb38-9532-46a8-9fe5-1814df172e6f` | LIKELY |
| Nordic legacy DFU `00001530-1212-efde-1523-785feabcd123` + Penguin name | LIKELY |
| Name token: `Penguin-` prefix, `FS Ext Battery`, bare 10-digit serial | POSSIBLE alone |
| Manuf `0x09C8` + Flock GATT UUID | CONFIRMED |

**BLE — Raven (16-bit services 0x3100-0x3500):**

| Count of matching services | Tier |
|---|---|
| 1 | LIKELY |
| ≥2 | CONFIRMED |

The prior-report "five 128-bit UUIDs" claim was wrong: both canonical
upstreams (colonelpanichacks/flock-you `main.cpp:1795-1796`, wigle-sync
`detect.py`) match the 16-bit UUIDs. Fixed here, documented in the
classifier README.

### Scanner integration seams

**WiFi** (`src/modules/wifi/wifi_scanner.cpp:280-302`, after
`runPmfSniffPass()` and before publishing `WIFI_SCAN_COMPLETED`):

```cpp
for (auto& net : m_networks) {
    BadgeVerdict v = classifyWifiRowForSurveillance(net);
    if (v.kind != BadgeKind::NONE) {
        net.badges = v;
        publishBadgeHit(net, v, BadgeTargetKind::WIFI);
    }
}
```

`NetworkInfo` grows by one `BadgeVerdict` field (`badges`,
default-constructed empty). Row growth: 66 B × 64 cap = ~4.2 KB worst case,
well under slice-0184's heap floor.

**BLE** (`src/modules/ble/ble_scanner.cpp:131-194`, inside `onResult`,
under existing `m_mutex`):

The classifier reads `BLEDeviceInfo` only, so the service-UUID set must be
captured on the BLEDeviceInfo first. Add a `uint16_t service_uuid16[8]` +
`uint8_t service_uuid16_count` to `BLEDeviceInfo`; fill in `onResult` from
`advertisedDevice->getServiceUUIDCount()` / `getServiceUUID(i)` when the
UUID is 16-bit. Classifier reads only the array, stays pure.

For the 128-bit UUIDs (Flock GATT, Nordic DFU), store one 128-bit service
UUID slot (`uint8_t service_uuid128[16]` + `bool has_service_uuid128`); the
first 128-bit service UUID seen is kept. Keeps the struct bounded.

### Event publication

New event id in `src/core/event_types.h`:

```
// Passive-classifier badges (450-459)
BADGE_HIT = 450,
```

New payload in `src/core/event_data.h`:

```cpp
struct BadgeHitEventData {
    uint8_t  kind;              // BadgeKind
    uint8_t  tier;              // BadgeTier
    uint8_t  target_kind;       // BadgeTargetKind (0=WiFi, 1=BLE)
    uint8_t  target_mac[6];     // BSSID for WiFi, address for BLE
    char     label[16];
    char     reason[48];
};
```

Published synchronously inside the WiFi result-assembly loop (still before
any UI pass sees the list); queued on the BLE side using the same ISR-safe
pattern `BLE_DEVICE_FOUND` already uses.

### Row rendering

Compact row: when `net.badges.kind != NONE` and `tier >= LIKELY`, render the
`label[16]` in the row gutter (right side, dim). Details screen shows
`label` + `reason` verbatim, plus "Source: <classifier credit URL>" for the
operator to trace a false positive.

## Definition of Done

- **Given** a WiFi scan on a LAN where a BSSID starts `b4:1e:52`
  **When** the scan completes
  **Then** the row carries `BadgeKind::SURVEILLANCE` at tier `CONFIRMED`,
  label `"surv: flock"`, and one `BADGE_HIT` event fires with
  `target_mac` equal to that BSSID.

- **Given** a WiFi scan on a LAN with an SSID containing `Flock-ABC123`
  on a Qualcomm `00:03:7f` BSSID
  **When** the scan completes
  **Then** the row carries tier `CONFIRMED`, label `"surv: flock+"`,
  reason mentions "oui + ssid".

- **Given** a BLE scan where an advertiser has manufacturer id `0x09C8`
  but no Flock GATT UUID in its advertisement
  **When** the scan dispatches `onResult`
  **Then** the device carries tier `LIKELY`, label `"surv: flock-ble"`.

- **Given** a BLE advertiser exposing service UUIDs `0x3100` and `0x3300`
  **When** the scan dispatches `onResult`
  **Then** the device carries tier `CONFIRMED`, label `"surv: raven"`.

- **Given** a BLE advertiser exposing exactly one of the five Raven
  services (`0x3200` only)
  **When** the scan dispatches `onResult`
  **Then** the device carries tier `LIKELY`, not `CONFIRMED`.

- **Given** a WiFi scan on a generic home LAN with no Flock OUI, no
  Raven OUI, and no matching SSID
  **When** the scan completes
  **Then** no row carries a badge and no `BADGE_HIT` event fires.

## Verification

Native unit tests in `test/test_surveillance_classifier/`:

- `test_classifyWifi_flockOuiConfirmed` — `b4:1e:52` BSSID, any SSID
- `test_classifyWifi_flockOuiPlusSsidPromotes` — `00:03:7f` + `Flock-ABC`
- `test_classifyWifi_shotspotterOuiConfirmed` — `d4:11:d6` BSSID
- `test_classifyWifi_qualcommAloneIsPossible` — `00:03:7f`, generic SSID
- `test_classifyWifi_genericRowIsNone` — unrelated OUI, unrelated SSID
- `test_classifyBle_flockManufOnly` — 0x09C8, no UUIDs
- `test_classifyBle_flockManufPlusGattUuidConfirms` — both
- `test_classifyBle_ravenOneServiceLikely` — one of the five
- `test_classifyBle_ravenTwoServicesConfirmed` — two of the five
- `test_classifyBle_nordicDfuPlusPenguinName` — Nordic DFU + `Penguin-`
- `test_classifyBle_genericRowIsNone` — unrelated manuf, unrelated UUIDs
- `test_badgeVerdictSize_regression` — pins `sizeof(BadgeVerdict) == 66`
  so growth is visible in review.

Label/reason copy is stable across releases: a drift test asserts the
exact strings `"surv: flock"`, `"surv: flock+"`, `"surv: flock-ble"`,
`"surv: raven"`, `"surv: shotspt"`. Labels fit the 15-char `label[16]`
slot (one reason the gutter is compact: it has to render at font 1).

Scanner-hook integration is covered by the existing WiFi and BLE scanner
tests continuing to pass with the enlarged `NetworkInfo` / `BLEDeviceInfo`.
No new scanner-side native tests (hardware-dependent); the hook is a
2-line call site.

Hardware spot-check at merge: run the WiFi scanner in a known-Flock-free
environment and confirm no false SURVEILLANCE badge appears on neighbour
networks. Logged in LEDGER as a slice-0190 hardware-verify if the spot
check is deferred past merge.

## As built

(Filled in at merge.)

## Amendment — 2026-12-03: as-built freeze

Shipped on `main` at `987a69a` (PR #73, merged 2026-12-03) as designed. Shared
plumbing had already landed as ADR-0189 (BadgeKind, BadgeTier, BadgeVerdict 66 B
size-asserted, BadgeTargetKind, BADGE_HIT = 450 event + BadgeHitEventData
payload, row-embedded `badges` field on NetworkInfo / BLEDeviceInfo).
`src/utils/surveillance_classifier.{h,cpp,md}` carries the inline constexpr
signature tables cross-verified from upstream repos (full credit block in the
classifier README): 33 Flock OUI prefixes from `colonelpanichacks/flock-you`
`main.cpp` target_ouis[] lines 164-185, ShotSpotter sensor OUI `D4:11:D6` from
`operations-ivy/wigle-sync` `detect.py`, Flock BLE manufacturer `0x09C8`, Flock
GATT UUID `e8ccbb38-9532-46a8-9fe5-1814df172e6f`, Nordic legacy DFU UUID, SSID
substrings (`flock`, `penguin`, `fs ext battery`), Raven 16-bit services
`0x3100`-`0x3500` (corrected from the earlier 128-bit mis-claim; fixed here and
in the README). WiFi hook integrated between `runPmfSniffPass()` and
`WIFI_SCAN_COMPLETED` publish; BLE hook inside `onResult` under existing
`m_mutex`, with new service-UUID capture (bounded `uint16_t[8]` + one 128-bit
slot) keeping the classifier pure.

**Shipped labels** (15-char-safe for the row gutter):
`surv: flock`, `surv: flock+`, `surv: flock-ble`, `surv: shotspt`,
`surv: raven`, `surv: flock?`. All DoD scenarios met. 19 native tests cover
every tier branch plus the `sizeof(BadgeVerdict) == 66` pin and label-drift
pins. Native total moved 1335 → 1354.

**Field.** Flashed on Cardputer against a home network: no regressions, no
false positives on nearby APs, no SURVEILLANCE badges visible (expected in a
Flock/Raven-free environment). A ~7 KB BSS delta observed on boot drove a
same-session trim of ROGUE_AP's history table; the SURVEILLANCE side's own
footprint (BLE service-UUID slots on `BLEDeviceInfo`) stayed as designed.

**Carry-over.** Raw-IE retention + vendor-IE TLV match deferred to a LEDGER
follow-up (would promote some current POSSIBLE/LIKELY verdicts to CONFIRMED on
silicon-noisy OUIs; needs a `wifi_scanner` IE-retention design of its own).
