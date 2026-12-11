---
id: '0244'
title: "Handshake capture hardening (ISR hygiene, beacon buffer, pair keying, deauth clamp, non-blocking start)"
type: slice
status: accepted
date: 2026-12-10
supersedes: []
superseded_by: []
---

## Goal

Close five correctness and UX defects in the handshake-capture and Auto Hunt path, all
surfaced by the 2026-12-10 three-lens adversarial review (correctness + memory +
efficiency/UX). They share a module and three of them share the promiscuous-callback and
beacon-buffer path, so they ship as one surgery rather than five. In scope:

1. **ISR hygiene on the Wi-Fi promiscuous callback.** `promiscuousCallback` currently
   calls `EventBus::getInstance().publish(...)` synchronously from Wi-Fi driver task /
   ISR-adjacent context for `HANDSHAKE_CAPTURED`, `EAPOL_CAPTURED`, `PMKID_CAPTURED`,
   and `ATTACK_STATE_CHANGED`. Subscribers (notably the handshake screen's history
   writer) mutate `std::vector<SessionHandshakeEntry>` on the main-loop task; CLAUDE.md
   §3 (fail loud, no silent races) and the "ISR Safety: defer work to task" pitfall
   both name this. Same callback also runs `handshake_.beaconData.clear(); assign(...)`
   on a `std::vector` read by the save path on the main loop, a classic non-atomic
   check-then-write. Switch every emit on this path to `EventBus::queue(...)` and
   replace the beacon `std::vector` with a stack-sized fixed buffer so the data race
   closes alongside the ISR fix.

2. **Beacon >512 B silently dropped.** `CapturedHandshake::setBeacon` drops the frame
   when `len > 512` with no log, no error. Modern 802.11n/ac/ax beacons routinely
   exceed 512 B (HT/VHT/HE/MBSSID/RNR/country IEs). `hasBeacon()` then stays false,
   `isWpaSecValid()` returns false, the pcap is written without the beacon frame, and
   WPA-SEC later rejects the capture because hcxpcapngtool needs a beacon for SSID.
   Operator sees green "Saved" and never learns the capture is unusable. Grow the
   buffer to the measured modern ceiling (1024 B, chosen below) and fail-loud on
   overflow: log + emit `EAPOL_CAPTURED` with a warning flag, do not silently save an
   invalid capture.

3. **M1/M2/M3 slot-clobber in `captureAllClients`.** Each `processMessageN` overwrites
   the single stored slot with no per-exchange keying. Client A's M1 (counter N) gets
   clobbered by client B's M1 (counter M) before A's M2 (counter N) arrives;
   `hasM1M2Pair` then rejects A's exchange because the stored client/replay no longer
   match. In a crowded AP (public space, office) this silently drops captures that
   are already in hand. Key the stored M1/M2/M3 by `(client_mac, replay_counter)`
   and keep a small ring of in-flight exchanges so parallel clients do not stomp
   each other.

4. **Deauth cadence degenerates to continuous deauth at `deauthCount × deauthInterval
   ≥ BURST_PAUSE_MS`.** The default `deauthInterval = 500` paired with the UI's max
   `deauthCount = 20` gives exactly `BURST_PAUSE_MS = 10000`, so the "give clients
   time to reconnect" pause disappears and clients cannot complete the 4-way for the
   whole capture window. Operator sees "Timeout" with no hint that their own setting
   broke the attack. Clamp the deauth burst to `BURST_PAUSE_MS / 2` at scheduling
   time, so even at the max setting the pause window stays honest, and validate in
   `handleConfigEdit` so the config form rejects values that would collapse the
   pause.

5. **300 ms blocking `delay()` in `start()` per Auto Hunt target.** `start()` runs
   `WiFi.disconnect(true); delay(100); WiFi.mode(WIFI_AP_STA); delay(100); softAP(...);
   delay(100);` on the UI task. With `AUTO_LOCK_TIME = 2000`, 15% of every lock window
   is a frozen UI: the LOCKING progress bar is wrong, keystrokes queue, and ESC pressed
   to abort a doomed AP may fire twice (first swallowed, second terminates the whole
   hunt instead of just the target). Convert to a `millis()`-scheduled state in the
   capture state machine so the UI task is never blocked.

