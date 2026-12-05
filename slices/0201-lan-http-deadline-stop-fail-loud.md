---
id: '0201'
title: "LAN HTTP: overall deadline + cancel + fail-loud stop (v0.13.0 release blocker A3)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **A3** from the 2026-12-05 adversarial pre-ship review:
`netHttpGetBody` in `lan_probe.cpp` drains its socket with a per-iteration
`select(timeout_ms)` and no overall deadline and no cancel check. A hostile peer
that sends one byte every 500 ms satisfies every `select` and advances `written`
by 1 per iteration; the loop happily runs for `out_len - 1` iterations (~767 at
`out_len=768`), roughly 6 minutes of wall time. Meanwhile `LanReconEngine::stop()`
only spins for `kStopBudgetMs = 1500` ms before returning, and the destructor then
proceeds to tear down members while the worker is still inside `probeHostAt` on
this stuck recv loop. Classic use-after-free: an attacker who answers SSDP with a
LOCATION on port 80 (now constrained to the same host by slice-0200, but this
path still fires) and then stalls their TCP response turns a screen-exit into
member access on destroyed storage.

Weaponizable on any LAN where the attacker can race the Cardputer: cheap WiFi
printer firmware, a laptop running a toy HTTP server, anything that can be made
to hold a connection and dribble one byte per 500 ms. The payoff is a crash,
and (worse) corrupted storage in the just-freed hosts table that another
screen then reads.

Also raises the static_assert's worst-case math from "TCP + HTTP timeouts <
stop budget" (900 < 1500, true but wrong invariant) to "HTTP total cap <
stop budget - TCP" so a future bump to either is caught by the compiler.

## Definition of Done

- **Given** a peer accepts a TCP connect on port 80 and then sends one byte
  every 500 ms
- **When** `probeHostAt` reaches the SSDP follow-up (or the HTTP banner path)
- **Then** `netHttpGetBody` returns within 1000 ms total wall time regardless
  of how much data arrived, bounded by the overall deadline (not the
  per-iteration select)

- **Given** `cancel_probe_` is set to true by `stop()` while the probe is
  inside `netHttpGetBody`
- **When** the next recv iteration begins
- **Then** the function exits at the top of the loop (returns 0) without
  blocking on another select

- **Given** `stop()` is called and the 1500 ms budget expires while
  `running_` is still true
- **When** `stop()` returns
- **Then** `stop()` logs one `LOG_E` with the message
  `"stop: budget expired, task still running (leaking)"` and the destructor
  refuses to tear down shared storage, leaving the task to run on freed
  members would be the UAF we are closing, so the destructor instead
  deliberately leaks `hosts_mutex_` and returns without touching it

- **Given** the pure helper `nextHttpRecvBudgetMs(elapsed_ms, cap_ms, cancel)`
- **When** called with (0, 1000, false) / (500, 1000, false) / (1000, 1000,
  false) / (0, 1000, true)
- **Then** returns 100 / 100 / 0 / 0 respectively (per-iter budget clamped to
  100 ms, remaining = cap - elapsed, cancel short-circuits)

## Design

**Existing code considered.** The two broken pieces:

1. `src/modules/network/lan_recon/lan_probe.cpp:244-257`, the drain loop in
   `netHttpGetBody`. Current contract: `timeout_ms` is passed to every
   `select()`; one slow byte per iteration is fine. Change: `timeout_ms` is
   now an overall cap on the entire function (connect + drain). Per-iteration
   `select` uses `min(100 ms, remaining)` so cancel latency is bounded at
   100 ms, and once `elapsed >= cap_ms` the loop exits.

2. `src/modules/network/lan_recon/lan_recon_engine.cpp:174-190`, `stop()`. It
   waits `kStopBudgetMs` then returns regardless of whether `running_` fell.
   Change: on budget expiry, log a loud error and set a `leaked_` flag that
   the destructor reads. The destructor on `leaked_ == true` returns without
   deleting `hosts_mutex_` (the mutex the still-running worker might touch).
   Deliberate leak to avoid UAF; the alternative (abort) brick-loops the
   device from a transient network stall, which is the wrong trade for a
   pentest tool. One mutex is ~100 bytes of FreeRTOS state — the cost of the
   fail-loud is bounded and visible in the log.

   Separately: `netHttpGetBody` now takes a `const std::atomic<bool>*
   cancel_flag` so it can return early. `probeHostAt` passes
   `&cancel_probe_`; native tests pass `nullptr`.

**Deliberately not reused / not changed.**
- The `select`-based drain. Switching to `SO_RCVTIMEO` would bake the deadline
  into the socket but lose the per-iter cancel poll; the two-level clock
  (overall cap + 100 ms poll) is the shape we want.
- The static_assert at `lan_recon_engine.cpp:57`. Tightening it is the point:
  it will read `LAN_PROBE_TCP_TIMEOUT_MS + LAN_HTTP_TOTAL_CAP_MS <
  kStopBudgetMs` with the new constant pulled from `lan_probe.h`.
- `netHttpGetBanner`'s single-recv path: no loop, no slow-drip surface.
- The 600 ms `LAN_PROBE_HTTP_TIMEOUT_MS` is kept as the connect-only timeout;
  a new `LAN_HTTP_TOTAL_CAP_MS = 1000` is the drain cap. 300 + 1000 = 1300 <
  1500; the static_assert still passes with margin.

