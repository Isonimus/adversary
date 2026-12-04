---
id: '0196'
title: "WARDRIVING_NETWORK_LOGGED whole-row payload + emit"
type: slice
status: accepted
date: 2026-12-04
supersedes: []
superseded_by: []
---

## Goal

Close the third of the four slice-0193 larger-gap preconditions for the
SessionRecorder (ADR-0033 Phase 1, v0.14.0): the wardriving CSV emit. Today
`WardrivingManager::writeNetworkToCSV` appends a WiGLE row straight to SD and
nothing reaches the bus, so a recorder subscribed to `WARDRIVING_NETWORK_LOGGED`
sees zero rows even during an active drive. That makes the deliverable's
coverage summary ("N networks logged, M with GPS, time span T") impossible to
reconstruct from the recorder stream alone, which is the whole point of
Phase 1.

The slice-0193 inventory calls this out explicitly: "`wardriving_screen.cpp`
writes directly to CSV; no emit". The payload shape is "the most involved" of
the four gaps because a usable report line needs the whole row: identity,
radio, security, signal, location, time. The remaining gap after this one is
`RFID_AUDIT_*` / `RFID_TAG_LOST` absence-timer (slice-0197).

## Definition of Done

- **Given** an active wardriving session scanning WiFi with no GPS fix
- **When** `WardrivingManager::flushToSD()` writes a pending WiFi entry to the
  session CSV
- **Then** exactly one `WARDRIVING_NETWORK_LOGGED` event is published whose
  payload carries the BSSID, SSID, channel, RSSI, security code, and
  `obsType==WIFI`, with `hasGPS==false` and the GPS fields zeroed

- **Given** an active wardriving session with a current GPS fix
- **When** a WiFi entry is flushed whose `NetworkEntry.hasGPS==true`
- **Then** the emitted payload carries the entry's latitude, longitude,
  altitude and satellite count, and `hasGPS==true`

- **Given** an active wardriving session scanning BLE
- **When** a BLE entry is flushed
- **Then** the payload carries `obsType==BLE`, `channel==0`, the device
  address in `bssid`, and the device name in `ssid`

- **Given** a wall-clock time sync (TimeManager::now() returns non-zero) and
  an entry whose `firstSeenMs` is 7 seconds behind current `millis()`
- **When** the entry is flushed
- **Then** the payload's `firstSeenEpoch` is `now - 7` (reconstructed from
  uptime delta, same arithmetic as `formatWigleTimestamp`)

- **Given** no wall-clock sync (TimeManager::now() returns 0)
- **When** an entry is flushed
- **Then** the payload's `firstSeenEpoch` is 0 (the recorder treats 0 as
  "unknown wall-clock" and falls back to its own ingest time)

## Design

**Existing code considered.** Searched for the row-write site: one site,
`WardrivingManager::writeNetworkToCSV`
([wardriving_manager.cpp:574](../src/modules/wardriving/wardriving_manager.cpp#L574)),
called from `flushToSD` once per unique entry per flush. Dedup already lives
upstream in `getOrCreateEntry`, so one emit at the successful-append point is
one event per unique network logged in the session. Searched for an existing
whole-row carrier: `NetworkEntry`
([wardriving_types.h:68](../src/modules/wardriving/wardriving_types.h#L68))
already holds every field a report line needs except the wall-clock epoch,
which `formatWigleRow` reconstructs from `millis()` delta and `TimeManager::now()`.
Searched the EventBus inventory
([slice-0193](0193-eventbus-emission-inventory.md)): the enum value
`WARDRIVING_NETWORK_LOGGED = 332` and its name-mapping case are already in
place from the original cross-reference pass, so this slice only adds the
payload struct, the union member, and the emit.

**Deliberately not reused.** `NetworkEventData` (the WiFi-scanner payload)
has the right identity fields but no GPS, no observation type, and no
wall-clock time: extending it would add GPS fields to a struct emitted every
scan cycle (hot path), inflating the shared union for a dozen subscribers
that don't need it. A dedicated `WardrivingLogEventData` keeps the cost on
the one event that pays it. Not emitting the AuthMode string (`[WPA2-PSK-CCMP][ESS]`
etc.): the recorder takes the raw `security` byte and the final CSV already
has the string via `formatWigleRow`, so carrying both forms would duplicate
the enum-to-string decision at every subscriber.

**Payload shape.** New struct in [`src/core/event_data.h`](../src/core/event_data.h),
added to the `EventData::payload` union alongside the 18 existing members:

```cpp
struct WardrivingLogEventData {
    char     ssid[33];          // network SSID or BLE device name
    uint8_t  bssid[6];          // BSSID or BLE address
    int8_t   rssi;              // best RSSI seen this session
    uint8_t  channel;           // WiFi channel (1..14); 0 for BLE
    uint8_t  security;          // raw encryptionType byte (WiFi.h)
    uint8_t  obsType;           // ObservationType (0=WIFI, 1=BLE)
    double   latitude;
    double   longitude;
    float    altitude;
    uint8_t  satellites;
    bool     hasGPS;
    uint32_t firstSeenEpoch;    // wall-clock seconds; 0 if TimeManager unset
};
```

Sized ~72 B after padding. The current union-largest is
`CredentialEventData` at 167 B, so this does not grow `sizeof(EventData)`.

**Payload builder (pure helper, native-testable).** The non-trivial piece is
`firstSeenEpoch` reconstruction, which must stay in lockstep with
`formatWigleTimestamp` so recorder time matches CSV time. Extract to a header
helper in [`src/utils/`](../src/utils/):

```cpp
// src/utils/wardriving_log_payload.h
inline WardrivingLogEventData makeWardrivingLogPayload(
    const wardriving::NetworkEntry& entry,
    uint32_t currentMillis,
    time_t currentEpoch);
```

Logic: copy identity/radio/signal/GPS fields verbatim; compute epoch as
`currentEpoch > 0 ? currentEpoch - (currentMillis - entry.firstSeenMs) / 1000 : 0`.
Same `(currentMillis - firstSeenMs)/1000` arithmetic used by
`formatWigleTimestamp`.

**Emit site.** Inside `writeNetworkToCSV`, right before `file.close()`, only
after `file.print(row)` ran. Publish (not queue): this is the wardriving
task, not an ISR. Guarded by `#ifndef UNIT_TEST` to match the SD-write
block's existing scope. Native tests exercise `makeWardrivingLogPayload`
directly, not the manager.

**No emit on CSV-open failure.** The existing control flow returns `false`
before the `file.close()` on open failure; the emit point sits after a
successful write, so a silently-failed row does not generate a misleading
event. This mirrors the `SD_READY`/`SD_ERROR` edges from slice-0194: the
recorder only sees what actually happened.

## Verification

- `test_wardriving_log_payload` (new, native): covers payload-builder shapes
  for the five DoD scenarios: WiFi no-GPS, WiFi with-GPS, BLE, epoch
  reconstruction, unset-epoch. Tests import `wardriving_types.h` and the new
  helper header; no SD/EventBus deps.
- `test_eventbus_data_sizes` (if extant) picks up the new union member via
  the existing `sizeof(EventData)` assertion; otherwise this slice does not
  add a sizeof-regression test for a 72-byte struct that fits inside the
  current union footprint.
- Device build (cardputer env serial, `-j 2`) confirms the emit compiles in
  the real wardriving path.
- Native suite count moves from 1397 to 1402 (five new tests).

Hardware verification deferred: this slice adds no new UX; the emit is
invisible until the SessionRecorder subscribes in a later Phase 1 slice. The
precondition is "the event fires with the right payload", which the native
tests cover directly.

## As built

To be filled in at merge.
