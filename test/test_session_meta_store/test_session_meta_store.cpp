/**
 * @file test_session_meta_store.cpp
 * @brief Native unit tests for the on-SD SessionStore (ADR-0246, slice-0247).
 *
 * The slice spec names the test directory test_session_store/ but that name is
 * already taken by the dashboard HTTP session store under
 * src/modules/server/. The two modules are unrelated (one holds a cookie
 * table for the embedded web dashboard, this one persists engagement-session
 * meta.json files to SD); renaming this directory to test_session_meta_store
 * avoids the name collision without touching the older suite. The eight tests
 * below carry the exact names the slice's Verification section lists.
 */

#include <unity.h>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "modules/session/session_store.h"
#include "utils/clock_source.h"

using namespace adversary;
using namespace adversary::session;

namespace {

// In-memory SessionIO backend: holds a map of id -> serialized meta.json,
// plus an insertion-order list so listIds can report newest-first by order
// of creation (the on-device backend uses directory mtime; this stub's
// equivalent is insertion order after a sortByCreatedAtDesc() helper).
class FakeIO : public SessionIO {
public:
    size_t listIds(SessionId* out, size_t cap) override {
        // Sort by stored created_at desc so tests can assert order deterministically.
        std::vector<std::pair<SessionId, time_t>> sortable;
        sortable.reserve(data_.size());
        for (const auto& kv : data_) {
            CurrentSession s{};
            if (SessionStore::parseMeta(kv.second.c_str(), s)) {
                sortable.push_back({s.id, s.created_at});
            }
        }
        std::sort(sortable.begin(), sortable.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        size_t n = 0;
        for (size_t i = 0; i < sortable.size() && n < cap; ++i, ++n) {
            out[n] = sortable[i].first;
        }
        return n;
    }

    bool readMeta(const SessionId& id, CurrentSession& out) override {
        auto it = data_.find(std::string(id.value));
        if (it == data_.end()) return false;
        return SessionStore::parseMeta(it->second.c_str(), out);
    }

    bool writeMeta(const CurrentSession& session) override {
        char buf[1536];
        const size_t n = SessionStore::serializeMeta(session, buf, sizeof(buf));
        if (n == 0) return false;
        data_[std::string(session.id.value)] = std::string(buf, n);
        return true;
    }

    bool removeSession(const SessionId& id) override {
        data_.erase(std::string(id.value));
        removed_.push_back(std::string(id.value));
        return true;
    }

    std::map<std::string, std::string> data_;
    std::vector<std::string> removed_;
};

// Fixtures: fresh IO and store per test, and a controllable clock.
FakeIO* g_io = nullptr;
SessionStore* g_store = nullptr;
time_t g_now = 1700000000;  // arbitrary fixed base
int g_idCounter = 0;

time_t fakeNow() { return g_now; }

void fakeIdGenerator(SessionId& out) {
    std::snprintf(out.value, SESSION_ID_LEN, "fakeid_%03d", g_idCounter++);
}

void fakeHmacGenerator(char* out_hex, size_t cap) {
    if (cap < SESSION_HMAC_HEX_LEN) return;
    // 64 fixed hex chars so parseMeta round-trips a known value.
    const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 64; ++i) out_hex[i] = hex[i % 16];
    out_hex[64] = '\0';
}

// Capture-manifest cascade spy: records every id that onDeleted sees.
std::vector<std::string> g_cascadeCalls;
void captureOnDeleted(const SessionId& id) {
    g_cascadeCalls.push_back(std::string(id.value));
}

// slice-0263: callback-order spy for the deleteSession-of-active-session cascade.
// Each invocation appends a tag so the test can assert onEnded precedes onDeleted.
std::vector<std::string> g_callbackOrder;
void orderSpyActivated(const CurrentSession&) { g_callbackOrder.push_back("activated"); }
void orderSpyEnded() { g_callbackOrder.push_back("ended"); }
void orderSpyDeleted(const SessionId&) { g_callbackOrder.push_back("deleted"); }

}  // namespace

void setUp() {
    g_io = new FakeIO();
    g_store = new SessionStore(*g_io);
    g_store->setNowForTest(fakeNow);
    g_store->setIdGeneratorForTest(fakeIdGenerator);
    g_store->setHmacGeneratorForTest(fakeHmacGenerator);
    g_now = 1700000000;
    g_idCounter = 0;
    g_cascadeCalls.clear();
    g_callbackOrder.clear();
    clock::resetForTest();
}

