/**
 * @file test_session_rehydrate.cpp
 * @brief Native tests for boot-time orphan reconciliation (ADR-0246, slice-0250).
 */

#include <unity.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

#include "modules/session/session_manager.h"
#include "modules/session/session_status.h"
#include "modules/session/session_store.h"

using namespace adversary::session;

namespace {

class FakeIO : public SessionIO {
public:
    size_t listIds(SessionId* out, size_t cap) override {
        std::vector<CurrentSession> all;
        for (const auto& kv : data_) {
            CurrentSession s{};
            if (SessionStore::parseMeta(kv.second.c_str(), s)) all.push_back(s);
        }
        std::sort(all.begin(), all.end(),
                  [](const CurrentSession& a, const CurrentSession& b) {
                      return a.created_at > b.created_at;
                  });
        size_t n = 0;
        for (; n < all.size() && n < cap; ++n) out[n] = all[n].id;
        return n;
    }
    bool readMeta(const SessionId& id, CurrentSession& out) override {
        auto it = data_.find(id.value);
        return it != data_.end() && SessionStore::parseMeta(it->second.c_str(), out);
    }
    bool writeMeta(const CurrentSession& session) override {
        char buf[1536];
        const size_t n = SessionStore::serializeMeta(session, buf, sizeof(buf));
        if (n == 0) return false;
        data_[session.id.value] = std::string(buf, n);
        return true;
    }
    bool removeSession(const SessionId& id) override {
        data_.erase(id.value);
        return true;
    }
    std::map<std::string, std::string> data_;
};

constexpr time_t NOW = 1700000000;
constexpr time_t FIVE_MINUTES = 300;
constexpr time_t ELEVEN_MINUTES = 660;

FakeIO* g_io = nullptr;
SessionStore* g_store = nullptr;
int g_resumedCalls = 0;
char g_resumedId[SESSION_ID_LEN];

time_t fakeNow() { return NOW; }

void onResumedSpy(const CurrentSession& s) {
    ++g_resumedCalls;
    std::snprintf(g_resumedId, sizeof(g_resumedId), "%s", s.id.value);
}

CurrentSession makeSession(const char* id, time_t createdAt, SessionState state) {
    CurrentSession s{};
    std::snprintf(s.id.value, SESSION_ID_LEN, "%s", id);
    std::snprintf(s.name, SESSION_NAME_LEN, "name-%s", id);
    s.created_at = createdAt;
    s.state = state;
    s.clock_source_at_start = adversary::clock::ClockSource::RTC_ONLY;
    std::memset(s.hmac_key_hex, 'a', SESSION_HMAC_HEX_LEN - 1);
    return s;
}

CurrentSession seed(const CurrentSession& s) {
    TEST_ASSERT_TRUE(g_io->writeMeta(s));
    return s;
}

CurrentSession onDisk(const char* id) {
    SessionId sid{};
    std::snprintf(sid.value, SESSION_ID_LEN, "%s", id);
    CurrentSession s{};
    TEST_ASSERT_TRUE(g_io->readMeta(sid, s));
    return s;
}

}  // namespace

void setUp() {
    g_io = new FakeIO();
    g_store = new SessionStore(*g_io);
    g_store->setNowForTest(fakeNow);
    g_store->setOnSessionResumed(onResumedSpy);
    g_resumedCalls = 0;
    g_resumedId[0] = '\0';
    setSessionRecording(false);
}

void tearDown() {
    delete g_store;
    delete g_io;
}

void test_rehydrate_no_orphans_leaves_no_current() {
    seed(makeSession("old", NOW - 5000, SessionState::Ended));
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::None),
                      static_cast<int>(reconcileOrphans(*g_store, NOW)));
    TEST_ASSERT_NULL(g_store->currentSession());
    TEST_ASSERT_FALSE(isSessionRecording());
}

void test_rehydrate_single_orphan_auto_resumes() {
    seed(makeSession("a", NOW - 1000, SessionState::Active));
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::SingleResumed),
                      static_cast<int>(reconcileOrphans(*g_store, NOW)));
    TEST_ASSERT_NOT_NULL(g_store->currentSession());
    TEST_ASSERT_EQUAL_STRING("a", g_store->currentSession()->id.value);
    TEST_ASSERT_TRUE(isSessionRecording());
}

void test_rehydrate_fires_onResumed_once() {
    seed(makeSession("a", NOW - 1000, SessionState::Active));
    reconcileOrphans(*g_store, NOW);
    TEST_ASSERT_EQUAL_INT(1, g_resumedCalls);
    TEST_ASSERT_EQUAL_STRING("a", g_resumedId);
}

void test_rehydrate_multiple_orphans_picks_newest_ends_others() {
    seed(makeSession("oldest", NOW - 3000, SessionState::Active));
    seed(makeSession("middle", NOW - 2000, SessionState::Active));
    seed(makeSession("newest", NOW - 1000, SessionState::Active));
    SessionId candidate{};
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::MultipleOrphans),
                      static_cast<int>(reconcileOrphans(*g_store, NOW, &candidate)));
    TEST_ASSERT_EQUAL_STRING("newest", candidate.value);
    TEST_ASSERT_EQUAL_STRING("newest", g_store->currentSession()->id.value);
    TEST_ASSERT_EQUAL(static_cast<int>(SessionState::Active),
                      static_cast<int>(onDisk("newest").state));
    for (const char* id : {"oldest", "middle"}) {
        const CurrentSession s = onDisk(id);
        TEST_ASSERT_EQUAL(static_cast<int>(SessionState::Ended), static_cast<int>(s.state));
        TEST_ASSERT_EQUAL_INT64(s.created_at, s.ended_at);
    }
}

