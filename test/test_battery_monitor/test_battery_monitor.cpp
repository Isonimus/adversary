/**
 * @file test_battery_monitor.cpp
 * @brief Native tests for BatteryMonitor edge detection (slice-0194).
 */

#include <unity.h>

#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"
#include "hal/power/battery_monitor.h"

using namespace adversary;

namespace {
int g_readerValue = 100;
int readLevel() { return g_readerValue; }

struct Capture {
    int lowCount = 0;
    int criticalCount = 0;
    uint8_t lastLowPercent = 0;
    uint8_t lastCriticalPercent = 0;
};

Capture g_cap;
uint32_t g_lowHandler = 0;
uint32_t g_criticalHandler = 0;

void installBusCapture() {
    g_cap = Capture{};
    g_lowHandler = EventBus::getInstance().subscribe(
        EventType::BATTERY_LOW,
        [](const EventData& e) {
            g_cap.lowCount++;
            g_cap.lastLowPercent = e.payload.battery.percent;
        });
    g_criticalHandler = EventBus::getInstance().subscribe(
        EventType::BATTERY_CRITICAL,
        [](const EventData& e) {
            g_cap.criticalCount++;
            g_cap.lastCriticalPercent = e.payload.battery.percent;
        });
}

void removeBusCapture() {
    EventBus::getInstance().unsubscribe(g_lowHandler);
    EventBus::getInstance().unsubscribe(g_criticalHandler);
}
}  // namespace

void setUp() {
    installBusCapture();
    g_readerValue = 100;
}

void tearDown() {
    removeBusCapture();
}

void test_normalToLow_emitsOnceAtEdge() {
    BatteryMonitor mon(readLevel, 1000);
    g_readerValue = 25;
    mon.update(0);
    TEST_ASSERT_EQUAL_INT(0, g_cap.lowCount);

    g_readerValue = 15;
    mon.update(2000);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);
    TEST_ASSERT_EQUAL_UINT8(15, g_cap.lastLowPercent);

    // staying in LOW does not re-emit
    g_readerValue = 12;
    mon.update(4000);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);
    TEST_ASSERT_EQUAL(static_cast<int>(BatteryMonitor::Level::kLow),
                     static_cast<int>(mon.current()));
}

void test_lowToCritical_emitsCritical() {
    BatteryMonitor mon(readLevel, 1000);
    g_readerValue = 15;
    mon.update(0);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);

    g_readerValue = 3;
    mon.update(2000);
    TEST_ASSERT_EQUAL_INT(1, g_cap.criticalCount);
    TEST_ASSERT_EQUAL_UINT8(3, g_cap.lastCriticalPercent);

    // staying CRITICAL does not re-emit
    mon.update(4000);
    TEST_ASSERT_EQUAL_INT(1, g_cap.criticalCount);
}

void test_normalToCritical_emitsCriticalOnly() {
    BatteryMonitor mon(readLevel, 1000);
    g_readerValue = 3;
    mon.update(2000);
    TEST_ASSERT_EQUAL_INT(0, g_cap.lowCount);
    TEST_ASSERT_EQUAL_INT(1, g_cap.criticalCount);
}

void test_recoveryIsSilent() {
    BatteryMonitor mon(readLevel, 1000);
    g_readerValue = 15;
    mon.update(0);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);

    g_readerValue = 60;
    mon.update(2000);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);
    TEST_ASSERT_EQUAL_INT(0, g_cap.criticalCount);
    TEST_ASSERT_EQUAL(static_cast<int>(BatteryMonitor::Level::kNormal),
                     static_cast<int>(mon.current()));
}

void test_hysteresis_prevents_flap_at_boundary() {
    BatteryMonitor mon(readLevel, 1000);
    g_readerValue = 20;
    mon.update(0);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);

    // Reading climbs to 22 (above enter=20 but below exit=25): stays LOW, silent.
    g_readerValue = 22;
    mon.update(2000);
    TEST_ASSERT_EQUAL(static_cast<int>(BatteryMonitor::Level::kLow),
                     static_cast<int>(mon.current()));

    // Back down to 18: still LOW, no re-emit.
    g_readerValue = 18;
    mon.update(4000);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);
}

void test_throttle_skipsBeforePeriod() {
    BatteryMonitor mon(readLevel, 1000);
    g_readerValue = 15;
    mon.update(0);
    TEST_ASSERT_EQUAL_INT(1, g_cap.lowCount);

    g_readerValue = 3;
    // Update within period window: throttled, no sample.
    mon.update(500);
    TEST_ASSERT_EQUAL_INT(0, g_cap.criticalCount);

    mon.update(1100);
    TEST_ASSERT_EQUAL_INT(1, g_cap.criticalCount);
}

void test_unsupportedReader_isNoop() {
    auto unsupported = []() { return -1; };
    BatteryMonitor mon(unsupported, 1000);
    mon.update(0);
    mon.update(2000);
    TEST_ASSERT_EQUAL_INT(0, g_cap.lowCount);
    TEST_ASSERT_EQUAL_INT(0, g_cap.criticalCount);
    TEST_ASSERT_EQUAL(static_cast<int>(BatteryMonitor::Level::kNormal),
                     static_cast<int>(mon.current()));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_normalToLow_emitsOnceAtEdge);
    RUN_TEST(test_lowToCritical_emitsCritical);
    RUN_TEST(test_normalToCritical_emitsCriticalOnly);
    RUN_TEST(test_recoveryIsSilent);
    RUN_TEST(test_hysteresis_prevents_flap_at_boundary);
    RUN_TEST(test_throttle_skipsBeforePeriod);
    RUN_TEST(test_unsupportedReader_isNoop);
    return UNITY_END();
}
