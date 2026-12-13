/**
 * @file test_session_recorder.cpp
 * @brief Native unit tests for SessionRecorder (ADR-0246, slice-0254).
 *
 * Recorder is pure over SessionEventIO (the writer it owns is also pure over
 * the same backend). FakeSessionEventIO records every append; tests parse the
 * resulting NDJSON lines back with ArduinoJson and assert type + payload
 * fields.
 */

#include <unity.h>

#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "modules/session/session_recorder.h"
#include "modules/session/session_store.h"
#include "utils/clock_source.h"

using namespace adversary;
using namespace adversary::session;

namespace {

struct AppendRecord {
    std::string id;
    std::string day;
    std::string bytes;
};

class FakeSessionEventIO : public SessionEventIO {
public:
    std::vector<AppendRecord> lines;
    std::vector<std::string> recorded_days;
    std::map<std::string, size_t> day_bytes;

    bool append(const SessionId& id, const char* day,
                const char* bytes, size_t len) override {
        lines.push_back({std::string(id.value), std::string(day), std::string(bytes, len)});
        day_bytes[day] += len;
        return true;
    }
    bool hasRecordedDay(const SessionId&, const char* day) override {
        for (const auto& d : recorded_days) if (d == day) return true;
        return false;
    }
    bool recordDay(const SessionId&, const char* day) override {
        recorded_days.emplace_back(day);
        return true;
    }
    size_t dayBytes(const SessionId&, const char* day) override {
        auto it = day_bytes.find(day);
        return it == day_bytes.end() ? 0 : it->second;
    }
};

SessionId makeId(const char* v) {
    SessionId id{};
    std::snprintf(id.value, SESSION_ID_LEN, "%s", v);
    return id;
}

CurrentSession makeSession(const char* id, const char* name,
                           const char* scope, bool redact,
                           clock::ClockSource src,
                           uint8_t resume_count,
                           std::time_t last_resumed_at) {
    CurrentSession s{};
    std::snprintf(s.id.value, SESSION_ID_LEN, "%s", id);
    std::snprintf(s.name, SESSION_NAME_LEN, "%s", name);
    std::snprintf(s.scope_csv, SESSION_SCOPE_PATH_LEN, "%s", scope);
    s.redact_on_export = redact;
    s.created_at = 1700000000;
    s.ended_at = 0;
    s.clock_source_at_start = src;
    s.state = SessionState::Active;
    s.resume_count = resume_count;
    s.last_resumed_at = last_resumed_at;
    return s;
}

std::time_t g_fake_now = 1700000500;
std::time_t fakeNow() { return g_fake_now; }

clock::ClockSource g_probe_source = clock::ClockSource::RTC_ONLY;
clock::ClockSource fakeProbe() { return g_probe_source; }

size_t countEventsOfType(const std::vector<AppendRecord>& lines, const char* type) {
    size_t n = 0;
    for (const auto& r : lines) {
        ArduinoJson::JsonDocument d;
        if (ArduinoJson::deserializeJson(d, r.bytes)) continue;
        const char* t = d["type"];
        if (t && std::strcmp(t, type) == 0) ++n;
    }
    return n;
}

const AppendRecord* firstOfType(const std::vector<AppendRecord>& lines, const char* type) {
    for (const auto& r : lines) {
        ArduinoJson::JsonDocument d;
        if (ArduinoJson::deserializeJson(d, r.bytes)) continue;
        const char* t = d["type"];
        if (t && std::strcmp(t, type) == 0) return &r;
    }
    return nullptr;
}

}  // namespace

void setUp() {
    g_fake_now = 1700000500;
    g_probe_source = clock::ClockSource::RTC_ONLY;
    clock::setProbeForTest(fakeProbe);
}

void tearDown() {
    clock::setProbeForTest(nullptr);
}

void test_recorder_start_on_create_emits_session_start_with_payload() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "ops-run", "/adversary/scope/a.csv", true,
                         clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(s);

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "session.start"));
    TEST_ASSERT_EQUAL(0u, countEventsOfType(io.lines, "session.resumed"));
    const AppendRecord* r = firstOfType(io.lines, "session.start");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL_STRING("S1", r->id.c_str());

    ArduinoJson::JsonDocument d;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, r->bytes));
    TEST_ASSERT_EQUAL_STRING("ops-run", d["payload"]["name"]);
    TEST_ASSERT_EQUAL_STRING("/adversary/scope/a.csv", d["payload"]["scope_csv"]);
    TEST_ASSERT_TRUE(d["payload"]["redact_on_export"].as<bool>());
    TEST_ASSERT_EQUAL_STRING(clock::toString(clock::ClockSource::NTP_PRIOR),
                             d["payload"]["clock_source"]);
}

void test_recorder_end_on_endsession_emits_session_end_empty_payload() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "n", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(s);
    const size_t before = io.lines.size();
    rec.onSessionEnded();

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "session.end"));
    TEST_ASSERT_EQUAL(before + 1u, io.lines.size());
    const AppendRecord* r = firstOfType(io.lines, "session.end");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, r->bytes));
    // payload must be an empty object (not absent)
    TEST_ASSERT_TRUE(d["payload"].is<ArduinoJson::JsonObject>());
    TEST_ASSERT_EQUAL(0u, d["payload"].as<ArduinoJson::JsonObject>().size());
    TEST_ASSERT_FALSE(rec.isActive());
}

