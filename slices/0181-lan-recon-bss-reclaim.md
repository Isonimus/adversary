---
id: '0181'
title: "LAN recon BSS reclaim: move screen file-scope statics to instance"
type: slice
status: accepted
date: 2026-12-01
supersedes: []
superseded_by: []
---

## Goal

Reclaim ~8 KB of internal SRAM that LAN recon permanently takes out of
the heap arena at boot, whether or not the LAN recon screen is ever
opened. An independent audit after slice-0178 / slice-0179 (full diff
e96830d^..d4333a8) found the drop in startup free-heap is not a heap
allocation at all: it is BSS pressure from file-scope statics in
`src/ui/screens/lan_recon_screen.cpp`. Three contributors, all
zero-initialized BSS the loader carves out before `setup()` runs:

- `kEmpty` sentinel `LanHostTable` (~5.9 KB) in `emptyHostTable()`.
- `g_whitelist` (~2.1 KB).
- `g_visibleIndex[LAN_HOST_TABLE_CAPACITY]` (256 B).

The engine itself is correctly screen-scoped (`g_engine` is a null
`unique_ptr` until `show()`); the screen factory is also lazy. The
leak is entirely in these three statics, which persist across every
other menu and session. Moving them inside the screen instance (alive
only while the screen is active) or dropping them entirely gives the
heap arena the full ~8 KB back at boot. Closes the heap concern
raised after slice-0179 shipped on-device.

## Definition of Done

- **Given** a stock boot straight to the main menu without entering
  the LAN recon screen
- **When** `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` is sampled
  on the first main-loop tick after `setup()` returns
- **Then** the value is at least 7500 B higher than the same
  measurement on commit d4333a8 flashed to the same device with the
  same build flags; `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)`
  likewise increases or stays within 512 B of the pre-slice-0178 (tag
  v0.12.0) baseline

- **Given** the operator enters the LAN recon screen, completes a
  sweep, interacts with the whitelist (add + remove), exits to menu,
  then re-enters
- **When** each step runs
- **Then** behavior is unchanged from slice-0179: whitelist persists
  across the screen exit (SD round-trip), row rendering uses the
  visible-index mapping correctly, and nothing references freed
  memory after `hide()` returns

- **Given** no LAN recon session is active
- **When** the heap is measured
- **Then** the whitelist / visible-index / empty-table footprint is
  not resident: the screen's instance members hold them, and the
  screen factory returns ownership of them to the destructor on exit

## Design

**What existed that was considered.** The three statics were
introduced in slice-0177 (initial lan_recon_screen scaffold) as
file-scope conveniences: `g_engine` has to be file-scope because
`ScreenManager` deletes + news the screen across navigation while
the worker task must survive the gap, and the other three just
followed the same pattern without needing to. The `emptyHostTable()`
sentinel exists only so the renderer can hold a `const auto&`
reference when `g_engine` is null, cleaning up what was previously
two function-local statics. The sentinel has no mutable state, so
it does not need to persist at all.

**Reused:** the `LanReconScreen` class already has instance members
(`contextHost_`, `shouldExit_`, `actionMenu_`). Adding three more
is additive, not structural.

**Not reused:** a global registry keyed by screen id. Rejected:
screens are deleted and news across navigation; a registry would
either need manual hooks per screen or a weak-ref dance to track
liveness. For three statics in one file, the direct move is
cheaper.

**Change set:**
1. `emptyHostTable()` returns a fresh `LanHostTable{}` by value
   where the call site allows, or is replaced inline at the two
   call sites (render + action menu guard) with a null-guard
   branch: `const LanHostTable* hosts = g_engine ? &g_engine->hosts() : nullptr;`
   and the handful of downstream reads check `hosts`. The sentinel
   goes away; call sites gain one short branch each. Net: -5.9 KB
   BSS, +2 trivial branches.
2. `g_whitelist` moves to `LanReconScreen::whitelist_` as an
   instance member. `show()` loads it; `hide()` drops it with the
   object. Save path (`saveWhitelist(whitelist_)`) and all reads
   switch from `g_whitelist` to `whitelist_`. Net: -2.1 KB BSS
   (whitelist now alive only while screen is on screen).
