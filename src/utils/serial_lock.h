#pragma once

/**
 * @file serial_lock.h
 * @brief Mutex guard for serializing writes to Serial (slice-0220).
 *
 * Every Serial.print* in our tree (utils/log.h LOG_* macros and
 * utils/error_logger.h inline functions) wraps its write in a SerialLogGuard
 * RAII scope. Without it, two tasks on separate cores can each start a
 * printf into the same UART and have their text interleaved mid-line
 * (observed 2026-12-06 as "Reason: 8 - ASSOC[INFO] WIFICONN: ...").
 *
 * The mutex is created lazily on first use and lives for the firmware's
 * lifetime; there is no teardown. If creation fails the guard degrades
 * to no-op so the macro still prints, unguarded, rather than deadlock.
 *
 * INVARIANT: no LOG_* call from inside an IRAM_ATTR function. The guard
 * takes a blocking mutex, which is unsafe in ISR context. ISR sites
 * that need to surface state must queue to the event bus (ISR-safe
 * EventBus::queue entry) and log from the main-loop handler.
 *
 * Out of scope: Arduino-ESP32 core log_w / log_e / etc. live in the
 * vendored framework and write to Serial without this mutex; a core
 * line may still interleave with one of ours. Tracked separately as
 * the CONFIG_LOG_DYNAMIC_LEVEL_CONTROL LEDGER audit.
 */

#ifdef NATIVE_BUILD

namespace adversary {
namespace log {

class SerialLogGuard {
public:
    SerialLogGuard() = default;
    ~SerialLogGuard() = default;
    SerialLogGuard(const SerialLogGuard&) = delete;
    SerialLogGuard& operator=(const SerialLogGuard&) = delete;
};

} // namespace log
} // namespace adversary

#else

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace adversary {
namespace log {

inline SemaphoreHandle_t serialLogMutex() {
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
        if (m_taken) {
            xSemaphoreGive(serialLogMutex());
        }
    }
    SerialLogGuard(const SerialLogGuard&) = delete;
    SerialLogGuard& operator=(const SerialLogGuard&) = delete;

private:
    bool m_taken;
};

} // namespace log
} // namespace adversary

#endif
