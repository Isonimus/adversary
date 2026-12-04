---
id: '0194'
title: "SD_ERROR / SD_READY + BATTERY_LOW / BATTERY_CRITICAL HAL emitters"
type: slice
status: accepted
date: 2026-12-04
supersedes: []
superseded_by: []
---

## Goal

Close two of the four larger-gap sub-slices the slice-0193 inventory flagged as
preconditions for the SessionRecorder (ADR-0033 Phase 1, v0.14.0): the SD-card
mount lifecycle and the battery-level thresholds. The recorder only sees what
reaches the bus, so a capture that silently failed to write because the card
went away mid-engagement, and a device that shut down on an empty pack without
closing the session cleanly, are both report-relevant holes in the deliverable.

The LEDGER entry for this precondition names `src/hal/storage/sd_manager.cpp`
and `src/hal/power/` (new) as the surfaces, and groups SD + battery together
because both are HAL-seam one-shots (edge-detect, publish, done) and share a
payload-definition commit. The other two gaps (`WARDRIVING_NETWORK_LOGGED`
whole-row payload, `RFID_TAG_LOST` absence-timer) stay in separate sub-slices:
they are not one-line edges.

## Definition of Done

- **Given** a boot on a Cardputer with a working SD card
- **When** `SDManager::init()` succeeds
- **Then** exactly one `SD_READY` event is published carrying the status enum
  and the card's free-byte count

- **Given** a boot on a Cardputer with no card inserted
- **When** `SDManager::init()` concludes `NO_CARD` (full FSPI ladder exhausted)
- **Then** exactly one `SD_ERROR` event is published carrying the terminal
  `NO_CARD` status

- **Given** a `BatteryMonitor` initialized in `NORMAL` with a reader returning
  25
- **When** the reader starts returning 15 and `update()` is called at or past
  the sample period
- **Then** exactly one `BATTERY_LOW` event is published with `percent == 15`,
  and no further `BATTERY_LOW` is published while the reading stays below the
  entry threshold

- **Given** a `BatteryMonitor` in `LOW`
- **When** the reader starts returning 3 and `update()` runs
- **Then** exactly one `BATTERY_CRITICAL` event is published with
  `percent == 3`, and the monitor stays in `CRITICAL` on subsequent updates
  until the reading rises past the exit threshold

- **Given** a `BatteryMonitor` in `LOW`
- **When** the reader recovers to 60 (device plugged in) and `update()` runs
- **Then** the monitor returns to `NORMAL` and no further event is published
  on the recovery edge (recovery is silent: the SessionRecorder cares about
  bad-state entries, not exits)

## Design

**Existing code considered.** Searched for prior battery sampling: the only
call site today is `src/ui/components/status_bar.h:145`, which reads
`M5.Power.getBatteryLevel()` on every render for its icon fill. That path is
UI-only, has no edge detection, and does not reach the bus — not reusable as
an emitter, but confirms the HAL call we route through on-device. Searched for
prior SD status consumers: `src/hal/storage/sd_manager.cpp` already owns the
`m_status` transitions at the four relevant sites (lines 83, 133, 191, 203 in
the current `#ifndef UNIT_TEST` block, plus 469/477 in the `UNIT_TEST` mock);
no subscriber exists for these today, and adding one at the HAL boundary is
new work. No prior `BatteryMonitor` or `src/hal/power/` tree exists.

**Deliberately not reused.** The `status_bar` battery read is per-frame and
has no state: wrapping it with an edge detector there would conflate rendering
with HAL emission, and the SessionRecorder must see events even when the
status bar is not drawn (menu screen hides it). A fresh seam is cheaper than
threading the detector through the UI.

**Event payloads.** Two new payload structs in `src/core/event_data.h`, added
to the `EventData::payload` union alongside the existing 16 members:

```cpp
struct SDStatusEventData {
    uint8_t  status;      // SDStatus enum value, cast
    uint64_t freeBytes;   // 0 on error paths
};
struct BatteryEventData {
    uint8_t percent;      // 0..100
};
```

`SDStatusEventData` carries the terminal status so a subscriber distinguishes
`NO_CARD` from `MOUNT_FAILED` without re-reading the singleton. `freeBytes`
is populated only on `SD_READY`; on `SD_ERROR` it is 0 because the card is
not readable. `BatteryEventData::percent` is the reading at the crossing
edge (15 or 3 in the DoD scenarios), so the recorder logs the actual edge
value, not a sample taken later.

**SD emission sites.** In `SDManager::init()` only — `remount()` calls
`init()` so its path is covered. Four edges in `#ifndef UNIT_TEST`:

- line 83: `TARGET_M5STICK` no-slot verdict → `SD_ERROR` (status=NO_CARD).
- line 133: Method 1 mount-by-launcher → `SD_READY`.
- line 191: Method 2 ladder exhausted → `SD_ERROR` (status=NO_CARD).
- line 203: Method 2 success → `SD_READY`.

And one edge in the `UNIT_TEST` mock block:

- line 469: mock init returns READY → `SD_READY`. The native test subscribes
  to `SD_READY`, calls `init()`, asserts it fires exactly once.

Mount failures mid-session (card ejected while mounted) are not covered here:
nothing today detects that, and adding a presence poll is a bigger piece of
work than a one-line emit at an existing status transition.

**BatteryMonitor.** New files `src/hal/power/battery_monitor.{h,cpp}`. Shape:

