/**
 * @file test_sd_manager_events.cpp
 * @brief Native tests for SDManager SD_READY / SD_ERROR emission (slice-0194).
 *
 * The UNIT_TEST mock init() always returns READY, so this suite exercises the
 * SD_READY edge end-to-end. The device-only SD_ERROR edges (TARGET_M5STICK
 * no-slot, FSPI ladder exhausted) are hardware-verified only; they use the
 * same publishSDTransition() helper, so this suite's wire-up test covers the
 * payload contract they share.
 */

#include <unity.h>

#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"
#include "hal/storage/sd_manager.h"

using namespace adversary;

namespace {
struct Capture {
    int readyCount = 0;
    int errorCount = 0;
    uint8_t lastReadyStatus = 0xFF;
};

Capture g_cap;
uint32_t g_readyH = 0;
uint32_t g_errorH = 0;

void installCapture() {
    g_cap = Capture{};
    g_readyH = EventBus::getInstance().subscribe(
        EventType::SD_READY,
        [](const EventData& e) {
            g_cap.readyCount++;
            g_cap.lastReadyStatus = e.payload.sdStatus.status;
        });
    g_errorH = EventBus::getInstance().subscribe(
        EventType::SD_ERROR,
        [](const EventData&) { g_cap.errorCount++; });
}

void removeCapture() {
    EventBus::getInstance().unsubscribe(g_readyH);
    EventBus::getInstance().unsubscribe(g_errorH);
}
}  // namespace

void setUp() {
    SDManager::getInstance().deinit();
    installCapture();
}

void tearDown() {
    removeCapture();
}

void test_mockInit_emitsSingleReady() {
    bool ok = SDManager::getInstance().init();
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_INT(1, g_cap.readyCount);
    TEST_ASSERT_EQUAL_INT(0, g_cap.errorCount);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(SDStatus::READY),
                            g_cap.lastReadyStatus);
}

void test_deinit_doesNotEmit() {
    SDManager::getInstance().init();
    TEST_ASSERT_EQUAL_INT(1, g_cap.readyCount);
    SDManager::getInstance().deinit();
    // deinit is a shutdown, not a terminal failure: no event (DoD note).
    TEST_ASSERT_EQUAL_INT(1, g_cap.readyCount);
    TEST_ASSERT_EQUAL_INT(0, g_cap.errorCount);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_mockInit_emitsSingleReady);
    RUN_TEST(test_deinit_doesNotEmit);
    return UNITY_END();
}
