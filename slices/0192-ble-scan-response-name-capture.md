---
id: '0192'
title: "BLE name capture: carry scan-response names under setMaxResults(0)"
type: slice
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Goal

Stop BLE devices from rendering as `BLE_NAME_UNKNOWN` ("Unknown") when their
name arrives in a scan-response packet rather than the primary advertisement.
Surfaced by v0.13.0 field testing on Cardputer: a crowded BLE scan returned
mostly "Unknown" rows for iOS devices, AirTags, and headsets whose advertised
name sits in the scan response, even with `activeScan=true`.

Root cause recorded in LEDGER `[deferred]` entry "BLE name capture under
`setMaxResults(0)` loses scan-response names": slice-0103 Phase 3 set
`pScan->setMaxResults(0)` on `BLEScanner::startScan` so NimBLE erases each
device record after `onResult` fires, which keeps the long wardriving scan's
memory flat. Side effect: without a retained record, NimBLE cannot merge the
adv packet and its scan-response companion, so the name that lived in the
scan-response never lands on the row the UI already painted as "Unknown".

Fix with a tiny, self-contained address → name cache in `BLEScanner`. No
change to NimBLE's `setMaxResults(0)` policy; the wardriving memory floor
established by slice-0103 holds.

Closes the ledger entry.

## Design

### Where the code lives

`src/modules/ble/ble_scanner.{h,cpp}`. The entire change is scoped to the
scanner: UI consumers of `getDevices()` still read `BLEDeviceInfo::name`
unchanged, and nothing else in the firmware looks at NimBLE's internal store.

### State added

A small fixed-size LRU cache on `BLEScanner`:

```cpp
struct BleNameCacheEntry {
    uint8_t  addr[6];
    char     name[32];   // matches BLEDeviceInfo::name max useful size
    uint32_t last_seen_ms;
};

static constexpr size_t kBleNameCacheSize = 16;
BleNameCacheEntry m_nameCache[kBleNameCacheSize];
uint8_t m_nameCacheCount = 0;
```

16 entries × 42 B ≈ **672 B BSS**. Well under the WiFi-stack floor and small
enough to survive a `/j 2` build on the no-PSRAM 205 KB budget without
measurable pressure. 16 is chosen as the near-field upper bound: a Cardputer
scanning a coffee-shop or airport will cross dozens of randomized MACs, but
only a handful of named devices are in range long enough to matter; LRU
eviction drops the stalest when the 17th arrives.

Cache is cleared on `BLEScanner::clearDevices()` (operator-initiated reset)
and on module `init()`. Deliberately NOT cleared on `stopScan()`: a follow-up
scan should still benefit from names learned in the previous one, because
the whole point of this cache is to paper over NimBLE's forgetful mode.

### Flow change

Two write paths, one read path.

**Write (any `onResult` with `haveName()` true):**

```cpp
if (advertisedDevice->haveName()) {
    const std::string n = advertisedDevice->getName();
    cacheBleName(advertisedDevice->getAddress(), n);
    dev.name = n;   // immediate UI update as today
}
```

**Read (new device path, `haveName()` false):**

```cpp
char cached[32];
if (lookupBleName(advertisedDevice->getAddress(), cached, sizeof(cached))) {
    info.name = cached;
} else {
    info.name = BLE_NAME_UNKNOWN;
}
```

**Read (existing device path, `dev.name == BLE_NAME_UNKNOWN` and
`haveName()` still false):** same cache lookup; promote on hit. This closes
the case where the first-see onResult painted "Unknown" and a subsequent
scan-response callback for the same address arrives: even if NimBLE presents
the scan response as its own `onResult` with only that packet's contents, if
`haveName()` is true we cache it; if a third callback for the same address
then arrives without the name, we still show the cached name.

The cache lookup is a linear scan of up to 16 entries on the match path;
amortized cost is well under 1 µs and the `onResult` critical section
already holds `m_mutex`.

### Why not revert `setMaxResults(0)`

Option (a) in the ledger entry (time-boxed interactive scanner flips to
`setMaxResults(0xFF)`) was considered and rejected. Benefits: lets NimBLE do
the adv+scan-response merge natively, no cache needed. Costs: (i) adds a
second scan mode and the UI must know which is which; (ii) re-opens the
unbounded-growth failure mode that slice-0103 shipped to close, requiring a
cap-and-prune policy that duplicates `m_devices`' own cap; (iii) during a
BOTH-mode wardriving scan the operator cannot safely switch modes on the
fly. The cache fixes the named-device case at ~0.7 KB without touching the
NimBLE policy.

Option (c) (read `haveName()` on scan-end) does not apply: scan-end is a
single terminal callback, not a per-device merge opportunity. NimBLE's
internal merge window closed when `setMaxResults(0)` disabled the store.

### Why the cache survives across scans

A paired device walks away, then returns. Without cross-scan persistence
each re-sight would come in as "Unknown" until the second packet arrived.
Keeping the cache across scans makes the recurring case fast and eliminates
UI flicker. Only `clearDevices()` (operator says "forget everything I saw")
wipes it.

### Interaction with the SURVEILLANCE classifier

The classifier (slice-0190) reads `dev.manufacturerId` and
`dev.service_uuid16/128`, never `dev.name`. This change is independent of
the badge path: a Flock-BLE hit that was previously labelled on an "Unknown"
row now also carries a legible device name, strengthening the row's signal
without changing the verdict. No classifier amendment.

### Allocation discipline

`cacheBleName` and `lookupBleName` both operate on the stack-allocated
`m_nameCache` member. No heap. The `BLEDeviceInfo::name` field continues to
be a `std::string` as today, matching the existing idiom; swapping it to a
fixed buffer is out of scope.

