---
id: '0223'
title: "Singleton hygiene: WardrivingManager bloom, BeaconSpam/ProbeFlood lists, TvBGone IRsend"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Three singleton-shaped leaks surfaced by the 2026-12-06 three-agent memory
audit, bundled because they share the same fix pattern (release on `stop`
/ `hide`) and each is too small to warrant its own slice. The fourth
item from the audit's bundle, `HandshakeCapture::beaconData retains
capacity after clear()`, was found during design-first inspection to be
**already handled**: `CapturedHandshake::reset()`
(`handshake_capture.h:240-245`) does `*this = CapturedHandshake()`,
which destructs the `std::vector<uint8_t>` and releases its buffer. The
audit missed the whole-struct replacement; the inline `.clear()` it
spotted at line 248 is in `setBeacon`, bounded to 512 B per capture.
Dropped from scope (no fix shipped).

The three items this slice ships:

1. **`WardrivingManager::seenFilter_`** is a `SeenFilter` value member
   on a lazy-`new`'d singleton (`wardriving_manager.cpp:28`,
   `wardriving_manager.h:301`). The bloom is ~6 KB fixed (48 000 bits,
   `wardriving_config.h:28`) and lives for the entire firmware uptime
   from the first wardriving-screen entry, even when no session is
   active. Device idle between sessions should return the 6 KB; it does
   not. Move the member to `std::unique_ptr<SeenFilter>`, allocate on
   `startSession()`, release on `stopSession()`/`discardSession()`.
   Known-planned follow-up per LEDGER line 237 (`WardrivingManager
   singleton release on stop`) — this slice **consolidates** that
   entry.

2. **`BeaconSpam::ssidList_` and `ProbeFlood::ssidList_`** are
   `std::vector<std::string>` members on singleton attack modules that
   grow to hold the active list when `start()` sets a mode, then
   **never shrink** on `stop()` (`beaconspam.cpp:214-225`,
   `probe_flood.cpp:148-160`). A long default list (Hunger Games names,
   top SSIDs) or a large custom list sets vector capacity high; the
   capacity sticks forever on the singleton. Add
   `ssidList_.clear(); ssidList_.shrink_to_fit();` to each `stop()`.
   Small bytes per site, but permanent.

3. **`TvBGoneBlaster::m_irSend`** is a raw `new IRsend(pin)` in
   `init()` that is **never deleted** (`tvbgone_blaster.cpp:45-49`);
   `stop()` only clears `m_blasting`. The IRsend object itself is small
   (<200 B), but it owns the RMT TX channel configured against the
   shared GPIO. CLAUDE.md's Cardputer expansion-header matrix warns
   that the IR pin is also a keyboard-row pin and other modules may
   need the same RMT channel; leaving the channel pinned across a
   screen exit is a hazard, not a leak in bytes. Add a `deinit()` on
   `TvBGoneBlaster` that `delete`s `m_irSend` and nulls it; call it
   from `IrTvBGoneScreen::hide()` after `stop()`. Mirrors the RAII
   pattern `ir_capture.cpp` already uses for `IRrecv`.

## Definition of Done

- **Given** a fresh boot with the wardriving screen never entered
- **When** memory is sampled before any session
- **Then** the ~6 KB bloom is not resident (contrast: pre-slice, the
  singleton is lazy-new'd on first `getInstance()`, and the bloom is a
  value member so it is allocated the moment the singleton is)

- **Given** a wardriving session has run and `stopSession` returned
- **When** memory is sampled at idle before `startSession` fires again
- **Then** the bloom is not resident (unique_ptr is null); the next
  `startSession` re-allocates it

- **Given** `BeaconSpam::setCustomSSIDs` was called with 32 SSIDs and
  `start()` ran
- **When** `stop()` returns
- **Then** `ssidList_.capacity() == 0` (`shrink_to_fit`'d)

- **Given** the operator enters the TV-B-Gone screen, starts a blast,
  stops it, and backs out to the menu
- **When** `IrTvBGoneScreen::hide()` returns
- **Then** `TvBGoneBlaster::m_irSend == nullptr` and the RMT channel on
  the IR TX pin is released; a subsequent entry re-creates it via
  `init()`

- **Given** the native test build
- **When** `pio test -e native` runs
- **Then** new test cases pin the three lifecycles and the suite stays
  green at 1477 + the new cases

## Design

**WardrivingManager unique_ptr shape.**

```cpp
// wardriving_manager.h
#include <memory>
// ...
std::unique_ptr<SeenFilter> seenFilter_;  // non-null only during an active session
```

```cpp
// wardriving_manager.cpp
bool WardrivingManager::startSession() {
    // ... existing preamble ...
    if (!seenFilter_) {
        seenFilter_ = std::make_unique<SeenFilter>();  // ~6 KB contiguous
    } else {
        seenFilter_->clear();  // reuse the slab if a prior session left it
    }
    // ... existing body unchanged ...
}

