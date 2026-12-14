/**
 * @file test_session_event_writer.cpp
 * @brief Native unit tests for SessionEventWriter (ADR-0246, slices 0251-0252).
 *
 * The writer is pure over a SessionEventIO backend: FakeSessionEventIO records
 * every append in a std::string so tests can parse each line back with
 * ArduinoJson and assert the mandatory envelope fields. The clock_source test
 * swaps the clock probe between calls to prove per-event resolution; the
 * rotation tests advance `nowFn_` across midnight to prove per-day file
 * roll + ordered `days[]` growth.
 */

#include <unity.h>

#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "modules/session/session_event_writer.h"
#include "utils/clock_source.h"

using namespace adversary;
using namespace adversary::session;

namespace {

struct AppendRecord {
    std::string day;
    std::string bytes;
};

class FakeSessionEventIO : public SessionEventIO {
public:
    std::vector<AppendRecord> lines;
    std::vector<std::string> recorded_days;
    std::map<std::string, size_t> day_bytes;  // key: "<day>"
    bool dir_exists = true;
    bool record_day_fails = false;

    bool append(const SessionId& /*id*/, const char* day,
                const char* bytes, size_t len) override {
        if (!dir_exists) return false;
        lines.push_back({std::string(day), std::string(bytes, len)});
        day_bytes[day] += len;
        return true;
    }

    bool hasRecordedDay(const SessionId& /*id*/, const char* day) override {
        for (const auto& d : recorded_days) {
            if (d == day) return true;
        }
        return false;
    }

    bool recordDay(const SessionId& /*id*/, const char* day) override {
        if (record_day_fails) return false;
        recorded_days.emplace_back(day);
        return true;
    }

    size_t dayBytes(const SessionId& /*id*/, const char* day) override {
        auto it = day_bytes.find(day);
        return it == day_bytes.end() ? 0 : it->second;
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

// UTC epoch seconds for 2026-12-13 12:00:00 and neighbours.
constexpr std::time_t TS_2026_12_13_1200 = 1797163200;  // noon UTC
constexpr std::time_t TS_2026_12_13_2359 = 1797206340;  // 23:59 UTC
constexpr std::time_t TS_2026_12_14_0001 = 1797206460;  // 00:01 UTC next day

}  // namespace

void setUp() {
    g_fake_now = TS_2026_12_13_1200;
    g_probe_source = clock::ClockSource::RTC_ONLY;
    clock::setProbeForTest(probeSource);
}

void tearDown() {
    clock::setProbeForTest(nullptr);
    clock::resetForTest();
}

// --- Slice-0251: envelope + per-call clock_source ---------------------------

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
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(parsed, io.lines[0].bytes));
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
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(a, io.lines[0].bytes));
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(b, io.lines[1].bytes));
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
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(parsed, io.lines[0].bytes));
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
    TEST_ASSERT_EQUAL_CHAR('\n', io.lines[0].bytes.back());
    TEST_ASSERT_EQUAL_CHAR('\n', io.lines[1].bytes.back());
}

// --- Slice-0252: per-day rotation + days[] index ----------------------------

void test_rotation_first_append_creates_dated_file_and_records_day() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.lines[0].day.c_str());
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.recorded_days.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.recorded_days[0].c_str());
}

void test_rotation_same_day_does_not_rerecord() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));
    TEST_ASSERT_TRUE(writer.appendEvent("ev.b"));
    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.lines[0].day.c_str());
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.lines[1].day.c_str());
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.recorded_days.size()));
}

void test_rotation_midnight_roll_adds_next_day_in_order() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    g_fake_now = TS_2026_12_13_2359;
    TEST_ASSERT_TRUE(writer.appendEvent("ev.pre_midnight"));
    g_fake_now = TS_2026_12_14_0001;
    TEST_ASSERT_TRUE(writer.appendEvent("ev.post_midnight"));

    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.lines[0].day.c_str());
    TEST_ASSERT_EQUAL_STRING("2026-12-14", io.lines[1].day.c_str());
    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.recorded_days.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.recorded_days[0].c_str());
    TEST_ASSERT_EQUAL_STRING("2026-12-14", io.recorded_days[1].c_str());
}

