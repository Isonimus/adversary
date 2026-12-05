---
id: '0199'
title: "LAN sweep: clamp to /24 around self (v0.13.0 release blocker C1, folds B5 + B9)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **C1** from the 2026-12-05 adversarial pre-ship review of the
LAN RECON feature: `LanReconEngine::sweepArp` sizes the ARP fan-out from
`WiFi.subnetMask()` unbounded. On any netmask wider than /24 (a /16 ISP CPE default
is normal; the probe LAN `Livebox6s-DFF1` reports exactly that: `192.168.1.10` with
`netmask 255.255.0.0`), `sweep_total_` lands at `bcst_h - net_h - 1` = 65534, the
engine broadcasts ~65 k ARP requests, saturates the WiFi TX queue for minutes, and
starves everything else on the shared radio including the keyboard cancel the
operator would press to abort. Folded in (same edit):

- **B5** — footer counters assume `<=` three-digit `swept/total`, so buffers are
  sized for `"SWEEP %u/%u"` ≤ 13 chars (`lan_recon_screen.cpp:283`). A five-digit
  total overflows the `char right[16]` (fits numerically, but leaves no room for
  the `CANC %u/%u  %uh` variant at `:292` which was sized for 17 chars). Clamping
  `sweep_total_` ≤ 254 restores the invariant the footer already assumes.
- **B9** — the retry pass caps at `retried < 254` (`lan_recon_engine.cpp:364`),
  a vestigial sizing from the retired slice-0185 `misses[]` buffer. With the sweep
  bounded by /24 the loop can never exceed 254 iterations anyway; the magic 254
  becomes redundant and goes.

## Definition of Done

- **Given** a station joined on a /24 netmask
- **When** `sweepArp` runs
- **Then** `sweep_total_` is `254` and behaviour is identical to the pre-fix path
  (no regression on the common case)

- **Given** a station joined on a netmask wider than /24 (e.g. /16 `255.255.0.0`
  on the probe LAN)
- **When** `sweepArp` runs
- **Then** the engine clamps the fan-out to the /24 that contains `self_ip_`
  (i.e. `self_ip_h & 0xFFFFFF00`..`| 0xFF`), `sweep_total_` is at most `254`, a
  single `LOG_W` records the actual mask vs the clamped /24 so the operator sees
  the truncation, and no more than ~254 ARP requests leave the device per sweep

- **Given** a station joined on a narrower netmask (e.g. /28)
- **When** `sweepArp` runs
- **Then** the native mask is honored unchanged (clamp is a ceiling, not a floor)

- **Given** the retry pass walks the same /24 window
- **When** any iteration runs
- **Then** the vestigial `retried < 254` guard is gone and the loop terminates on
  the `h < bcst_h` bound alone

- **Given** the status footer renders during SWEEP, PROBE, or CANC
- **When** `sweep_total_` is at most 254
- **Then** every `snprintf` into `char right[16]` fits with its documented
  character budget (≤ 13 / ≤ 13 / ≤ 17 chars) and no truncation occurs

## Design

**Existing code considered.** `LanReconEngine::sweepArp` at
`src/modules/network/lan_recon/lan_recon_engine.cpp:316`. It computes
`network_be = self_ip_ & netmask_` and `broadcast_be = network_be | ~netmask_`,
then walks every host between them. The path that burns under a wide mask is
the two for-loops at `:345` and `:364` which broadcast one ARP per slot. The
footer snprintfs at `lan_recon_screen.cpp:283..292` size their output buffers
for three-digit counters; buffer size (16 B) is correct for /24 but tight for
anything larger once a second decimal pair is added (CANC variant). Reuse: the
whole sweep/retry/drain machinery stays; we change only the bounds. The
`sendArpRequest` fan-out loop, the sniffer ring, the `drainSnifferWindow`
timing, and the retry-pass semantics are untouched.

**Deliberately not reused / not changed.** The netmask field (`netmask_`) stays
populated from `WiFi.subnetMask()` verbatim; callers that want the real mask
(gateway reachability tests, per-host lwIP routing) must not see a lie. The
clamp lives inside `sweepArp` as a bound on the walk, not as a mutation of
`netmask_`. No change to `self_ip_`, `gateway_ip_`, the sniffer, or the retry
pass drain window.

**Clamp.** After computing `net_h` and `bcst_h` from the real mask, if the
window is wider than /24 (`bcst_h - net_h > 255`) replace the window with the
/24 that contains `self_ip_`:

```cpp
uint32_t self_h = ntohl(self_ip_);
net_h  = self_h & 0xFFFFFF00u;
bcst_h = net_h | 0x000000FFu;
LOG_W("LANENG", "sweepArp: netmask wider than /24 (%08x), clamping to /24 around self",
      static_cast<unsigned>(ntohl(netmask_)));
```

`sweep_total_` is then computed from the (possibly clamped) bounds the same
way as today: `bcst_h - net_h - 1`, which is `≤ 254`. Narrower masks (/25 and
smaller) take the native bounds unchanged.

