---
id: '0228'
title: "Bump Isonimus/esp32-arduino-adv-libs pin v0.1.1 to v0.1.4 to adopt the TinyUSB-slim overlay"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Pin the adversary firmware to `Isonimus/esp32-arduino-adv-libs v0.1.4`, up
from v0.1.1, to cash the ~15.9 KB of boot `.bss` reclaimed by the
TinyUSB-slim overlay shipped in `esp32-adv-libs:ADR-0032` +
`esp32-adv-libs:slice-0033` + `esp32-adv-libs:slice-0034`. Both intermediate
tags (v0.1.2 and v0.1.3) were skipped: v0.1.2 added the L2TAP VFS (useful
but the LAN recon engine already pivoted to lwIP `etharp` on slice-0178, so
L2TAP is parked waiting on a Phase 2/3 driver); v0.1.3 shipped the TinyUSB
slim with one missing flag (`CONFIG_TINYUSB_DFU_ENABLED`) measured against
its own artifact; v0.1.4 is the correct seven-flag set. Jumping straight to
v0.1.4 avoids a doomed intermediate smoke pass.

This is the consumer-side adoption of the `esp32-adv-libs` v0.1.4 release;
no code changes in `src/`, just the `platform_packages` URL + the pinned
SHA256 + the `DEPENDENCIES.lock.md` re-stamp.

## Definition of Done

- **Given** `platformio.ini` pinning
  `framework-arduinoespressif32-libs` at the v0.1.4 URL and
  `scripts/build-zip-checksums.json` carrying the v0.1.4 SHA256
- **When** both device envs are built serially (`pio run -e cardputer -j 2`,
  then `pio run -e m5stick -j 2`) and native tests run
  (`pio test -e native`)
- **Then** both builds succeed; native tests pass 1484/1484; the cardputer
  firmware.elf has no `.bss` symbol matching
  `ncm_epbuf|_mscd_epbuf|_dfu_epbuf|_midid|_videod|_vendord` per
  `xtensa-esp32s3-elf-nm --size-sort -S`.

- **Given** the v0.1.4-linked firmware flashed on a Cardputer and read over
  USB-CDC
- **When** `HEAP,post_setup` is captured from the boot log
- **Then** free heap and largest contiguous slab are at least at the
  CLAUDE.md-recorded v0.11.0 floor
  (largest contiguous ~102 KB clean boot).

- **Given** the running v0.1.4-linked firmware on real hardware
- **When** four smoke tests run: (1) USB-CDC serial prints boot log,
  (2) BadUSB HID payload types `hello` on a connected host,
  (3) Mouse Jiggler enumerates as HID mouse and moves the pointer,
  (4) deauth frame TX works against a controlled target
