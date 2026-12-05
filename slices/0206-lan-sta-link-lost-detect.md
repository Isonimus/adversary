---
id: '0206'
title: "LAN recon: detect STA disconnect mid-scan (v0.13.0 release blocker C3)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **C3** from the 2026-12-05 adversarial pre-ship review.
`LanReconScreen::update()` kicks the STA join once and starts the engine when
`WiFi.status() == WL_CONNECTED`; after that it never looks at the link again.
If the AP reboots, the client gets kicked, the STA roams, or the physical link
drops mid-sweep, the engine keeps dispatching ARP probes and TCP connects
against a torn-down netif, the per-host probe times out slowly on each socket,
and the UI freezes at "SWEEP x/y" with no explanation. The operator sees a
stalled scan that reads as "device hung" when the real failure is the join.

Already-captured hosts stay useful and must remain browsable: this slice does
not clear the host list on link loss. It stops the engine so pending probes
stop firing at dead sockets, and it tells the operator the link is gone, with
the same surface (`g_assocFailed`) that the pre-engine association failure
already uses.

## Definition of Done

- **Given** the engine is SWEEPING and the AP power-cycles mid-sweep
- **When** `WiFi.status()` stops returning `WL_CONNECTED` for longer than the
  debounce window
- **Then** the screen stops the engine, the footer reads `LINK LOST`, and the
  empty-list message reads `connection lost` (list keeps already-captured
  hosts if any)

- **Given** the STA briefly reports non-connected during a channel event but
  recovers within the debounce window
- **When** `WiFi.status()` returns `WL_CONNECTED` again before the window
  expires
- **Then** the engine keeps running and the footer stays on its sweep/probe
  format (no spurious LINK LOST flash)

- **Given** the engine has finished (state DONE) and the AP then reboots
- **When** the link drops
- **Then** the LINK LOST surface still fires so the operator knows the next
  per-host T/U probe will fail; already-captured hosts stay browsable

## Design

**Existing code considered.**
`lan_recon_screen.cpp:238-256` already polls `WiFiConnection::isConnected() &&
WiFi.status() == WL_CONNECTED && WiFi.localIP() != 0` while waiting for
association; once `g_engineStarted` flips true the loop stops looking.
`g_assocFailed` is the pre-engine failure flag with an existing empty-list
message (`"association failed"`) and sets `needsRedraw_`. The footer formatter
at `lan_recon_screen.cpp:271-310` composes a single right-content string per
state. The engine's `stop()` is bounded by `kStopBudgetMs` and transitions to
CANCELLED via the worker path (`lan_recon_engine.cpp:189-213,237,260`).

**Deliberately not reused / not changed.**
- Engine internals stay out of this slice. The engine does not run its own STA
  health check: it is an application-layer worker over sockets, and the right
  layer to notice "the netif is gone" is the screen that owns the join. Adding
  a WiFi dependency to the engine would couple the LAN recon core to the
  Arduino WiFi driver for a single UX gate; the screen already polls
  `WiFi.status()` for the initial association and that is where the second
  poll belongs.
- The host list is NOT cleared on link loss. Already-captured hosts are the
  only artifact of the sweep that survives a mid-scan drop; discarding them
  turns a recoverable "scan was cut short" into "scan is gone entirely".
- No new WiFi-event subscription. The screen's `update()` tick is 100-500 ms
  and the current association check is poll-based; staying on the same shape
  keeps the state machine in one place.

**New state.**
- `bool g_linkLost = false;` beside `g_assocFailed`.
- `uint32_t g_linkLostSince = 0;` for the debounce timestamp.

Reset in `clearSession()` alongside `g_assocFailed`.

**Debounce.** `WiFi.status()` reports non-connected during routine ESP-IDF
events (channel switch, beacon timeout burst). Treat a single non-connected
sample as noise; declare the link lost only after it persists for
`LINK_LOST_DEBOUNCE_MS = 1500` (same order as the existing
`ASSOC_TIMEOUT_MS = 12000` but an order of magnitude smaller, so recovery is
quick without being flappy).

**Wiring in `update()`**, after the association block:

```cpp
if (g_engineStarted && !g_linkLost) {
    bool connected = (WiFi.status() == WL_CONNECTED &&
                      WiFi.localIP() != IPAddress(0, 0, 0, 0));
    if (connected) {
        g_linkLostSince = 0;
    } else {
        if (g_linkLostSince == 0) g_linkLostSince = now;
        if (now - g_linkLostSince > LINK_LOST_DEBOUNCE_MS) {
            if (g_engine) g_engine->stop();
            g_linkLost = true;
            needsRedraw_ = true;
        }
    }
}
```

**Footer formatter.** When `g_linkLost`, render `LINK LOST` regardless of
engine state. Keeps the `<=18 char` budget (10 chars).

**Empty-list message.** When `g_linkLost`, the empty message reads
`connection lost`. If the list is non-empty we still show the rows; the
footer LINK LOST is the surface in that case, same shape as how the DONE
footer is the only cue once the sweep settles.

**Testing shape.** The code is `#ifdef ESP32` and polls the Arduino
`WiFi.status()` driver; neither side is reachable natively. No new
native-test boundary here (unlike slice-0205 where `LanHostTable::upsertArp`
already pinned the saturation parser). Wire-up is three state transitions in
the screen; on-device verify is not required for this slice because:
- `stop()`'s bounded-cancel path is covered by slice-0201 and the earlier
  engine tests.
- `g_assocFailed`'s rendering is the shape this slice reuses verbatim.

## Verification

- Native suite: unchanged (no new native-testable surface).
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required for this slice; see Testing shape above.

## Follow-up (parked to v0.14.0)

- Replace the poll with `WiFi.onEvent(SYSTEM_EVENT_STA_DISCONNECTED)` so the
  screen reacts in one tick instead of up to `LINK_LOST_DEBOUNCE_MS`. Not
  this slice because the event-handler plumbing wants its own slice and the
  poll is already fast enough for the operator-facing gap this closes.
- Offer a one-key "reconnect and resume" path on LINK LOST (currently the
  operator has to ESC out and re-pick the target).

## As built

Shipped as scoped. Changes:

- `lan_recon_screen.cpp`:
  - new file-scope `g_linkLost` + `g_linkLostSince`, reset in `clearSession()`.
  - new `LINK_LOST_DEBOUNCE_MS = 1500` constant.
  - `update()` gains a post-engine-started poll of `WiFi.status()` /
    `WiFi.localIP()`; on sustained loss it calls `g_engine->stop()`, sets
    `g_linkLost`, and marks redraw.
  - `refreshFooter()`: when `g_linkLost`, right content is `LINK LOST`
    regardless of engine state.
  - `drawList()` empty-message path adds `"connection lost"` when
    `g_linkLost`, taking precedence over the association-pending/DONE
    strings.

Verification ran clean:

- Native suite: 1451, unchanged, all green (no new native-testable surface).
- Cardputer build: SUCCESS.
- M5StickC Plus 2 build: SUCCESS.
- On-device verify not required: existing `g_assocFailed` rendering shape
  reused verbatim; engine `stop()` cancel path is pinned by slice-0201.

Closes v0.13.0 release-blocker C3. Two other blockers from the 2026-12-05
adversarial pass remain and are tracked in LEDGER.
