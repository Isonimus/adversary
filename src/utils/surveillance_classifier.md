# SURVEILLANCE classifier: signature sourcing + credit

This document holds the upstream-attribution block for the signatures in
`surveillance_classifier.cpp` and the policy that keeps them honest. The
classifier file keeps a short `src: <tag>` inside each `BadgeVerdict::reason`
so a hit on the device traces back without an internet round-trip; the long
form lives here.

## Scope

Classifies two device families from passive scanner signals:

- **Flock Safety** ALPR cameras (Falcon SKU; solar-powered pole units),
  plus the "Penguin" battery and "FS Ext Battery" accessories that ship
  alongside them.
- **ShotSpotter / SoundThinking Raven** acoustic gunshot sensors
  (rooftop / pole-mounted microphone arrays).

Both are read-only verdicts over data the WiFi and BLE scanners already
collect. No probing, no association, nothing leaves the device.

## Upstream credit

Signatures below were cross-verified from these public repositories (dates
pulled 2026-12-03). Where a signature appears in more than one upstream we
cite the primary + a confirming reference.

| Signature | Primary source | Confirming reference |
|---|---|---|
| Flock OUI target list (33 entries) | [colonelpanichacks/flock-you](https://github.com/colonelpanichacks/flock-you) `main.cpp:164-185` | [datasets/NitekryDPaul_wifi_ouis.md](https://github.com/colonelpanichacks/flock-you/blob/main/datasets/NitekryDPaul_wifi_ouis.md) |
| Flock SSID substrings (`flock`, `penguin`, `fs ext battery`) | colonelpanichacks/flock-you `main.cpp:~155` | [colonelpanichacks/flock-you#43](https://github.com/colonelpanichacks/flock-you/issues/43) ("Flock Camera net." SKU) |
| Flock BLE manufacturer ID `0x09C8` (XUNTONG) | colonelpanichacks/flock-you `main.cpp:1794-1802` | [zmattmanz/flock-detection](https://github.com/zmattmanz/flock-detection) scoring 60/100 |
| Flock GATT UUID `e8ccbb38-9532-46a8-9fe5-1814df172e6f` | colonelpanichacks/flock-you `main.cpp:1794-1802` | [simeononsecurity/flock-you-esp32](https://github.com/simeononsecurity/flock-you-esp32) |
| Nordic legacy DFU UUID `00001530-1212-efde-1523-785feabcd123` | colonelpanichacks/flock-you `main.cpp:1794-1802` | (Nordic Semiconductor's assigned legacy-DFU service) |
| ShotSpotter sensor OUI `D4:11:D6` | [operations-ivy/wigle-sync](https://github.com/operations-ivy/wigle-sync) `detect.py` `SHOTSPOTTER_OUI` | wigle-sync PR #86 |
| Raven 16-bit services `0x3100`-`0x3500` | wigle-sync `detect.py` `RAVEN_SERVICES` | colonelpanichacks/flock-you `main.cpp:1795-1796` |

Honourable mentions (not yet mapped to a signature here):

- **[Evil0ctopus/poseidon_adv](https://github.com/Evil0ctopus/poseidon_adv)** -
  surveillance-device signature catalog; used to cross-check Raven and
  broader ALPR vendor lists.
- **[Plume](https://github.com/zmattmanz/plume/)** - scoring model for
  weighted BLE signal combinations.
- **0xXyc** - publicly shared Flock IE fingerprint work (upstreamed via
  flock-you). Not consumed here because this slice does not retain raw
  IEs; see LEDGER deferred item "Add raw-IE retention + vendor-IE TLV
  match".
- **[MaxwellDPS/Flock-You-Android](https://github.com/MaxwellDPS/Flock-You-Android)** -
  BLE detection write-up used to cross-check tier assignments.

## What counts as CONFIRMED

The tier field on a BadgeVerdict is the confidence bar for the row gutter.
A classifier returning `CONFIRMED` is a promise the badge will be shown
in-list; `LIKELY` is the same promise with weaker priors. `POSSIBLE` is for
signals that are real but on their own too false-positive-prone for the row
gutter: event bus and details screen only, by ADR-0189 Decision 3.

| Tier | Bar |
|---|---|
| **CONFIRMED** | A uniquely assigned identifier matches. BSSID in Flock's or ShotSpotter's own IEEE MA-L range. GATT UUID + manufacturer ID pair. ≥2 Raven 16-bit services. |
| **LIKELY** | Two corroborating signals, or one strong signal from a dedicated vendor table. A listed Flock OUI (not Flock-MA-L). A single Raven service. Flock BLE manufacturer id alone. Flock SSID substring alone. |
| **POSSIBLE** | One weak signal in isolation. Qualcomm QCA9377 silicon OUI alone. BLE name token (`Penguin-`, `FS Ext Battery`) alone. |

## Signatures policy

- **No runtime fetch.** Signatures ship in flash, baked into the firmware
  image. A new Flock SKU is a patch release, not an over-the-air sync.
  Rationale: the tool's no-exfil discipline forbids pulling a list we
  cannot audit, and a signature db that mutates between boots makes the
  verdict non-reproducible.
- **Frozen at release.** The constexpr tables in `surveillance_classifier.cpp`
  are the only authoritative copy. Updates come as a slice + commit, and the
  row always carries a `src: <tag>` inside its reason so the operator can
  trace a false positive to the signature that fired.
- **Updates require a re-check of the per-row source.** If a Flock OUI
  rotates out of the camera-radio pool and into a consumer product, the
  tier on that row needs dropping, not deleting: an OUI with no current
  Flock role still has historical weight if the hit was recorded earlier.

## Known false-positive paths

- **Qualcomm Atheros `00:03:7F`** - silicon OUI for the QCA9377 radio.
  Used by Flock cameras but also by generic consumer routers, access
  points, and dev boards. Shipped as `POSSIBLE` so it never surfaces a
  Flock badge on a generic router alone; promotes to `CONFIRMED` only
  when paired with a Flock SSID substring.
- **`00:F4:8D`** - overlaps consumer TP-Link ranges. Upstream keeps it
  LIKELY; we match. Expect occasional FP on crowded consumer networks.
- **Penguin-name-only BLE hit** - any BLE device named `Penguin-<digits>`
  trips the token. Shipped as `POSSIBLE` (not in row gutter).

## Hardware verification

A hardware spot-check is tracked in LEDGER for post-merge: run the scanner
in a known-Flock-free environment and confirm no SURVEILLANCE badge
appears on neighbour networks.

If a FP is observed, the fix is to tighten the signature, not to delete
the badge: record the FP in the slice-0190 amendment and adjust the tier
in a follow-up slice.
