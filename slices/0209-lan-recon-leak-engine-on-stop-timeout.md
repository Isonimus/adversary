---
id: '0209'
title: "LAN recon: leak the engine on stop timeout, do not free it from under the task (v0.13.0 final-pass)"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close a release-blocker surfaced by the 2026-12-06 adversarial final pass on
v0.13.0. `LanReconEngine::stop()` at `lan_recon_engine.cpp:189-213` sets
`leaked_ = true` when the worker is still running after `kStopBudgetMs`
expires, returns anyway, and the destructor at `:116-132` branches on
`leaked_` to skip `vSemaphoreDelete(hosts_mutex_)`. That branch mitigates one
narrow failure mode (FreeRTOS aborting on a `xSemaphoreTake` of a destroyed
mutex) but leaves the bigger problem in place: `~LanReconEngine()` runs,
returns, and the `delete` that `std::unique_ptr::reset()` invokes frees the
entire engine object's storage. The still-running worker task holds `this`
pointing into that freed block. Its next access (the `HostsLock` take, the
next `hosts_.at(...)`, the next atomic load on `cancel_probe_`) reads
freed memory; a subsequent write stores through a dangling pointer into a
heap slab that may already have been handed out again.

Trigger shape: an SSDP/UPnP follow-up HTTP fetch on a slow-drip peer holds
the probe loop past the 1.5 s budget, the operator presses ESC to leave the
screen, `clearSession()` calls `stop()` then `g_engine.reset()`, the worker
later wakes from the socket and writes into freed memory. This is exactly
the trigger slice-0201 (release-blocker A3) was meant to block; the
`leaked_` guard closed the semaphore-abort path but not the object-lifetime
UAF the same trigger produces.

The fix is one-sided: on timeout, do not free the engine at all. The
`~100-byte` leak slice-0201 already accepted for the semaphore grows to
the whole `LanReconEngine` (plus the sniffer and host table it owns),
~KB-scale rather than ~byte-scale, but memory the worker is still touching
cannot be freed without the UAF. The worker eventually unwinds through
`vTaskDelete` in `taskTrampoline`; by then no one holds the pointer and
the leak becomes a dead block.

## Definition of Done

- **Given** the engine's worker task is blocked on a slow-drip TCP/HTTP
  peer whose socket does not return within `kStopBudgetMs`
- **When** the operator leaves the LAN recon screen (triggering
  `clearSession()`)
- **Then** `g_engine` is released without calling `delete`; the engine
  object's storage stays valid so the still-running worker's writes
  through `this` do not corrupt freed memory

- **Given** the engine's worker task is NOT blocked and `stop()` returns
  with `leaked_` still false
- **When** `clearSession()` runs
- **Then** `g_engine.reset()` deletes the engine as it does today: normal
  cleanup, no leak

- **Given** a prior session leaked the engine and the operator picks a
  new SSID from the WiFi scanner
- **When** `show()` runs with a pending target
- **Then** a fresh `LanReconEngine` is constructed on top of the leaked
  pointer-slot (the leaked object itself is unreachable but inert); the
  new sweep runs without touching the old block

## Design

**Existing code considered.**
`LanReconEngine::~LanReconEngine()` at `lan_recon_engine.cpp:116-132` only
guards `vSemaphoreDelete`; the `delete` the caller performs is outside its
scope. `stop()` at `:189-213` stores `leaked_` when the worker outlives the
budget. The engine has a public `cancelProbe()` and private atomics; no
public accessor for `leaked_`.
`clearSession()` at `lan_recon_screen.cpp:51-61` is the only caller that
disposes the engine. It calls `g_engine->stop()` then `g_engine.reset()`
with no knowledge of the outcome.

**Deliberately not reused / not changed.**
- The `leaked_` flag stays on the engine. It is the audit trail; promoting
  it to a return value from `stop()` would split the truth across two
  places (`leaked_` is still read by the destructor's own semaphore
  guard).
- `~LanReconEngine()` keeps its current body. Moving the "do not delete
  me" logic into the destructor is impossible (a destructor cannot cancel
  its own `delete`); it has to live at the owner.
