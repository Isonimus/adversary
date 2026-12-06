---
id: '0212'
title: "LAN recon safety nits: IRAM, queue-drop audit, size() lock, HIDDEN comment"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close four small-but-real safety/correctness nits logged against the v0.13.0 LAN recon
subsystem during the final adversarial pass. Each one is too small to deserve its own
slice and all four live inside the same engine + sniffer + host table triad, so they
bundle. From the ledger's `[cleanup-v0.13.0]` section:

- **g.** `LanSniffer::rxTrampoline` is `IRAM_ATTR`, but the helpers it fan-outs into are
  not: `detectArpBodyOffset`, the anonymous-namespace `macHeaderLen`, and `push` all run
  from the WiFi driver's RX task context and are reachable mid-RX while the flash cache
  may be off (SD/NVS write underway). On ESP32 a non-IRAM function call from an
  IRAM-attributed caller while `spi_flash_op` holds the cache off is an immediate
  LoadStoreError panic. Latent until the first time an SD write and an ARP reply
  collide; we have not hit it in field logs but the shape is a known ESP-IDF footgun.

- **e.** `EventBus::queue()` returns `bool` (false on queue-full). The engine calls it
  twice (`LAN_HOST_DISCOVERED` after ARP upsert, `LAN_HOST_UPDATED` after a probe merge)
  and both call sites discard the return. On a saturated queue the event is silently
  dropped, in violation of the global §3 fail-loud rule: the UI then shows a stale list
  with no audit trail for the gap.

- **f.** `LanReconScreen::refreshFooter` and `LanReconEngine::requestTcpProbe` /
  `requestUdpProbe` all read `hosts_.size()` without holding `HostsLock`. The lock
  contract in `lan_recon_engine.h` is explicit: "Every read or write of a LanHost field
  in device code must be held under this lock." The `count_` member that `.size()` reads
  is mutated by the worker's `upsertArp` under the engine-side lock, so an unlocked read
  on core 1 is a formal data race. Aligned size_t reads are torn-free on xtensa in
  practice, but the lock is a few microseconds and the contract is a contract.

