---
id: '0189'
title: "Passive-classifier plumbing for scanner-badge annotations"
type: architecture
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Context

v0.13.0 "KNOWING THE WIRE" calls out two scanner-badge features in the roadmap
that are the same shape:

- **SURVEILLANCE badge** (Flock ALPR / ShotSpotter Raven): spot known
  physical-surveillance hardware from its WiFi/BLE signature so the operator sees
  it marked the moment the scan completes. Signature discipline is the point: no
  probing, no association, nothing leaves the device.
- **ROGUE AP badge**: impersonator spotting. A known SSID appearing on a BSSID or
  OUI that does not match prior observations is the signal; the classifier never
  has to send a packet.

Both are read-only verdicts over data the scanner already has: an SSID list, a
BSSID, an OUI, maybe a manufacturer id for BLE. Both need a place to park a
small signature database that ships in flash (no SD read on the hot path, no
network fetch). Both want the verdict visible as a per-row annotation on the
existing scanner lists and as an event other subsystems (dashboard, future
alerting) can subscribe to. The roadmap note is explicit: "one shared small
classifier-plumbing ADR covers both."

This ADR is that plumbing. It does not list signatures (those ship in the
per-badge slices) and it does not design the UI pixel layout (slices own that).
It fixes the four decisions that would otherwise be re-litigated twice:

1. Where classifier source lives in the tree, and under what contract.
2. How signature databases are declared and credited.
3. What the verdict looks like at the type level, and how it reaches the row.
4. How the verdict is published to the rest of the firmware.

## Decision

### 1. Classifier source layout

Each badge family is a pure function in `src/utils/`:

```
src/utils/
  passive_classifier.h           // shared types (BadgeKind, BadgeVerdict, BadgeTier)
  surveillance_classifier.h/.cpp // slice 0190
  rogue_ap_classifier.h/.cpp     // slice 0191
```

The contract for each classifier is one header function per input shape:

```cpp
// Zero in/out sockets, zero singletons, zero allocations past constexpr
// signature tables. Returns a verdict by value.
BadgeVerdict classifyWifiRow(const NetworkInfo& net,
                             const KnownBssidTable* history);
BadgeVerdict classifyBleRow(const BLEDeviceInfo& dev);
```

Pure means pure: no `millis()`, no `Serial.print`, no heap. Everything the
classifier needs is passed in. This is what lets the whole family ship with
native unit coverage, no mocks, no fixtures beyond test-side hand-built
`NetworkInfo` rows.

The call site is the scanner module, between the result assembly and the
`WIFI_SCAN_COMPLETED` publish:

```cpp
// src/modules/wifi/wifi_scanner.cpp, after runPmfSniffPass():
for (auto& net : m_networks) {
    BadgeVerdict v = classifyWifiRow(net, &m_knownBssids);
    if (v.kind != BadgeKind::NONE) {
        net.badges = v;  // new field on NetworkInfo, default-constructed empty
        publishBadgeHit(net, v);
    }
}
```

The BLE path hooks the same way inside `BLEScanner::onResult` (one cheap
classify per new/updated device, under the existing `m_mutex`).

### 2. Signature databases

Each classifier owns its signature table as a `constexpr`-ish aggregate
(prefer `inline constexpr` arrays of plain-old structs; sizeable string
tables may need `constexpr std::array` with string literals). Tables live
inside the classifier `.cpp` to keep the include surface small. Shape:

```cpp
struct SurveillanceSignature {
    const char*  label;        // e.g. "Flock"
    uint8_t      oui[3];       // 00:00:00 if OUI-agnostic
    const char*  ssid_pattern; // nullptr if any SSID
    BadgeTier    tier;         // CONFIRMED / LIKELY / POSSIBLE
    const char*  source;       // credit line, free-form
};
```

**Sourcing and credit.** The SURVEILLANCE tables credit upstream communities
(Plume, poseidon_adv, 0xXyc et al., flock-you) in two places:

- A `source` field on each signature row, so a hit always carries attribution
  into the verdict payload.
- A per-classifier `README.md` next to the `.cpp`, holding the full credit
  block, the signature-sourcing policy, and the "what counts as CONFIRMED"
  bar. CI's doc-linter reads these; the linter's `READ_SCOPE` extends to
  `src/utils/*_classifier_*.md` as part of this ADR landing.

No signature database is pulled at runtime. Updates are a firmware release.
This is on purpose: the Adversary's signature discipline forbids a runtime
fetch from a third-party list it cannot audit, and a signature db that
mutates between boots makes the verdict non-reproducible.

### 3. Verdict type + row annotation

```cpp
enum class BadgeKind : uint8_t {
    NONE = 0,
    SURVEILLANCE = 1,
    ROGUE_AP = 2,
};

enum class BadgeTier : uint8_t {
    NONE = 0,
    POSSIBLE = 1,   // one weak signal
    LIKELY   = 2,   // two corroborating signals
    CONFIRMED = 3,  // exact OUI + SSID match against a CONFIRMED signature
};

struct BadgeVerdict {
    BadgeKind kind;
    BadgeTier tier;
    char      label[16];   // short, rendered in the row gutter
    char      reason[48];  // why this tier fired, shown in details
};
```

