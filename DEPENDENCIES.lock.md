# Dependency lock — resolved tree

PlatformIO has **no native lockfile**. `platformio.ini` pins every dependency this
project *declares* to an exact version (no `^` ranges), but a library's own manifest can
still declare its children with `*`, which drifts on a fresh resolve. To close that gap,
the transitive deps of the M5 board libs are pinned explicitly in `platformio.ini` too,
and this file records the **complete** resolved tree — direct, transitive, platform, and
toolchain — as a diffable snapshot.

Purpose: a clone must build the same bytes we tested. If a rebuild resolves anything not
listed here, that is drift — investigate before trusting the build.

- **Verify:** `pio pkg list -e cardputer` (and `-e m5stick`, `-e native`) must match the
  trees below.
- **Bump:** change the pin in `platformio.ini`, re-resolve, rebuild all three envs, run
  `pio test -e native`, then update this snapshot **in the same commit**. If the bump changes
  a platform/arduino-libs release-ZIP URL, also re-fetch the asset, recompute its SHA256, and
  update `scripts/build-zip-checksums.json` in the same commit (ADR-0125).
- **Platform / arduino-libs** are pinned by exact release-ZIP URL in `platformio.ini`
  (`[env:cardputer]` / `[env:m5stick]`); the resolved versions are recorded below. The bytes
  at those two URLs are integrity-pinned by SHA256 in `scripts/build-zip-checksums.json`,
  verified by CI's `build-zip-integrity` gate (ADR-0125), since a GitHub release asset can be
  re-uploaded at a fixed URL.
- **Gate:** CI's `dep-lock-staleness` job fails the build when the "Last verified" date
  below predates the latest release tag, so a release can't be cut on an unverified
  snapshot (slice-0080). Keeping this stamp current on every release keeps the gate green.

