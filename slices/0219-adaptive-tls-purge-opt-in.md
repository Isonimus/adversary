---
id: '0219'
title: "SystemManager: make adaptive TLS canvas purge opt-in, stop poisoning BLE screens"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Fix the "BLE Spam renders the menu, not the attack UI" regression
observed 2026-12-06 during slice-0217 smoke (LEDGER `[bug]`). The
attack loop runs correctly, but the UI stays frozen on whatever was
last drawn because the canvas was purged out from under it.

Root cause: commit `3099867 fix(karma): unbreak post-Karma TLS sync
via adaptive canvas purge` added an auto-override to
`SystemManager::prepareForMemoryIntensiveTask`: when a caller asks to
keep the canvas (`purgeCanvas=false`) but the largest contiguous free
block has fallen below `heap_policy::TLS_CONTIG_PURGE_FLOOR` (30 KB),
the function purges the canvas anyway "for TLS" and logs
`SYSTEM: Largest block <N> < 30000 - forcing canvas purge for TLS`.
That branch is correct for its original trigger (Karma -> TLS sync,
~80 KB free but largest block ~19 KB), but it fires on ANY caller
passing `purgeCanvas=false`, not just TLS flows.

The three BLE screens (`ble_spam`, `ble_tracker`, `ble_scanner`) each
pass `purgeCanvas=false` because they draw to the canvas. After a
wardriving session (which leaves heap fragmented much like Karma
did), entering any of them trips the adaptive purge, the canvas is
freed, and the attack loop runs blind. The operator sees the menu.

Design-layer fix: respect `purgeCanvas=false` absolutely at this
function. Move the adaptive TLS behaviour behind a third
opt-in parameter `adaptiveTlsPurge=false`. The one true consumer of
the adaptive path (pwncrack refresh at `captures_screen.cpp:282`)
opts in explicitly; the three BLE screens stay unchanged and now
get the "keep canvas" contract they already ask for.

## Definition of Done

- **Given** the operator runs a wardriving BOTH-mode session, exits
  to carousel (heap fragmented, largest block < 30 KB)
- **When** they enter BLE Spam
- **Then** the BLE logo + animation renders as in v0.12.0; no
  `SYSTEM: Largest block <N> < 30000 - forcing canvas purge for TLS`
  line appears in serial on BLE Spam entry

- **Given** the operator runs a Karma session (heap fragments to
  ~19 KB largest block), exits, enters Captures and triggers a
  pwncrack cracked-result refresh (the adaptive-purge use case)
- **When** `prepareForMemoryIntensiveTask(purgeCanvas=false,
  keepWifiUp=false, adaptiveTlsPurge=true)` is called
- **Then** the adaptive purge still fires (log line present), the
  TLS handshake succeeds, and the canvas is restored on the
  subsequent `restoreFromMemoryIntensiveTask()` call

- **Given** any other caller passing `purgeCanvas=false` without
  opting into the adaptive purge
- **When** heap is under the floor
- **Then** the canvas stays resident, the operator-visible UI keeps
  drawing, and the caller gets the heap state it asked for (no
  silent "we'll just purge anyway for TLS")

## Design

Two edits.

**1. `SystemManager::prepareForMemoryIntensiveTask` gains an
`adaptiveTlsPurge` opt-in.** Signature:

```cpp
void prepareForMemoryIntensiveTask(bool purgeCanvas = true,
                                   bool keepWifiUp = false,
                                   bool adaptiveTlsPurge = false);
```

Body: the existing adaptive branch is gated on the new flag so only
callers that explicitly opt in see the auto-purge.

```cpp
if (!purgeCanvas && !m_canvasPurged && adaptiveTlsPurge) {
    size_t largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (largest < heap_policy::TLS_CONTIG_PURGE_FLOOR) {
        LOG_W("SYSTEM", "Largest block %u < %u - forcing canvas purge for TLS",
              (unsigned int)largest,
              (unsigned int)heap_policy::TLS_CONTIG_PURGE_FLOOR);
        purgeCanvas = true;
    }
}
```

