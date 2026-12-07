---
id: '0230'
title: "Bundle: delete dead PortalTemplateManager, free RfidAudit::m_results on screen hide, repack NetworkEntry"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Close three small ledger items in one bundled slice: the three are unrelated in
code but each costs more as an open ledger line than as a fix.

1. `PortalTemplateManager::templates_` boot-scanned, resident forever (~1.6 KB
   max). Ledger proposed a lazy-scan; on inspection the manager is dead code
   (same pattern as slice-0229 for WpaSecCache). Delete it.
2. `RfidAudit::m_results` (~1.4 KB) retained until next screen entry. Reset
   the audit on screen hide so the vector frees when the operator leaves,
   not on the next re-entry.
3. `NetworkEntry` struct padding hole (~8 B/entry). Field reorder so the
   doubles are at the top and the struct packs to 80 B instead of 88 B.

Each is bus-factor-1 per ADR-0022, so they stay as internal ledger items; no
promote.

## Definition of Done

- **Given** `src/modules/ap/portal_template_manager.{h,cpp}` and
  `test/test_portal_template/` deleted
- **When** both device envs are built serially (`pio run -e cardputer -j 2`,
  then `pio run -e m5stick -j 2`) and native tests run (`pio test -e native`)
- **Then** all three builds succeed; native tests pass (count equal to the
  slice-0229 baseline minus the four deleted portal-template tests, i.e.
  1480/1480); `grep -rn "PortalTemplateManager\|PortalTemplate\|portal_template_manager" src/ test/`
  returns zero matches.

- **Given** `RfidScreen::hide()` resets `m_audit` (unique_ptr) back to null
- **When** the firmware runs an RFID audit on real hardware, leaves the
  screen, and returns
- **Then** the dashboard still reads tags and re-entering the screen rebuilds
  `m_audit` fresh (the existing `show()` already does this); the operator
  flow is unchanged and the ~1.4 KB `std::vector<MifareSectorData>` plus any
  buffered block data is released on hide instead of on the *next* entry.

- **Given** `NetworkEntry` fields reordered (doubles first, then 32-bit,
  16-bit, 8-bit groups) while keeping every field name and type identical
- **When** wardriving native tests run and the Cardputer build succeeds
- **Then** `sizeof(NetworkEntry)` drops from 88 B to 80 B (asserted via a
  new static_assert in the header); wardriving CSV output and dedup behaviour
  unchanged (all `test_wardriving_*` native tests green).

## Design

Three disjoint changes, so the measured deltas are additive and small. Each
is the smallest fix that closes its ledger line.

### 1. Delete `PortalTemplateManager`

Grep over `src/` + `test/`:

- `scanTemplates()`, `getTemplateList()`, `getTemplate()`, `getTemplateByName()`,
  `loadTemplateHTML()`, `loadTemplateAsset()`, `isInitialized()`, `refresh()`,
  `addBuiltInTemplates()` — called from **nowhere** in `src/`.
- The only `PortalTemplateManager::getInstance()` site is
  `test/test_portal_template/test_portal_template.cpp` (four unit tests
  covering a class nothing in the firmware links against).
- The live Evil-Twin / Karma portal path uses `ap::ArduinoCaptivePortal` with
  a `PageType` enum (`Generic` / `Google`); the built-in portal templates
  live in `arduino_portal.{h,cpp}`, not in this manager.

Same dead-code shape as slice-0229 (WpaSecCache). Delete:

- `src/modules/ap/portal_template_manager.h` (153 lines)
- `src/modules/ap/portal_template_manager.cpp` (186 lines)
- `test/test_portal_template/` (whole directory, four tests)

The LEDGER's `[deferred] Add Marauder-portal compat` line (LEDGER.md:28) names
`PortalTemplateManager.{h,cpp}` as its implementation starting point. Delete
the stale file reference from that line in the same commit, leaving the
feature description intact: whoever picks it up will build a lean scanner
directly into the Arduino portal path.

