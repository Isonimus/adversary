---
id: '0210'
title: "LAN recon: keep polling link health while on the details screen (v0.13.0 final-pass)"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close a release-blocker surfaced by the 2026-12-06 adversarial final pass
on v0.13.0. Slice-0206 added a `WiFi.status()` poll to
`LanReconScreen::update()` so a mid-sweep STA disconnect surfaces as
`"LINK LOST"` in the footer and `"connection lost"` in the list. The
poll is gated on `if (!active_) return;` at `lan_recon_screen.cpp:260`;
during a drill-down into `LanHostDetailsScreen`, `LanReconScreen` is not
active and the poll does not fire. For the entire time the operator is
inspecting a host, the link is unchecked: if the AP reboots during that
window, the details screen's `t` / `u` handlers call
`requestTcpProbeByMac` against an engine that still thinks it is
running, the probe times out silently on a dead socket, and the details
screen reports `"(no open ports)"` as if it genuinely scanned. The
"scanning TCP..." toast is a fail-loud violation of its own: it
promises a scan that cannot complete.

This slice makes link-health detection cover both screens so the
"LINK LOST" invariant from slice-0206 holds across drill-down.

## Definition of Done

- **Given** the engine is running, the operator has drilled into
  `LanHostDetailsScreen`, and the AP power-cycles mid-inspection
- **When** the debounce window expires while the details screen is on
  top
- **Then** the engine is stopped, `g_linkLost` is set, and the next
  `t` / `u` press surfaces `"session ended"` (via the slice-0211 enum
  fix) or back-on-list the footer reads `"LINK LOST"`

- **Given** the operator is on the details screen and the link is OK
- **When** the operator presses `t` to re-run the TCP probe
- **Then** the probe runs as before (no regression on the common path)

- **Given** a brief non-connected blip on the details screen that
  recovers within `LINK_LOST_DEBOUNCE_MS`
- **When** the details screen is on top
- **Then** no false LINK LOST state is set; the debounce behaves the
  same as on the list screen

## Design

**Existing code considered.**
Slice-0206's poll lives at `lan_recon_screen.cpp:295-313` inside
`LanReconScreen::update()`. All the state it touches
(`g_engine`, `g_engineStarted`, `g_linkLost`, `g_linkLostSince`,
`LINK_LOST_DEBOUNCE_MS`) is in the file's anonymous namespace so the
poll is already screen-static. `LanHostDetailsScreen::update()` exists
and ticks at the normal UI cadence; the screen manager drives only the
active screen (`screen_manager.cpp:123-125`).

**Deliberately not reused / not changed.**
- No event subscription. Slice-0206 explicitly parked the
  `WiFi.onEvent(STA_DISCONNECTED)` path to v0.14.0 because the
  event-handler plumbing wants its own slice. The poll is already fast
  enough once it actually runs; this slice just makes sure it runs.
- No engine-internal link check. The engine stays a socket-level
  worker as in slice-0206's rationale.
- No sharing of `g_linkLostSince` with other screens that do not own
  the LAN recon session. The poll stays scoped to the two screens that
  are part of the same session flow (list, details).

**New shape.** Extract the poll body into a public static on
`LanReconScreen`:

```cpp
// lan_recon_screen.h
static void pollLinkHealth(uint32_t now_ms);
```

Body (identical to the inline block):

```cpp
void LanReconScreen::pollLinkHealth(uint32_t now_ms) {
#ifdef ESP32
    if (!g_engineStarted || g_linkLost) return;
    bool connected = (WiFi.status() == WL_CONNECTED &&
                      WiFi.localIP() != IPAddress(0, 0, 0, 0));
    if (connected) {
        g_linkLostSince = 0;
        return;
    }
    if (g_linkLostSince == 0) g_linkLostSince = now_ms;
    if (now_ms - g_linkLostSince > LINK_LOST_DEBOUNCE_MS) {
        if (g_engine) g_engine->stop();
        g_linkLost = true;
    }
#else
    (void)now_ms;
#endif
}
```

Note the drop of `needsRedraw_ = true`: the list screen sets that after
the call (it still redraws on link loss); the details screen does not
need to redraw itself on link loss (its own fields are still valid),
and the toast on the next `t` / `u` will be the surface. If the
operator backs out to the list after a link-loss while on details, the
list's own `update()` will see `g_linkLost` already true and skip the
poll block (the `!g_linkLost` guard is preserved), and `refreshFooter`
will render `"LINK LOST"` from slice-0206.

**Call sites.**
- `LanReconScreen::update()` replaces its inline poll block with
  `pollLinkHealth(now); if (g_linkLost) needsRedraw_ = true;`.
- `LanHostDetailsScreen::update()` gains `pollLinkHealth(millis());`
  near the top (under `#ifdef ESP32`), with no redraw: details snapshot
  stays rendered; the operator notices via toast on next action or via
  the list footer on back.

**Testing shape.** As with slice-0206, the poll is ESP32-gated and
WiFi-driver-bound; not natively testable. The extraction preserves the
exact branch logic of slice-0206, which was itself shipped without a
native test on the same grounds. No new native cases; verification is
builds green on both targets.

## Verification

- Native suite: unchanged (1455 -> 1455), all green.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required: extraction is a straight lift of the
  slice-0206 block into a static method; the second call site does the
  same work the first one already does.

## Follow-up (parked to v0.14.0)

- `WiFi.onEvent(STA_DISCONNECTED)` subscription still parked (same
  reason as slice-0206); once wired, it replaces both callers of
  `pollLinkHealth`.
- Details screen could show its own ephemeral `"LINK LOST"` toast once
  when the poll trips while it is on top, so the operator learns the
  state without having to press `t`.

## As built

Shipped as scoped. Changes:

- `lan_recon_screen.h`: new public static
  `static void pollLinkHealth(uint32_t now_ms);`.
- `lan_recon_screen.cpp`: slice-0206 poll block moved verbatim into
  the new static; `LanReconScreen::update()` replaces the inline
  block with `pollLinkHealth(now); if (g_linkLost) needsRedraw_ = true;`.
- `lan_host_details_screen.h`: `update()` override is no longer an
  inline no-op.
- `lan_host_details_screen.cpp`: new `update()` body calls
  `LanReconScreen::pollLinkHealth(millis())` under `#ifdef ESP32`
  with no redraw of its own.

Verification ran clean:

- Native suite: 1455, unchanged, all green.
- Cardputer build: SUCCESS, 42.1 s.
- M5StickC Plus 2 build: SUCCESS, 44.3 s.
- On-device verify not required: a straight extraction of the
  slice-0206 block to a static method; the second caller does the
  same work the first one already does.

Closes a v0.13.0 final-pass release-blocker. Rides with slice-0209
(leak engine on stop timeout) and slice-0211 (probe reject enum
distinguishes stopped-session).