void test_recorder_resumed_on_installfromdisk_emits_session_resumed() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "n", "sc", false, clock::ClockSource::NTP_PRIOR, 3, 1700000400);
    rec.onSessionActivated(s);

    TEST_ASSERT_EQUAL(0u, countEventsOfType(io.lines, "session.start"));
    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "session.resumed"));

    const AppendRecord* r = firstOfType(io.lines, "session.resumed");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, r->bytes));
    TEST_ASSERT_EQUAL(3, d["payload"]["resume_count"].as<int>());
    TEST_ASSERT_EQUAL(1700000400, d["payload"]["last_resumed_at"].as<int64_t>());
}

void test_recorder_resumed_on_resumesession_emits_session_resumed() {
    // SessionStore::resumeSession bumps resume_count THEN fires onActivated.
    // From the recorder's perspective this is identical to installActiveFromDisk:
    // resume_count >= 1 at the moment the callback fires. Covers both code paths
    // via the one dispatch rule.
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "n", "sc", false, clock::ClockSource::NTP_PRIOR, 1, 1700000500);
    rec.onSessionActivated(s);

    TEST_ASSERT_EQUAL(0u, countEventsOfType(io.lines, "session.start"));
    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "session.resumed"));
}

void test_recorder_create_after_end_writes_to_new_session_dir() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto a = makeSession("SESS_A", "a", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(a);
    rec.onSessionEnded();
    const size_t boundary = io.lines.size();

    auto b = makeSession("SESS_B", "b", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(b);

    TEST_ASSERT_GREATER_THAN(boundary, io.lines.size());
    // Every line after the boundary is addressed to SESS_B; no straggler to SESS_A.
    for (size_t i = boundary; i < io.lines.size(); ++i) {
        TEST_ASSERT_EQUAL_STRING("SESS_B", io.lines[i].id.c_str());
    }
    // A got exactly its start + end; B got exactly its start.
    size_t a_count = 0, b_count = 0;
    for (const auto& r : io.lines) {
        if (r.id == "SESS_A") ++a_count;
        else if (r.id == "SESS_B") ++b_count;
    }
    TEST_ASSERT_EQUAL(2u, a_count);
    TEST_ASSERT_EQUAL(1u, b_count);
}

void test_recorder_no_writer_no_append_after_end() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "n", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(s);
    rec.onSessionEnded();
    const size_t after_end = io.lines.size();

    // A redundant second end must be a no-op (no writer, no SD line).
    rec.onSessionEnded();
    TEST_ASSERT_EQUAL(after_end, io.lines.size());
    TEST_ASSERT_FALSE(rec.isActive());
    TEST_ASSERT_NULL(rec.writer());
}

void test_recorder_payload_shapes_match_documented_schemas() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    // start: name, scope_csv, clock_source, redact_on_export (exactly these)
    auto s = makeSession("S1", "n", "sc", true, clock::ClockSource::GPS, 0, 0);
    rec.onSessionActivated(s);
    {
        const AppendRecord* r = firstOfType(io.lines, "session.start");
        ArduinoJson::JsonDocument d;
        ArduinoJson::deserializeJson(d, r->bytes);
        auto p = d["payload"].as<ArduinoJson::JsonObject>();
        TEST_ASSERT_EQUAL(4u, p.size());
        TEST_ASSERT_TRUE(p["name"].is<const char*>());
        TEST_ASSERT_TRUE(p["scope_csv"].is<const char*>());
        TEST_ASSERT_TRUE(p["clock_source"].is<const char*>());
        TEST_ASSERT_TRUE(p["redact_on_export"].is<bool>());
    }

    rec.onSessionEnded();

    // resumed: resume_count, last_resumed_at (exactly these)
    auto r2 = makeSession("S2", "n", "sc", false, clock::ClockSource::NTP_PRIOR, 2, 1700000400);
    rec.onSessionActivated(r2);
    {
        const AppendRecord* r = firstOfType(io.lines, "session.resumed");
        ArduinoJson::JsonDocument d;
        ArduinoJson::deserializeJson(d, r->bytes);
        auto p = d["payload"].as<ArduinoJson::JsonObject>();
        TEST_ASSERT_EQUAL(2u, p.size());
        TEST_ASSERT_TRUE(p["resume_count"].is<unsigned>());
        TEST_ASSERT_TRUE(p["last_resumed_at"].is<int64_t>());
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_recorder_start_on_create_emits_session_start_with_payload);
    RUN_TEST(test_recorder_end_on_endsession_emits_session_end_empty_payload);
    RUN_TEST(test_recorder_resumed_on_installfromdisk_emits_session_resumed);
    RUN_TEST(test_recorder_resumed_on_resumesession_emits_session_resumed);
    RUN_TEST(test_recorder_create_after_end_writes_to_new_session_dir);
    RUN_TEST(test_recorder_no_writer_no_append_after_end);
    RUN_TEST(test_recorder_payload_shapes_match_documented_schemas);
    return UNITY_END();
}