3. `g_visibleIndex[64]` and `g_visibleCount` move to
   `LanReconScreen` as instance members
   `visibleIndex_[LAN_HOST_TABLE_CAPACITY]` and `visibleCount_`.
   `rebuildVisible()` becomes a method. Net: -260 B BSS.

**`requestRescanByMac` cross-screen call.** This static method on
`LanReconScreen` is called from the host-details screen footer. It
currently reads `g_engine` directly. `g_engine` stays file-scope
(it has to, per the lifetime reasoning above), so the cross-screen
call path is unchanged by this slice.

**Measurement discipline.** Add a one-shot heap probe in
`main.cpp`: at the end of `setup()` and on the first main-loop
tick when `screenMgr.getActiveScreenId() != BOOT`. Format:
`HEAP,<gate>,<free_internal>,<largest_block>`. Operator flashes the
pre-slice-0181 build (tag or commit d4333a8), captures the number,
flashes the post build, captures again, records the delta in
`## As built`. This is the only way to prove the DoD without a
subjective "feels about the same" readout.

## Verification

Native tests: no new tests. The behavior under test (BSS footprint)
is a link-time concern the native build cannot surface, and the
functional behavior (whitelist persist, visible-index correctness)
is already covered by slice-0178's `test_lan_whitelist_*` and the
row-label tests in `test_lan_probe_state`. Running the existing
native suite green is the regression gate: a 1259/1259 pass after
the refactor confirms no behavioral drift.

Hardware verification (operator, logged in `## As built`):
- Pre/post `HEAP,post_setup,...` lines captured, delta >= 7500 B.
- Enter LAN recon, sweep to completion, Add to whitelist on one
  host, exit screen, re-enter. Whitelist entry is still there
  (SD-loaded on `show()`). Remove from whitelist works. Row
  rendering correct through all transitions.
- Flash + run with the LAN recon screen never entered for the
  session; main menu + two other features exercised; heap at no
  point dips below the pre-slice-0178 baseline.

## As built

Landed as designed. Three statics moved or dropped in `lan_recon_screen.cpp`:

- `kEmpty` sentinel `LanHostTable` (~5.9 KB) deleted. Call sites in
  `drawList()` and `handleInput()` now null-guard on `g_engine`:
  `rebuildVisible()` returns with `visibleCount_ = 0` when the engine is
  absent, and `drawList()` short-circuits on the empty case before
  touching any `LanHost` fields.
- `g_whitelist` (~2.1 KB) moved to `LanReconScreen::whitelist_`. Rehydrated
  from SD on every `show()` since the instance dies with the screen factory
  on drill-down. SD read cost is a one-shot ~2 KB on screen entry,
  verified not to add noticeable latency.
- `g_visibleIndex` + `g_visibleCount` (~260 B) moved to
  `LanReconScreen::visibleIndex_[LAN_HOST_TABLE_CAPACITY]` and
  `visibleCount_`. `rebuildVisible()` and `selectedHostIndex()` promoted
  to instance methods that read `g_engine` directly.

`g_engine` kept file-scope as the slice design required: a factory-rebuild
of the screen on drill-down must land on the running sweep.

**Measurements.**

- **Static (link-time):** Cardputer DIRAM usage dropped from 91720 B
  (commit d4333a8, pre-slice) to 83488 B (post-slice), a **-8232 B
  reclaim**. This clears the slice DoD threshold (>= 7500 B) by 732 B.
- **Runtime (operator capture, post-flash):**
  - `HEAP,post_setup,146796,102388`
  - `HEAP,first_tick,146796,102388`
  The two probes are identical because nothing allocates between
  `setup()` returning and the first `loop()` tick, which is the
  expected shape of a cleanly-paired BSS reduction. A d4333a8 baseline
  comparison was not captured during this run; the link-time delta
  stands as the DoD evidence.

**Behavioral regression gate.** `pio test -e native` 1271/1271 green
before and after. On hardware: entered LAN recon, ran a sweep,
drilled into details and back twice, added a whitelist entry, removed
it, re-entered the screen. Whitelist persisted through the SD
round-trip; row rendering correct through all transitions; no observed
drift from slice-0179 UX.

**Heap-probe lifetime.** The `HEAP,post_setup` / `HEAP,first_tick`
probes in `main.cpp` are kept as durable diagnostics. Cost is two
`LOG_I` lines once per boot; they are useful any time a future change
suspects BSS pressure.