void tearDown() {
    delete g_store;
    delete g_io;
    g_store = nullptr;
    g_io = nullptr;
    clock::resetForTest();
}

// -- SessionStore tests ------------------------------------------------------

void test_createSession_writes_meta_json_v1() {
    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession(
        "my session", "/adversary/config/engagement.csv", true,
        clock::ClockSource::GPS, &id));

    // Round-trip through parseMeta and assert every field.
    const std::string& json = g_io->data_[std::string(id.value)];
    CurrentSession parsed{};
    TEST_ASSERT_TRUE(SessionStore::parseMeta(json.c_str(), parsed));
    TEST_ASSERT_EQUAL_STRING(id.value, parsed.id.value);
    TEST_ASSERT_EQUAL_STRING("my session", parsed.name);
    TEST_ASSERT_EQUAL_STRING("/adversary/config/engagement.csv", parsed.scope_csv);
    TEST_ASSERT_TRUE(parsed.redact_on_export);
    TEST_ASSERT_EQUAL(SessionState::Active, parsed.state);
    TEST_ASSERT_EQUAL(clock::ClockSource::GPS, parsed.clock_source_at_start);
    TEST_ASSERT_EQUAL_UINT32(1700000000u, static_cast<uint32_t>(parsed.created_at));
    TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(parsed.ended_at));
    // 64 hex chars + NUL.
    TEST_ASSERT_EQUAL_UINT(64u, std::strlen(parsed.hmac_key_hex));
    // schema_version is not exposed through parseMeta; assert it textually.
    TEST_ASSERT_NOT_NULL(std::strstr(json.c_str(), "\"schema_version\":1"));
}

void test_createSession_empty_scope_path_is_allowed() {
    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession(
        "empty scope", "", false, clock::ClockSource::RTC_ONLY, &id));
    const std::string& json = g_io->data_[std::string(id.value)];
    CurrentSession parsed{};
    TEST_ASSERT_TRUE(SessionStore::parseMeta(json.c_str(), parsed));
    TEST_ASSERT_EQUAL_STRING("", parsed.scope_csv);
}

void test_endSession_flips_state_and_sets_ended_at() {
    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession("s", "", false,
                                            clock::ClockSource::RTC_ONLY, &id));
    g_now = 1700000500;
    TEST_ASSERT_TRUE(g_store->endSession());

    CurrentSession reloaded{};
    TEST_ASSERT_TRUE(g_io->readMeta(id, reloaded));
    TEST_ASSERT_EQUAL(SessionState::Ended, reloaded.state);
    TEST_ASSERT_TRUE(reloaded.ended_at >= reloaded.created_at);
    TEST_ASSERT_EQUAL_UINT32(1700000500u, static_cast<uint32_t>(reloaded.ended_at));
}

void test_listSessions_orders_newest_first() {
    SessionId a{}, b{}, c{};
    g_now = 1700000100; TEST_ASSERT_TRUE(g_store->createSession("a", "", false,
        clock::ClockSource::RTC_ONLY, &a));
    TEST_ASSERT_TRUE(g_store->endSession());
    g_now = 1700000300; TEST_ASSERT_TRUE(g_store->createSession("b", "", false,
        clock::ClockSource::RTC_ONLY, &b));
    TEST_ASSERT_TRUE(g_store->endSession());
    g_now = 1700000200; TEST_ASSERT_TRUE(g_store->createSession("c", "", false,
        clock::ClockSource::RTC_ONLY, &c));
    TEST_ASSERT_TRUE(g_store->endSession());

    SessionSummary out[8];
    const size_t n = g_store->listSessions(out, 8);
    TEST_ASSERT_EQUAL_UINT(3u, static_cast<unsigned>(n));
    // Newest (b @ 300) first, then c @ 200, then a @ 100.
    TEST_ASSERT_EQUAL_STRING(b.value, out[0].id.value);
    TEST_ASSERT_EQUAL_STRING(c.value, out[1].id.value);
    TEST_ASSERT_EQUAL_STRING(a.value, out[2].id.value);
}