Last verified: 2026-12-17 (v0.14.0 cut): native 1741/1741, cardputer + m5stick
builds SUCCESS. Cardputer RAM 79,072 B / Flash 2,744,799 B; m5stick RAM
80,448 B / Flash 2,712,731 B. No dependency changes since the 2026-12-12
stamp; the native count moved 1576 -> 1741 across the v0.14.0 cycle: the
sessions epic (ADR-0246, slices 0247-0276) is the bulk of the +165,
with incremental test suites for SessionRecorder lifecycle + status +
rehydrate + meta store (test_session_recorder, test_session_status,
test_session_rehydrate, test_session_meta_store), NDJSON writer rotation
and soft-cap (test_session_writer), per-event clock-source, scope CSV
loader + in_scope helper, dashboard events endpoint, and the capture-
manifest session_tag cascade. The remainder: +4 for the WPA-SEC
hcxpcapngtool 6.x classifier (two parses + two edge cases), plus the
theme + footer-hints incidentals from the PMF Info screen (PR #84) and
the BLE re-latch screen. Cardputer RAM +2,928 B / Flash +84,844 B vs
v0.13.3; m5stick RAM +2,920 B / Flash +84,384 B. The matching cross-
target RAM delta localises to SessionRecorder BSS (SessionRecorder +
NdjsonWriter are Meyers singletons with pooled JsonDocuments per
slice-0264; buffers are sized to the slice-0253 soft caps, resident
across the session lifetime). The Flash delta is dominated by the new
sessions module tree (recorder, writer, scope CSV loader, override
publisher, UI screens for sessions list + override prompt) plus the
dashboard sessions view + NDJSON events endpoint (ADR-0270). Re-resolved
all three envs at release time: trees below unchanged.

Prior stamp: 2026-12-12 (v0.13.3 cut): native 1576/1576. Cardputer RAM
76,144 B / Flash 2,659,955 B; m5stick RAM 77,528 B / Flash 2,628,347 B.
No dependency changes since the 2026-12-10 stamp; the native count moved 1535 -> 1576 across the capture-hardening
cycle (slice-0244 + ADR-0245 + the boundary / breaker fixes): +18 for
test_pwncrack_breaker, +5 for test_multipart_boundary, +4 for the
isDeauthPaused predicate in test_handshake_capture, +4 for the
wouldOverwriteM2 predicate in test_handshake_pairing, the remainder
across the PMKID all-zero reject and incidental capture coverage.
Cardputer RAM +5,248 B / Flash +3,512 B vs v0.13.2; m5stick RAM
+5,248 B / Flash +3,116 B. The matching RAM delta across both targets
localises to the HandshakeCapture singleton (5,240 B via nm). Two
distinct causes: (a) commit 6605ec5 converted it from heap-resident
(leaked new HandshakeCapture()) to BSS-resident Meyers, shifting
~2,500 B from the pinned post-WiFi contiguous heap pool into BSS. Net
runtime effect is a GAIN of ~2,500 B on the scarce ~43 KB contiguous
slab (CLAUDE.md s3.5 rule 4, same pattern as slices 0223/0225/0226/0227);
(b) slice-0244 added inflightM1_[4] and inflightM3_[4] caches
(~2,500 B total) that close a multi-client M1/M3 clobbering bug, with
telemetry in place (inflightM1Promotions_, EvictionsWhileValid_,
MissAfterM2_) to resize MAX_INFLIGHT_M1/M3 from field data in a future
slice. The remaining +12 B is the three new scalar members
(pauseDeauthUntil_, consecutiveFailures_, breakerUntilMs_);
multipart_boundary constants live in rodata (flash), not RAM.
Re-resolved all three envs at release time: trees below unchanged.

Prior stamp: 2026-12-10 (v0.13.2 cut): native 1535/1535. Cardputer RAM
70,896 B / Flash 2,656,443 B; m5stick RAM 72,280 B / Flash 2,625,231 B.
No dependency changes since the 2026-12-07 stamp.

Prior stamp: 2026-12-07 (slice-0228): native 1484/1484. Captured here because
the v0.1.4 bump narrative below is still the standing explanation for the
current resolved tree.

Re-resolved all three envs after the owned-libs pin bump
`Isonimus/esp32-arduino-adv-libs v0.1.1 -> v0.1.4` (slice-0228), which adopts
the TinyUSB-slim overlay disabling seven unused device-class drivers
(`esp32-adv-libs:ADR-0032` + `esp32-adv-libs:slice-0033` +
`esp32-adv-libs:slice-0034`). Intermediate tags v0.1.2 and v0.1.3 were
skipped: v0.1.2 added the L2TAP VFS which is parked behind the Phase 2/3
LAN work (slice-0178), and v0.1.3 shipped the TinyUSB slim with one missed
flag (full-DFU class) measured against its own artifact and corrected in
v0.1.4. The bump reclaims ~15.9 KB of boot `.bss` (cardputer env: RAM
26.5% -> 21.6%, Flash 2,663,127 -> 2,649,339; measured on-device
`HEAP,post_setup` 157,336 free / 114,676 largest contiguous, ~12 KB above
the CLAUDE.md-recorded v0.11.0 clean-boot floor). The new ZIP SHA256
(`1a5a1db5...845a`) is pinned in `scripts/build-zip-checksums.json`; package
manifest still reports upstream `5.5.1+sha.8410210c9a0` (same ESP-IDF
commit, same `ieee80211_raw_frame_sanity_check` WEAK overlay from patch #1).
m5stick build unchanged (ESP32 has no USB-OTG peripheral so TinyUSB device
classes don't link there). Native count moved 1455 to 1484 over 2026-12-06
to 2026-12-07 cycle: +13 for slice-0222's WPA-SEC/pwncrack/WiGLE
String-to-char-buf classifier, +16 for other incidental hardening.

Note on the shared package cache: `pio pkg list -e native` can report
`framework-arduinoespressif32 @ 3.3.7` because resolving the host `native` platform pings
the global package slot, but the `native` env builds with host gcc and never links that
framework. The embedded envs pin platform `55.03.34`, which requires the 3.3.4 framework by
exact URL; resolving either embedded env restores the slot to 3.3.4 + libs
`sha.8410210c9a` (confirmed in the build metadata). CI builds the factory image in a clean
cache, so the shipped bytes are the 3.3.4 tree recorded below.

---

## Declared pins (`platformio.ini`)

| Library | Pin | Env | Notes |
|---|---|---|---|
| bblanchon/ArduinoJson | 7.4.3 | all | was `^7.2.1`; native previously skewed to 7.4.2 |
| h2zero/NimBLE-Arduino | 1.4.3 | embedded | was `^1.4.1` |
| kkloesener/MFRC522_I2C | 1.0.0 | embedded | was `^1.0` (only 1.0.0 published) |
| crankyoldgit/IRremoteESP8266 | 2.9.0 | embedded | was `^2.8.6` |
| m5stack/M5GFX | 0.2.28 | embedded | transitive of both board libs; was `*` |
| m5stack/M5Unified | 0.2.21 | embedded | transitive of both board libs; was `*` |
| m5stack/M5Cardputer | 1.1.1 | cardputer | was `^1.0.0` |
| arduino-irremote/IRremote | 4.7.1 | cardputer | transitive of M5Cardputer; was `*` |
| m5stack/M5StickCPlus2 | 1.0.2 | m5stick | was `^1.0.0` |
| m5stack/M5Family | 0.1.3 | m5stick | transitive of M5StickCPlus2; was `*` |
| dfrobot/DFRobot_GP8XXX | 1.1.0 | m5stick | transitive of M5StickCPlus2; was `*` |
| fastled/FastLED | 3.10.3 | cardputer, m5stick | was `^3.6.0` |
| throwtheswitch/Unity | 2.6.0 | native | was `^2.5.2` |

`arduino-irremote/IRremote` (the Arduino-IRremote 4.x lib pulled by M5Cardputer) is a
*different* library from `crankyoldgit/IRremoteESP8266` (which the firmware uses directly).
The owner alias matters: the registry also exposes `z3t0/IRremote@4.7.1`; the installed
package's repository is `github.com/Arduino-IRremote/Arduino-IRremote`, i.e. the
`arduino-irremote` owner — pin that one so the resolver never double-installs.

---

## Resolved library tree

### `cardputer`
```
ArduinoJson         @ 7.4.3
FastLED             @ 3.10.3
IRremote            @ 4.7.1        (arduino-irremote/IRremote)
IRremoteESP8266     @ 2.9.0
M5Cardputer        @ 1.1.1
├── IRremote        @ 4.7.1
├── M5GFX           @ 0.2.28
└── M5Unified       @ 0.2.21
MFRC522_I2C         @ 1.0.0
NimBLE-Arduino      @ 1.4.3
```

### `m5stick`
```
ArduinoJson         @ 7.4.3
DFRobot_GP8XXX      @ 1.1.0
FastLED             @ 3.10.3
IRremoteESP8266     @ 2.9.0
M5Family            @ 0.1.3
M5GFX               @ 0.2.28
M5StickCPlus2      @ 1.0.2
└── M5Unified       @ 0.2.21
MFRC522_I2C         @ 1.0.0
NimBLE-Arduino      @ 1.4.3
```

### `native`
```
ArduinoJson         @ 7.4.3
Unity               @ 2.6.0
```

---

## Platform & toolchain (embedded envs)

Pinned by exact release-ZIP URL in `platformio.ini`; resolved versions:

```
platform  espressif32                       @ 55.3.34
          framework-arduinoespressif32      @ 3.3.4
          framework-arduinoespressif32-libs @ 5.5.1+sha.8410210c9a0  (Isonimus/esp32-arduino-adv-libs v0.1.4 drop-in; libnet80211.a ships ieee80211_raw_frame_sanity_check WEAK; seven TinyUSB device-class drivers disabled via overlay)
tools     tool-esptoolpy                    @ 5.1.0
          tool-dfuutil-arduino              @ 1.11.0
          tool-mkfatfs                      @ 2.0.1
          tool-mklittlefs                   @ 3.2.0
          tool-mklittlefs4                  @ 4.0.2
          tool-mkspiffs                     @ 2.230.0
          tool-esp-rom-elfs                 @ 2024.10.11
          toolchain-xtensa-esp-elf          @ 14.2.0+20250730
```
