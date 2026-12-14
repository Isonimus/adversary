/**
 * @file test_scope_pub.cpp
 * @brief Native unit tests for the shared scope gate + publishers (ADR-0258, slice-0259).
 */

#include <unity.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"
#include "modules/session/scope_pub.h"
#include "modules/session/scope_table.h"
#include "ui/components/confirm_dialog.h"

using namespace adversary;

// ---- Fixture: in-memory ScopeIO feeding canned CSV lines --------------------

namespace {

struct FakeScopeIO : public scope::ScopeIO {
    std::vector<std::string> lines;
    bool readLines(const char* /*path*/,
                   void (*on_line)(const char*, size_t, void*),
                   void* ctx) override {
        for (size_t i = 0; i < lines.size(); ++i) {
            on_line(lines[i].c_str(), i + 1, ctx);
        }
        return true;
    }
};

struct CapturedEvent {
    EventType type;
    ScopeDecisionEventData scope;
};

std::vector<CapturedEvent> captured;
EventBus::HandlerId handler_rejected = 0;
EventBus::HandlerId handler_override = 0;

void installCaptureHandlers() {
    handler_rejected = EventBus::getInstance().subscribe(
        EventType::SCOPE_REJECTED,
        [](const EventData& e) {
            captured.push_back({EventType::SCOPE_REJECTED, e.payload.scope});
        });
    handler_override = EventBus::getInstance().subscribe(
        EventType::SCOPE_OVERRIDE,
        [](const EventData& e) {
            captured.push_back({EventType::SCOPE_OVERRIDE, e.payload.scope});
        });
}

}  // namespace

void setUp() {
    scope::ScopeTable::instance().clear();
    EventBus::getInstance().reset();
    captured.clear();
    installCaptureHandlers();
}

void tearDown() {
    EventBus::getInstance().reset();
    scope::ScopeTable::instance().clear();
    captured.clear();
}

// ---- evaluateScopeGate ------------------------------------------------------

void test_evaluate_gate_empty_table_allows() {
    uint8_t bssid[6] = {1, 2, 3, 4, 5, 6};
    const auto r = session::evaluateScopeGate("AnyAp", bssid, 6);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(session::ScopeGateResult::Allowed),
                          static_cast<int>(r));
}

void test_evaluate_gate_bssid_match_allows() {
    FakeScopeIO io;
    io.lines.push_back("bssid,aa:bb:cc:dd:ee:ff,TargetAP");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));
    TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)scope::ScopeTable::instance().size());

    uint8_t bssid[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    const auto r = session::evaluateScopeGate("Whatever", bssid, 11);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(session::ScopeGateResult::Allowed),
                          static_cast<int>(r));
}

void test_evaluate_gate_ssid_match_allows() {
    FakeScopeIO io;
    io.lines.push_back("ssid,CoffeeNet,Allowed");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));

    uint8_t bssid[6] = {9, 9, 9, 9, 9, 9};
    const auto r = session::evaluateScopeGate("CoffeeNet", bssid, 1);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(session::ScopeGateResult::Allowed),
                          static_cast<int>(r));
}

void test_evaluate_gate_no_match_prompts() {
    FakeScopeIO io;
    io.lines.push_back("bssid,aa:bb:cc:dd:ee:ff,TargetAP");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));

    uint8_t bssid[6] = {1, 2, 3, 4, 5, 6};
    const auto r = session::evaluateScopeGate("OtherAP", bssid, 6);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(session::ScopeGateResult::NeedsPrompt),
                          static_cast<int>(r));
}

// ---- publishers -------------------------------------------------------------

void test_publish_scope_rejected_shapes_event() {
    uint8_t bssid[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    session::publishScopeRejected("Victim", bssid, 11, "autohunt_out_of_scope");
    TEST_ASSERT_EQUAL_size_t(1, captured.size());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(EventType::SCOPE_REJECTED),
                          static_cast<int>(captured[0].type));
    TEST_ASSERT_EQUAL_UINT8(1, captured[0].scope.kind);
    TEST_ASSERT_EQUAL_STRING("Victim", captured[0].scope.ssid);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(bssid, captured[0].scope.bssid, 6);
    TEST_ASSERT_EQUAL_UINT8(11, captured[0].scope.channel);
    TEST_ASSERT_EQUAL_STRING("autohunt_out_of_scope", captured[0].scope.reason);
}

void test_publish_scope_override_shapes_event() {
    uint8_t bssid[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    session::publishScopeOverride("Target", bssid, 6, "manual_deauth_start");
    TEST_ASSERT_EQUAL_size_t(1, captured.size());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(EventType::SCOPE_OVERRIDE),
                          static_cast<int>(captured[0].type));
    TEST_ASSERT_EQUAL_UINT8(1, captured[0].scope.kind);
    TEST_ASSERT_EQUAL_STRING("Target", captured[0].scope.ssid);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(bssid, captured[0].scope.bssid, 6);
    TEST_ASSERT_EQUAL_UINT8(6, captured[0].scope.channel);
    TEST_ASSERT_EQUAL_STRING("manual_deauth_start", captured[0].scope.reason);
}

// ---- slice-0263: fixed-SSID (check_bssid=false) --------------------------

void test_evaluate_gate_check_bssid_false_ignores_bssid_match() {
    // Even if the operator scope lists a BSSID that equals the one we pass,
    // the SSID-only variant must skip that match path.
    FakeScopeIO io;
    io.lines.push_back("bssid,aa:bb:cc:dd:ee:ff,TargetAP");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));

    uint8_t matchingBssid[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    const auto r = session::evaluateScopeGate("SomeSsid", matchingBssid, 6,
                                              /*check_bssid=*/false);
    // With check_bssid=false and no SSID match in scope, must prompt.
    TEST_ASSERT_EQUAL_INT(static_cast<int>(session::ScopeGateResult::NeedsPrompt),
                          static_cast<int>(r));
}

