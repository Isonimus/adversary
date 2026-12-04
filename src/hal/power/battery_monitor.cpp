#include "battery_monitor.h"

#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"

namespace adversary {

BatteryMonitor::BatteryMonitor(LevelReader reader, uint32_t periodMs)
    : m_reader(reader)
    , m_periodMs(periodMs)
    , m_lastSampleMs(0)
    , m_sampled(false)
    , m_level(Level::kNormal)
{
}

void BatteryMonitor::update(uint32_t nowMs) {
    if (!m_reader) return;
    if (m_sampled && (nowMs - m_lastSampleMs) < m_periodMs) return;

    int reading = m_reader();
    m_lastSampleMs = nowMs;
    m_sampled = true;
    if (reading < 0) return;  // reader unsupported on this hardware

    uint8_t percent = (reading > 100) ? 100 : static_cast<uint8_t>(reading);

    Level next = m_level;
    switch (m_level) {
        case Level::kNormal:
            if (percent <= kCriticalEnterPercent)      next = Level::kCritical;
            else if (percent <= kLowEnterPercent)      next = Level::kLow;
            break;
        case Level::kLow:
            if (percent <= kCriticalEnterPercent)      next = Level::kCritical;
            else if (percent >= kLowExitPercent)       next = Level::kNormal;
            break;
        case Level::kCritical:
            if (percent >= kCriticalExitPercent) {
                next = (percent >= kLowExitPercent) ? Level::kNormal : Level::kLow;
            }
            break;
    }

    if (next == m_level) return;

    // Only entry edges publish (DoD scenario #5: recovery is silent).
    bool enteredBad = (next == Level::kLow && m_level == Level::kNormal) ||
                      (next == Level::kCritical && m_level != Level::kCritical);
    m_level = next;
    if (!enteredBad) return;

    EventType type = (next == Level::kCritical) ? EventType::BATTERY_CRITICAL
                                                 : EventType::BATTERY_LOW;
    EventData event(type);
    event.payload.battery.percent = percent;
    EventBus::getInstance().publish(event);
}

}  // namespace adversary