void test_rehydrate_bumps_resume_count_and_stamps_last_resumed_at() {
    seed(makeSession("a", NOW - 1000, SessionState::Active));
    reconcileOrphans(*g_store, NOW);
    const CurrentSession s = onDisk("a");
    TEST_ASSERT_EQUAL_UINT8(1, s.resume_count);
    TEST_ASSERT_EQUAL_INT64(NOW, s.last_resumed_at);
}

void test_rehydrate_two_in_ten_minutes_blocks_auto_resume() {
    CurrentSession s = makeSession("a", NOW - 1000, SessionState::Active);
    s.resume_count = 1;
    s.last_resumed_at = NOW - FIVE_MINUTES;
    seed(s);
    SessionId candidate{};
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::TwoInTenBlocked),
                      static_cast<int>(reconcileOrphans(*g_store, NOW, &candidate)));
    TEST_ASSERT_NULL(g_store->currentSession());
    TEST_ASSERT_FALSE(isSessionRecording());
    TEST_ASSERT_EQUAL_INT(0, g_resumedCalls);
    TEST_ASSERT_EQUAL_STRING("a", candidate.value);
    // A blocked boot must not bump the counters, or the gate would never clear.
    TEST_ASSERT_EQUAL_UINT8(1, onDisk("a").resume_count);
    TEST_ASSERT_EQUAL_INT64(NOW - FIVE_MINUTES, onDisk("a").last_resumed_at);
}

void test_rehydrate_resumes_again_after_window_elapses() {
    CurrentSession s = makeSession("a", NOW - 5000, SessionState::Active);
    s.resume_count = 1;
    s.last_resumed_at = NOW - ELEVEN_MINUTES;
    seed(s);
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::SingleResumed),
                      static_cast<int>(reconcileOrphans(*g_store, NOW)));
    TEST_ASSERT_EQUAL_UINT8(2, onDisk("a").resume_count);
}

void test_rehydrate_multiple_orphans_still_gates_chosen_one() {
    seed(makeSession("older", NOW - 3000, SessionState::Active));
    CurrentSession newest = makeSession("newest", NOW - 1000, SessionState::Active);
    newest.resume_count = 1;
    newest.last_resumed_at = NOW - FIVE_MINUTES;
    seed(newest);
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::MultipleOrphans),
                      static_cast<int>(reconcileOrphans(*g_store, NOW)));
    TEST_ASSERT_NULL(g_store->currentSession());
}

void test_rehydrate_backcompat_missing_fields_default_to_zero() {
    // Meta as written by slices 0247-0249: no last_resumed_at, no resume_count.
    const char* legacy =
        "{\"schema_version\":1,\"id\":\"legacy\",\"name\":\"n\",\"state\":\"active\","
        "\"created_at\":1699999000,\"ended_at\":0,\"scope_csv\":\"\","
        "\"redact_on_export\":false,\"clock_source_at_start\":\"rtc_only\","
        "\"hmac_key_hex\":\"aaaa\",\"days\":[]}";
    g_io->data_["legacy"] = legacy;
    CurrentSession parsed{};
    TEST_ASSERT_TRUE(SessionStore::parseMeta(legacy, parsed));
    TEST_ASSERT_EQUAL_UINT8(0, parsed.resume_count);
    TEST_ASSERT_EQUAL_INT64(0, parsed.last_resumed_at);
    TEST_ASSERT_EQUAL(static_cast<int>(RehydrationOutcome::SingleResumed),
                      static_cast<int>(reconcileOrphans(*g_store, NOW)));
    TEST_ASSERT_EQUAL_UINT8(1, onDisk("legacy").resume_count);
}

void test_createSession_rejects_if_disk_has_active_orphan() {
    seed(makeSession("orphan", NOW - 1000, SessionState::Active));
    SessionId id{};
    TEST_ASSERT_FALSE(g_store->createSession("x", "", false,
                                             adversary::clock::ClockSource::RTC_ONLY, &id));
    TEST_ASSERT_NULL(g_store->currentSession());
}

void test_createSession_succeeds_when_disk_holds_only_ended_sessions() {
    seed(makeSession("done", NOW - 1000, SessionState::Ended));
    SessionId id{};
    TEST_ASSERT_TRUE(g_store->createSession("x", "", false,
                                            adversary::clock::ClockSource::RTC_ONLY, &id));
}

void test_resumeSession_bumps_resume_bookkeeping() {
    seed(makeSession("done", NOW - 1000, SessionState::Ended));
    SessionId id{};
    std::snprintf(id.value, SESSION_ID_LEN, "done");
    TEST_ASSERT_TRUE(g_store->resumeSession(id));
    TEST_ASSERT_EQUAL_UINT8(1, onDisk("done").resume_count);
    TEST_ASSERT_EQUAL_INT64(NOW, onDisk("done").last_resumed_at);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_rehydrate_no_orphans_leaves_no_current);
    RUN_TEST(test_rehydrate_single_orphan_auto_resumes);
    RUN_TEST(test_rehydrate_fires_onResumed_once);
    RUN_TEST(test_rehydrate_multiple_orphans_picks_newest_ends_others);
    RUN_TEST(test_rehydrate_bumps_resume_count_and_stamps_last_resumed_at);
    RUN_TEST(test_rehydrate_two_in_ten_minutes_blocks_auto_resume);
    RUN_TEST(test_rehydrate_resumes_again_after_window_elapses);
    RUN_TEST(test_rehydrate_multiple_orphans_still_gates_chosen_one);
    RUN_TEST(test_rehydrate_backcompat_missing_fields_default_to_zero);
    RUN_TEST(test_createSession_rejects_if_disk_has_active_orphan);
    RUN_TEST(test_createSession_succeeds_when_disk_holds_only_ended_sessions);
    RUN_TEST(test_resumeSession_bumps_resume_bookkeeping);
    return UNITY_END();
}