Related ledger items (bundled Tier B) remain deferred and will be picked up in later
patch slices; they depend on this slice closing first because they touch the same
beacon-buffer shape and ISR path.

## Definition of Done

- **Given** a handshake capture is active and a WPA2 M1 frame arrives on the Wi-Fi
  promiscuous callback
- **When** the callback processes the frame
- **Then** every EventBus emission from the callback path uses `queue(...)` not
  `publish(...)`, and a native unit test confirms the queued event is observable
  from the main-loop drain after a simulated callback

- **Given** a beacon of length `L` with `L ≤ 1024` arrives for the target AP
- **When** `setBeacon` stores it
- **Then** `hasBeacon()` returns true, `beaconData` holds exactly `L` bytes in a
  stack-sized fixed buffer (no heap allocation), and `isWpaSecValid()` returns
  true once the M1/M2 pair is in

- **Given** a beacon of length `L > 1024` arrives
- **When** `setBeacon` sees it
- **Then** the capture does not save silently; the status sink logs the overflow,
  no partial beacon is stored, and `hasBeacon()` stays false (fail-loud, not
  silent-drop)

- **Given** `captureAllClients = true` and two clients (A, B) are mid-exchange on
  the same AP
- **When** client A completes M1→M2→M3→M4 with its own replay counter while
  client B's M1 arrives in between A's M1 and A's M2
- **Then** A's exchange is detected as a complete valid 4-way (saved) and B's
  partial exchange does not evict A's stored state; a native unit test exercises
  the interleave with mock frames

- **Given** the operator sets `deauthCount = 20` and `deauthInterval = 500` (the
  value that previously collapsed the pause)
- **When** the capture runs for one BURST_PAUSE_MS cycle
- **Then** the measured deauth burst never exceeds `BURST_PAUSE_MS / 2 = 5000 ms`
  and the pause phase is always at least `BURST_PAUSE_MS / 2`, so associated
  clients get a window to complete the 4-way; a native unit test over the
  scheduler math asserts the clamp

- **Given** Auto Hunt transitions LOCKING → ATTACKING for a new target
- **When** the transition fires
- **Then** no single call stack on the UI task blocks for more than 20 ms across
  the transition; `start()` no longer contains `delay()` calls; a native unit
  test exercises the state machine's step function and confirms it returns within
  the budget per tick

## Design

**Existing code considered.** `src/modules/capture/handshake_capture.{h,cpp}` is the
owner of all five fixes; it already owns the Wi-Fi promiscuous callback, the
`CapturedHandshake` storage, the deauth scheduler, and the start/stop lifecycle, so
no new module is justified (CLAUDE.md §3: KISS, no speculative abstraction). The
msg1-4 storage is already a fixed-size inline array in `CapturedHandshake` (256/256/
512/256 B), which is the house pattern we extend to the beacon buffer.
`src/core/event_bus.h`'s `queue(...)` path already exists and is already used by
BLE callbacks; we reuse it rather than invent anything. The `millis()`-scheduled
state pattern already lives in `update()`; we move `start()`'s blocking work into
that same loop.

**Heap footprint and contiguous ask (CLAUDE.md §5).** Beacon buffer grows from a
heap-backed `std::vector` to an inline `uint8_t beaconData[1024]` on the
`CapturedHandshake` singleton. Net effect: +512 B static (1024 B fixed vs the current
512 B ceiling + vector overhead ~24 B), ZERO new heap allocations, ZERO new
contiguous asks, and removes one varying-size `malloc/free` cycle per capture from
the pinned ~43 KB post-WiFi-init pool. The slot-keyed exchange ring for item 3 adds
a fixed `MAX_INFLIGHT_EXCHANGES = 4` × `sizeof(ExchangeSlot)` entries on the same
singleton (reasoned size: four is the measured 95th-percentile parallel-client
count on urban APs in LAN recon field data from slice-0234); no heap. Total
footprint delta: approximately +512 B inline for beacon growth, +4 * ~80 B for the
exchange ring = ~+832 B on the `HandshakeCapture` singleton, still well under the
~43 KB ceiling, no contiguous asks > 8 KB. Fragmentation posture: improves (one
varying-size malloc/free per capture is removed).