**Why /24 and not a configurable cap.** /24 is the universally deployed home
LAN size; the operator's `Livebox6s-DFF1` LAN has at most a few dozen live
hosts in its own /24 slice, and any host outside it is not reachable without
inter-VLAN routing we would not see anyway. A configurable cap is a knob with
no clear right value and belongs in v0.14.0 if it ever does, not here.

**Why a WARN log, not a blocking error.** The feature stays usable on the
common case (most CPE reports /24, the probe LAN happens to report /16). A
hard reject would turn a working scan into a dead screen for every /16 ISP.
The one-line WARN prints the actual mask so the operator knows the sweep is
truncated; no UI toast is added because no screen-side logic branches on the
clamp.

**Retry cap removal.** The `retried < 254` term in the retry-pass `for` at
`:364` is dropped. With `sweep_total_ ≤ 254` the `h < bcst_h` bound already
caps iterations below the old magic number; keeping the `< 254` term would
just be dead algebra. The variable `retried` stays because
`if (retried > 0) drainSnifferWindow(ARP_RETRY_DRAIN_MS);` at `:384` still
needs to decide whether the drain window runs at all.

**Footer buffers.** No code change in `lan_recon_screen.cpp`; the DoD only
verifies the invariant the existing comments already claim ("<= 13 ch",
"<= 17 ch") holds once the engine never produces four- or five-digit totals.

## Verification

- `test_lan_sweep_clamp` (new native). Drives a tiny fixture around the
  clamp-decision logic by extracting it into a free helper
  `computeSweepWindow(self_ip_be, netmask_be, &net_h_out, &bcst_h_out,
  &clamped_out)` so the pure arithmetic can be tested without lwIP. Cases:
  - **/24 passthrough**: `self=192.168.1.42`, `mask=255.255.255.0` →
    `net=192.168.1.0`, `bcst=192.168.1.255`, `clamped=false`.
  - **/16 clamp**: `self=192.168.1.10`, `mask=255.255.0.0` → window becomes
    `192.168.1.0..192.168.1.255`, `clamped=true` (the probe-LAN case).
  - **/8 clamp**: `self=10.0.5.7`, `mask=255.0.0.0` → `10.0.5.0..10.0.5.255`,
    `clamped=true`.
  - **/25 passthrough**: `self=10.0.0.5`, `mask=255.255.255.128` →
    `10.0.0.0..10.0.0.127`, `clamped=false` (narrower than /24 unaffected).
  - **/28 passthrough**: `self=192.168.1.17`, `mask=255.255.255.240` →
    `192.168.1.16..192.168.1.31`, `clamped=false`.
  - **/30 passthrough**: `self=10.0.0.2`, `mask=255.255.255.252` →
    `10.0.0.0..10.0.0.3`, `clamped=false`.
  - **sweep_total upper bound**: for every clamp case, `bcst_h - net_h - 1 ≤
    254` (/24 yields 254 usable slots in the walk; the .0 and broadcast .255
    are skipped by the for-loop bounds in sweepArp).
- Native suite moves 1411 → 1417 (six new cases, one file).
- Cardputer + M5StickC Plus 2 serial builds green. No RAM/Flash delta
  expected (one helper, three new arithmetic lines, one removed guard).
- On-device verification is not required for this slice: the bug is
  structural (bounds arithmetic), the native test pins the arithmetic for
  every netmask the operator can be on, and the probe-LAN case is in the
  test matrix. A quick device smoke-run of the LAN screen on the home /16
  LAN after the change (one sweep, confirm the WARN prints and the footer
  never shows a 4+ digit total) is the end-of-slice sanity check.

## As built

Shipped as scoped. Changes:

- `lan_recon_engine.h`: new inline free function `computeSweepWindow(self_be,
  mask_be, net_h_out, bcst_h_out, clamped_out)`. Pure arithmetic, no lwIP
  dependency, host-testable. Uses `__builtin_bswap32` so it compiles on native
  without `<arpa/inet.h>` and on ESP32 without pulling the lwIP headers into
  the engine header.
- `lan_recon_engine.cpp::sweepArp`: calls the helper, emits one `LOG_W` when
  clamped, drops the vestigial `retried < 254` term from the retry-pass loop
  (loop termination is now `h < bcst_h` alone).
- `test_lan_sweep_clamp` (new native, 6 cases): /24 passthrough, /16 clamp
  (probe-LAN case), /8 clamp, /25/28/30 passthrough. Pins the 254-upper-bound
  invariant the footer buffers assume.

Correction from the pre-slice design: /24 yields 254 usable walk slots, not
253. The DoD numbers were written as 253 and have been normalized to 254
across the slice doc. The footer-buffer invariant still holds: three-digit
counters fit in all three snprintf targets.

Verification ran clean:

- Native suite 1411 → 1417, all green.
- Cardputer build: SUCCESS, 38.6 s.
- M5StickC Plus 2 build: SUCCESS, 36.0 s.
- No RAM/Flash delta expected (one new inline helper, one WARN call, one
  removed loop term).

Closes v0.13.0 release-blockers **C1** (/24 clamp), **B5** (footer-overflow
invariant), and **B9** (vestigial retry cap). Nine other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