void test_rotation_existing_days_list_is_respected() {
    FakeSessionEventIO io;
    // Simulate a prior boot that already recorded today in meta.json.days[].
    io.recorded_days.emplace_back("2026-12-13");

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.lines[0].day.c_str());
    // Still exactly one entry: hasRecordedDay found it, recordDay was not called.
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.recorded_days.size()));
}

void test_rotation_returns_false_when_recordDay_fails() {
    FakeSessionEventIO io;
    io.record_day_fails = true;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_FALSE(writer.appendEvent("ev.a"));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.recorded_days.size()));
}

void test_rotation_days_preserve_write_order_not_sorted() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);

    g_fake_now = TS_2026_12_14_0001;  // day D+1 first
    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));
    g_fake_now = TS_2026_12_13_1200;  // then day D
    TEST_ASSERT_TRUE(writer.appendEvent("ev.b"));

    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.recorded_days.size()));
    TEST_ASSERT_EQUAL_STRING("2026-12-14", io.recorded_days[0].c_str());
    TEST_ASSERT_EQUAL_STRING("2026-12-13", io.recorded_days[1].c_str());
}

// --- Slice-0253: per-day soft and hard size caps + LOG_CAPPED ---------------

namespace {
constexpr size_t SOFT_CAP_BYTES = 5 * 1024 * 1024;
constexpr size_t HARD_CAP_BYTES = 10 * 1024 * 1024;

size_t countEventsOfType(const std::vector<AppendRecord>& recs, const char* type) {
    size_t n = 0;
    for (const auto& r : recs) {
        ArduinoJson::JsonDocument d;
        if (ArduinoJson::deserializeJson(d, r.bytes)) continue;
        const char* t = d["type"].as<const char*>();
        if (t && std::strcmp(t, type) == 0) ++n;
    }
    return n;
}
}  // namespace

void test_cap_below_soft_no_cap_event() {
    FakeSessionEventIO io;
    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.a"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(countEventsOfType(io.lines, "log.soft_cap")));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(countEventsOfType(io.lines, "log.capped")));
}

void test_cap_soft_crossing_emits_log_soft_cap_once() {
    FakeSessionEventIO io;
    io.day_bytes["2026-12-13"] = SOFT_CAP_BYTES - 50;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.cross"));
    // Caller's line lands, then a log.soft_cap follow-up.
    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(io.lines.size()));
    ArduinoJson::JsonDocument d;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, io.lines[0].bytes));
    TEST_ASSERT_EQUAL_STRING("ev.cross", d["type"].as<const char*>());
    ArduinoJson::JsonDocument d2;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d2, io.lines[1].bytes));
    TEST_ASSERT_EQUAL_STRING("log.soft_cap", d2["type"].as<const char*>());

    TEST_ASSERT_TRUE(writer.appendEvent("ev.after"));
    TEST_ASSERT_EQUAL_UINT(3u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(countEventsOfType(io.lines, "log.soft_cap")));
}

void test_cap_hard_crossing_drops_caller_emits_log_capped_once() {
    FakeSessionEventIO io;
    io.day_bytes["2026-12-13"] = HARD_CAP_BYTES - 50;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    const size_t before = io.lines.size();
    TEST_ASSERT_TRUE(writer.appendEvent("ev.cross_hard"));
    // Caller's `ev.cross_hard` is dropped; one log.capped landed.
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(io.lines.size() - before));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(countEventsOfType(io.lines, "ev.cross_hard")));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(countEventsOfType(io.lines, "log.capped")));
}

void test_cap_hard_once_latched_further_appends_are_silent_true() {
    FakeSessionEventIO io;
    io.day_bytes["2026-12-13"] = HARD_CAP_BYTES - 50;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.cross_hard"));  // latches
    const size_t latched_lines = io.lines.size();

    TEST_ASSERT_TRUE(writer.appendEvent("ev.after1"));
    TEST_ASSERT_TRUE(writer.appendEvent("ev.after2"));
    TEST_ASSERT_TRUE(writer.appendEvent("ev.after3"));

    TEST_ASSERT_EQUAL_UINT(latched_lines, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(countEventsOfType(io.lines, "log.capped")));
}