```cpp
class BatteryMonitor {
public:
    using LevelReader = int (*)();  // returns 0..100 or -1 if unsupported

    enum class Level : uint8_t { NORMAL, LOW, CRITICAL };

    static constexpr uint8_t kLowEnterPercent      = 20;
    static constexpr uint8_t kLowExitPercent       = 25;   // hysteresis
    static constexpr uint8_t kCriticalEnterPercent = 5;
    static constexpr uint8_t kCriticalExitPercent  = 10;   // hysteresis
    static constexpr uint32_t kDefaultPeriodMs     = 10000;

    BatteryMonitor(LevelReader reader, uint32_t periodMs = kDefaultPeriodMs);

    // Call from main loop. Self-throttles to periodMs between samples.
    // nowMs is injected so native tests drive time without millis().
    void update(uint32_t nowMs);

    Level current() const { return m_level; }
};
```

Hysteresis (ADR-0085 destructive-action-verb precedent: pick one rule and
apply it everywhere). Entering `LOW` at ≤20 but only exiting to `NORMAL` at
≥25 prevents a bus flap when the reading sits on the boundary. Same gap for
`CRITICAL` (≤5 enter, ≥10 exit). An unsupported reader (returns -1) silently
no-ops: the monitor is useless on Cardputer today because `M5.Power.getBatteryLevel()`
reports garbage there (per `main.cpp:636` "Battery sense not supported on
Cardputer"), but will work on M5StickC Plus2 and does not need to; its job is
to be in place when the hardware does report, so the recorder path is wired.

Recovery is silent (DoD scenario #5) because the recorder does not need an
event for "device is fine again"; it cares about entering bad states. If a
subscriber needs recovery later, add `BATTERY_RECOVERED` then. Rule of three:
no speculative generality.

**Wiring.** `main.cpp` gets one `BatteryMonitor` instance, constructed with
`[]() { return (int)M5.Power.getBatteryLevel(); }` under `#ifdef ARDUINO`,
and `update(millis())` in the main loop beside the 5 s heartbeat block. The
monitor is not instantiated in the native build; tests construct it directly
with an injected reader.

## Verification

- `test_battery_monitor` (new): native. Six tests covering the five DoD
  scenarios plus a throttling check (update called before period elapses
  does not sample). Uses a function-pointer reader whose return value is
  driven by a static variable the test mutates.
- `test_sd_manager_events` (new): native. Subscribes to `SD_READY` /
  `SD_ERROR`, calls `SDManager::getInstance().init()` (mock path),
  asserts exactly one `SD_READY` fires with `status == READY`. The
  device-only `SD_ERROR` edges (lines 83, 191 on the `#ifndef UNIT_TEST`
  path) are hardware-verified only on the ADV field build; their native
  twin is the "no-card init returns false and no spurious SD_READY" guard
  the test also covers by `deinit()`-ing to force `NOT_INITIALIZED` and
  asserting no event fires on the transition.
- Native suite 1374 → 1380 (6 BatteryMonitor + 2 SD events, less any
  rename).
- Cardputer build: RAM/Flash headroom unchanged within rounding; the
  BatteryMonitor instance is one `Level` byte + one `uint32_t lastSampleMs`
  + a function pointer.

## As built

Shipped the slice end-to-end.

- Added `SDStatusEventData` (status + freeBytes) and `BatteryEventData`
  (percent) payload structs to `src/core/event_data.h`, wired into the
  `EventData::payload` union.
- `SDManager::init()` now calls a file-local `publishSDTransition()` helper at
  all five status edges: the TARGET_M5STICK no-slot path, Method 1 mount-by-
  launcher, Method 2 ladder exhausted, Method 2 success, and the UNIT_TEST
  mock init. `freeBytes` is read from `getCardInfo()` on the two success
  paths and left 0 on error. `deinit()` deliberately does not emit (it is a
  shutdown, not a terminal failure).
- New `src/hal/power/battery_monitor.{h,cpp}`: HAL-free edge detector with
  injected `LevelReader`, three-state hysteresis (NORMAL/LOW/CRITICAL, enter
  20/5, exit 25/10), 10 s default sample period, silent recovery. The on-
  device reader is a lambda calling `M5.Power.getBatteryLevel()` wired in
  `src/main.cpp` where the old "Battery sense not supported on Cardputer"
  comment lived. Enum values prefixed `kNormal/kLow/kCritical` to dodge the
  Arduino.h `LOW` macro.
- Enum value in `Level` is `k`-prefixed because Arduino.h defines `LOW` as a
  macro; the device build errored on the collision and native did not.
  Standard Arduino-firmware gotcha.
- `test_battery_monitor` (new): 7 tests covering all 5 DoD scenarios plus
  throttle and unsupported-reader cases.
- `test_sd_manager_events` (new): 2 tests covering the mock `SD_READY` edge
  and the "deinit is silent" guard. The four device-only `SD_ERROR` edges
  share the same helper, so the payload contract is covered.
- Native suite 1374 → 1383 (+9), all passing.
- Cardputer build: RAM 26.5% (unchanged), Flash 78.7% → 78.8%.
- M5StickC Plus 2 build: clean.

The slice closes two of the four SessionRecorder preconditions the LEDGER
flagged (SD + battery HAL); the remaining two (`WARDRIVING_NETWORK_LOGGED`
whole-row payload, `RFID_TAG_LOST` absence-timer) stay as separate sub-
slices because they are not one-line edges.