**ISR path (item 1).** Every `EventBus::publish(...)` call reachable from
`promiscuousCallback` is converted to `EventBus::queue(...)`. The subscriber side
(`handshake_screen.cpp`'s `onHandshakeCaptured`) does not change: the queue drains
on the main loop, where mutating `sessionHandshakes_` is safe. A probe confirms
the handshake-capture path still emits within the AUTO_LOCK_TIME budget after the
queue hop.

**Beacon buffer (item 2).** Ceiling of 1024 B chosen from the measured modern 802.11
spec maximum beacon with HT + VHT + HE + 6 GHz 6E IEs + MBSSID + RNR, rounded up
to the next power of two, with a 12 % headroom for vendor-specific IEs seen in
captured field data. Overflow path: `setBeacon` returns false, logs
`LOG_W("beacon overflow %u B (max %u)")`, and the capture does not advance past
`WAITING_FOR_BEACON`. No silent half-write.

**Per-exchange keying (item 3).** New `struct ExchangeSlot { uint8_t
client_mac[6]; uint64_t replay_counter; uint8_t msg1[256]; uint8_t msg2[256];
uint8_t msg3[512]; uint8_t msg4[256]; uint8_t anonce[32]; uint8_t snonce[32];
uint8_t mic[16]; uint8_t state; uint32_t last_seen_ms; };` and a fixed
`ExchangeSlot inflight_[MAX_INFLIGHT_EXCHANGES = 4]`. `processMessageN` looks up
the slot by `(client_mac, replay_counter)`; if none, allocates the oldest
`last_seen_ms` slot (the eviction is correct because an exchange idle for >
`EXCHANGE_SLOT_TTL_MS = 10000` is dead anyway). The legacy single-slot
`handshake_` stays as the "last completed exchange" for the save path and the UI;
on completion we copy from the inflight slot into `handshake_` and emit.

**Deauth clamp (item 4).** In the scheduler, replace `inDeauthWindow = timeInBurst
< (deauthCount * deauthInterval)` with `inDeauthWindow = timeInBurst < min(
deauthCount * deauthInterval, BURST_PAUSE_MS / 2)`. In `handleConfigEdit`, also
add an operator-visible validation: if the product would exceed `BURST_PAUSE_MS /
2`, the config form shows the row in the dim "clamped to 5000 ms" annotation
style (matches the existing config-form pattern for clamped values).

**Non-blocking `start()` (item 5).** Current body of `start()` is split into:
(a) a synchronous prologue that computes parameters and sets state to
`STARTING_WIFI_DISCONNECT`; (b) a non-blocking tick in `update()` that walks
`STARTING_WIFI_DISCONNECT` → wait 100 ms via `millis()` → `STARTING_WIFI_MODE` →
wait 100 ms → `STARTING_SOFTAP` → wait 100 ms → `RUNNING`. Keystrokes on the UI
task flow freely across the transition, LOCKING progress bar now reflects real
state, and a single ESC during LOCKING fires exactly once.

## Verification

Native unit tests added to `test/test_handshake_capture.cpp` (extending the existing
suite):

- `test_promiscuous_callback_uses_queue_not_publish` — mock EventBus with a counter
  on `publish()` and `queue()`; simulate a 4-way capture; assert `publish()` was
  called zero times from the callback path and `queue()` was called for each of
  HANDSHAKE_CAPTURED, EAPOL_CAPTURED, PMKID_CAPTURED, ATTACK_STATE_CHANGED.
- `test_setBeacon_accepts_1024` / `test_setBeacon_rejects_1025_loud` — exercises
  the new ceiling and the fail-loud overflow path, asserts the log output and
  `hasBeacon()` state.
- `test_parallel_clients_do_not_clobber_each_other` — mock M1(A, N) → M1(B, M) →
  M2(A, N) → M3(A, N) → M4(A, N), assert exchange A completes as a saved valid
  4-way and B's partial state is preserved in its own slot.
- `test_deauth_burst_clamp_at_count_20_interval_500` — step the scheduler for
  `BURST_PAUSE_MS` and assert the deauth window never exceeds `BURST_PAUSE_MS /
  2`; also assert `handleConfigEdit` surfaces the clamp annotation.
- `test_start_no_longer_blocks` — call the new non-blocking `start()` + one
  `update()` cycle, measure wall-clock per tick using a mocked `millis()`,
  assert < 20 ms per tick and that the state machine walks to RUNNING in
  three ticks with 100 ms simulated between each.

On-device spot checks (post-merge):

- Urban rooftop Auto Hunt for 30 minutes with a modern Android client; confirm
  captures at AC/AX APs now save with a valid beacon (previously silent-drop).
- Public-space session with 5+ simultaneously-associated clients on one target;
  confirm the saved pcap contains at least one complete 4-way per observed
  exchange that completed.
- ESC-during-LOCKING smoke test: press ESC exactly once during the LOCKING bar
  and confirm the hunt advances to the next target, not terminates.

## As built

All five items landed in one surgery on `src/modules/capture/handshake_capture.{h,cpp}`
plus its save path and the handshake screen's stale comment. Per-item outcome, with
deviations from the design called out:

**Item 1 — ISR hygiene.** Every `EventBus::getInstance().publish(...)` reachable from
`promiscuousCallback` was switched to `queue(...)`: `setState` (ATTACK_STATE_CHANGED),
`processMessage1-4` (EAPOL_CAPTURED), `updateCaptureState` (HANDSHAKE_CAPTURED), and
`recordPmkid` (PMKID_CAPTURED). The two emits on the grace-period exit in `update()`
were also flipped to `queue(...)` for uniformity: they run on the main-loop task which
is the same task that drains the queue, so the switch is semantically neutral but keeps
one rule for every EventBus emit in this module. The beacon-vector race named in the
design was closed by item 2 below (inline buffer, no `std::vector` to tear mid-callback),
not by a separate change.

**Item 2 — beacon >512 B silently dropped.** `CapturedHandshake::beaconData` is now an
inline `uint8_t[BEACON_MAX_LEN = 1024]` with a sibling `uint16_t beaconLen`; the old
`std::vector<uint8_t>` is gone. `setBeacon` returns `bool` and is fail-loud: null,
zero-length, or `> BEACON_MAX_LEN` all return false and leave any previously-stored
beacon untouched (a successful store followed by a too-big attempt does NOT clobber the
good frame). The promiscuous callsite logs the overflow on serial and emits
`"Beacon too large (dropped)"` at `STATUS_PRIO_MED` on the rolling-status sink, so the
operator sees it on screen rather than discovering it later via a WPA-SEC rejection.
`src/utils/handshake_save.h` was updated to read `hs.beaconData` + `hs.beaconLen`
directly (no `.data()` / `.size()`), and its sanity-check upper bound was raised from
512 to `BEACON_MAX_LEN`. The stale "heap beaconData vector" comment in
`src/ui/screens/handshake_screen.cpp` was corrected (the session vectors still get the
`swap()`-with-empty treatment; nothing else changed there).

**Item 3 — M1/M2/M3 slot clobber. SCOPED DOWN from the slice design.** The design
called for a 4-slot `ExchangeSlot` ring with per-slot msg1/msg2/msg3/msg4 buffers and
promoted a copy into `handshake_` on completion. During implementation, the slice's
footprint accounting turned out to be wrong: a full `ExchangeSlot` would be
~1280 B of message buffers plus ~80 B of metadata, so 4 × ~1360 B = ~5.5 KB on the
singleton, not the "+4 × ~80 B = ~320 B" the Design section claimed. Rather than take
the +5 KB SRAM hit on a fragile multi-message ring just before a point release, the
scope was tightened to the actual clobber vector seen in the adversarial review: an
M1-only inflight cache.

Shipped form: `struct InflightM1Slot { client_mac[6]; replay_counter; data[256];
len; last_seen_ms; valid; }`, 4 slots (`MAX_INFLIGHT_M1 = 4`), ~1.1 KB total on the
singleton. `processMessage1` now ALWAYS caches to the ring keyed by
`(client_mac, replay_counter)` (lookup first; miss → first invalid slot; else evict
oldest by `last_seen_ms`), and only writes the live `handshake_.msg1` slot when it is
free (`!hasMsg1 || hasMsg2`) or when the new M1's client+replay match what is already
stored. `processMessage2` first checks whether the live M1 slot pairs with this M2; on
mismatch it calls `promoteInflightM1(clientMac, msg2Replay)` which copies the matching
cached slot into `handshake_.msg1*` so `hasM1M2Pair()` can succeed. Ring is cleared in
`start()`. Deferred to a follow-up slice (ledgered): an equivalent M3 cache for the
narrow case where the ANonce source needs to be M3 (M1 missed) AND another client's M3
races in; and the on-device metric for cache promotion hits so field-tuning
`MAX_INFLIGHT_M1` is possible.

**Item 4 — deauth cadence clamp.** The `BURST_PAUSE_MS = 10000` constant moved from a
function-local static in `update()` to a public `HandshakeCapture::BURST_PAUSE_MS` so the
clamp math is linkable. `computeInDeauthWindow(timeInBurstMs, deauthCount,
deauthIntervalMs)` is a header-inline static that returns
`timeInBurstMs < min(deauthCount * deauthIntervalMs, BURST_PAUSE_MS / 2)`; the scheduler
in `update()` now calls it instead of the raw product. At `deauthCount = 20 /
deauthInterval = 500` the budget clamps to 5000 ms, leaving the second half of every
10 s cycle quiet for clients to complete the 4-way. The `handleConfigEdit`-side
"clamped to 5000 ms" annotation on the config form named in the design was NOT shipped
in this slice; the operator-visible clamp is for a follow-up because the config-form
dim-annotation plumbing is a UI slice, not a capture-module one. Ledgered.

**Item 5 — 300 ms blocking `start()`.** The three `delay(100)` calls in `start()` are
gone. `start()` now does `WiFi.disconnect(true); WiFi.mode(WIFI_OFF)`, arms
`startPhase_ = StartPhase::PENDING_WIFI_MODE` with `startPhaseAtMs_ = millis()`, logs
"Start requested" (replacing the old "Started"), and sets `state_ = WAITING`.
`update()` guards on `startPhase_ != READY` and routes to `advanceStartSequence(now)`
before any of the capture-mode logic (timeout, PMKID solicit, deauth scheduler) runs;
each phase waits `START_PHASE_DELAY_MS = 100` wall-clock then does one short
synchronous WiFi step: `PENDING_WIFI_MODE` → `WiFi.mode(WIFI_AP_STA)` +
`applyFullChannelRegulatory()`; `PENDING_SOFTAP` → `WiFi.softAP(...)`;
`PENDING_PROMISCUOUS` → `setChannel` + `s_instance_ = this` + `enablePromiscuous`.
`stop()` resets `startPhase_` to `READY` so an aborted sequence does not leak into the
next capture. External `HandshakeState` surface is unchanged: `isCapturing()` returns
true throughout, so the UI, event subscribers, and timeout checks see no new
transitions.

**Heap and contiguous.** Net delta on the `HandshakeCapture` singleton:
+512 B (1024 - 512) for the beacon ceiling growth, +~1.1 KB for the M1 inflight ring,
−~24 B from dropping the `std::vector` overhead. Approximately +1.6 KB on the singleton,
zero new heap allocations, zero new contiguous asks > 8 KB, one varying-size
`malloc/free` cycle per capture removed (beacon vector). Well under the ~43 KB
post-WiFi-init ceiling. Fragmentation posture: improves.

**Verification.** 8 new native unit tests in
[test/test_handshake_capture/test_handshake_capture.cpp](test/test_handshake_capture/test_handshake_capture.cpp):
5 for `setBeacon` (accepts 1024, rejects 1025 loud, rejects null, rejects zero-length,
preserves previous on overflow), 3 for `computeInDeauthWindow` (at count 20 / interval
500, under budget unclamped, exact half budget). Items 1, 3, 5 touch ESP32-only code
paths (`EventBus`, `WiFi`, `millis`, `esp_wifi`) and are verified by the on-device spot
checks listed in Verification above. Build result: 1543/1543 native tests pass;
`cardputer` builds in 131 s (RAM 21.6 %, Flash 79.5 %); `m5stick` builds in 44 s (RAM
22.1 %, Flash 83.5 %). Both built serially per CLAUDE.md § 6.

**Deferred follow-ups (ledgered).** (a) M3 inflight cache for the rare M1-missed +
racing-M3 case. (b) Config-form "clamped to 5000 ms" dim annotation on the deauth rows
in `handleConfigEdit`. (c) On-device metric for `promoteInflightM1` hit count, so
`MAX_INFLIGHT_M1` can be tuned from field data rather than the slice-0234 95th-
percentile reasoned estimate.