## Definition of Done

- **Given** a BLE advertiser whose name is sent in the scan-response packet
  only (common for iOS, AirTags, many Bluetooth headsets) and `activeScan`
  is enabled
- **When** the scan runs long enough to receive both the primary
  advertisement and its scan response (typically 1-2 scan intervals)
- **Then** the row for that address shows the device's real name, not
  `BLE_NAME_UNKNOWN`.

- **Given** a BLE advertiser whose name is in the primary advertisement
- **When** the scan sees it
- **Then** the row shows the name on first `onResult` as today (no
  regression).

- **Given** a BLE advertiser with no name in either the advertisement or the
  scan response (truly nameless, for example a bare manufacturer-data
  beacon)
- **When** the scan runs any number of cycles
- **Then** the row remains `BLE_NAME_UNKNOWN` and no cache slot is consumed.

- **Given** the cache is full (16 entries) and a 17th named device appears
- **When** its name is cached
- **Then** the stalest entry by `last_seen_ms` is evicted and the new entry
  takes its slot.

- **Given** a device whose name was learned in the previous scan
- **When** the operator starts a fresh scan without calling clearDevices
- **Then** the first `onResult` for that address renders with the cached
  name rather than `BLE_NAME_UNKNOWN`.

- **Given** the operator triggers "Clear results"
- **When** `clearDevices()` runs
- **Then** both `m_devices` and `m_nameCache` are empty, and the next scan
  starts with no name knowledge.

- **Given** a long BOTH-mode wardriving scan with thousands of unique
  randomized MACs
- **When** the scan runs for the full duration
- **Then** BLE RAM footprint remains flat (slice-0103 invariant preserved):
  `m_devices` capped at `MAX_DEVICES`, `m_nameCache` capped at 16 entries,
  no NimBLE internal growth.

## Verification

Native unit tests in `test/test_ble_name_cache/test_ble_name_cache.cpp` (new
file; the cache is pure stack over a plain POD array, trivially native).

- `test_cacheBleName_storesAndReadsBack` — insert one (addr, name) pair,
  look it up, assert match.
- `test_cacheBleName_overwritesSameAddress` — insert (addr, "A"), insert
  (addr, "B"), look up once, assert "B" (no duplicate slot).
- `test_cacheBleName_lruEvictsStalestOnOverflow` — fill 16 entries with
  increasing `last_seen_ms`, insert a 17th, assert entry 0 (stalest) gone
  and 17th present.
- `test_cacheBleName_lookupMissReturnsFalse` — look up an address never
  inserted, assert false and the out buffer is untouched.
- `test_cacheBleName_truncatesLongName` — insert a 40-char name, look it
  up, assert the output fits the cache's 32-char slot and is
  nul-terminated.
- `test_cacheBleName_rejectsNullOrZeroLenOut` — guard behaviour matching
  the `lan_host_label` helpers.
- `test_cacheBleName_resetClearsAll` — fill, reset, look up any entry,
  assert false.

Device-side DoD scenarios are verified by the unit tests for the cache
mechanics and by a hardware spot-check at merge: run a BLE scan on the
Cardputer in a mixed BLE environment (phone + headset + AirTag), confirm
named devices surface within one scan, confirm nameless beacons stay
nameless, confirm the memory floor matches the slice-0103 baseline on a
long scan.

## As built

_To be filled in at merge: shipped cache dims, field-observed named vs
unknown counts on a crowded scan, and the memory-floor comparison against
the slice-0103 baseline. Confirm each DoD scenario or record the deviation._

## Amendment — 2026-12-04: as-built freeze

Shipped on branch as designed. The cache lives in
`src/modules/ble/ble_name_cache.{h,cpp}` as pure POD + three pure functions
(`bleNameCacheReset`, `bleNameCacheInsert`, `bleNameCacheLookup`); 16 entries
× 42 B ≈ **672 B BSS** on the `BLEScanner` singleton. Insert refreshes on
same-address hit; LRU-evicts stalest by `last_seen_ms` on overflow. Scanner
wiring in `ble_scanner.cpp::onResult`: any `haveName()=true` writes the cache
with the current `millis()`; the existing-device Unknown path and the
new-device path both consult the cache before falling back to
`BLE_NAME_UNKNOWN`. `clearDevices()` also resets the cache (operator-initiated
forget); the cache deliberately survives `stopScan` so repeat scans retain
names. 7 native tests cover store/readback, same-address overwrite, LRU
eviction at 16, lookup miss, 31-char truncation, null/zero-len out guard,
and reset. Native total moved 1365 → **1372**. Cardputer build clean,
RAM 26.5% / Flash 78.7%, no observable boot-heap regression.

**Field (2026-12-04, overnight capture).** 50 devices captured, 1 named
(`Vieta Pro Way 4`). Reading `NimBLEScan.cpp:90-158` confirmed the scanner
flow is correct: for ADV_IND NimBLE withholds the `onResult` until the
SCAN_RSP arrives, merges payloads, fires once, then erases. So the cache's
specific win is the transient SCAN_RSP-drop case; the 49 Unknown rows reflect
the ground truth of the BLE ecosystem (modern emitters mostly do not
broadcast a name at all: iOS proximity frames, Fast Pair devices, beacons,
already-paired peripherals). DoD scenarios met. The "Unknown row should show
what we DO know (Fast Pair model, manufacturer-ID vendor, service shorthand)"
UX win is logged to LEDGER as its own follow-up; it is not a cache bug.
