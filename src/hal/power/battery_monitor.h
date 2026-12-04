#pragma once

/**
 * @file battery_monitor.h
 * @brief Periodic battery-level edge detector that publishes BATTERY_LOW /
 *        BATTERY_CRITICAL on threshold crossings (slice-0194).
 *
 * The on-device level reader is `M5.Power.getBatteryLevel()` (0..100, or -1
 * when the platform does not support it). The reader is injected as a
 * function pointer so native tests drive levels directly without pulling the
 * M5Unified stack into the native build. Hysteresis gaps (LOW enter<=20,
 * exit>=25; CRITICAL enter<=5, exit>=10) prevent a bus flap when the reading
 * sits on the boundary. Recovery is silent: only entry into a bad state
 * publishes, because the SessionRecorder (ADR-0033) logs edge-into, not
 * edge-out-of.
 */

#include <cstdint>

namespace adversary {

class BatteryMonitor {
public:
    using LevelReader = int (*)();

    // Values are prefixed to dodge Arduino.h's LOW/HIGH macros.
    enum class Level : uint8_t { kNormal, kLow, kCritical };

    static constexpr uint8_t  kLowEnterPercent      = 20;
    static constexpr uint8_t  kLowExitPercent       = 25;
    static constexpr uint8_t  kCriticalEnterPercent = 5;
    static constexpr uint8_t  kCriticalExitPercent  = 10;
    static constexpr uint32_t kDefaultPeriodMs      = 10000;

    BatteryMonitor(LevelReader reader, uint32_t periodMs = kDefaultPeriodMs);

    void update(uint32_t nowMs);

    Level current() const { return m_level; }

private:
    LevelReader m_reader;
    uint32_t    m_periodMs;
    uint32_t    m_lastSampleMs;
    bool        m_sampled;
    Level       m_level;
};

}  // namespace adversary