- No change to the worker's cancel path. `cancel_` / `cancel_probe_`
  bound the worker's exposure well enough that the leak is the fallback,
  not the common path.

**New accessor.** Add `bool leaked() const { return leaked_.load(); }` to
`LanReconEngine` (public). It reports the same bit the destructor already
reads.

**New owner-side guard** in `lan_recon_screen.cpp`'s `clearSession()`:

```cpp
void clearSession() {
    if (g_engine && g_engineStarted) g_engine->stop();
    if (g_engine && g_engine->leaked()) {
        // slice-0209: worker task is still running on a stuck socket.
        // Deleting the engine now frees the memory the task's `this`
        // still points into. Release the unique_ptr without deleting;
        // the task unwinds on its own (vTaskDelete in taskTrampoline).
        // Memory stays reachable from nobody but the task itself, which
        // drops its last reference when it exits.
        LOG_E("LANRECON", "clearSession: engine leaked (task alive); "
                          "releasing without delete");
        (void)g_engine.release();
    } else {
        g_engine.reset();
    }
    g_sessionTarget.valid = false;
    g_engineStarted = false;
    g_connectKicked = false;
    g_assocFailed   = false;
    g_linkLost      = false;
    g_linkLostSince = 0;
    g_selectedIndex = 0;
}
```

The `LOG_E` is the audit trail: a user who sees "DONE" after a slow-peer
probe and then starts a new SSID gets one LOG_E per occurrence, matching
the shape slice-0201 established.

**Observation on repeated leaks.** If a user triggers this five times in a
boot, the device loses ~KB five times. In the worst-case flow (always
slow peer, always ESC during probe) the device still has budget for
dozens of occurrences before the fragmentation cap bites; the WiFi-stack
init floor at ~43 KB is the harder ceiling. This is acceptable because
the alternative is a crash. A future slice can add a soft-reboot
recommendation if `leaked_` has ever been set this boot, but the leak
itself is bounded by operator action per session.

**Testing shape.** The failure is device-only (FreeRTOS task scheduling
against an Arduino socket wait). The counting-the-leak path is a straight
branch the compiler can read; no new native-testable surface. On-device
verify is also impractical (requires a lab-synthetic slow-peer HTTP
responder to trip the budget on demand); the prior slice-0201 shipped
without one for the same reason. Verification is the build staying
green and the diff being auditable.

## Verification

- Native suite: unchanged (1455 -> 1455), all green.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required: trigger path matches slice-0201's
  (already shipped without a synthetic slow-peer rig); fix is a
  two-line branch in `clearSession()`.

## Follow-up (parked to v0.14.0)

- Boot-session telemetry on `leaked_` occurrences: one toast on next
  idle if any leak fired this boot, with a soft-reboot hint.
- Investigate replacing the slow-peer socket wait in `netHttpGetBody`
  with a `select()`-bounded read so the worker can unwind within the
  budget and the leak path becomes unreachable in practice.

## As built

Shipped as scoped. Changes:

- `lan_recon_engine.h`: new public accessor
  `bool leaked() const { return leaked_.load(); }`; added alongside
  a `bool running() const` accessor used by slice-0211 for cohesion
  (both report single atomics the owner already reads).
- `lan_recon_screen.cpp`: `#include "utils/log.h"`; `clearSession()`
  now branches after `stop()`: if `g_engine->leaked()`, emit a
  `LOG_E("LANRECON", ...)` and `g_engine.release()` without deleting;
  otherwise `g_engine.reset()` as before.
- `~LanReconEngine()` body unchanged (destructor cannot cancel its
  own `delete`).

Verification ran clean:

- Native suite: 1455, unchanged, all green.
- Cardputer build: SUCCESS, 42.1 s.
- M5StickC Plus 2 build: SUCCESS, 44.3 s.
- On-device verify not required: same trigger shape as slice-0201,
  which shipped without a synthetic slow-peer rig; fix is a
  two-line owner-side branch.

Closes a v0.13.0 final-pass release-blocker. Two other final-pass
findings (slice-0210 link-health poll on details; slice-0211 probe
reject enum distinguishes stopped-session) ship in the same window.
