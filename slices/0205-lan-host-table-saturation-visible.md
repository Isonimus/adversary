---
id: '0205'
title: "LAN recon: surface host-table saturation drops (v0.13.0 release blocker C2)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **C2** from the 2026-12-05 adversarial pre-ship review.
`LanHostTable::upsertArp` returns `{index=-1, inserted=false}` when the table is
full and the MAC is not already present; `LanReconEngine::ingestArpReply` has
always ignored that saturation signal silently. On any /24 with more than
`LAN_HOST_TABLE_CAPACITY` (64) hosts, the operator sees the sweep hit the /24
cap, the "DONE N hosts" footer settles at `N <= 64`, and the dropped replies
are invisible: nothing in the log, nothing in the footer, nothing in the host
list. The operator reads "scan complete" when the scan was in fact capped.

The 64-slot cap itself is correct (ADR-rationale is pinned in `lan_host.h`: a
254-slot inline buffer fights WiFi stack contiguous-heap pressure on the real
device). This slice does not raise the cap; it makes the drops visible so the
operator can decide to narrow the LAN scope, rerun after whitelisting, or
accept the truncation.

## Definition of Done

- **Given** a /24 with 80 responding hosts
- **When** the sweep finishes
- **Then** the "sweep done" log line reports `dropped_saturation=16` in
  addition to the existing sniffer-ring drop count

- **Given** the same /24 (80 hosts)
- **When** the engine state is DONE
- **Then** the footer reads `DONE 64 hosts +16drop` (instead of the current
  silent `DONE 64 hosts`)

- **Given** a /24 with 50 hosts (under the 64 cap)
- **When** the sweep finishes
- **Then** `saturationDropped() == 0` and the footer stays `DONE N hosts`
  with no `+Xdrop` suffix

- **Given** a MAC that is already present in a full table announces again
- **When** `upsertArp` is called
- **Then** the row is updated in-place and the saturation counter does not
  increment (existing-row refresh is not a drop)

## Design

**Existing code considered.**
`LanHostTable::upsertArp` already returns `{index=-1, inserted=false}` on
saturation (`lan_host.h:138`). The engine already calls `LOG_W("LANENG",
"sweep done: hosts=%u pushed=%u dropped=%u", ...)` at
`lan_recon_engine.cpp:415` where `dropped` is the sniffer-ring drop count,
not the table-saturation count. The footer formatter at
`lan_recon_screen.cpp:271-298` has a 32-byte right-content buffer; the DONE
line currently uses 15 chars so there is budget for `+Nndrop` (<= 8 chars).

**Deliberately not reused / not changed.**
- `LAN_HOST_TABLE_CAPACITY` stays at 64. Raising it is the thing the pinned
  comment in `lan_host.h` refuses, and the right fix for ">64 hosts" is a
  tighter LAN scope (whitelist-driven subset), not a bigger array.
- `sniffer_.dropped()` stays its own number; ring-full on the sniffer side is
  a different failure mode (ARP RX pressure, not table pressure).
- The warning is emitted inside `sweepArp()` so it rides the existing sweep
  log cadence; no new heartbeat log.

**New state.** `LanReconEngine::sat_dropped_` (plain `uint32_t`, written only
on the engine's core-0 task, read by the UI task on core-1 through
`saturationDropped()`; same visibility story as `swept_` / `sweep_total_`,
whose cross-core tears the slice-0179 UX accepts as cosmetic for a monotonic
counter).

**Wiring.**
- `start()` resets `sat_dropped_ = 0` beside the existing `swept_ = 0`.
- `ingestArpReply()`: after the `upsertArp` call, `if (res.index == -1 &&
  !res.inserted) ++sat_dropped_;`. Guard with `&& !res.inserted` even though
  `inserted` implies `index >= 0`, for the parser-contract reader.
- `sweepArp()` end: if `sat_dropped_ > 0`, emit a second WARN
  `LOG_W("LANENG", "sweep saturation: table full, dropped %u new hosts (cap=%u)",
  sat_dropped_, LAN_HOST_TABLE_CAPACITY);`. The existing summary line gets
  `sat=%u` appended so one log scrape captures both.
- `lan_recon_screen.cpp` footer: when `sat_dropped_ > 0` and state is DONE or
  CANCELLED, render `DONE 64 hosts +16drop` / `CANC %u/%u %uh +%ud`. SWEEPING
  / PROBING states keep the existing format (the number is only meaningful
  once the sweep has finished).

**Testing shape.** `LanHostTable::upsertArp` saturation semantics are already
pure and are what the engine counts on; this is the right boundary to pin in
native tests. Two cases added to `test_lan_host_table`:
- fill to capacity, next insert returns `{-1, false}`
- fill to capacity, then an already-present MAC refreshes in-place (returns
  `{existing_index, false}` with `inserted=false`; the engine must not count
  this as a saturation drop)

The engine-level counter (3 lines of integer arithmetic plus a WARN) is not
separately testable on native (the engine is ESP32-gated). The footer
format is testable only via render inspection, which the project does not do
natively. On-device verify is not required for this slice; the saturation
semantics are pinned by the native cases, and the wire-up at the engine +
footer is a straight read-through.

## Verification

- `test_lan_host_table`: two new cases pinning saturation (`-1` on new MAC
  when full; existing-MAC refresh at capacity still works).
- Native suite 1449 -> 1451, all green.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required for this slice; see above.

## Follow-up (parked to v0.14.0)

- Operator-facing hint toast: "LAN >64 hosts; narrow scope via whitelist"
  shown once per sweep when `sat_dropped_ > 0`. Deferred because the toast
  surface rework is its own thread; the footer string is enough to unblock
  the ship.
- Raise the cap behind a runtime knob gated on the WiFi-stack-init-floor
  measurement; requires the >40 KB contiguous allocation plan called out
  under CLAUDE.md "WiFi stack init floor (measured 2026-12-01)".

## As built

Shipped as scoped. Changes:

- `lan_recon_engine.h`: new `sat_dropped_` member and
  `saturationDropped()` accessor; same cross-core visibility story as
  `swept_` / `sweep_total_`.
- `lan_recon_engine.cpp`:
  - ctor + `start()` reset `sat_dropped_` to 0.
  - `ingestArpReply()` increments on `{res.index == -1 && !inserted}`.
  - `sweepArp()` end: summary line gains `sat=%u`; a second WARN
    `"sweep saturation: table full, dropped %u new hosts (cap=%u)"`
    fires only when `sat_dropped_ > 0`.
- `lan_recon_screen.cpp`: DONE footer reads `DONE %uh +%udrop` when
  `sat > 0`, keeps `DONE  %u hosts` when 0. CANCELLED gains an equivalent
  `+%ud` suffix.
- `test_lan_host_table`: two new cases pinning saturation (`-1` on new
  MAC at capacity; existing-MAC refresh at capacity still returns its
  slot index with `inserted=false`).

Verification ran clean:

- Native suite 1449 -> 1451, all green.
- Cardputer build: SUCCESS, 39.1 s.
- M5StickC Plus 2 build: SUCCESS, 36.5 s.
- On-device verify not required: saturation semantics pinned by native
  cases; engine counter and footer wire-up is a straight read-through.

Closes v0.13.0 release-blocker C2. Three other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