void WardrivingManager::stopSession() {
    // ... existing body ...
    seenFilter_.reset();  // release the slab back to the heap
}

void WardrivingManager::discardSession() {
    // ... existing body ...
    seenFilter_.reset();
}
```

Two design choices to record here:

- **`stopSession` RELEASES, not just `clear()`s.** The LEDGER item
  originally hinted at `reset()+free()`; the free is the point. Clearing
  the bits keeps the 6 KB allocation; resetting the `unique_ptr` is
  what returns it.
- **`startSession` reuses the slab if `seenFilter_` is non-null** (the
  prior session's filter was never freed — e.g. the screen's `hide`
  didn't call `stopSession` because the session had already ended).
  Clearing an existing bloom is cheaper than reallocating 6 KB.

Accessor hardening: three methods touch `seenFilter_` on the hot path
(`isSeen`, `markSeen`, `clear`). They are only reachable from inside
an active session, so `seenFilter_` is non-null by invariant; if it
is null, the fail-loud shape is a `LOG_E` + return-false (never a
null-deref). Alternative considered: a `std::optional<SeenFilter>`
in-place; rejected because the allocation lives on the stack of the
singleton and a `unique_ptr` makes the lifetime explicit to a reader.

**BeaconSpam / ProbeFlood shape.**

```cpp
void BeaconSpam::stop() {
    if (state_ == BeaconSpamState::IDLE) return;
#ifdef ESP32
    WiFi.mode(WIFI_OFF);
    delay(50);
    LOG_I("BEACON", "Stopped. Sent %lu beacons", (unsigned long)stats_.beaconsSent);
#endif
    ssidList_.clear();
    ssidList_.shrink_to_fit();  // release the vector slab back to the heap
    currentSsidIndex_ = 0;
    setState(BeaconSpamState::IDLE);
}
```

Same shape in `ProbeFlood::stop()`. `shrink_to_fit` is non-binding per
the standard but the ESP-IDF's `std::vector` implementation honors it
(same mechanism we already rely on in `BLEScanner::clearDevices()`,
`WiFiScanner::clearResults()` from slice-0216, and
`KarmaAP::stop()` from the Karma-era fix). No new behaviour at `start()`:
the current code already sets `ssidList_` fresh (either `= getSSIDList(mode)`
or via `setCustomSSIDs` before `start()`).

**TvBGoneBlaster deinit shape.**

```cpp
// tvbgone_blaster.h
void deinit();

// tvbgone_blaster.cpp
void TvBGoneBlaster::deinit() {
    stop();
    if (m_irSend != nullptr) {
        delete m_irSend;
        m_irSend = nullptr;
        LOG_I("IR", "Blaster deinitialized (RMT released)");
    }
}
```

Caller:

```cpp
// ir_tvbgone_screen.cpp
void IrTvBGoneScreen::hide() {
    if (completionHandlerId_ != 0) {
        EventBus::getInstance().unsubscribe(completionHandlerId_);
        completionHandlerId_ = 0;
    }
    m_active = false;
    m_blaster.deinit();  // frees m_irSend + releases the RMT channel
}
```

`IRsend::begin()` reserves an RMT channel on the configured pin; the
destructor of `IRsend` (in the `IRremoteESP8266` library) releases it.
There is no public teardown on `IRsend` beyond the destructor, so the
`delete` is the release mechanism. `init()` is already idempotent
(returns early if `m_irSend != nullptr`), so a next entry allocates
cleanly.

Reuse considered: the `TvBGoneBlaster` constructor + destructor pattern
could be reworked to hold `IRsend` by value instead of by pointer. Rejected
for this slice because `IRsend` wants a pin number at construction time
that differs per board, and the current lazy-`new`-in-`init` lets that
choice be made after target macros are available without a factory;
switching to value semantics would need a factory or a two-phase init,
off-theme for a hygiene slice.

Grep-pass verifier. After the three edits, a repo-wide grep for a
value-member pattern matching our LEDGER audit's callouts must return
no hits other than the fixes themselves:

- `grep -nE "^\s*SeenFilter\s+seenFilter_\s*;" src/` — no matches.
- `grep -nE "IRsend\*\s+m_irSend" src/modules/ir/tvbgone_blaster.h` — 1
  match (the member declaration, unchanged).

## Verification

- **Native unit tests (new):** `test/test_wardriving_bloom_lifetime/` and
  additional cases in `test_beacon_spam`, `test_probe_flood` where the
  harness already exists.
  - Bloom lifecycle: start → add key → verify seen → stop → next start
    does not see the previous key (bloom was reset); idle before any
    session cannot test "memory sampled" natively but the native test
    *can* assert the unique_ptr lifetime via a new public accessor
    `hasActiveBloom()` (test-only shim, device also uses it in `isSeen`
    as the fail-loud guard).
  - BeaconSpam / ProbeFlood: call `setCustomSSIDs` with N entries,
    `start()` + `stop()`, assert `ssidList.capacity() == 0`. A new
    getter `ssidListCapacity()` under `#ifdef UNIT_TEST` keeps the
    public API clean on device.

