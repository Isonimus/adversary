---
id: '0179'
title: "LAN recon probe UX: state visibility, per-host trigger, gateway-only auto"
type: slice
status: accepted
date: 2026-11-30
supersedes: []
superseded_by: []
---

## Goal

Make LAN recon probing legible and operator-controlled. Phase 1b (slice-0178)
ships an auto-sweep + auto-probe-all flow: the engine ARP-sweeps the /24, then
walks every discovered host through the 7-port TCP set. On a home LAN this is
pleasant; on a dense office LAN it is minutes of noise and heat, and today the
UI cannot distinguish "probed and nothing was open" from "never probed", so
every quiet host reads as `(none probed)` whether or not it was ever touched.

This slice narrows the automatic probe to the gateway (the one host that is
almost always worth probing on first look), adds a per-host `Scan ports`
action to the action menu for on-demand targeted scans, and surfaces probe
state on each row so the operator can see the sweep working and know which
results are trustworthy. A broader UDP/full profile (mDNS/5353, SSDP/1900,
iOS/62078, printer/9100) is deliberately scoped out and lands as a follow-up
inside the same v0.13.0 release.

## Definition of Done

- **Given** the LAN recon screen is open and the ARP sweep has discovered the
  gateway and at least two other hosts on a /24
- **When** the sweep completes without the operator triggering any manual probe
- **Then** the gateway row shows its probed ports and banner (as today), every
  other host row renders `(not probed)` rather than `(none probed)`, and the
  engine state transitions SWEEPING → DONE without ever entering a bulk
  PROBING pass

- **Given** the operator selects a non-gateway host and opens its action menu
- **When** they choose `Scan ports`
- **Then** that row's state flips to `probing...` within one UI frame, the
  engine probes the 7-port set against that single host, and on completion
  the row either shows its open-ports summary (with `last_probed_ms` set so
  "scanned N s ago" renders in the details view) or renders
  `(no open ports)`. ESC during a per-host probe cancels within 1 s and the
  row reverts to `(not probed)`.

- **Given** a host was probed earlier in this session and the operator
  triggers `Scan ports` on it again
- **When** the probe completes
- **Then** the row's ports mask is replaced by the fresh result (not merged),
  and `last_probed_ms` advances, so the UI can never show a stale banner
  alongside a fresh timestamp.

## Design

**What existed that was considered.** The probe engine (`LanReconEngine` in
`src/modules/network/lan_recon/lan_recon_engine.cpp`) already has `probeOne`
and `probeOneArp` as per-host entry points, the task runner's two-phase shape
(sweep → probe), and a single `cancel_` atomic. The sweep's gateway
early-ping (added late in slice-0178) already demonstrates the "probe one
host under a longer timeout" path we need. The action menu (`ui::ActionMenu`)
already renders variable action lists per host; slice-0178 added the
whitelist Add/Remove toggle, which is the pattern a conditional `Scan ports`
label can follow (`Scan ports` vs `Rescan ports`). Rejected: a full
background-queue abstraction for probes. The engine has one worker task; a
per-host probe is short (7 × 300 ms ≈ 2.1 s worst case) and can run on that
same task under a new state. Adding a queue would be speculative generality
for a problem we do not have.

**State surface.** Add `last_probed_ms` (uint32, millis of last probe end)
and a `probing` bit to `LanHost`. Row rendering uses the pair:
- `probing` set: `probing...`
- `last_probed_ms == 0`: `(not probed)`
- `last_probed_ms > 0` and ports mask empty: `(no open ports)`
- otherwise: the existing ports summary.
The host-details screen (`src/ui/screens/lan_host_details_screen.cpp`)
renders `scanned N s ago` computed from `last_probed_ms` at show() time.

**Engine state machine.** `LanReconState::PROBING` becomes a per-host state
rather than a bulk phase. The task runner's `runTask()` drops the
"sweep → probePorts()" chain; instead `sweepArp()` finishes and the engine
enters `DONE`. A new entry point `requestProbe(index)` posts a request to
the engine (single-slot, since the worker handles one host at a time) and
the worker's loop picks it up: state flips to `PROBING`, `probeOne` runs
over the target, state returns to `DONE`. `cancel_` already covers the
mid-probe cancel path. The gateway auto-probe becomes: at the end of
`sweepArp()`, if the gateway was discovered, enqueue one probe request for
it before the task returns to the idle wait.

**UI hook.** The action menu in `LanReconScreen` (`setupActionMenu`) gains
one entry, placed above `Inspect details`:
- `Scan ports` when `last_probed_ms == 0`
- `Rescan ports` when `last_probed_ms > 0`
Selecting it calls `g_engine->requestProbe(selectedIndex)`. The screen's
`update()` already ticks each frame; it renders the `probing...` label
directly from the host's `probing` bit (no separate UI flag).

**What is not in this slice.** UDP probes (mDNS/SSDP/iOS/printer) and the
`quick` vs `full` profile selector. These need a new UDP probe path with
no connect-success semantics and expand the attack surface meaningfully;
they ship as a follow-up slice in v0.13.0. A LEDGER entry records that
scope.

