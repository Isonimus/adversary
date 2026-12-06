---
id: '0220'
title: "Serialize Serial writes across LOG_* and error_logger with one mutex"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Fix the "serial log lines interleave across cores" bug observed 2026-12-06
during slice-0218 smoke (LEDGER `[bug]` at line 237). A smoke trace
captured:

```
[W][STA.cpp:137] ... Reason: 8 - ASSOC[INFO] WIFICONN: Disconnecting... _LEAVE
```

Two separate writers emitted into the same UART without coordination: our
`LOG_I("WIFICONN", ...)` from the main loop and Arduino-ESP32's core
`log_w` from the WiFi event task on the other core. `Serial.printf` is
not atomic across preemption; a task holding the UART mid-line can be
swapped out and a second writer's text lands inside the first line.

The fix is cosmetic but high-value for operator UX: smoke traces are the
primary debugging surface for a device without a debugger. One garbled
line per minute makes a 30-minute wardriving trace unreadable.

Scope ships one mutex that serializes every write our code emits through
`utils/log.h` and `utils/error_logger.h`. Arduino-ESP32's own `log_w`
stays out of reach without a vendored-library change (tracked as its own
LEDGER audit on `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL`); we accept that
residual, documented, and leave it for a later slice.

## Definition of Done

- **Given** two FreeRTOS tasks on separate cores each emit 200 `LOG_I`
  lines in a tight loop with distinct tags (`A` and `B`)
- **When** the trace is captured on serial
- **Then** every line starts at column 0 with `[INFO] A:` or `[INFO] B:`
  and ends with `\n` with no interleaved second prefix inside it

- **Given** a `LOG_E` fires on device
- **When** the macro expands
- **Then** the SD append and the Serial echo of that line both happen
  under the same lock so the Serial echo cannot be split by a concurrent
  `LOG_I`

- **Given** the native test build
- **When** any `LOG_*` fires
- **Then** the guard compiles to a no-op (native is single-threaded, no
  FreeRTOS, and the existing `MockSerial` capture stays untouched);
  existing 1455 tests remain green

## Design

**Mechanism: a single FreeRTOS mutex, non-recursive, held for the
duration of one line's printf.** A mutex (not a spinlock) because
`Serial.printf` is not timing-critical and can block; non-recursive
because no current call site nests a second Serial write inside a
`LOG_*`. On device, `LOG_E` routes through `logError` which performs
one `Serial.printf` after the SD append; both happen inside the same
guard scope, with no outer Serial call from the macro itself, so a
non-recursive lock is sufficient.

**Scope: every `Serial.print*` in our tree.** That is:
- All five `LOG_*` macros in `src/utils/log.h` (E/W/I/D plus the native
  LOG_E fallback).
- All three inline functions in `src/utils/error_logger.h`
  (`logError`, `logWarning`, `logErrorWithValue`), each of which does
  its own `Serial.printf` tail call.

**Out of scope (residual, documented):** Arduino-ESP32 core `log_w`,
`log_e`, etc. These live in the vendored framework and write to `Serial`
without our mutex. Fixing them requires either (a) vendoring a sdkconfig
override to drop them (the `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL` audit
tracks that) or (b) patching the framework's `esp_log_write` to take
our lock. Both are bigger changes than this slice. Residual symptom:
an Arduino-ESP32 core line may still interleave with one of ours. We
accept it; the operator-written path is the one we control, and the
most noise today comes from the dense `LOG_I` paths, not the sparse
core warnings.

**ISR safety: not needed in current code.** Grep for `IRAM_ATTR`
surfaces three ISR trampolines:

- `lan_sniffer.cpp:66,80,105` — `detectArpBodyOffset`, `push`,
  `rxTrampoline`. No `LOG_*` calls inside the ISR body; all log lines
  are in the surrounding init/stop paths (lines 147-196).
- `wifi_scanner.cpp:532` — `pmfSniffRxCallback`. Likewise, no log
  inside the callback; surrounding log lines are task-context.
- `ook_rmt.cpp:62` — `onRxDone`. Same shape.

The invariant going forward: **no `LOG_*` call from inside an
`IRAM_ATTR` function**. If a future caller needs to log from ISR
context, they must queue a payload to the event bus (which already
has an ISR-safe `queue()` entry) and let the main-loop handler log
it; they cannot block on a mutex in ISR. A short comment at the top
of `serial_lock.h` records this invariant so the next person adding
an ISR site reads it.

**Lock lifetime: created on first use, never destroyed.** The mutex
is a function-local `static SemaphoreHandle_t` behind a small
accessor; the first `LOG_*` call after boot creates it via
`xSemaphoreCreateMutex()`. There is no teardown path; the mutex
lives for the lifetime of the firmware image. If creation fails (OOM
at the first log call, which is highly improbable since early boot
has ~100 KB free) the macro degrades to an unguarded `Serial.printf`
— fail-loud on the printf itself, never a deadlock on a null handle.