- **Full native suite:** `pio test -e native` stays ≥ 1477 + the new
  cases.

- **Device builds:** `pio run -e cardputer -j 2` and
  `pio run -e m5stick -j 2` link clean, serial per the parallel-build
  invariant.

- **Hardware smoke (next session):**
  1. Enter wardriving idle, immediately back out: free heap on return
     should be the same as before entering (no 6 KB resident bloom
     from an unlaunched session).
  2. Start a wardriving session, run 30 seconds, stop. Free heap on
     return should also be the same as pre-entry (allocation released
     on stop).
  3. Enter TV-B-Gone, start-stop-back-to-menu. Confirm
     `[INFO] IR: Blaster deinitialized (RMT released)` on serial and
     that re-entering TV-B-Gone works (RMT channel re-acquired).
  4. BeaconSpam + ProbeFlood: enter, start, stop, back-to-menu, enter
     another WiFi screen. Expected: no regression; the vector release
     is small-bytes and will only show in a long session.

## As built

Shipped as one commit alongside the slice doc. Three singletons touched
plus one screen caller, test shim getters added where needed:

- **`src/modules/wardriving/wardriving_manager.{h,cpp}`** — `seenFilter_`
  changed from `SeenFilter` value member to `std::unique_ptr<SeenFilter>`.
  `startSession()` allocates with `std::make_unique<SeenFilter>()` on
  first entry, re-uses + `clear()`s the slab on a subsequent entry if a
  prior path left the pointer non-null. `stopSession()` and
  `discardSession()` both call `seenFilter_.reset()` (release). The hot
  accessors `hasSeenBSSID` and `addNewNetwork` fail-loud (`LOG_E` +
  return) if the bloom is null (invariant: only reachable from an
  active-session code path). New public const
  `hasActiveBloom()` exposes the pointer state for tests and callers.
- **`src/modules/attack/beacon_spam.cpp`** + **`.h`** — `stop()` now
  calls `ssidList_.clear(); ssidList_.shrink_to_fit(); currentSsidIndex_ = 0;`
  so the vector slab returns to the heap. New `getSsidListSize()` /
  `getSsidListCapacity()` const getters pin the behaviour for native
  tests (and are useful diagnostic surface).
- **`src/modules/attack/probe_flood.cpp`** + **`.h`** — same three-line
  release in `stop()`, same two getters.
- **`src/modules/ir/tvbgone_blaster.{h,cpp}`** — new `deinit()` that
  calls `stop()` and then `delete m_irSend; m_irSend = nullptr;`.
  `init()` is already idempotent (returns early if `m_irSend != nullptr`),
  so a later entry re-acquires. Serial log emits
  `"Blaster deinitialized (RMT released)"` to make the release visible.
- **`src/ui/screens/ir_tvbgone_screen.cpp`** — `hide()` now calls
  `m_blaster.deinit()` instead of `m_blaster.stop()`.
- **`test/test_wardriving_bloom_lifetime/`** (new, 5 cases): bloom is
  null before any session, allocates on `startSession`, releases on
  `stopSession` and `discardSession`, and the next session does NOT
  remember the previous session's keys (proves the bloom slab was reset
  rather than carried over).
- **`test/test_beacon_spam/`** (+1 case): `setCustomSSIDs(10)` → `start` →
  `stop` → `getSsidListSize()` and `getSsidListCapacity()` are both 0.
- **`test/test_probe_flood/`** (+1 case): same shape.

Grep verification done at write time:
- `grep -nE "^\s*SeenFilter\s+seenFilter_\s*;" src/` — no matches (member
  is now `std::unique_ptr<SeenFilter>`).
- `grep -nE "IRsend\*\s+m_irSend" src/modules/ir/tvbgone_blaster.h` — 1
  match (member declaration, unchanged).

Verification: `pio test -e native` green at **1484/1484** (1477 + 7 new).
`pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` link clean,
serial per the parallel-build invariant.

**Out of scope (dropped at design time):** the audit also flagged
`HandshakeCapture::beaconData retains capacity after clear()`. Inspection
found `CapturedHandshake::reset()` (`handshake_capture.h:240-245`) does
`*this = CapturedHandshake()`, which destructs the vector and releases its
buffer. The `.clear()` the audit spotted is in `setBeacon` and is bounded
to 512 B per capture. No change needed.

Hardware smoke deferred to the next device session; the four scenarios
in `## Verification` are the gates.

LEDGER `[feature]` "Singleton hygiene bundle: WardrivingManager bloom +
BeaconSpam/ProbeFlood `ssidList_` + HandshakeCapture `beaconData` +
TvBGoneBlaster `m_irSend` (slice-0223, planned)" deleted in the same
commit. LEDGER `[deferred]` "`WardrivingManager` singleton release on
stop" (pre-slice line 237) also deleted — this slice **consolidates** it,
with the stricter shape (release the heap slab on stop, not just clear
its bits).