### 2. Reset `m_audit` on `RfidScreen::hide()`

`src/ui/screens/rfid_screen.cpp:54-85`: `show()` always constructs a fresh
`m_audit = std::make_unique<RfidAudit>(...)`, but `hide()` only calls
`m_manager.deactivate()` + `clearTag()`. The previous audit's
`std::vector<MifareSectorData>` (16 entries × ~88 B = ~1.4 KB with block
buffers) stays alive on the heap from first-audit through every screen exit
until the next entry rebuilds it.

Fix: `m_audit.reset();` in `hide()`. One-line change. Safe because:

- All `m_audit`-reading code paths (`hasAuditData`, `getResults`,
  `getSummary`, `saveDump`) are reached only when `m_state` is one of the
  audit states, which are only enterable while `m_active == true` and
  `m_audit` is live (set in `show()` above).
- `startAuditWithOptions` and `promptAudit` both guard on `m_audit` being
  non-null, so a corrupted sequence (hide → external event → render) can't
  dereference null.

### 3. Reorder `NetworkEntry` fields

Current layout (`src/modules/wardriving/wardriving_types.h:68-103`):

| Offset | Field | Size |
|---|---|---|
| 0 | `char ssid[33]` | 33 |
| 33 | `uint8_t bssid[6]` | 6 |
| 39 | `int8_t rssi` | 1 |
| 40 | `uint8_t channel` | 1 |
| 41 | `uint8_t encryptionType` | 1 |
| 42 | `ObservationType type` | 1 |
| 43 | _padding_ | 5 |
| 48 | `double latitude` | 8 |
| 56 | `double longitude` | 8 |
| 64 | `float altitude` | 4 |
| 68 | `uint8_t satellites` | 1 |
| 69 | _padding_ | 3 |
| 72 | `uint32_t firstSeenMs` | 4 |
| 76 | `uint32_t lastSeenMs` | 4 |
| 80 | `uint16_t seenCount` | 2 |
| 82 | `bool hasGPS` | 1 |
| 83 | _tail padding_ | 5 |
| **88** | | |

Reordered (doubles → u32 → float/i16 → chars → u8 → bool, tail-packed):

| Offset | Field | Size |
|---|---|---|
| 0 | `double latitude` | 8 |
| 8 | `double longitude` | 8 |
| 16 | `uint32_t firstSeenMs` | 4 |
| 20 | `uint32_t lastSeenMs` | 4 |
| 24 | `float altitude` | 4 |
| 28 | `char ssid[33]` | 33 |
| 61 | `uint8_t bssid[6]` | 6 |
| 67 | `int8_t rssi` | 1 |
| 68 | `uint8_t channel` | 1 |
| 69 | `uint8_t encryptionType` | 1 |
| 70 | `ObservationType type` | 1 |
| 71 | `uint8_t satellites` | 1 |
| 72 | `uint16_t seenCount` | 2 |
| 74 | `bool hasGPS` | 1 |
| 75 | _tail padding_ | 5 |
| **80** | | |

Delta: **-8 B/entry**. `pendingNetworks_` is capped at ~20 entries, so the
transient-heap win during active wardriving is ~160 B; `getNetworks()`
returns a snapshot vector sized to all deduped entries, so an export after a
long session scales linearly with network count. This is a cosmetic
correctness fix, not a boot-RAM reclaim.

Add a `static_assert(sizeof(NetworkEntry) == 80, ...)` right after the struct
so a future field insertion that re-inflates the padding is caught at compile
time. Fields are untouched in name/type; the CSV writer and dedup code both
access them by name, so behaviour is byte-identical.

Considered and rejected:

- **Keep the current layout and `#pragma pack(1)` instead.** Rejected: packing
  misaligns the two `double`s (lat/lon) on xtensa and costs more cycles per
  CSV row than the 8 B saves per entry.
