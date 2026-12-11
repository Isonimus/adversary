---
id: '0245'
title: "Event-triggered post-M1 deauth pause to protect the induced 4-way"
type: architecture
status: accepted
date: 2026-12-11
supersedes: []
superseded_by: []
---

## Context

The handshake capture deauth loop is time-based (`handshake_capture.cpp:452`): starting
`PRE_DEAUTH_DELAY_MS = 500` after capture start, it runs a repeating cycle of
`BURST_PAUSE_MS = 10000` with a burst of `deauthCount * deauthInterval` ms of deauth
frames and the rest as a quiet window for the target client to complete the 4-way. The
burst budget is clamped to `BURST_PAUSE_MS / 2` (slice-0244 item 4) so a long configured
burst can't starve the quiet half.

The ADR-0145 pairing predicates and slice-0244's inflight M1/M3 rings make the capture
pipeline tolerant to multi-client races. What they don't protect against is the attacker
cutting off the very exchange the attacker induced: when the AP sends M1 inside the
burst window, our continued deauth bursts can keep tearing down the client's association
before M2 lands (the client receives our deauth between M1 and M2, drops, and reassociates
at a new replay counter). The deauth was supposed to be a one-shot kick; running it
continuously *through* the handshake we're trying to catch is self-defeating.

M5PORKCHOP's Oink module (surveyed 2026-12-11, `oink.cpp:2306-2309` via
`DEAUTH_POST_M1_LISTEN_MS`) addresses this by pausing deauth for a short listen window
whenever M1 is observed from the target. The pause is purely event-triggered; the
underlying burst schedule is left alone.

## Decision

Add an event-triggered pause to the auto-deauth loop. On any **inbound M1** from the
target AP during capture, set `pauseDeauthUntil_ = now + POST_M1_LISTEN_MS`; the deauth
decision in `handleTimerEvent`'s autoDeauth branch returns early while
`now < pauseDeauthUntil_`. The pause composes with, rather than replaces, the existing
burst/quiet cycle: when the current moment is already inside a quiet window, the pause
is a no-op (quiet dominates); when it clips into a burst, it defers the rest of that
burst to let the 4-way complete.

### Parameter choices

- **`POST_M1_LISTEN_MS = 1500`** — enough slack for a normal 4-way to complete: on a
  cooperative client M2 lands within ~50 ms of M1, M3 within another ~50 ms, M4 within
  another ~50 ms, with up to ~500 ms of 802.11 retry latency per step in bad RF. 1500 ms
  is also well under the 5000 ms clamped burst budget, so even a worst-case cycle still
  spends most of its burst phase deauthing.
- **M1 as the trigger, not M2 or M3** — M1 is the earliest "4-way started" signal we
  have, and deauth inside the M1→M2 gap is the specific case that nullifies a run. M3
  extends the pause by the same `POST_M1_LISTEN_MS` because M3 means the 4-way is still
  in flight and a stray deauth now would un-crackable the exchange exactly as the M2
  overwrite case did (ADR-0145 + slice following b0d4a1e). M2 and M4 do NOT extend: by
  M2 the pair we care about is already captured (ADR-0145); by M4 the exchange is done.
- **Scope: target BSSID only** — the M1 trigger only fires when the frame's BSSID
  matches `config_.targetBssid` (already filtered upstream in `processEAPOL`), so cross-AP
  M1 traffic during channel-pinned capture won't idle the attack.

### Interaction with existing timing

- **PRE_DEAUTH_DELAY_MS (500)** — `pauseDeauthUntil_` is set independently and reset on
  each capture start (`stats_.reset()`). During the pre-deauth delay the deauth loop
  already short-circuits; the pause has no effect there.
- **Burst/quiet cycle math (`computeInDeauthWindow`)** — unchanged. The pause gates the
  final `sendDeauth()` call rather than altering the cycle calculation, so operators see
  the same burst cadence modulo the event-triggered gaps.
- **Auto-hunt scan rotation** — auto-hunt owns the capture lifecycle one AP at a time;
  the pause lives inside that single capture and does not touch the rotation scheduler.

### Why not alternatives considered

- **Snap the cycle into its quiet phase on M1** — rewrites `stats_.captureStartTime` to
  align `timeInBurst` with the quiet window. More invasive, breaks the single-source-of-
  truth on cycle start time, and makes the pause length implicit in the burst/quiet split
  instead of a tunable constant. Rejected.
- **Longer static burst/quiet cycle** — slackens the problem without fixing it: a longer
  quiet gives more odds of M1 falling inside a quiet window, but M1 inside a burst still
  gets interrupted. Rejected.
- **Pause on M2 instead of M1** — too late: the dangerous window is M1 → M2, and by M2
  the client has already survived it. Reduces the pause's value to protecting M3/M4,
  which is strictly less important than the ANonce + MIC pair. Rejected.
- **Vector-per-pair capture store (Oink's structural answer)** — removes the single-slot
  overwrite problem entirely but is a separate structural rework (tracked as the
  multi-client parallel tracking item). This ADR is the smaller, additive change that
  closes most of the real-world gap now.

### Replicate Oink's echo filter?

Oink also filters M1 destined to its own STA MAC to avoid falsely marking "deauth
success" on a PMKID-probe echo. Our solicit path (ADR-0138) uses a locally-administered
spoofed STA, so the PMKID probe echo naturally does not match any associated client we
would be deauthing; the risk is dormant on our architecture and does not need the filter
to be re-implemented here. Deferred unless a field case surfaces.

## Consequences

- One `uint32_t` added to `HandshakeCapture` state (`pauseDeauthUntil_`), reset on
  capture start/stop. No heap, no allocations, no fragility.
- One new constant (`POST_M1_LISTEN_MS`), exported for the test to pin its value.
- The deauth branch of `handleTimerEvent` grows one `if` for the pause check.
- `processMessage1` and `processMessage3` set `pauseDeauthUntil_` when the frame is a
  valid M1/M3 inside an active capture session.
- Native-testable: the pause arithmetic is pure, so a small helper `isDeauthPaused(now,
  pauseUntil)` lives on `HandshakeCapture` or in a free function and is unit-tested
  against synthetic (now, pauseUntil) tuples.
- No change to `.22000`/`.pcap` output, the PMKID path, PMF handling, or auto-hunt
  scanning. Field smoke test is: observe that a target AP completes a 4-way at least as
  often as before; regression would show the opposite, auto-hunt captures per unit time
  dropping.