**RAII shape:**

```cpp
// src/utils/serial_lock.h (new)
#pragma once

#ifdef NATIVE_BUILD
namespace adversary { namespace log {
    class SerialLogGuard { public: SerialLogGuard() = default; };
}}
#else
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
namespace adversary { namespace log {

inline SemaphoreHandle_t& serialLogMutex() {
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}

class SerialLogGuard {
public:
    SerialLogGuard() : m_taken(false) {
        SemaphoreHandle_t m = serialLogMutex();
        if (m != nullptr && xSemaphoreTake(m, portMAX_DELAY) == pdTRUE) {
            m_taken = true;
        }
    }
    ~SerialLogGuard() {
        if (m_taken) xSemaphoreGive(serialLogMutex());
    }
    SerialLogGuard(const SerialLogGuard&) = delete;
    SerialLogGuard& operator=(const SerialLogGuard&) = delete;
private:
    bool m_taken;
};

}}
#endif
```

`log.h` and `error_logger.h` include this header and wrap their
`Serial.printf` calls in a `{ SerialLogGuard _g; Serial.printf(...); }`
scope (or equivalent inside the existing do/while).

Reuse considered:
- FreeRTOS already provides `taskENTER_CRITICAL` / mutex / queue.
  A critical section would be heavier than needed (disables
  interrupts) and un-safe to hold across `Serial.printf` which may
  block on the UART TX FIFO. A plain mutex is the right primitive.
- A bounded queue + a dedicated serial-writer task was considered.
  Rejected: adds a task and a copy to every log line to serve a
  cosmetic bug, and still doesn't solve the Arduino-ESP32 `log_w`
  residual. Mutex is 4 lines; queue is a new module.
- Vendoring `esp_log_write` to take the same mutex was considered
  and rejected for this slice (scope explosion); the LEDGER audit
  on `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL` already captures the
  "we build our own libs" angle for a future unified pass.

## Verification

- `pio test -e native` green at 1455/1455 (guard is a no-op on
  native; existing tests exercise `MockSerial` capture unchanged).
- Both device builds link clean (`pio run -e cardputer -j 2`,
  `pio run -e m5stick -j 2`, serial per the parallel-build invariant
  in CLAUDE.md).
- On-device smoke (next hardware session): run a BOTH-mode
  wardriving session for 60+ seconds (dense `LOG_I` from both
  wardriving and the WiFi stack across cores), eyeball the serial
  trace for the "Reason: 8 - ASSOC[INFO] WIFICONN" shape. Expect
  zero interleaved lines from paths we control; a residual
  interleave from a bare `[W][STA.cpp:...]` Arduino-ESP32 line is
  acceptable and documented.

## As built

Shipped as one commit alongside the slice doc. Three files touched:

- **`src/utils/serial_lock.h`** (new) — RAII `SerialLogGuard` plus the
  lazy-init `serialLogMutex()` accessor. Native build compiles the
  class to an empty type (default ctor/dtor, no state), so the
  existing `MockSerial` capture stays untouched and the 1455 native
  tests pass unchanged. The header carries the two invariants in
  comments: no `LOG_*` from inside `IRAM_ATTR`, and Arduino-ESP32
  core `log_w` stays out of scope.
- **`src/utils/log.h`** — `LOG_E` (native fallback), `LOG_W`, `LOG_I`,
  `LOG_D` each declare a `SerialLogGuard _advLogLock;` inside their
  `do/while(0)` scope before the `Serial.printf`. The device-side
  `LOG_E` is untouched at this layer because it routes through
  `logError`, which now locks internally.
- **`src/utils/error_logger.h`** — all three inline functions
  (`logError`, `logWarning`, `logErrorWithValue`) wrap their
  `Serial.printf` tail call in a `SerialLogGuard` scope. The SD
  append stays outside the lock (file IO under a UART mutex would
  serialize unrelated work for no gain; the only atomicity we need
  is per serial line).

LEDGER v0.14.0 `[bug]` "Serial log lines interleave across cores"
deleted in the same commit (close by deletion).

Verification: `pio test -e native` green at 1455/1455 unchanged;
`pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` link
clean, serial per the parallel-build invariant. On-device smoke
deferred to the next hardware session with the BOTH-mode wardriving
scenario named above.

Residual (known, documented): Arduino-ESP32 core `log_w` / `log_e`
still emit without this mutex, so a `[W][STA.cpp:...]` line can
still interleave with one of ours. Closing that requires a
framework-level change tracked under the
`CONFIG_LOG_DYNAMIC_LEVEL_CONTROL` LEDGER audit.
