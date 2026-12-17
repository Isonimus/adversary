/**
 * @file test_session_status.cpp
 * @brief Native unit tests for session_status (ADR-0246, slice-0249).
 *
 * Five scenarios, names verbatim from slice-0249 Verification:
 *  - defaults_false
 *  - setSessionRecording_true_flips_flag
 *  - onSessionActivatedForStatus_sets_flag
 *  - onSessionEndedForStatus_clears_flag
 *  - activated_then_ended_returns_to_false
 */

#include <unity.h>

#include <cstring>

#include "modules/session/session_status.h"

using namespace adversary;
using namespace adversary::session;

namespace {

CurrentSession makeFakeSession() {
    CurrentSession s{};
    std::strncpy(s.id.value, "20261213_120000_abcd", SESSION_ID_LEN - 1);
    std::strncpy(s.name, "test-session", SESSION_NAME_LEN - 1);
    std::strncpy(s.scope_csv, "/adversary/config/scope-example.csv",
                 SESSION_SCOPE_PATH_LEN - 1);
    s.redact_on_export = false;
    s.created_at = 1765627200;  // 2026-12-13 12:00:00 UTC
    s.ended_at = 0;
    s.state = SessionState::Active;
    return s;
}

// Each test sets the flag explicitly first so an earlier test's residue cannot
// bleed in (Unity shares process state across tests).
void reset() { setSessionRecording(false); }

}  // namespace

void setUp() { reset(); }
void tearDown() { reset(); }

void test_isSessionRecording_defaults_false() {
    TEST_ASSERT_FALSE(isSessionRecording());
}

void test_setSessionRecording_true_flips_flag() {
    setSessionRecording(true);
    TEST_ASSERT_TRUE(isSessionRecording());
    setSessionRecording(false);
    TEST_ASSERT_FALSE(isSessionRecording());
}

void test_onSessionActivatedForStatus_sets_flag() {
    const auto s = makeFakeSession();
    onSessionActivatedForStatus(s);
    TEST_ASSERT_TRUE(isSessionRecording());
}

void test_onSessionEndedForStatus_clears_flag() {
    setSessionRecording(true);
    onSessionEndedForStatus();
    TEST_ASSERT_FALSE(isSessionRecording());
}

void test_activated_then_ended_returns_to_false() {
    const auto s = makeFakeSession();
    onSessionActivatedForStatus(s);
    TEST_ASSERT_TRUE(isSessionRecording());
    onSessionEndedForStatus();
    TEST_ASSERT_FALSE(isSessionRecording());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_isSessionRecording_defaults_false);
    RUN_TEST(test_setSessionRecording_true_flips_flag);
    RUN_TEST(test_onSessionActivatedForStatus_sets_flag);
    RUN_TEST(test_onSessionEndedForStatus_clears_flag);
    RUN_TEST(test_activated_then_ended_returns_to_false);
    return UNITY_END();
}
