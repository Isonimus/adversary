/**
 * @file test_scope_table.cpp
 * @brief Native unit tests for the scope CSV parser + in_scope() helper
 *        (ADR-0246, slice-0248).
 *
 * The parser is pure (`ScopeTable::load()` takes a `ScopeIO&` that is
 * stubbed in-memory here), so every scenario in the slice's Verification
 * section runs natively with no SD. The ten test names below match the slice
 * spec verbatim.
 */

#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "modules/session/scope_table.h"

using namespace adversary;
using namespace adversary::scope;

namespace {

// In-memory ScopeIO: returns a caller-supplied list of lines. Comment and
// blank-line filtering is the SD backend's job in the real build; here the
// tests spell out exactly the lines they want the parser to see.
class FakeIO : public ScopeIO {
public:
    std::vector<std::string> lines;
    bool fail = false;

    bool readLines(const char* /*path*/,
                   void (*on_line)(const char* text, size_t line_no, void* ctx),
                   void* ctx) override {
        if (fail) return false;
        for (size_t i = 0; i < lines.size(); ++i) {
            on_line(lines[i].c_str(), i + 1, ctx);
        }
        return true;
    }
};

// Captured-log sink. The scope parser emits SCOPE_BAD_ROW / SCOPE_TRUNCATED
// / SCOPE_LOADED through the logger seam; we snapshot each line for asserts.
std::vector<std::string> g_logs;

void captureLog(const char* msg) {
    if (msg) g_logs.push_back(std::string(msg));
}

bool anyLogContains(const char* needle) {
    for (const auto& line : g_logs) {
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

void setUp() {
    ScopeTable::instance().clear();
    g_logs.clear();
    setScopeLogger(captureLog);
}

void tearDown() {
    ScopeTable::instance().clear();
    setScopeLogger(nullptr);
}

// --- Slice Verification tests -----------------------------------------------

void test_load_ssid_and_bssid_rows_match() {
    FakeIO io;
    io.lines = {
        "ssid,CorpNet,",
        "bssid,AA:BB:CC:DD:EE:FF,hq-ap",
    };
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_EQUAL_UINT(2u, static_cast<unsigned>(ScopeTable::instance().size()));

    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::ssid("CorpNet")));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(
        Target::bssid(0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF)));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::ssid("GuestWifi")));
}

void test_empty_scope_matches_nothing() {
    FakeIO io;  // no lines
    // Empty path is the ADR-0246 decision-4 case: table cleared, true returned.
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, ""));
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(ScopeTable::instance().size()));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::ssid("anything")));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(
        Target::bssid(1, 2, 3, 4, 5, 6)));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::channel(6)));
}

void test_bssid_prefix_3byte_oui() {
    FakeIO io;
    io.lines = {"bssid_prefix,AA:BB:CC,vendor-oui"};
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(
        Target::bssid(0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33)));
}

void test_bssid_prefix_rejects_different_oui() {
    FakeIO io;
    io.lines = {"bssid_prefix,AA:BB:CC,vendor-oui"};
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(
        Target::bssid(0xAA, 0xBB, 0xDD, 0x11, 0x22, 0x33)));
}

void test_channel_range_inclusive_bounds() {
    FakeIO io;
    io.lines = {"channel_range,1-6,2.4GHz lower"};
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::channel(1)));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::channel(6)));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::channel(7)));
}

void test_channel_single_value() {
    FakeIO io;
    io.lines = {"channel_range,11,single"};
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::channel(11)));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::channel(10)));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::channel(12)));
}

void test_cap_truncates_and_logs() {
    FakeIO io;
    // 40 rows: above MAX_SCOPE_ENTRIES (32).
    for (int i = 0; i < 40; ++i) {
        char line[48];
        std::snprintf(line, sizeof(line), "ssid,net-%02d,", i);
        io.lines.push_back(line);
    }
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_EQUAL_UINT(static_cast<unsigned>(MAX_SCOPE_ENTRIES),
                           static_cast<unsigned>(ScopeTable::instance().size()));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::ssid("net-00")));
    // Row 32+ was dropped.
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::ssid("net-32")));
    TEST_ASSERT_TRUE(anyLogContains("SCOPE_TRUNCATED"));
}

void test_bad_row_skipped_loader_continues() {
    FakeIO io;
    io.lines = {
        "port,22,bad-kind",              // unknown kind
        "bssid,AA:BB,malformed",         // too short
        "ssid,GoodNet,after-bad-rows",   // valid
    };
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(ScopeTable::instance().size()));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::ssid("GoodNet")));
    TEST_ASSERT_TRUE(anyLogContains("SCOPE_BAD_ROW: line 1"));
    TEST_ASSERT_TRUE(anyLogContains("SCOPE_BAD_ROW: line 2"));
}

void test_reversed_channel_range_rejected() {
    FakeIO io;
    io.lines = {
        "channel_range,6-1,reversed",
        "channel_range,1-6,ok",
    };
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(ScopeTable::instance().size()));
    TEST_ASSERT_TRUE(anyLogContains("SCOPE_BAD_ROW: line 1"));
    TEST_ASSERT_TRUE(ScopeTable::instance().in_scope(Target::channel(3)));
}

void test_clear_empties_table() {
    FakeIO io;
    io.lines = {"ssid,CorpNet,"};
    TEST_ASSERT_TRUE(ScopeTable::instance().load(io, "/x.csv"));
    TEST_ASSERT_EQUAL_UINT(1u, static_cast<unsigned>(ScopeTable::instance().size()));

    ScopeTable::instance().clear();
    TEST_ASSERT_EQUAL_UINT(0u, static_cast<unsigned>(ScopeTable::instance().size()));
    TEST_ASSERT_FALSE(ScopeTable::instance().in_scope(Target::ssid("CorpNet")));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_load_ssid_and_bssid_rows_match);
    RUN_TEST(test_empty_scope_matches_nothing);
    RUN_TEST(test_bssid_prefix_3byte_oui);
    RUN_TEST(test_bssid_prefix_rejects_different_oui);
    RUN_TEST(test_channel_range_inclusive_bounds);
    RUN_TEST(test_channel_single_value);
    RUN_TEST(test_cap_truncates_and_logs);
    RUN_TEST(test_bad_row_skipped_loader_continues);
    RUN_TEST(test_reversed_channel_range_rejected);
    RUN_TEST(test_clear_empties_table);
    return UNITY_END();
}
