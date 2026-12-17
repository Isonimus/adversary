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

#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"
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
    EventBus::getInstance().reset();
}

void tearDown() {
    clock::setProbeForTest(nullptr);
    EventBus::getInstance().reset();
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

// --- slice-0255: module event wiring ---

namespace {

void activateFreshSession(SessionRecorder& rec, const char* id = "BUS1") {
    auto s = makeSession(id, "n", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(s);
}

}  // namespace

// slice-0265: scan.completed subscription dropped; event stays on the bus for
// live UI consumers, but the recorder no longer tails it.
void test_bus_scan_completed_is_not_subscribed_after_slice_0265() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    TEST_ASSERT_TRUE(rec.attachToBus(EventBus::getInstance()));
    activateFreshSession(rec);
    const size_t before = io.lines.size();

    EventData e(EventType::WIFI_SCAN_COMPLETED);
    e.payload.scan.count = 17;
    e.payload.scan.duration = 1234;
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(0u, countEventsOfType(io.lines, "log.scan.completed"));
    TEST_ASSERT_EQUAL(before, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_handshake_captured_appends_handshake_line_with_bssid_hex() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    TEST_ASSERT_TRUE(rec.attachToBus(EventBus::getInstance()));
    activateFreshSession(rec);

    EventData e(EventType::HANDSHAKE_CAPTURED);
    std::snprintf(e.payload.handshake.ssid, 33, "TestAP");
    std::snprintf(e.payload.handshake.filename, 64, "cap.pcap");
    uint8_t b[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    std::memcpy(e.payload.handshake.bssid, b, 6);
    e.payload.handshake.channel = 6;
    e.payload.handshake.type = 0;  // 4WAY
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.handshake.captured");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("TestAP", d["payload"]["ssid"]);
    TEST_ASSERT_EQUAL_STRING("aa:bb:cc:dd:ee:ff", d["payload"]["bssid"]);
    TEST_ASSERT_EQUAL(6, d["payload"]["channel"].as<int>());
    TEST_ASSERT_EQUAL_STRING("4WAY", d["payload"]["type"]);
    TEST_ASSERT_EQUAL_STRING("cap.pcap", d["payload"]["filename"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_handshake_type_decodes_4way_pmkid_eapol() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    const uint8_t types[3] = {0, 1, 2};
    const char* names[3] = {"4WAY", "PMKID", "EAPOL"};
    for (int i = 0; i < 3; ++i) {
        EventData e(EventType::HANDSHAKE_CAPTURED);
        std::snprintf(e.payload.handshake.ssid, 33, "AP%d", i);
        std::snprintf(e.payload.handshake.filename, 64, "f%d", i);
        std::memset(e.payload.handshake.bssid, 0, 6);
        e.payload.handshake.channel = 1;
        e.payload.handshake.type = types[i];
        EventBus::getInstance().publish(e);
    }

    TEST_ASSERT_EQUAL(3u, countEventsOfType(io.lines, "log.handshake.captured"));
    int seen = 0;
    for (const auto& line : io.lines) {
        ArduinoJson::JsonDocument d;
        if (ArduinoJson::deserializeJson(d, line.bytes)) continue;
        const char* t = d["type"];
        if (!t || std::strcmp(t, "log.handshake.captured") != 0) continue;
        TEST_ASSERT_EQUAL_STRING(names[seen], d["payload"]["type"]);
        ++seen;
    }
    TEST_ASSERT_EQUAL(3, seen);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_credential_captured_appends_full_payload_raw() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::CREDENTIAL_CAPTURED);
    std::snprintf(e.payload.credential.ssid, 33, "EvilTwin");
    std::snprintf(e.payload.credential.username, 64, "alice");
    std::snprintf(e.payload.credential.password, 64, "hunter2!");
    uint8_t m[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    std::memcpy(e.payload.credential.clientMac, m, 6);
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.credential.captured");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("EvilTwin", d["payload"]["ssid"]);
    TEST_ASSERT_EQUAL_STRING("alice", d["payload"]["username"]);
    TEST_ASSERT_EQUAL_STRING("hunter2!", d["payload"]["password"]);
    TEST_ASSERT_EQUAL_STRING("01:02:03:04:05:06", d["payload"]["client_mac"]);
    rec.detachFromBus(EventBus::getInstance());
}

// slice-0265: attack_type and state fields are now string-decoded at write time.
void test_bus_attack_state_changed_appends_decoded_string_payload() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::ATTACK_STATE_CHANGED);
    e.payload.attack.attackType = 3;   // HANDSHAKE
    e.payload.attack.oldState = 1;      // RUNNING
    e.payload.attack.newState = 2;      // PAUSED
    e.payload.attack.packetCount = 4096;
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.attack.state_changed");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("handshake", d["payload"]["attack_type"]);
    TEST_ASSERT_EQUAL_STRING("running", d["payload"]["old_state"]);
    TEST_ASSERT_EQUAL_STRING("paused", d["payload"]["new_state"]);
    TEST_ASSERT_EQUAL(4096, d["payload"]["packet_count"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_event_when_inactive_writes_nothing() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    // No session activated: writer_ is empty.

    EventData e(EventType::WIFI_SCAN_COMPLETED);
    e.payload.scan.count = 5;
    e.payload.scan.duration = 100;
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(0u, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_event_after_end_writes_nothing() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);
    rec.onSessionEnded();
    const size_t after_end = io.lines.size();

    EventData e(EventType::HANDSHAKE_CAPTURED);
    std::memset(&e.payload.handshake, 0, sizeof(e.payload.handshake));
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(after_end, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_scope_rejected_appends_log_scope_rejected() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::SCOPE_REJECTED);
    e.payload.scope.kind = 1;
    std::snprintf(e.payload.scope.ssid, 33, "OutOfScopeAP");
    uint8_t b[6] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
    std::memcpy(e.payload.scope.bssid, b, 6);
    e.payload.scope.channel = 11;
    std::snprintf(e.payload.scope.reason, 32, "autohunt_out_of_scope");
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "log.scope.rejected"));
    const AppendRecord* r = firstOfType(io.lines, "log.scope.rejected");
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("bssid", d["payload"]["kind"]);
    TEST_ASSERT_EQUAL_STRING("OutOfScopeAP", d["payload"]["ssid"]);
    TEST_ASSERT_EQUAL_STRING("de:ad:be:ef:00:01", d["payload"]["bssid"]);
    TEST_ASSERT_EQUAL(11, d["payload"]["channel"].as<int>());
    TEST_ASSERT_EQUAL_STRING("autohunt_out_of_scope", d["payload"]["reason"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_scope_override_appends_log_scope_override() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::SCOPE_OVERRIDE);
    e.payload.scope.kind = 0;
    std::snprintf(e.payload.scope.ssid, 33, "OperatorForced");
    std::memset(e.payload.scope.bssid, 0, 6);
    e.payload.scope.channel = 0;
    std::snprintf(e.payload.scope.reason, 32, "operator_confirmed");
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "log.scope.override"));
    const AppendRecord* r = firstOfType(io.lines, "log.scope.override");
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("ssid", d["payload"]["kind"]);
    TEST_ASSERT_EQUAL_STRING("OperatorForced", d["payload"]["ssid"]);
    TEST_ASSERT_EQUAL_STRING("operator_confirmed", d["payload"]["reason"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_scope_event_inactive_session_writes_nothing() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    // No session activated.

    EventData e(EventType::SCOPE_REJECTED);
    e.payload.scope.kind = 1;
    std::memset(e.payload.scope.bssid, 0, 6);
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(0u, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
}

// ---- slice-0262: RFID audit events -----------------------------------------

void test_bus_rfid_key_found_appends_log_rfid_key_found() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::RFID_KEY_FOUND);
    e.payload.rfidKeyFound.sector = 3;
    e.payload.rfidKeyFound.is_key_b = 1;
    const uint8_t key[6] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5};
    std::memcpy(e.payload.rfidKeyFound.key, key, 6);
    e.payload.rfidKeyFound.key_index = 2;
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "log.rfid.key_found"));
    const AppendRecord* r = firstOfType(io.lines, "log.rfid.key_found");
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(3, d["payload"]["sector"].as<int>());
    TEST_ASSERT_TRUE(d["payload"]["is_key_b"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("a0:a1:a2:a3:a4:a5", d["payload"]["key"]);
    TEST_ASSERT_EQUAL(2, d["payload"]["key_index"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

// slice-0265: rfid.audit_progress subscription dropped; audit_completed +
// key_found carry everything an engagement report needs.
void test_bus_rfid_audit_progress_is_not_subscribed_after_slice_0265() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);
    const size_t before = io.lines.size();

    EventData e(EventType::RFID_AUDIT_PROGRESS);
    e.payload.rfidAuditProgress.sector = 7;
    e.payload.rfidAuditProgress.keys_found = 11;
    e.payload.rfidAuditProgress.elapsed_ms = 4321;
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(0u, countEventsOfType(io.lines, "log.rfid.audit_progress"));
    TEST_ASSERT_EQUAL(before, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_rfid_audit_completed_appends_log_rfid_audit_completed() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::RFID_AUDIT_COMPLETED);
    e.payload.rfidAuditCompleted.total_keys_found = 29;
    e.payload.rfidAuditCompleted.sectors_fully_cracked = 14;
    e.payload.rfidAuditCompleted.sectors_partially_cracked = 1;
    e.payload.rfidAuditCompleted.sectors_uncracked = 1;
    e.payload.rfidAuditCompleted.duration_ms = 12345;
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "log.rfid.audit_completed"));
    const AppendRecord* r = firstOfType(io.lines, "log.rfid.audit_completed");
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(29, d["payload"]["total_keys_found"].as<int>());
    TEST_ASSERT_EQUAL(14, d["payload"]["sectors_fully_cracked"].as<int>());
    TEST_ASSERT_EQUAL(1, d["payload"]["sectors_partially_cracked"].as<int>());
    TEST_ASSERT_EQUAL(1, d["payload"]["sectors_uncracked"].as<int>());
    TEST_ASSERT_EQUAL(12345, d["payload"]["duration_ms"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_rfid_event_inactive_session_writes_nothing() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    // No session activated.

    EventData e(EventType::RFID_AUDIT_PROGRESS);
    std::memset(&e.payload.rfidAuditProgress, 0, sizeof(e.payload.rfidAuditProgress));
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(0u, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_detach_stops_handler_firing() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);
    rec.detachFromBus(EventBus::getInstance());
    const size_t before = io.lines.size();

    EventData e(EventType::WIFI_SCAN_COMPLETED);
    e.payload.scan.count = 1;
    e.payload.scan.duration = 1;
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(before, io.lines.size());
}

// slice-0266 Tier-3 event coverage.

void test_bus_sd_error_appends_log_sd_error() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::SD_ERROR);
    e.payload.sdStatus.status = 3;  // SDStatus::ERROR
    e.payload.sdStatus.freeBytes = 0;
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.sd.error");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(3, d["payload"]["status"].as<int>());
    TEST_ASSERT_EQUAL(0, d["payload"]["free_bytes"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_ap_started_appends_log_ap_started() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::AP_STARTED);
    std::snprintf(e.payload.network.ssid, 33, "coffee");
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.ap.started");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("coffee", d["payload"]["ssid"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_ap_stopped_appends_log_ap_stopped() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::AP_STOPPED);
    std::snprintf(e.payload.network.ssid, 33, "coffee");
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.ap.stopped");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("coffee", d["payload"]["ssid"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_client_connected_appends_log_client_connected() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::CLIENT_CONNECTED);
    std::snprintf(e.payload.network.ssid, 33, "freewifi");
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.client.connected");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("freewifi", d["payload"]["ssid"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_badge_hit_appends_log_badge_hit() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::BADGE_HIT);
    e.payload.badgeHit.kind = 2;
    e.payload.badgeHit.tier = 1;
    e.payload.badgeHit.target_kind = 0;
    uint8_t mac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    std::memcpy(e.payload.badgeHit.target_mac, mac, 6);
    std::snprintf(e.payload.badgeHit.label, 16, "OPEN_AP");
    std::snprintf(e.payload.badgeHit.reason, 48, "unencrypted");
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.badge.hit");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(2, d["payload"]["kind"].as<int>());
    TEST_ASSERT_EQUAL(1, d["payload"]["tier"].as<int>());
    TEST_ASSERT_EQUAL(0, d["payload"]["target_kind"].as<int>());
    TEST_ASSERT_EQUAL_STRING("11:22:33:44:55:66", d["payload"]["target_mac"]);
    TEST_ASSERT_EQUAL_STRING("OPEN_AP", d["payload"]["label"]);
    TEST_ASSERT_EQUAL_STRING("unencrypted", d["payload"]["reason"]);
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_pmkid_captured_appends_log_pmkid_captured() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::PMKID_CAPTURED);
    std::snprintf(e.payload.handshake.ssid, 33, "TargetAP");
    uint8_t b[6] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
    std::memcpy(e.payload.handshake.bssid, b, 6);
    e.payload.handshake.channel = 11;
    e.payload.handshake.type = 1;  // PMKID
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.pmkid.captured");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL_STRING("TargetAP", d["payload"]["ssid"]);
    TEST_ASSERT_EQUAL_STRING("de:ad:be:ef:00:01", d["payload"]["bssid"]);
    TEST_ASSERT_EQUAL(11, d["payload"]["channel"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_attack_target_selected_appends_log_attack_target_selected() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::ATTACK_TARGET_SELECTED);
    e.payload.attackTarget.targetScreen = 42;
    std::snprintf(e.payload.attackTarget.ssid, 33, "VictimAP");
    uint8_t b[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    std::memcpy(e.payload.attackTarget.bssid, b, 6);
    e.payload.attackTarget.channel = 6;
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.attack.target_selected");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(42, d["payload"]["target_screen"].as<int>());
    TEST_ASSERT_EQUAL_STRING("VictimAP", d["payload"]["ssid"]);
    TEST_ASSERT_EQUAL_STRING("01:02:03:04:05:06", d["payload"]["bssid"]);
    TEST_ASSERT_EQUAL(6, d["payload"]["channel"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_sniffer_started_appends_log_sniffer_started() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::SNIFFER_STARTED);
    e.payload.packet.count = 0;
    e.payload.packet.rate = 0;
    e.payload.packet.type = 11;  // channel stashed here by packet_sniffer
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.sniffer.started");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(11, d["payload"]["channel"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_sniffer_stopped_appends_log_sniffer_stopped() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::SNIFFER_STOPPED);
    e.payload.packet.count = 12345;
    e.payload.packet.rate = 0;
    e.payload.packet.type = 0;
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.sniffer.stopped");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(12345, d["payload"]["packet_count"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_ble_attack_started_appends_log_ble_attack_started() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::BLE_ATTACK_STARTED);
    e.payload.attack.attackType = 2;  // provider id
    e.payload.attack.oldState = 0;
    e.payload.attack.newState = 1;
    e.payload.attack.packetCount = 0;
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.ble_attack.started");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(2, d["payload"]["provider"].as<int>());
    TEST_ASSERT_EQUAL(0, d["payload"]["packet_count"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_ble_attack_stopped_appends_log_ble_attack_stopped() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::BLE_ATTACK_STOPPED);
    e.payload.attack.attackType = 2;
    e.payload.attack.oldState = 1;
    e.payload.attack.newState = 0;
    e.payload.attack.packetCount = 7777;
    EventBus::getInstance().publish(e);

    const AppendRecord* r = firstOfType(io.lines, "log.ble_attack.stopped");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    TEST_ASSERT_EQUAL(2, d["payload"]["provider"].as<int>());
    TEST_ASSERT_EQUAL(7777, d["payload"]["packet_count"].as<int>());
    rec.detachFromBus(EventBus::getInstance());
}

void test_bus_ir_transmission_completed_appends_log_ir_transmission_completed() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);

    EventData e(EventType::IR_TRANSMISSION_COMPLETED);
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "log.ir.transmission_completed"));
    const AppendRecord* r = firstOfType(io.lines, "log.ir.transmission_completed");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    ArduinoJson::deserializeJson(d, r->bytes);
    // Empty payload like session.end.
    TEST_ASSERT_TRUE(d["payload"].is<ArduinoJson::JsonObject>());
    TEST_ASSERT_EQUAL(0u, d["payload"].as<ArduinoJson::JsonObject>().size());
    rec.detachFromBus(EventBus::getInstance());
}

// --- slice-0267 Tier-4 defensive hardening ---

void test_end_before_overwrite_on_double_activate() {
    // Item 2: if a second onSessionActivated fires without an intervening
    // onSessionEnded (unreachable today, defensive), the recorder emits
    // session.end against the old writer before emplacing the new one, so the
    // old session's audit trail is not orphaned.
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto a = makeSession("SESS_A", "a", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(a);
    auto b = makeSession("SESS_B", "b", "sc", false, clock::ClockSource::NTP_PRIOR, 0, 0);
    rec.onSessionActivated(b);

    // SESS_A got its start + synthetic end; SESS_B got its start.
    size_t a_start = 0, a_end = 0, b_start = 0;
    for (const auto& r : io.lines) {
        ArduinoJson::JsonDocument d;
        if (ArduinoJson::deserializeJson(d, r.bytes)) continue;
        const char* t = d["type"];
        if (!t) continue;
        if (r.id == "SESS_A" && std::strcmp(t, "session.start") == 0) ++a_start;
        if (r.id == "SESS_A" && std::strcmp(t, "session.end") == 0) ++a_end;
        if (r.id == "SESS_B" && std::strcmp(t, "session.start") == 0) ++b_start;
    }
    TEST_ASSERT_EQUAL(1u, a_start);
    TEST_ASSERT_EQUAL(1u, a_end);
    TEST_ASSERT_EQUAL(1u, b_start);
    TEST_ASSERT_TRUE(rec.isActive());
}

void test_resume_count_saturated_field_present_at_max() {
    // Item 8: a session resumed MAX_RESUME_COUNT times carries a sidecar
    // boolean so audit replay can tell 255 from "much more than 255".
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "n", "sc", false, clock::ClockSource::NTP_PRIOR,
                         MAX_RESUME_COUNT, 1700000400);
    rec.onSessionActivated(s);

    const AppendRecord* r = firstOfType(io.lines, "session.resumed");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, r->bytes));
    TEST_ASSERT_TRUE(d["payload"]["resume_count_saturated"].is<bool>());
    TEST_ASSERT_TRUE(d["payload"]["resume_count_saturated"].as<bool>());
    TEST_ASSERT_EQUAL(MAX_RESUME_COUNT, d["payload"]["resume_count"].as<int>());
}