void test_cap_hard_state_recovered_from_file_size_across_construction() {
    FakeSessionEventIO io;
    io.day_bytes["2026-12-13"] = HARD_CAP_BYTES + 10;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.after_reboot"));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.lines.size()));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(countEventsOfType(io.lines, "log.capped")));
}

void test_cap_day_roll_resets_soft_and_hard_latches() {
    FakeSessionEventIO io;
    io.day_bytes["2026-12-13"] = HARD_CAP_BYTES - 50;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_TRUE(writer.appendEvent("ev.cross_hard"));  // latches on D
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(countEventsOfType(io.lines, "log.capped")));

    g_fake_now = TS_2026_12_14_0001;
    TEST_ASSERT_TRUE(writer.appendEvent("ev.d_plus_1"));

    // One extra line landed on the new day under the new date tag.
    bool found_on_new_day = false;
    for (const auto& r : io.lines) {
        if (r.day == "2026-12-14") {
            ArduinoJson::JsonDocument d;
            TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, r.bytes));
            TEST_ASSERT_EQUAL_STRING("ev.d_plus_1", d["type"].as<const char*>());
            found_on_new_day = true;
        }
    }
    TEST_ASSERT_TRUE(found_on_new_day);
    // No second log.capped emitted on the roll.
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(countEventsOfType(io.lines, "log.capped")));
}

// --- slice-0267 Tier-4 defensive hardening ---

void test_recordday_failure_latches_writer_dead() {
    // Item 3: a recordDay failure marks the writer dead for the rest of the
    // session. The first append returns false (bubbling the recordDay error);
    // the second returns false immediately without touching the backend so
    // bytes_today_ cannot advance against a stale counter.
    FakeSessionEventIO io;
    io.record_day_fails = true;

    SessionEventWriter writer(io, makeId("sid"));
    writer.setNowForTest(fakeNow);
    g_fake_now = TS_2026_12_13_1200;

    TEST_ASSERT_FALSE(writer.appendEvent("ev.a"));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.lines.size()));

    // Clear the fault flag: a surviving writer would now succeed. But a dead
    // writer is terminal: it stays dead even after the backend recovers.
    io.record_day_fails = false;
    TEST_ASSERT_FALSE(writer.appendEvent("ev.b"));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.lines.size()));
    // And no extra recordDay attempt was made against the recovered backend.
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(io.recorded_days.size()));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_appendEvent_writes_envelope_with_ts_type_clock_source_payload);
    RUN_TEST(test_appendEvent_clock_source_is_resolved_per_call);
    RUN_TEST(test_appendEvent_returns_false_when_session_dir_missing);
    RUN_TEST(test_appendEvent_returns_false_when_payload_serialization_fails);
    RUN_TEST(test_appendEvent_payload_can_be_empty_object);
    RUN_TEST(test_appendEvent_newline_terminated);
    RUN_TEST(test_rotation_first_append_creates_dated_file_and_records_day);
    RUN_TEST(test_rotation_same_day_does_not_rerecord);
    RUN_TEST(test_rotation_midnight_roll_adds_next_day_in_order);
    RUN_TEST(test_rotation_existing_days_list_is_respected);
    RUN_TEST(test_rotation_returns_false_when_recordDay_fails);
    RUN_TEST(test_rotation_days_preserve_write_order_not_sorted);
    RUN_TEST(test_cap_below_soft_no_cap_event);
    RUN_TEST(test_cap_soft_crossing_emits_log_soft_cap_once);
    RUN_TEST(test_cap_hard_crossing_drops_caller_emits_log_capped_once);
    RUN_TEST(test_cap_hard_once_latched_further_appends_are_silent_true);
    RUN_TEST(test_cap_hard_state_recovered_from_file_size_across_construction);
    RUN_TEST(test_cap_day_roll_resets_soft_and_hard_latches);
    RUN_TEST(test_recordday_failure_latches_writer_dead);
    return UNITY_END();
}