- **d.** The `LAN_HOST_FLAG_HIDDEN` doc-comment reads "a later rediscovery still de-dupes
  by MAC", which during review was read as "rediscovery clears HIDDEN". `upsertArp` on
  the existing-host branch only refreshes `ip` + `last_seen_ms`, so HIDDEN persists for
  the life of the sweep session. Current behaviour is the one we want ("Remove **from
  session**" should mean exactly that), so the fix is a comment clarification, not a
  code change: say the flag persists until `clearSession` (new SSID or fresh scan).

## Definition of Done

- **Given** the sniffer trampoline is called by the WiFi driver while an SD write
  holds the flash cache off
- **When** `rxTrampoline` drops through `macHeaderLen` -> `detectArpBodyOffset` ->
  `push`
- **Then** every function in that call chain is linked into IRAM (verified via `nm`
  showing all three symbols in `.iram0.text`)

- **Given** the EventBus queue is saturated with pending events
- **When** the engine publishes a `LAN_HOST_DISCOVERED` or `LAN_HOST_UPDATED`
- **Then** `queue()` returning false emits one `LOG_W("LAN_RECON", ...)` line so the
  drop is visible in serial, and never silently swallowed

- **Given** the UI is reading the host list on core 1 while the worker is upserting a
  freshly-replied host on core 0
- **When** `refreshFooter`, `requestTcpProbe`, or `requestUdpProbe` sample
  `hosts_.size()`
- **Then** the read is taken under a `HostsLock`, matching the lock contract spelled
  out in `lan_recon_engine.h`

- **Given** an operator hides a host via "Remove from session" and the sweep continues
  to see that MAC in subsequent ARP replies
- **When** a reviewer reads the `LAN_HOST_FLAG_HIDDEN` doc-comment
- **Then** the comment states explicitly that the flag persists until `clearSession`;
  no code change

## Design

Four small fixes, each in one place:

1. **IRAM_ATTR on sniffer helpers.** Mark `LanSniffer::detectArpBodyOffset` and
   `LanSniffer::push` with `IRAM_ATTR` in `lan_sniffer.cpp` (the member definitions, not
   the header — ESP-IDF's convention). The anonymous-namespace `macHeaderLen` is
   currently `inline`; keep it `inline` **and** add `IRAM_ATTR`. All three are reachable
   from the IRAM-attributed trampoline; linking any of them into flash means a
   cache-off crash the moment an SD or NVS write overlaps an ARP reply. Native build
   defines `IRAM_ATTR` to nothing (ESP-IDF header path isn't included), so guard the
   attribute behind `#ifdef ESP32`.

2. **Check `EventBus::queue()` returns in `lan_recon_engine.cpp`.** Two call sites, one
   in the ARP ingest path and one in `publishHostUpdate`. Wrap both: `if
   (!EventBus::getInstance().queue(ev)) LOG_W("LAN_RECON", "event queue full, dropped
   <type>");`. The log line names the event type so the operator can tell a host-discover
   drop apart from a host-update drop.

3. **Take HostsLock around `hosts_.size()` reads.** Three sites:
   - `LanReconScreen::refreshFooter` (ui/screens/lan_recon_screen.cpp): wrap the three
     accessor reads (`swept()`, `sweepTotal()`, `hosts().size()`, `saturationDropped()`,
     `state()`) in a `HostsLock` scope. The UI already holds the lock in multiple other
     call sites in the same file.
   - `LanReconEngine::requestTcpProbe` and `requestUdpProbe`
     (modules/network/lan_recon/lan_recon_engine.cpp): wrap the bounds-check in
     `HostsLock lock(this);`. The `compare_exchange_strong` on the atomic request slot
     stays as-is: it is already correctly locked-free.

   Why not just atomic-ize `count_`? Because `count_` is paired with array writes under
   the same lock (the worker writes `hosts_[count_]` then `++count_`), so atomicizing
   the counter alone still leaves a torn read of the row data. The HostsLock is the
   right boundary.

4. **HIDDEN comment clarification.** In `lan_host.h` at the `LAN_HOST_FLAG_HIDDEN`
   enumerator, replace the current doc-comment with wording that makes the lifetime
   explicit: the flag is set by the operator's "Remove from session" and persists
   until `LanHostTable::clear()` runs (new SSID or fresh scan). No code change.

Reuse / alternatives considered:
- EventBus already has a `publish()` call used elsewhere (synchronous dispatch); using
  it instead of `queue()` would avoid the full-queue case. Deliberately not doing that:
  the engine runs on core 0 and `publish()` would fire subscribers (UI redraws, toasts)
  from the worker task, which is exactly what `queue()` exists to avoid. The fix is to
  surface the drop, not to change the dispatch path.
- A single `HostsLock` taken for the whole screen `update()` tick was considered and
  rejected: screen `update()` runs at ~30 Hz and holds the lock longer than needed
  would starve the worker's upsertArp. Short scoped locks around each
  cross-core-touching block (the existing pattern) is already correct.

## Verification

- `pio test -e native` green with the existing suite (no behavioural change to any
  native-reachable code path; LanSniffer is ESP32-only, EventBus queue-full behaviour
  is unchanged on native where the queue is unbounded).
- Both device builds (`cardputer` and `m5stick`) link clean, serially.
- `xtensa-esp-elf-nm` on the cardputer ELF shows
  `LanSniffer::rxTrampoline`, `LanSniffer::detectArpBodyOffset`,
  `LanSniffer::push`, and the anon-ns `macHeaderLen` all in `.iram0.text`
  (verified by grepping `nm -n` output for each symbol and confirming the section
  label).
- Smoke (deferred to hardware): run LAN recon against a /24, confirm no serial
  LoadStoreError during an SD snapshot write; confirm "event queue full" LOG_W appears
  only under deliberate saturation and never under normal use.

## As built

Shipped as a single commit with the slice doc. All four nits closed as designed:

- **g.** `LanSniffer::detectArpBodyOffset`, the anon-ns `macHeaderLen`, and
  `LanSniffer::push` are now `IRAM_ATTR`. `lan_sniffer.cpp` pulls `esp_attr.h` for
  the macro on ESP32 and defines `IRAM_ATTR` as empty on native so the attribute
  travels with the function signature uniformly. Device builds link clean.

- **e.** Both `EventBus::queue()` call sites in `lan_recon_engine.cpp`
  (`ingestArpReply` on `LAN_HOST_DISCOVERED`, `publishHostUpdate` on
  `LAN_HOST_UPDATED`) now check the return and emit `LOG_W("LANENG",
  "event queue full, dropped <type>")` on drop. Tag aligned with the rest of
  the file.

- **f.** `LanReconScreen::refreshFooter` reads `swept/sweepTotal/hosts/.size()/
  saturationDropped/state` under a single scoped `LanReconEngine::HostsLock`,
  matching the lock contract. `requestTcpProbe` / `requestUdpProbe` wrap the
  `hosts_.size()` bounds-check in a scoped `HostsLock` and release before the
  atomic `compare_exchange_strong` (which needs no lock).

- **d.** `LAN_HOST_FLAG_HIDDEN` doc-comment now spells out that `upsertArp` on
  the existing-host branch deliberately does NOT clear HIDDEN and the flag
  persists for the session lifetime; only `LanHostTable::clear` (fresh scan /
  new SSID) resets it. No code change.

Verification: `pio test -e native` green at 1455/1455; both device builds
link clean.