void test_evaluate_gate_check_bssid_false_still_matches_ssid() {
    FakeScopeIO io;
    io.lines.push_back("ssid,CoffeeNet,Allowed");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));

    uint8_t anyBssid[6] = {1, 2, 3, 4, 5, 6};
    const auto r = session::evaluateScopeGate("CoffeeNet", anyBssid, 1,
                                              /*check_bssid=*/false);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(session::ScopeGateResult::Allowed),
                          static_cast<int>(r));
}

void test_publish_scope_override_ssid_only_emits_kind_ssid_and_zero_bssid() {
    uint8_t ignoredBssid[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE};
    session::publishScopeOverride("FixedTwin", ignoredBssid, 0,
                                  "manual_evil_twin_start",
                                  /*include_bssid=*/false);
    TEST_ASSERT_EQUAL_size_t(1, captured.size());
    TEST_ASSERT_EQUAL_UINT8(0, captured[0].scope.kind);  // Ssid
    TEST_ASSERT_EQUAL_STRING("FixedTwin", captured[0].scope.ssid);
    const uint8_t zero[6] = {0};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(zero, captured[0].scope.bssid, 6);
    TEST_ASSERT_EQUAL_STRING("manual_evil_twin_start", captured[0].scope.reason);
}

// ---- slice-0268: configureScopeOverrideDialog + reason constants ----------

void test_configure_override_dialog_formats_four_detail_lines() {
    FakeScopeIO io;
    io.lines.push_back("ssid,CoffeeNet,Allowed");
    io.lines.push_back("bssid,aa:bb:cc:dd:ee:ff,TargetAP");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));

    uint8_t bssid[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    ui::ConfirmDialog dialog;
    session::configureScopeOverrideDialog(dialog, "TargetAp", bssid, 6);

    TEST_ASSERT_EQUAL_INT(4, dialog.detailCount());
    TEST_ASSERT_EQUAL_STRING("SSID: TargetAp", dialog.detailAt(0));
    TEST_ASSERT_EQUAL_STRING("BSSID: aa:bb:cc:dd:ee:ff", dialog.detailAt(1));
    TEST_ASSERT_EQUAL_STRING("Scope: 2 entries, no match", dialog.detailAt(2));
    TEST_ASSERT_EQUAL_STRING("Logged to session journal.", dialog.detailAt(3));
    TEST_ASSERT_FALSE(dialog.showsUndoWarning());  // severity Warning, not Destructive
}

void test_configure_override_dialog_hidden_ssid_label() {
    uint8_t bssid[6] = {1, 2, 3, 4, 5, 6};
    ui::ConfirmDialog dialog;
    session::configureScopeOverrideDialog(dialog, "", bssid, 1);
    TEST_ASSERT_EQUAL_STRING("SSID: (hidden)", dialog.detailAt(0));
}

void test_configure_override_dialog_fixed_ssid_bssid_line() {
    uint8_t ignored[6] = {0, 0, 0, 0, 0, 0};
    ui::ConfirmDialog dialog;
    session::configureScopeOverrideDialog(dialog, "FixedAp", ignored, 6,
                                          /*fixed_ssid=*/true);
    TEST_ASSERT_EQUAL_STRING("BSSID: (fixed-SSID mode, no BSSID)",
                             dialog.detailAt(1));
}

void test_configure_override_dialog_singular_entry() {
    FakeScopeIO io;
    io.lines.push_back("ssid,Only,Allowed");
    TEST_ASSERT_TRUE(scope::ScopeTable::instance().load(io, "/x"));
    uint8_t bssid[6] = {1, 2, 3, 4, 5, 6};
    ui::ConfirmDialog dialog;
    session::configureScopeOverrideDialog(dialog, "Mismatch", bssid, 1);
    TEST_ASSERT_EQUAL_STRING("Scope: 1 entry, no match", dialog.detailAt(2));
}

void test_reason_constants_match_audit_log_vocabulary() {
    TEST_ASSERT_EQUAL_STRING("manual_deauth_start",
                             session::kReasonManualDeauthStart);
    TEST_ASSERT_EQUAL_STRING("manual_evil_twin_start",
                             session::kReasonManualEvilTwinStart);
    TEST_ASSERT_EQUAL_STRING("manual_handshake_start",
                             session::kReasonManualHandshakeStart);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_evaluate_gate_empty_table_allows);
    RUN_TEST(test_evaluate_gate_bssid_match_allows);
    RUN_TEST(test_evaluate_gate_ssid_match_allows);
    RUN_TEST(test_evaluate_gate_no_match_prompts);
    RUN_TEST(test_publish_scope_rejected_shapes_event);
    RUN_TEST(test_publish_scope_override_shapes_event);
    RUN_TEST(test_evaluate_gate_check_bssid_false_ignores_bssid_match);
    RUN_TEST(test_evaluate_gate_check_bssid_false_still_matches_ssid);
    RUN_TEST(test_publish_scope_override_ssid_only_emits_kind_ssid_and_zero_bssid);
    RUN_TEST(test_configure_override_dialog_formats_four_detail_lines);
    RUN_TEST(test_configure_override_dialog_hidden_ssid_label);
    RUN_TEST(test_configure_override_dialog_fixed_ssid_bssid_line);
    RUN_TEST(test_configure_override_dialog_singular_entry);
    RUN_TEST(test_reason_constants_match_audit_log_vocabulary);
    return UNITY_END();
}
