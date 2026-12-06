---
id: '0207'
title: "LAN recon: details-screen probe toasts tell the truth (v0.13.0 release blocker C4)"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **C4** from the 2026-12-05 adversarial pre-ship review.
`LanReconScreen::requestTcpProbeByMac` / `requestUdpProbeByMac` are declared
`void` and drop the inner `requestTcpProbe` / `requestUdpProbe` return bool
on the floor. The host-details screen's `t`/`u` handlers unconditionally
toast `"scanning TCP..."` / `"scanning UDP..."` whether the request was
accepted, the single-slot was busy, the MAC is no longer in the host table,
or the engine session is already gone. The operator reads "scanning" when
nothing is scanning: a fail-loud violation (CLAUDE.md §3) that turns a
silenced reject into "the scan hung" ten seconds later when no result
arrives.

The list-screen's `S`/`U` menu already distinguishes accept from busy with
"probe busy" (`lan_recon_screen.cpp:559-565`). This slice brings the details
screen up to that bar and adds the two rejection modes the list-screen does
not need to handle (the list rebuilds from the engine each frame, so it
cannot look at a stale MAC or a dead session).

## Definition of Done

- **Given** the details screen is open and the engine accepts a probe request
- **When** the operator presses `t` or `u`
- **Then** the toast reads `"scanning TCP..."` / `"scanning UDP..."` as before

- **Given** the details screen is open and a probe of the matching protocol
  is already in flight
- **When** the operator presses `t` or `u`
- **Then** the toast reads `"probe busy"` and no second probe is enqueued

- **Given** the details screen is open and the LAN recon session has been
  torn down (`g_engine` is null)
- **When** the operator presses `t` or `u`
- **Then** the toast reads `"session ended"` and nothing is enqueued

- **Given** the details screen is open and the host's MAC is no longer in
  the engine's host table (session restarted, host removed from session)
- **When** the operator presses `t` or `u`
- **Then** the toast reads `"host gone"` and nothing is enqueued

## Design

**Existing code considered.**
`LanReconScreen::handleAction` already pins the accept/busy distinction for
the list-screen at `lan_recon_screen.cpp:559-565`: it calls
`g_engine->requestTcpProbe(idx)` / `requestUdpProbe(idx)`, reads the bool,
and toasts `"probe busy"` on false. `LanReconEngine::requestTcpProbe` at
`lan_recon_engine.cpp:690-702` returns false in three cases: engine not
running, index out of range, or the single-slot `compare_exchange_strong`
lost. The by-MAC helpers at `lan_recon_screen.cpp:75-94` wrap a MAC-to-index
lookup under `HostsLock` around the same engine calls, and drop the engine
return value.

**Deliberately not reused / not changed.**
- The engine's two probe-request methods stay as-is. Adding richer return
  codes to the engine would spread the taxonomy across the boundary that
  the engine does not own: the engine only knows "accepted" vs "rejected".
  Whether the rejection was "no session" or "unknown host" is screen-layer
  knowledge (does `g_engine` exist? did `findByMac` hit?), so the taxonomy
  lives in the screen helper.
- The list-screen's `handleAction` path stays with its direct engine calls
  and its two-state `"scanning X..."` / `"probe busy"` toasts. The list
  rebuilds its visible index from the engine every frame; it cannot see a
  dead session (the screen would have already popped) and cannot look at a
  MAC not in the table (the row would not be drawn). Rewriting it through
  the by-MAC helper would add an engine-ptr-null branch that is dead by
  construction.
- No new toast surface. Reuses the existing `ToastManager::show` path the
  list-screen already uses.

**New shape.** A four-state enum in `lan_recon_screen.h`:

```cpp
enum class ProbeRequestResult : uint8_t {
    Started,       // request was enqueued, show "scanning X..."
    Busy,          // single-slot already holds a pending index
    SessionEnded,  // g_engine is null; details screen outlived the session
    HostGone,      // engine is live but the MAC is not in the host table
};
```

The two by-MAC helpers return it instead of `void`:

```cpp
static ProbeRequestResult requestTcpProbeByMac(const uint8_t mac[6]);
static ProbeRequestResult requestUdpProbeByMac(const uint8_t mac[6]);
```

Helper body (identical shape for both protocols):