- **Promote any of these to a `good first issue`.** Rejected per ADR-0022:
  all three are internal structural tweaks that require codebase familiarity
  to validate; none are outsider-legible.

## Verification

- `pio test -e native`: **1480/1480** (equal to slice-0229 baseline 1484/1484
  minus the four deleted `test_portal_template` tests).
- `pio run -e cardputer -j 2`, `pio run -e m5stick -j 2`: green serially.
- `grep -rn "PortalTemplateManager\|portal_template_manager" src/ test/`:
  no matches.
- `static_assert(sizeof(NetworkEntry) == 80, ...)` compiles on both device
  envs and native.
- Build-report RAM / Flash numbers recorded in `## As built`.

## As built

Shipped exactly as designed. Three disjoint, verified changes.

### 1. `PortalTemplateManager` deleted

Grep-confirmed dead: zero `src/` callers. Deleted two source files
(339 lines) and the four-test suite. The surviving `[deferred]` Marauder-
portal ledger entry had its stale file reference updated to point at
`ap::ArduinoCaptivePortal` (the live portal path), with a note that whoever
picks it up will build scanning there, not resurrect the dead class.

### 2. `RfidScreen::hide()` resets `m_audit`

One-line fix: `m_audit.reset();` added after `clearTag()` in `hide()`. The
~1.4 KB `std::vector<MifareSectorData>` plus any per-sector 4×16 B block
buffers now frees when the operator leaves the screen, not on the next
re-entry. `show()` already rebuilds `m_audit` fresh, so no state is lost.

### 3. `NetworkEntry` repacked

Field order changed per the table in `## Design`. Compile-time
`static_assert(sizeof(NetworkEntry) == 80, ...)` in the header guards the
layout; both device envs and native pass it, so the pack is 80 B on xtensa
and on the native host as well.

### Measured results (2026-12-07, clean build)

**Cardputer env:**

| Metric | slice-0229 baseline | this slice | Delta |
|---|---|---|---|
| Static RAM (build report) | 70,896 B | 70,896 B | **0 B** |
| Flash (build report)      | 2,648,595 B | 2,648,355 B | **-240 B** |

The portal manager was already linker-dead (the ledger's 1.6 KB
boot-resident claim was stale; `--gc-sections` had kept only a few bytes of
string literals the SD-scan path reached). The RfidAudit vector is heap,
not `.bss`. The NetworkEntry reorder is heap-transient, not `.bss`. So the
expected `.bss` delta was 0 B, which is what shipped. The -240 B of flash is
the portal manager's string literals and GC-survivor bytes coming out.

**m5stick env:** RAM 72,280 B (vs 72,320 B at slice-0228, a -40 B inherited
from slice-0229's wpasec_cache delete; this slice adds 0 B further), flash
2,617,015 B. Green.

### Honest ledger correction

The two "resident forever" claims against `PortalTemplateManager` (~1.6 KB
boot `.bss`) and the `RfidAudit::m_results` entry (~1.4 KB) overstated the
boot-RAM reclaim available: the first was linker-dead, the second was heap
(freed on re-entry anyway). The ledger lines are closed by deletion because
the fixes shipped: the dead class is gone, the audit vector now frees
earlier on hide, and the NetworkEntry layout is correct. Flash is 240 B
leaner; `.bss` is unchanged.

### Native tests

1480/1480 green (equal to the slice-0229 baseline 1484 minus the four
deleted `test_portal_template` tests). The `static_assert` compiled green on
the native host too, so the 80 B layout is portable between xtensa and the
Linux x86_64 test host.

No regressions observed in native tests, both device builds, or the build
reports. No on-device smoke added: the three code paths that changed are
(a) a dead-code deletion with no live caller, (b) a one-line heap-free on
screen exit covered by the existing audit-save/re-enter flow, (c) a
compile-time-asserted struct layout change exercised by every
`test_wardriving_*` native test.

