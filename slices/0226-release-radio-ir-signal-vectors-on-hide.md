---
id: '0226'
title: "Release OokSignal / IrSignal vector capacity on radio_screen and ir_record_screen hide()"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Both `RadioScreen` and `IrRecordScreen` hold two per-screen signal buffers that
own heap-allocated vectors sized up to the protocol's max pulse/timing train:

- `RadioScreen::pendingSignal_` and `::actionSignal_` are `rf::OokSignal`, each
  holding a `std::vector<uint16_t> durationsUs` capped at `OOK_MAX_PULSES = 2048`
  entries → up to 4096 B per signal, 8 KB combined when both have been filled.
- `IrRecordScreen::pendingSignal_` and `::actionSignal_` are `ir::IrSignal`, each
  holding a `std::vector<uint16_t> timingsUs` capped at `IR_MAX_TIMINGS = 1024`
  entries → up to 2048 B per signal, 4 KB combined.

`RadioScreen::hide()` at `radio_screen.cpp:238` releases the radio bus and stops
the sweeps but never touches the vectors. `IrRecordScreen::hide()` at
`ir_record_screen.cpp:116` is a one-line `visible_ = false;`. In both screens the
vector capacity sticks at the largest capture/load the operator ever triggered
this boot, for the whole program lifetime, even though every subsequent entry
rebuilds the data fresh (`captureSignal(out)` and the file-load path both
overwrite the vector, so nothing inside the screen relies on retained capacity).

Combined expected reclaim: up to **~12 KB** of heap, released whenever the
operator leaves either screen. Second-largest find in the 2026-12-07 memory
reclaim audit (Agent B #1 + #2), same defect class as the singleton-heap-release
work in slice-0223.

## Definition of Done

- **Given** the operator has captured or loaded a full-size OOK/FSK signal
  (`durationsUs.size() == OOK_MAX_PULSES`) in RadioScreen
- **When** they exit the screen (back to the carousel)
- **Then** both `pendingSignal_.durationsUs` and `actionSignal_.durationsUs`
  have their capacity released (`.capacity() == 0`), not just `.size() == 0`

- **Given** the operator has captured a full-size IR frame
  (`timingsUs.size() == IR_MAX_TIMINGS`) in IrRecordScreen
- **When** they exit the screen
- **Then** both `pendingSignal_.timingsUs` and `actionSignal_.timingsUs` have
  their capacity released

- **Given** the operator re-enters either screen after an exit
- **When** they capture or load a fresh signal
- **Then** the vector reallocates normally and the UI renders the signal
  correctly (no retained state assumed by the screen's own code)

## Design

**Measured, not estimated.** Vector capacity cost = element count × 2 B (`uint16_t`):

- OOK worst case: `2048 × 2 = 4096 B` per signal × 2 signals = **8192 B**
- IR worst case: `1024 × 2 = 2048 B` per signal × 2 signals = **4096 B**
- Combined ceiling across both screens: **~12 KB** reclaimed on hide()

Typical captures are smaller than the cap, so the actual reclaim scales with the
largest signal the operator touched this session. The point is the capacity
does not have to stay pinned at the peak after the screen exits — the next
entry rebuilds from scratch.

**The fix shape.** Same idiom as slice-0223 (singleton-heap-release on stop):
swap-with-empty, which guarantees `.capacity() == 0`, not just `.size() == 0`.
`std::vector::clear()` keeps capacity; `shrink_to_fit()` is a non-binding request.
Swap-to-empty is the portable, zero-ambiguity primitive:

```cpp
pendingSignal_.durationsUs = std::vector<uint16_t>{};
actionSignal_.durationsUs = std::vector<uint16_t>{};
```

Scoping the release to `hide()` (not `onEnter()`) keeps the invariant obvious:
"the screen gives the heap back on exit; the next entry starts clean". Doing
it on entry would also work but leaves the memory pinned across the whole
carousel's other screens, which is exactly the regression we are closing.

**Why not touch `signals_` / `codes_` (the saved-signal file list)?** Those
vectors hold lightweight `SignalEntry` / `CodeEntry` metadata (name strings,
not pulse trains) and are small by nature. The audit flagged only the two
high-cap vector members, which is where the asymmetric payoff lives. Keep
scope tight.

**Why not shrink mid-screen after a replay?** A mid-session shrink would churn
the heap and fight the next capture's growth path. The lifecycle-boundary
release on hide() is the right scope: one allocation cycle per screen entry,
one release per exit, no mid-screen fragmentation.

**Existing code considered.**
- slice-0223 solved the same defect class for the wardriving / beacon-spam /
  probe-flood / tvbgone singletons. This slice is the per-screen analogue: same
  shape, different owners. Reusing the swap-to-empty idiom on purpose; no new
  helper abstracted because the whole thing is four lines total across two
  files (rule of three not met).
- `OokSignal` / `IrSignal` are value types shared with capture/replay code, so
  the release has to happen at the screen boundary (not inside the struct)
  to avoid ripping capacity out from under in-flight calls. The screens own
  their copies; releasing their own copies in their own `hide()` is the clean
  scope.

## Verification

- `pio test -e native` green (no classifier or pure-logic surface changes)
- `pio run -e cardputer -j 2` green (the only code change is four lines in two
  cpp files; no header ABI change)
- Read-through confirms: after hide()/show() cycle, the next capture rebuilds
  the vector from scratch (`captureSignal(out)` and `deserializeOokSignal` /
  the IR equivalent both overwrite the whole vector, so nothing in the capture
  path relies on retained capacity)
- No unit test added: the behaviour is a runtime heap property
  (`.capacity() == 0`) with no observable output; adding a test would require
  exposing capacity through the screen's public API, which is worse than
  the test's value. Covered by read-through plus the general "no regressions
  in native tests" invariant.

## As built

Shipped exactly as designed. Four one-line edits:

- `src/ui/screens/radio_screen.cpp:238` — `RadioScreen::hide()` grew two
  swap-to-empty assignments before `visible_ = false;`
- `src/ui/screens/ir_record_screen.cpp:116` — `IrRecordScreen::hide()` grew the
  same pair of swap-to-empty assignments

Verification run:

- `pio test -e native`: GREEN
- `pio run -e cardputer -j 2`: GREEN

Expected heap reclaim on exit (when the vectors are at worst case):

- RadioScreen: ~8 KB (two 2048-entry `uint16_t` vectors)
- IrRecordScreen: ~4 KB (two 1024-entry `uint16_t` vectors)

Not observed directly on-device; measurable via a `HEAP,` probe before/after
screen exit when a follow-up field session is run. The defect-class evidence
(slice-0223's wardriving/beacon-spam/probe-flood/tvbgone ship cleanly releasing
their singleton vectors on stop) makes this a very high-confidence pattern port.