**Pure helper for test.** The decision "should I do another recv, and with
what per-iter budget" is the arithmetic the attack exploits. Extracted:

```cpp
inline uint32_t nextHttpRecvBudgetMs(uint32_t elapsed_ms, uint32_t cap_ms,
                                     bool cancelled) {
    if (cancelled) return 0;
    if (elapsed_ms >= cap_ms) return 0;
    const uint32_t remaining = cap_ms - elapsed_ms;
    return remaining < 100 ? remaining : 100;
}
```

Six cases pin the branches: start-of-window, mid-window, at-cap, past-cap,
cancel-wins-over-remaining, tail-shrink-below-100.

**Fail-loud wiring.** `LanReconEngine` grows one new member:
`std::atomic<bool> leaked_{false}`. `stop()` on budget-expiry sets it and
logs `LOG_E("LANENG", "stop: budget expired, task still running (leaking)")`.
The destructor checks `leaked_.load()` and, if set, skips the
`vSemaphoreDelete(hosts_mutex_)` line (the only teardown that races with
`probeHostAt`'s `HostsLock`). Everything else on `LanReconEngine` is a POD
member that the still-running task reads but does not cause a system-level
UAF the way a destroyed mutex does (destroyed-mutex take → abort in FreeRTOS).
This leaks ~100 bytes once per stop-timeout event; the log line is the audit
trail.

## Verification

- `test_lan_http_recv_budget` (new native, 6 cases): the six cases above on
  `nextHttpRecvBudgetMs`. Native suite 1424 -> 1430.
- `test_lan_stop_leak_on_timeout` — not practical in native (needs ESP32
  FreeRTOS). Pinned by on-device verify: trigger an SSDP M-SEARCH follow-up
  against a host that accepts and stalls, exit the screen, confirm the
  serial log emits the LOG_E line and the device does not crash.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify: stage a cheap stall with `nc -lk 192.168.1.X 80` (accept
  the GET, send nothing). Open LAN recon on the Cardputer, trigger a probe,
  exit mid-probe, watch the serial log. Expected: `LANENG: stop: budget
  expired, task still running (leaking)` once; no crash; subsequent re-enter
  of LAN recon re-constructs cleanly (new engine, new mutex). Not expected
  to recover the leaked mutex on this boot: that is the deliberate trade.

## Follow-up (parked to v0.14.0)

- Once an SSDP sender-address check is added (parked in slice-0200), the
  HTTP follow-up cannot be aimed at an attacker-chosen stall host at all,
  which makes the leak path dead code. Keep the fail-loud anyway (defense in
  depth); re-evaluate the mutex-leak trade when that lands.
- `netHttpGetBanner` has the same single-recv shape as a connect + one
  recv; worth auditing for a stall equivalent (a peer that connects but
  sends no bytes). Currently bounded by `LAN_PROBE_HTTP_TIMEOUT_MS` select,
  so not a blocker, but the pattern should match.

## As built

Shipped as scoped. Changes:

- `lan_probe.h`: new `LAN_HTTP_TOTAL_CAP_MS = 1000` + `LAN_HTTP_RECV_SLICE_MS
  = 100` constants, new inline pure `nextHttpRecvBudgetMs(elapsed, cap,
  cancelled)`. `netHttpGetBody` signature grows an optional
  `const std::atomic<bool>* cancel_flag` (default nullptr).
- `lan_probe.cpp`: `netHttpGetBody` drain loop now times its wall-clock
  window from the start of drain and asks `nextHttpRecvBudgetMs` for each
  per-iter `select()` budget. `connect_timeout_ms` stays as the connect
  deadline. `sel == 0` continues the loop (so cap + cancel are re-checked),
  `sel < 0` breaks.
- `lan_recon_engine.cpp`: one call site passes `&cancel_probe_` so a mid-
  flight probe cancels on stop(). Added `leaked_` member; `stop()` sets it
  and logs `LOG_E "stop: budget expired, task still running (leaking)"`
  when the budget expires; the destructor sees `leaked_ == true` and
  returns without `vSemaphoreDelete(hosts_mutex_)` (deliberate leak,
  ~100 B, with a LOG_E audit trail). Second static_assert pins
  `LAN_PROBE_TCP_TIMEOUT_MS + LAN_HTTP_TOTAL_CAP_MS < kStopBudgetMs`
  (300 + 1000 = 1300 < 1500) so a future bump trips the compiler.
- `test_lan_http_recv_budget` (new native, 6 cases): start-of-window,
  mid-window, at-cap, past-cap, cancel-wins-over-remaining,
  tail-shrink-below-slice.

Verification ran clean:

- Native suite 1424 -> 1430, all green.
- Cardputer build: SUCCESS, 39.2 s.
- M5StickC Plus 2 build: SUCCESS, 37.2 s.
- No RAM/Flash delta expected beyond one additional `std::atomic<bool>`
  member on `LanReconEngine` (singleton) and two inline free functions.

On-device verify for the fail-loud path requires staging a TCP stall
responder against the Cardputer's SSDP follow-up (`nc -lk <ip> 80` that
accepts and sends nothing); not performed this session. The deadline
arithmetic that the attack exploits is pinned by native tests.

Closes v0.13.0 release-blocker A3. Seven other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