Default `false` is the safer new behaviour: any caller that didn't
know about the flag gets strict respect for its `purgeCanvas`
setting. The one caller that depends on the adaptive path is updated
explicitly.

**2. `captures_screen.cpp:282` (pwncrack refresh) opts in.** The
only callsite that relies on the Karma -> TLS adaptive rescue. The
block's own comment at `captures_screen.cpp:275-282` documents the
"not purging; TLS gate bails with a toast if heap is tight" intent,
which is exactly the case the adaptive purge lifts into a working
sync instead of a failed one.

```cpp
SystemManager::getInstance().prepareForMemoryIntensiveTask(
    /*purgeCanvas=*/false,
    /*keepWifiUp=*/false,
    /*adaptiveTlsPurge=*/true);
```

The other two TLS callsites (`captures_screen.cpp:183` bulk sync,
`:343` wigle) already pass `purgeCanvas=true` or the default `true`,
so they purge unconditionally and never reach the adaptive branch.
Nothing to change there.

Reuse considered:
- A separate `prepareForTlsOp()` helper vs an opt-in flag was
  considered. Rejected: the overlap with `prepareForMemoryIntensiveTask`
  is ~95% and the only real difference is the adaptive branch;
  splitting would invite drift. The flag keeps the single code path
  and makes the intent explicit at the one callsite that cares.
- An enum (`TaskKind::TLS` vs `BLE_RADIO`) was considered. Rejected
  for now: the function already takes two bools and a third flag is
  smaller than threading an enum through. Rule-of-three applies if a
  future caller wants a different behaviour-opt-in.

Native build: `SystemManager::prepareForMemoryIntensiveTask` is
ESP32-only (guarded at the call sites); the native suite does not
exercise this path. No test changes.

## Verification

- `pio test -e native` green at 1455/1455 unchanged.
- Both device builds link clean (`pio run -e cardputer -j 2`,
  `pio run -e m5stick -j 2`, serial).
- On-device smoke (next hardware session):
  - Run wardriving BOTH-mode for ~30 s, exit to carousel, enter
    BLE Spam. Expect the BLE logo + animation to render; NO
    `SYSTEM: Largest block ... - forcing canvas purge for TLS`
    line on BLE Spam entry.
  - Same with BLE Tracker and BLE Scanner: canvas-backed UI
    renders normally, no spurious purge line.
  - Still-working case: run Karma for 5+ cycles (fragments heap),
    exit, open Captures, trigger a pwncrack refresh. Expect the
    adaptive purge line to fire now (opt-in explicit), TLS handshake
    to succeed, canvas restored after.

## As built

Shipped as one commit alongside the slice doc. Two edits:

- **`SystemManager::prepareForMemoryIntensiveTask`** gains a third
  parameter `bool adaptiveTlsPurge = false`. The adaptive branch
  that forces a canvas purge when the largest contiguous block is
  below `heap_policy::TLS_CONTIG_PURGE_FLOOR` now runs only when the
  caller opts in. Everything else (BLE screens, bulk sync, wigle,
  system-level prepares) keeps the `purgeCanvas` contract it asked
  for. Signature + call-site comment updated in both the header and
  the implementation.
- **`captures_screen.cpp:282`** (pwncrack cracked-results refresh)
  opts in explicitly with
  `prepareForMemoryIntensiveTask(false, false, /*adaptiveTlsPurge=*/true)`.
  The other two TLS callsites (`:183` bulk sync and `:343` wigle)
  already pass `purgeCanvas=true` or default-true, so they purge
  unconditionally and never reach the adaptive branch; no change
  needed.

LEDGER v0.14.0 `[bug]` "BLE Spam attack screen renders the menu, not
the attack UI" deleted in the same commit (close by deletion). The
root cause (adaptive purge firing on any `purgeCanvas=false` caller)
applied equally to BLE Tracker and BLE Scanner; both inherit the fix.

Verification: native 1455/1455 unchanged; both device builds link
clean. On-device confirmation deferred to the next hardware session
with the smoke scenarios named above.

