/**
 * @file test_session_event_writer.cpp
 * @brief Native unit tests for SessionEventWriter (ADR-0246, slice-0251).
 *
 * The writer is pure over a SessionEventIO backend: FakeSessionEventIO records
 * every append in a std::string so tests can parse each line back with
 * ArduinoJson and assert the four mandatory fields. The clock_source test
 * swaps the clock probe between calls to prove per-event resolution.
 */

#include <unity.h>

#include <ArduinoJson.h>

#include <cstring>
#include <string>
#include <vector>

#include "modules/session/session_event_writer.h"
#include "utils/clock_source.h"

using namespace adversary;
using namespace adversary::session;

namespace {

class FakeSessionEventIO : public SessionEventIO {
public:
    std::vector<std::string> lines;
    bool dir_exists = true;

    bool append(const SessionId& /*id*/, const char* bytes, size_t len) override {
        if (!dir_exists) return false;
        lines.emplace_back(bytes, len);
        return true;
    }
};

SessionId makeId(const char* v) {
    SessionId id{};
    std::snprintf(id.value, SESSION_ID_LEN, "%s", v);
    return id;
}

std::time_t g_fake_now = 1000;
std::time_t fakeNow() { return g_fake_now; }

clock::ClockSource g_probe_source = clock::ClockSource::RTC_ONLY;
clock::ClockSource probeSource() { return g_probe_source; }

}  // namespace

void setUp() {
    g_fake_now = 1000;
    g_probe_source = clock::ClockSource::RTC_ONLY;
    clock::setProbeForTest(probeSource);
}

void tearDown() {
    clock::setProbeForTest(nullptr);
    clock::resetForTest();
}

void test_appendEvent_writes_envelope_with_ts_type_clock_source_payload() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("20261213_100000_abcd"));
    writer.setNowForTest(fakeNow);
    g_fake_now = 1700000000;
    g_probe_source = clock::ClockSource::NTP_PRIOR;

    ArduinoJson::JsonDocument payload;
    payload["ssid"] = "CorpNet";
    payload["ch"] = 6;

    TEST_ASSERT_TRUE(writer.appendEvent("scan.hit", payload.as<ArduinoJson::JsonVariantConst>()));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.lines.size()));

    ArduinoJson::JsonDocument parsed;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(parsed, io.lines[0]));
    TEST_ASSERT_EQUAL_UINT32(1700000000u, parsed["ts"].as<uint32_t>());
    TEST_ASSERT_EQUAL_STRING("scan.hit", parsed["type"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("ntp_prior", parsed["clock_source"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("CorpNet", parsed["payload"]["ssid"].as<const char*>());
    TEST_ASSERT_EQUAL_INT(6, parsed["payload"]["ch"].as<int>());
}

void test_appendEvent_clock_source_is_resolved_per_call() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    g_probe_source = clock::ClockSource::GPS;
    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));

    g_probe_source = clock::ClockSource::RTC_ONLY;
    TEST_ASSERT_TRUE(writer.appendEvent("ev.b"));

    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.lines.size()));

    ArduinoJson::JsonDocument a, b;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(a, io.lines[0]));
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(b, io.lines[1]));
    TEST_ASSERT_EQUAL_STRING("gps", a["clock_source"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("rtc_only", b["clock_source"].as<const char*>());
}

void test_appendEvent_returns_false_when_session_dir_missing() {
    FakeSessionEventIO io;
    io.dir_exists = false;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    TEST_ASSERT_FALSE(writer.appendEvent("ev.x"));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.lines.size()));
}

void test_appendEvent_returns_false_when_payload_serialization_fails() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    // Build a payload whose serialized form blows past the 768-byte line cap.
    // One ~900-char value guarantees overflow regardless of envelope overhead.
    std::string big(900, 'x');
    ArduinoJson::JsonDocument payload;
    payload["blob"] = big;

    TEST_ASSERT_FALSE(writer.appendEvent("ev.big",
                                         payload.as<ArduinoJson::JsonVariantConst>()));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.lines.size()));
}

void test_appendEvent_payload_can_be_empty_object() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    TEST_ASSERT_TRUE(writer.appendEvent("ev.none"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.lines.size()));

    ArduinoJson::JsonDocument parsed;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(parsed, io.lines[0]));
    TEST_ASSERT_EQUAL_STRING("ev.none", parsed["type"].as<const char*>());
    TEST_ASSERT_TRUE(parsed["payload"].is<ArduinoJson::JsonObjectConst>());
    TEST_ASSERT_EQUAL_UINT(0u,
        static_cast<unsigned>(parsed["payload"].as<ArduinoJson::JsonObjectConst>().size()));
}

void test_appendEvent_newline_terminated() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));
    TEST_ASSERT_TRUE(writer.appendEvent("ev.b"));
    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_CHAR('\n', io.lines[0].back());
    TEST_ASSERT_EQUAL_CHAR('\n', io.lines[1].back());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_appendEvent_writes_envelope_with_ts_type_clock_source_payload);
    RUN_TEST(test_appendEvent_clock_source_is_resolved_per_call);
    RUN_TEST(test_appendEvent_returns_false_when_session_dir_missing);
    RUN_TEST(test_appendEvent_returns_false_when_payload_serialization_fails);
    RUN_TEST(test_appendEvent_payload_can_be_empty_object);
    RUN_TEST(test_appendEvent_newline_terminated);
    return UNITY_END();
}