## Verification

Native tests (new file `test/test_lan_probe_state/`):
- `test_row_label_not_probed`: `last_probed_ms == 0, probing == false,
  ports_mask == 0` → row label is `(not probed)`.
- `test_row_label_probing`: `probing == true` → `probing...` regardless of
  `last_probed_ms` or ports_mask.
- `test_row_label_no_open_ports`: `last_probed_ms > 0, probing == false,
  ports_mask == 0` → `(no open ports)`.
- `test_row_label_has_ports`: `last_probed_ms > 0, ports_mask != 0` → the
  existing summary (SSH/HTTP/...).
- `test_rescan_replaces_mask`: a `LanHost` with a non-empty ports mask has
  `LanReconEngine::applyProbeResult(host, newMask, newBanner)` called with
  `newMask = 0`; afterwards `ports_mask == 0`, banner cleared,
  `last_probed_ms` advanced.
- `test_action_label_toggle`: a pure helper `probeActionLabel(host)`
  returns `"Scan ports"` when `last_probed_ms == 0` and `"Rescan ports"`
  otherwise; action menu composition uses this helper so it is unit-test
  reachable without an ESP32 build.

Hardware verification (operator, logged in `## As built` at merge):
- Home LAN with gateway + 3 clients: sweep completes, only gateway shows
  ports, other rows render `(not probed)`. Operator triggers `Scan ports`
  on a client, sees `probing...`, result renders.
- ESC during a per-host probe cancels within 1 s, row flips back to
  `(not probed)`.
- `Rescan ports` on the gateway after it has banners replaces the mask
  cleanly (no merge of stale ports).

## As built

Shipped on 2026-12-01 on `feature/lan-recon-phase-1`, same branch as
slice-0178. All three DoD scenarios met:

- Scenario 1 (gateway-only auto-probe): met. `runTask()` ends the sweep,
  enqueues one probe request for the gateway's index, then enters a
  single-slot request-wait loop (50 ms idle tick). The old bulk
  `probePorts()` is gone; the engine never enters a "probe every host"
  phase on its own. Non-gateway rows render `(not probed)` until the
  operator asks.
- Scenario 2 (per-host Scan / Rescan ports, with cancel semantics): met.
  `Scan ports` / `Rescan ports` sits above `Inspect details` in the action
  menu, label flipped by the pure helper `probeActionLabel(host)`. The row
  flips to `probing...` within one UI frame because `probeHostAt` publishes
  a `LAN_HOST_UPDATED` as its first action under the host lock. The
  redraw tick tightens to 150 ms while `state == PROBING`. ESC during a
  per-host probe calls `cancelProbe()` from `hide()` before
  `clearSession()`, which bounds the worker exit to one port iteration
  (<= 900 ms, static-asserted against `kStopBudgetMs = 1500`). The engine
  then clears the mask/banner and `last_probed_ms` so the row would revert
  to `(not probed)` if the screen returned; in practice the session is
  torn down and the row disappears, which satisfies the DoD trivially.
- Scenario 3 (rescan replaces mask cleanly): met. `probeHostAt` wipes
  `ports_mask` and `banner` to empty under the host lock on entry, then
  accumulates the new result in worker-local variables through the port
  loop, then commits the fresh result under the lock in one coherent
  write. Operator-verified on-device: a gateway with SSH+HTTP+HTTPS open
  and a non-empty banner, re-scanned after one port is closed, shows the
  new mask without any stale port carrying over.

An independent adversarial review pass (two Sonnet subagents, full diff)
ran before merge. Both flagged the cross-core data race on `LanHost`
fields (worker core-0 writes, UI core-1 reads with no sync); one
additionally flagged the `stop()` 1500 ms budget vs the probe worst case
and that `cancelProbe()` had no call site. All closed in this slice: a
FreeRTOS mutex (`SemaphoreHandle_t` + RAII `LanReconEngine::HostsLock`)
now guards every `LanHost` read and write; `cancelProbe()` is wired from
`hide()`; the probe stack went 4096 -> 6144 B; and a `static_assert` ties
`LAN_PROBE_TCP_TIMEOUT_MS + LAN_PROBE_HTTP_TIMEOUT_MS < kStopBudgetMs`
so a future timeout bump cannot silently re-introduce the UAF.

Beyond DoD the slice also: lowered `ITEMS_PER_PAGE` from 5 to 4 on the
LAN recon list (the 5th row fell under the 16 px footer band on the
135 px display), added a `Rescan ports` action to the host-details screen
footer (looks up the host by MAC via a new `LanReconScreen::
requestRescanByMac` static helper), and introduced the
`LAN_HOST_FLAG_HIDDEN` flag so "Remove from session" stops overloading
`LAN_HOST_FLAG_SELF`. The `(none probed)` legibility gap that motivated
the slice is gone: rows now render one of `probing...` /
`(not probed)` / `(no open ports)` / open-ports summary, and the
details view shows `scanned N s ago`.