void test_resume_count_saturated_field_absent_below_max() {
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);

    auto s = makeSession("S1", "n", "sc", false, clock::ClockSource::NTP_PRIOR,
                         MAX_RESUME_COUNT - 1, 1700000400);
    rec.onSessionActivated(s);

    const AppendRecord* r = firstOfType(io.lines, "session.resumed");
    TEST_ASSERT_NOT_NULL(r);
    ArduinoJson::JsonDocument d;
    TEST_ASSERT_FALSE(ArduinoJson::deserializeJson(d, r->bytes));
    // Field is absent, not false, so grep for the key finds only saturated rows.
    TEST_ASSERT_FALSE(d["payload"]["resume_count_saturated"].is<bool>());
}

void test_rfid_is_key_b_true_only_for_nonzero() {
    // Item 7: the serializer now reads `!= 0` instead of `static_cast<bool>`.
    // Behaviour matches for the current {0, 1} publisher contract; this test
    // pins both legs so a future refactor cannot regress silently.
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);
    const size_t before = io.lines.size();

    EventData e1(EventType::RFID_KEY_FOUND);
    std::memset(&e1.payload.rfidKeyFound, 0, sizeof(e1.payload.rfidKeyFound));
    e1.payload.rfidKeyFound.sector = 1;
    e1.payload.rfidKeyFound.is_key_b = 1;
    EventBus::getInstance().publish(e1);

    EventData e0(EventType::RFID_KEY_FOUND);
    std::memset(&e0.payload.rfidKeyFound, 0, sizeof(e0.payload.rfidKeyFound));
    e0.payload.rfidKeyFound.sector = 2;
    e0.payload.rfidKeyFound.is_key_b = 0;
    EventBus::getInstance().publish(e0);

    bool saw_true = false;
    bool saw_false = false;
    for (size_t i = before; i < io.lines.size(); ++i) {
        ArduinoJson::JsonDocument d;
        if (ArduinoJson::deserializeJson(d, io.lines[i].bytes)) continue;
        const char* t = d["type"];
        if (!t || std::strcmp(t, "log.rfid.key_found") != 0) continue;
        if (d["payload"]["is_key_b"].as<bool>()) saw_true = true;
        else saw_false = true;
    }
    TEST_ASSERT_TRUE(saw_true);
    TEST_ASSERT_TRUE(saw_false);
    rec.detachFromBus(EventBus::getInstance());
}