The verdict is embedded in the row record (`NetworkInfo::badges`,
`BLEDeviceInfo::badges`). The render side reads it like any other row field;
no second table to join.

**Tier policy.** Only `LIKELY` and `CONFIRMED` surface in the compact row
annotation. `POSSIBLE` is still emitted on the event bus and shows in the
details screen, but a one-weak-signal badge cluttering the scanner list has
false-positive cost higher than its value.

**False-positive stance.** A classifier is allowed to be wrong; the UI copy
matters. The badge label never asserts identity ("Flock camera here") and
always frames tier ("surv: flock-oui" / "surv: likely-flock"). The details
screen shows the exact signature row that fired, including `source`, so an
operator looking at a false positive can trace it back.

### 4. EventBus wiring

One new event type covers both badges and future ones:

```
// src/core/event_types.h, LAN Recon neighbour range promoted to 440-459
BADGE_HIT = 450,
```

Payload (added to `event_data.h` union):

```cpp
struct BadgeHitEventData {
    uint8_t   kind;        // BadgeKind
    uint8_t   tier;        // BadgeTier
    uint8_t   target_mac[6]; // BSSID for WiFi, address for BLE
    uint8_t   target_kind; // 0=WiFi, 1=BLE
    char      label[16];
    char      reason[48];
};
```

The event fires once per classify that produces a `kind != NONE`. The scanner
publishes synchronously inside its result-assembly loop (we are already
between scan-complete and `WIFI_SCAN_COMPLETED`, so it is still before any
UI pass sees the list). The BLE path queues (ISR-safe pattern the BLE
module already uses for `BLE_DEVICE_FOUND`).

### 5. Native testability

Each classifier ships with a `test/test_<name>/` fixture that hand-builds
`NetworkInfo` / `BLEDeviceInfo` rows and asserts the verdict byte-for-byte.
No mocks needed since the contract is pure. The badge enums and tier policy
get their own small test to pin the labels (`"surv: flock-oui"` is UI copy;
a drift test keeps it stable).

## Consequences

**Positive.**

- Two badge features ride one small set of types, one event, and one call
  site in each scanner. Adding a third badge later (karma suspect, pwn-box
  OUI, etc.) is a new classifier file + one `BadgeKind` entry.
- Signature coverage is auditable: all tables live in-source and in a
  `README` next to them. No runtime fetch, no SD dependency.
- Verdicts are reproducible across boots and devices on the same firmware
  version. "Why did this row badge?" is answered by reading the signature
  array.
- Dashboard pickup is near-free: subscribe to `BADGE_HIT`, no second
  scraper of the scanner list.

**Negative.**

- Signatures ship frozen inside firmware. A new Flock SKU shows up → we cut
  a patch release. Accepted: this is the discipline cost of not fetching
  lists we cannot audit.
- `NetworkInfo` and `BLEDeviceInfo` grow by `sizeof(BadgeVerdict) = 66 B`
  each. Scanner lists are capped (64 WiFi rows, see MAX_DEVICES for BLE),
  so the worst-case growth is ~4.2 KB + ~2 KB. Fits under the slice-0184
  heap-floor numbers; no risk to the WiFi-stack floor pinned in CLAUDE.md.
- The classifiers' tier threshold (LIKELY vs POSSIBLE) is a judgement call
  that cannot be perfectly tuned in unit tests. The `source` field + the
  per-classifier `README` are the escape hatch: when a signature is wrong
  we have a place to argue it.

**Rejected alternatives.**

- *One monolithic classifier switch.* A single `classify(NetworkInfo)` that
  returns a `BadgeKind` with hard-coded logic per kind. Fails the "third
  badge" test: adding RogueAP to the same function would mean every
  SURVEILLANCE change risks a regression on ROGUE_AP.
- *Runtime signature fetch from a remote list.* Would keep signatures
  fresh but violates the tool's no-exfil discipline and makes verdicts
  non-reproducible. Covered in slice-0190's "why not SD/HTTP fetch".
- *Badge as a separate parallel table keyed by BSSID.* Means a join on
  every row render. Embedding the verdict in the row is a flat read and
  the row is already copied around.

## References

- Scanner result-assembly seam: `src/modules/wifi/wifi_scanner.cpp:280-302`
  (post-PMF, pre-publish).
- BLE result seam: `src/modules/ble/ble_scanner.cpp:131-194`
  (`onResult`, under `m_mutex`).
- NetworkInfo shape: `src/modules/wifi/wifi_scanner.h:47-72`.
- BLEDeviceInfo shape: `src/modules/ble/ble_scanner.h:19-...`.
- Upstream signature communities for SURVEILLANCE: slice-0190 credits
  (Plume, poseidon_adv, 0xXyc, flock-you).