- **Then** all four behave exactly as on v0.1.1; the CDC+HID composite
  descriptor still enumerates and the orthogonal `libnet80211` weaken
  (patch #1) is unaffected.

## Design

Measured basis is `esp32-adv-libs:ADR-0032` + its 2026-12-07 Amendment.
The consumer side is three files:

- **`platformio.ini`** (both envs): swap the `platform_packages` URL
  `v0.1.1/...20261115-e68e301.zip` → `v0.1.4/...20261207-e68e301.zip`.
  Comment prose at both sites names v0.1.4 + slice-0228.
- **`scripts/build-zip-checksums.json`**: swap the key (URL) and value
  (SHA256) to the v0.1.4 pair. Fetched from the release artifact:
  `1a5a1db53c864a7745f08b5526e1b847b57f0dbfa0d134d67324f72a830c245a`.
- **`DEPENDENCIES.lock.md`**: re-stamp "Last verified" with today's date
  and the measured native + both-device-build result; update the
  `framework-arduinoespressif32-libs` line to cite `v0.1.4`; narrative
  paragraph grows one sentence recording the ~15.9 KB `.bss` reclaim and
  the ADR-0032 citation.

Intermediate tags skipped. The adversary tree never pinned v0.1.2
(L2TAP is still parked behind the Phase 2/3 LAN work, slice-0178) or
v0.1.3 (the first-pass TinyUSB slim, superseded 10 min later by v0.1.4
when the full-DFU miss was measured on-device). Going straight to
v0.1.4 is the honest, provenance-clean move: our commit history
records one pin bump, not three.

No `src/` changes. No slice ADR needed on our side: the architectural
decision lives entirely in `esp32-adv-libs:ADR-0032`; this slice ships
its adoption.

## Verification

- `pio test -e native` green (1484/1484).
- `pio run -e cardputer -j 2`, `pio run -e m5stick -j 2` green serially.
- Cardputer firmware.elf symbol check: six/seven TinyUSB class
  symbols absent from `.bss` per `nm`.
- Cardputer flash + boot log: `HEAP,post_setup` meets or exceeds the
  v0.11.0 floor.
- Four smoke tests on real hardware.

## As built

Shipped exactly as designed. Three-file pin bump, zero `src/` changes.

Measured results (2026-12-07, clean build, cardputer env):

| Metric | v0.1.1 baseline | v0.1.4 (this slice) | Delta |
|---|---|---|---|
| Static RAM (build report) | 26.5% (86,856 B) | 21.6% (70,936 B) | **-15,920 B** |
| Flash (build report) | 2,663,127 B | 2,649,339 B | -13,788 B |
| `nm` `_mscd_epbuf`, `ncm_epbuf`, `_dfu_epbuf`, `_midid*`, `_videod*`, `_vendord*` | present | **all absent** | 7/7 killed |

Boot-time heap probes on real hardware (Cardputer, flashed from this
build, USB-CDC read):

```
HEAP,post_setup,157336,114676
HEAP,first_tick,157336,114676
```

Largest contiguous slab **114,676 B ≈ 112 KB**, which is ~12 KB above
the CLAUDE.md-recorded v0.11.0 clean-boot floor of ≈ 102 KB. Free heap
157,336 B. Not just recovered to the pre-regression baseline;
exceeded it. Combined with slices 0225 (`.bss` fix for the three upload
response buffers, ~6 KB) and 0227 (TrafficProxy::domainStorage_ lazy
heap, ~6 KB) shipped the same day, cumulative memory-audit recovery
this cycle is **~28 KB**, well past the 20 KB target.

m5stick env also built green (RAM 22.1% / 72,320 B; unchanged from
v0.1.1 because ESP32 has no USB-OTG peripheral and does not link the
TinyUSB device-class drivers at all; the slim is ESP32-S3-only).

Native tests: 1484/1484 green.

**Smoke-test status:**

- **USB-CDC serial** (DoD scenario 3.1): CONFIRMED. The `HEAP,post_setup`
  lines above were captured through the CDC-ACM path on `/dev/ttyACM0`;
  that proves the TinyUSB composite descriptor with the CDC+HID-only
  class set enumerates and the `Serial` path is live.
- **BadUSB HID payload** (DoD 3.2), **Mouse Jiggler** (DoD 3.3),
  **deauth TX** (DoD 3.4): **pending operator-verify**. Each needs
  interaction with victim hardware (paired host for HID, a controlled
  WPA2 AP for deauth) which is outside the firmware-build smoke I can
  run from the dev host. Ledgered as a hardware-verify follow-up
  (`[deferred]` line in LEDGER.md at commit time).

No regressions observed in native tests, both device builds, or the
boot log. Firmware image hash + build report attached via the commit
diff; the upstream `esp32-adv-libs:v0.1.4` release artifact is
provenance-pinned by SHA256 in `scripts/build-zip-checksums.json`.

## Amendment — 2026-12-07: operator-verify smoke tests closed

The three DoD smoke tests that shipped `pending operator-verify` ran
on real hardware the same day against the v0.1.4-linked firmware:

- **BadUSB HID payload** (DoD 3.2): CONFIRMED. Payload typed on a
  paired host, keystrokes received as expected; the HID keyboard
  descriptor survived the composite-descriptor rebuild.
- **Mouse Jiggler** (DoD 3.3): CONFIRMED. HID mouse descriptor
  enumerated on the paired host, pointer moved.
- **Deauth TX** (DoD 3.4): CONFIRMED against a controlled target.
  The orthogonal `libnet80211` weaken from patch #1 is unaffected
  by the TinyUSB slim rebuild (as designed, since the two overlays
  touch disjoint archives).

All four DoD scenarios are now green. Hardware-verify ledger line
closed by deletion.