void test_detach_from_attached_returns_to_not_attempted() {
    // Item 1 defence: detach from Attached leaves the recorder usable (back to
    // the default NotAttempted state). A subsequent lifecycle-only test driver
    // still activates normally.
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    TEST_ASSERT_TRUE(rec.attachToBus(EventBus::getInstance()));
    rec.detachFromBus(EventBus::getInstance());
    // Lifecycle-only: direct onSessionActivated call must still emplace.
    activateFreshSession(rec);
    TEST_ASSERT_TRUE(rec.isActive());
    TEST_ASSERT_EQUAL(1u, countEventsOfType(io.lines, "session.start"));
}

void test_bus_eapol_captured_is_not_subscribed() {
    // slice-0266: EAPOL_CAPTURED fires per-frame on M1 arrival and would
    // flood the journal; HANDSHAKE_CAPTURED already covers the terminal event.
    FakeSessionEventIO io;
    SessionRecorder rec(io);
    rec.setNowForTest(fakeNow);
    rec.attachToBus(EventBus::getInstance());
    activateFreshSession(rec);
    const size_t before = io.lines.size();

    EventData e(EventType::EAPOL_CAPTURED);
    std::memset(&e.payload.handshake, 0, sizeof(e.payload.handshake));
    EventBus::getInstance().publish(e);

    TEST_ASSERT_EQUAL(before, io.lines.size());
    rec.detachFromBus(EventBus::getInstance());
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
    RUN_TEST(test_bus_scan_completed_is_not_subscribed_after_slice_0265);
    RUN_TEST(test_bus_handshake_captured_appends_handshake_line_with_bssid_hex);
    RUN_TEST(test_bus_handshake_type_decodes_4way_pmkid_eapol);
    RUN_TEST(test_bus_credential_captured_appends_full_payload_raw);
    RUN_TEST(test_bus_attack_state_changed_appends_decoded_string_payload);
    RUN_TEST(test_bus_event_when_inactive_writes_nothing);
    RUN_TEST(test_bus_event_after_end_writes_nothing);
    RUN_TEST(test_bus_scope_rejected_appends_log_scope_rejected);
    RUN_TEST(test_bus_scope_override_appends_log_scope_override);
    RUN_TEST(test_bus_scope_event_inactive_session_writes_nothing);
    RUN_TEST(test_bus_rfid_key_found_appends_log_rfid_key_found);
    RUN_TEST(test_bus_rfid_audit_progress_is_not_subscribed_after_slice_0265);
    RUN_TEST(test_bus_rfid_audit_completed_appends_log_rfid_audit_completed);
    RUN_TEST(test_bus_rfid_event_inactive_session_writes_nothing);
    RUN_TEST(test_bus_detach_stops_handler_firing);
    RUN_TEST(test_bus_sd_error_appends_log_sd_error);
    RUN_TEST(test_bus_ap_started_appends_log_ap_started);
    RUN_TEST(test_bus_ap_stopped_appends_log_ap_stopped);
    RUN_TEST(test_bus_client_connected_appends_log_client_connected);
    RUN_TEST(test_bus_badge_hit_appends_log_badge_hit);
    RUN_TEST(test_bus_pmkid_captured_appends_log_pmkid_captured);
    RUN_TEST(test_bus_attack_target_selected_appends_log_attack_target_selected);
    RUN_TEST(test_bus_sniffer_started_appends_log_sniffer_started);
    RUN_TEST(test_bus_sniffer_stopped_appends_log_sniffer_stopped);
    RUN_TEST(test_bus_ble_attack_started_appends_log_ble_attack_started);
    RUN_TEST(test_bus_ble_attack_stopped_appends_log_ble_attack_stopped);
    RUN_TEST(test_bus_ir_transmission_completed_appends_log_ir_transmission_completed);
    RUN_TEST(test_bus_eapol_captured_is_not_subscribed);
    RUN_TEST(test_end_before_overwrite_on_double_activate);
    RUN_TEST(test_resume_count_saturated_field_present_at_max);
    RUN_TEST(test_resume_count_saturated_field_absent_below_max);
    RUN_TEST(test_rfid_is_key_b_true_only_for_nonzero);
    RUN_TEST(test_detach_from_attached_returns_to_not_attempted);
    return UNITY_END();
}