void test_deleteSession_removes_dir_and_clears_capture_manifest_refs() {
    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession("to-delete", "", false,
                                            clock::ClockSource::RTC_ONLY, &id));
    TEST_ASSERT_TRUE(g_store->endSession());
    g_store->setOnSessionDeleted(captureOnDeleted);

    TEST_ASSERT_TRUE(g_store->deleteSession(id));

    // Directory removed from backend.
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(g_io->data_.count(std::string(id.value))));
    // Capture-manifest cascade fired exactly once with this id.
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(g_cascadeCalls.size()));
    TEST_ASSERT_EQUAL_STRING(id.value, g_cascadeCalls[0].c_str());
}

// slice-0263: deleting the active session must fire onEnded BEFORE onDeleted,
// so the recorder emits session.end with a valid writer_ and the scope/manifest
// cascades see the session as ended before the id itself vanishes.
void test_deleteSession_of_active_fires_onEnded_before_onDeleted() {
    g_store->setOnSessionActivated(orderSpyActivated);
    g_store->setOnSessionEnded(orderSpyEnded);
    g_store->setOnSessionDeleted(orderSpyDeleted);

    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession("live", "", false,
                                            clock::ClockSource::RTC_ONLY, &id));
    g_callbackOrder.clear();  // drop the create's onActivated

    TEST_ASSERT_TRUE(g_store->deleteSession(id));

    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(g_callbackOrder.size()));
    TEST_ASSERT_EQUAL_STRING("ended", g_callbackOrder[0].c_str());
    TEST_ASSERT_EQUAL_STRING("deleted", g_callbackOrder[1].c_str());
}

// slice-0263: deleting a non-active (already-ended) session must NOT re-fire
// onEnded -- the session is already in the Ended state and the recorder has
// no writer to drop.
void test_deleteSession_of_already_ended_does_not_fire_onEnded() {
    g_store->setOnSessionEnded(orderSpyEnded);
    g_store->setOnSessionDeleted(orderSpyDeleted);

    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession("to-end", "", false,
                                            clock::ClockSource::RTC_ONLY, &id));
    TEST_ASSERT_TRUE(g_store->endSession());  // fires orderSpyEnded once
    g_callbackOrder.clear();

    TEST_ASSERT_TRUE(g_store->deleteSession(id));

    // Only "deleted" should fire; the session was already in Ended state.
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(g_callbackOrder.size()));
    TEST_ASSERT_EQUAL_STRING("deleted", g_callbackOrder[0].c_str());
}

void test_resumeSession_sets_state_active_on_a_prior_ended_session() {
    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession("r", "", false,
                                            clock::ClockSource::RTC_ONLY, &id));
    g_now = 1700000400;
    TEST_ASSERT_TRUE(g_store->endSession());

    TEST_ASSERT_TRUE(g_store->resumeSession(id));
    CurrentSession reloaded{};
    TEST_ASSERT_TRUE(g_io->readMeta(id, reloaded));
    TEST_ASSERT_EQUAL(SessionState::Active, reloaded.state);
    TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(reloaded.ended_at));
}

// -- clock_source tests ------------------------------------------------------

void test_clock_source_gps_wins_over_ntp() {
    clock::markNtpSync();
    clock::markGpsFix();
    TEST_ASSERT_EQUAL(clock::ClockSource::GPS, clock::sourceThisBoot());
}

void test_clock_source_rtc_only_is_the_default() {
    TEST_ASSERT_EQUAL(clock::ClockSource::RTC_ONLY, clock::sourceThisBoot());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_createSession_writes_meta_json_v1);
    RUN_TEST(test_createSession_empty_scope_path_is_allowed);
    RUN_TEST(test_endSession_flips_state_and_sets_ended_at);
    RUN_TEST(test_listSessions_orders_newest_first);
    RUN_TEST(test_deleteSession_removes_dir_and_clears_capture_manifest_refs);
    RUN_TEST(test_deleteSession_of_active_fires_onEnded_before_onDeleted);
    RUN_TEST(test_deleteSession_of_already_ended_does_not_fire_onEnded);
    RUN_TEST(test_resumeSession_sets_state_active_on_a_prior_ended_session);
    RUN_TEST(test_clock_source_gps_wins_over_ntp);
    RUN_TEST(test_clock_source_rtc_only_is_the_default);
    return UNITY_END();
}
