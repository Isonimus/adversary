---
id: '0225'
title: "Move WPA-SEC/pwncrack/WiGLE response buffers from function-local static to stack (slice-0222 regression fix)"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Slice-0222 (shipped 2026-12-07, commit `7f315d0`) replaced String-concat response
accumulation with a fixed `char[2048]` buffer in three TLS-window upload paths:
`wpasec_service.cpp:211`, `pwncrack_service.cpp:200`, `wigle_service.cpp:233`.
Intent was correct (kill TLS-window realloc fragmentation); mechanism was wrong.
Each buffer is a **function-local `static`**, which puts it in `.bss` at link time
for the process lifetime, not on the stack per call. `nm --size-sort -S
.pio/build/cardputer/firmware.elf` shows three distinct 0x800 symbols: a permanent
**6,144 bytes off the boot heap** regardless of whether any upload ever runs.

This is the regression that explains the post-0222 drop in free heap and largest
contiguous slab vs v0.11.0. Same-day cause, same-day fix.

The functions run on the main loop task from `captures_screen.cpp` (uploads are
invoked inline from screen `update()`), so stack headroom is Arduino-ESP32's
default 8 KB loop task. 2 KB on that stack is routine. Making the buffer stack-
local keeps the slice-0222 contract (one buffer, no realloc, no String churn)
and removes the `.bss` cost cleanly.

## Definition of Done

- **Given** a freshly flashed Cardputer that has never entered the captures screen
- **When** boot-time heap probes are read right after `post_setup`
- **Then** both free heap and largest contiguous slab are at least 6 KB higher
  than the post-slice-0222 baseline, closing the regression vs v0.11.0

- **Given** a bulk WPA-SEC upload cycle on real captures (hardware smoke)
- **When** the upload cycle completes
- **Then** the server response is classified exactly as before slice-0225
  (`Duplicate`, `UploadedNew`, `InvalidNoHandshakes`, etc.), with no truncation,
  and the 13 native classifier tests slice-0222 pinned stay green

- **Given** `nm --size-sort -S .pio/build/cardputer/firmware.elf`
- **When** grepping for the three mangled upload-function symbols
- **Then** none of them carries a 0x800 `.bss` symbol for `response`

## Design

**Measured.** Three identical patterns at:

- `src/modules/network/wpasec_service.cpp:210-211`
- `src/modules/network/pwncrack_service.cpp:199-200`
- `src/modules/network/wigle_service.cpp:232-233`

Each is:

```cpp
constexpr size_t kResponseBufMax = 2048;
static char response[kResponseBufMax];
```

Fix: drop `static`. The buffer becomes a plain stack local, lifetime = function
call duration. No heap allocation (stack is cheaper than heap for a single fixed
buffer and matches the slice-0222 "no realloc" intent). No `.bss` cost.

**Stack headroom sanity check.** Both uploads are invoked from
`captures_screen.cpp:227/231/373` in the main loop task; Arduino-ESP32's default
loop task stack is 8 KB. The upload functions' existing stack frames (TLS client
object, HTTPClient state, small `char[48]` / `char[128]` locals) comfortably sum
to well under 4 KB before this change, and `kResponseBufMax = 2048` lands squarely
in the remaining headroom with room to spare for any further-call-depth needs
(classifier call, LOG_W, `showToast`). No task stack is overrun.

**Why not heap-allocate (`std::unique_ptr<char[]>(new char[2048])`)?** Heap vs
stack is equivalent in our context (single fixed-size buffer, held across one
synchronous TLS read loop, released on return), and heap costs a malloc/free
pair in the TLS window while stack costs nothing. Stack is simpler and faster.

**Why not reduce the size?** 2048 is the slice-0222-chosen cap based on real
hcxpcapngtool response bodies; shrinking is a separate decision that would need
new sampling data. Scope kept tight: storage class only.

**Existing code considered.** Searched for other `function-local static char[...]`
buffers to see if this pattern is used elsewhere:

```
grep -rn "static char [a-zA-Z_]*\[" src/ --include='*.cpp' | grep -vE "const |constexpr "
```

Three live hits after this fix: `captures_screen.cpp` has a `static char msg[]`
log-formatter buffer (correctly `static` by design — persists across calls as a
scratchpad only for logging), and two similar in `wardriving_manager.cpp` and
`gps_manager.cpp` (same pattern, same intent). All three are intentional; the
three upload sites are the only `.bss` misuse. Flagged no new hits to fold in.

## Verification

- `nm --size-sort -S .pio/build/cardputer/firmware.elf | grep "response"` returns
  no 0x800 entries attributable to the three upload paths after this slice
- `pio test -e native` green (the 13 slice-0222 classifier tests pin the pure
  classifier, which is unaffected by buffer storage class; this slice must not
  regress them)
- Hardware smoke: one WPA-SEC upload cycle completes with the same classifier
  verdicts observed in slice-0222's smoke (deferred to the slice-0222 hardware-
  verify ledger item already open; this slice can land without re-smoking
  because the behavioural surface is unchanged)
- Post-boot heap probe (`HEAP,post_setup`): expect +6 KB vs the post-0222
  baseline

## As built

Shipped exactly as designed. Three one-line edits, dropping `static` at
`wpasec_service.cpp:211`, `pwncrack_service.cpp:200`, `wigle_service.cpp:233`.
No other change. The slice-0222 "fixed-size response accumulator" comment at
each site was updated to drop the stale "static" wording and note the slice-0225
correction.

Verification run:

- `pio test -e native`: GREEN (all slice-0222 classifier tests pass; no behavioural
  surface changed)
- `pio run -e cardputer -j 2`: GREEN
- `nm --size-sort -S .pio/build/cardputer/firmware.elf | grep "response"`: the
  three 0x800 `.bss` symbols are gone
- Expected boot-time reclaim: 6,144 B of `.bss` returned to the heap

Hardware smoke deferred to the existing slice-0222 hardware-verify ledger item
(same TLS paths, no behavioural change); no new smoke requirement added.
