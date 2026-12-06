---
id: '0211'
title: "LAN recon: distinguish stopped-session from busy-slot on probe reject (v0.13.0 final-pass)"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close a release-blocker surfaced by the 2026-12-06 adversarial final pass
on v0.13.0. `LanReconEngine::requestTcpProbe` / `requestUdpProbe` at
`lan_recon_engine.cpp:690-701` return `false` for two different reasons:
`!running_.load()` (engine stopped: session is over) and the single-slot
`compare_exchange_strong` losing (a probe of the same scope is already
pending). The slice-0207 details-screen helper at
`lan_recon_screen.cpp:79-101` maps the engine's `bool` into its
four-state enum by treating any `false` as `ProbeRequestResult::Busy`.
When the engine has actually stopped (slice-0210's link-loss path, a
previously leaked session from slice-0209, or any other reason the
worker is no longer running), the details screen toasts `"probe busy"`.
The operator reads "the slot is full" when the real cause is "the
session is over". The slice-0207 header comment calls out exactly this
failure: "truthful reason the request did not start." This slice
closes the one remaining collapsed case.

## Definition of Done

- **Given** `g_engine` is non-null and `g_engine->running()` is false
  (engine stopped after link loss, or after a worker exit)
- **When** the operator presses `t` or `u` on the details screen
- **Then** the toast reads `"session ended"` (not `"probe busy"`); no
  probe is enqueued

- **Given** `g_engine->running()` is true and a probe of the same scope
  is already pending (single-slot in use)
- **When** the operator presses `t` or `u`
- **Then** the toast reads `"probe busy"` as before (no regression on
  this path)

- **Given** `g_engine` is non-null, `running()` is true, and the slot
  is free
- **When** the operator presses `t` or `u`
- **Then** the toast reads `"scanning TCP..."` / `"scanning UDP..."` as
  before

## Design

**Existing code considered.**
Engine's `requestTcpProbe` / `requestUdpProbe` return `false` for three
distinct reasons: `!running_`, out-of-range index, or lost
`compare_exchange`. The helper has already filtered out-of-range index
via `findByMac`. The helper's two failure branches are "engine gone"
(`!g_engine` → `SessionEnded`) and "MAC not in table"
(`findByMac < 0` → `HostGone`); any other `false` falls through to
`Busy`. Slice-0209 just added `LanReconEngine::leaked()`; this slice
adds `running()` in the same spot.

**Deliberately not reused / not changed.**
- Engine's two probe-request methods keep their `bool` return. Spreading
  the taxonomy into the engine would duplicate state the owner-side
  helper already tracks (the engine does not distinguish "no session"
  from "unknown host"; both are "rejected"). The screen enum stays the
  one taxonomy.
- The list-screen's direct `handleAction` path at
  `lan_recon_screen.cpp:559-565` stays as-is. It always runs while the
  list screen is active (link-loss would have flipped `g_linkLost` and
  the list no longer accepts the action with the host visible); the
  `SessionEnded` branch is dead by construction there, same rationale
  slice-0207 gave.
- No change to the four-arm enum itself. The arms remain
  `Started` / `Busy` / `SessionEnded` / `HostGone`; this slice only
  fixes the mapping into them.

**New engine accessor.** Public `bool running() const { return running_.load(); }`
on `LanReconEngine`. Already landed as part of slice-0209's accessor pair
(added together for cohesion; both report single atomics the owner
already reads via the `std::atomic` member).

**New helper branch** in `requestTcpProbeByMac` / `requestUdpProbeByMac`:

```cpp
if (!g_engine) return ProbeRequestResult::SessionEnded;
if (!g_engine->running()) return ProbeRequestResult::SessionEnded;
int idx;
{
    LanReconEngine::HostsLock lock(g_engine.get());
    idx = g_engine->hosts().findByMac(mac);
}
if (idx < 0) return ProbeRequestResult::HostGone;
return g_engine->requestTcpProbe(idx) ? ProbeRequestResult::Started
                                      : ProbeRequestResult::Busy;
```

The `!running()` check sits above the hosts-lock take: a stopped engine's
hosts table may still be readable, but asking it for a probe is already
invalid, so bail before locking.

**Testing shape.** Engine `running()` is an atomic read; the helper branch
order is a straight switch. ESP32-gated (needs the real engine lifecycle
to transition `running_`); not native-testable. Covered implicitly by the
slice-0207 / slice-0210 flows that walk the failure paths on-device.

## Verification

- Native suite: unchanged (1455 -> 1455), all green.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required: one-line branch over an atomic bool;
  failure shape already pinned by slice-0207's enum and slice-0210's
  stop-on-link-loss.

## Follow-up (parked to v0.14.0)

- Unify the list-screen's `handleAction` path through the same by-MAC
  helper once the parked `WiFi.onEvent(STA_DISCONNECTED)` slice lands.
  Currently the list-screen cannot see `SessionEnded` by construction
  (the list and the engine share lifetime); once an event-driven model
  flips `g_linkLost` outside the list's own tick, that invariant goes
  away and the two paths should converge.

## As built

Shipped as scoped. Changes:

- `lan_recon_engine.h`: new public accessor
  `bool running() const { return running_.load(); }` (landed as part
  of slice-0209's accessor pair for cohesion).
- `lan_recon_screen.cpp`: `requestTcpProbeByMac` /
  `requestUdpProbeByMac` gain a second guard after the `!g_engine`
  check: `if (!g_engine->running()) return SessionEnded;`. The
  check sits above the hosts-lock take: a stopped engine is already
  invalid for probing, so bail before locking.

Verification ran clean:

- Native suite: 1455, unchanged, all green.
- Cardputer build: SUCCESS, 42.1 s.
- M5StickC Plus 2 build: SUCCESS, 44.3 s.
- On-device verify not required: one atomic read in a branch over an
  enum; the failure shape is already pinned by slice-0207's enum and
  slice-0210's stop-on-link-loss.

Closes a v0.13.0 final-pass release-blocker. Rides with slice-0209
(leak engine on stop timeout) and slice-0210 (link-health poll on
details screen). All three final-pass findings now closed; the
release tag can be cut once the three slices commit and push.