```cpp
if (!g_engine) return ProbeRequestResult::SessionEnded;
int idx;
{
    LanReconEngine::HostsLock lock(g_engine.get());
    idx = g_engine->hosts().findByMac(mac);
}
if (idx < 0) return ProbeRequestResult::HostGone;
return g_engine->requestTcpProbe(idx) ? ProbeRequestResult::Started
                                      : ProbeRequestResult::Busy;
```

(Index released before the engine call because `requestTcpProbe` itself
revalidates `index < hosts_.size()` under its own atomics and does not need
the hosts lock held; keeping the lock across the atomic compare-exchange
would be gratuitous.)

**Details-screen wiring** at `lan_host_details_screen.cpp:220-230`:

```cpp
case 't': case 'T': {
    const auto r = LanReconScreen::requestTcpProbeByMac(host_.mac);
    const char* msg = nullptr;
    switch (r) {
        case ProbeRequestResult::Started:      msg = "scanning TCP..."; break;
        case ProbeRequestResult::Busy:         msg = "probe busy";      break;
        case ProbeRequestResult::SessionEnded: msg = "session ended";   break;
        case ProbeRequestResult::HostGone:     msg = "host gone";       break;
    }
    ToastManager::getInstance().show(msg);
    return true;
}
```

Same shape for `u`/`U` with "scanning UDP...". Both branches now reflect
what actually happened at the engine boundary.

**Toast strings.** `"probe busy"` reuses the list-screen's verbatim string.
`"session ended"` and `"host gone"` are new. All three stay inside the
toast's single-line budget. English only, no em dashes, no magic values.

**Testing shape.** The helper body is ESP32-gated (touches `g_engine`,
`LanReconEngine::HostsLock`, Arduino WiFi stack indirectly through the
engine's lifecycle). The engine's `requestTcpProbe` returning false under
compare-exchange contention is already covered by its own single-slot
semantics (pure atomics; pinned by the engine tests). The enum-mapping in
the details screen is a straight switch with no branches to pin natively.
No new native cases; verification is the Cardputer + M5Stick builds stay
green.

## Verification

- Native suite: unchanged (1451 -> 1451), all green.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required: the engine single-slot semantics are
  pinned by existing engine tests; the by-MAC helper is a straight wrap
  around `findByMac` + `requestTcpProbe`; the details screen wiring is a
  four-arm switch with named enumerators.

## Follow-up (parked to v0.14.0)

- Unify the list-screen's `handleAction` path through the same by-MAC
  helper so there is one accept/busy site. Not this slice because the
  list-screen uses the index it already has in hand (cheaper than a
  MAC round-trip) and the "session ended" / "host gone" branches are
  dead by construction for it.
- A richer status line in the details view (last-probe-outcome stamp)
  instead of transient toasts, so a scrolled-away `"probe busy"` is
  not lost.

## As built

Shipped as scoped. Changes:

- `lan_recon_screen.h`: new nested `enum class ProbeRequestResult : uint8_t`
  (`Started` / `Busy` / `SessionEnded` / `HostGone`); `requestTcpProbeByMac`
  and `requestUdpProbeByMac` return it instead of `void`.
- `lan_recon_screen.cpp`: helper bodies branch on `!g_engine`
  (`SessionEnded`) then `findByMac < 0` (`HostGone`) then the engine's
  single-slot bool (`Started` / `Busy`). Hosts lock is released before the
  engine call because the engine's probe-request already revalidates the
  index under its own atomics.
- `lan_host_details_screen.cpp`: `t`/`u` handlers switch on the returned
  enum and toast `"scanning TCP..."` / `"scanning UDP..."` / `"probe busy"`
  / `"session ended"` / `"host gone"` respectively. Both arms wrapped in
  braced case blocks to scope the local `r` and `msg`.
- List-screen `handleAction` path unchanged (dead by construction for the
  two new branches; parked as v0.14.0 unification).

Verification ran clean:

- Native suite: 1451, unchanged, all green (no new native-testable surface).
- Cardputer build: SUCCESS, 40.1 s.
- M5StickC Plus 2 build: SUCCESS, 37.5 s.
- On-device verify not required: engine single-slot semantics pinned by
  existing engine tests; helper + details wiring are a straight switch
  over an enum.

Closes v0.13.0 release-blocker C4. One other blocker (C5, whitelist load
failure silently overwritten) from the 2026-12-05 adversarial pass remains
and is tracked in LEDGER.
