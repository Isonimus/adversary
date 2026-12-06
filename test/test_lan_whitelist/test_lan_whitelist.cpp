/**
 * @file test_lan_whitelist.cpp
 * @brief Whitelist: SSID sanitizer, path builder, JSON round-trip (slice-0177).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_whitelist.h"
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

void test_sanitize_ssid_passes_through_safe_chars() {
    char out[64];
    TEST_ASSERT_TRUE(sanitizeSsidForFilename("HomeWifi-5G.abc", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("HomeWifi-5G.abc", out);
}

void test_sanitize_ssid_replaces_slash_and_backslash() {
    char out[64];
    TEST_ASSERT_TRUE(sanitizeSsidForFilename("a/b\\c", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("a_b_c", out);
}

void test_sanitize_ssid_collapses_dotdot_traversal() {
    char out[64];
    TEST_ASSERT_TRUE(sanitizeSsidForFilename("..", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("__", out);
    TEST_ASSERT_TRUE(sanitizeSsidForFilename("x..y", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("x__y", out);
}

void test_sanitize_ssid_rejects_empty() {
    char out[64];
    TEST_ASSERT_FALSE(sanitizeSsidForFilename("", out, sizeof(out)));
}

void test_sanitize_ssid_rejects_too_small_buffer() {
    char out[1];
    TEST_ASSERT_FALSE(sanitizeSsidForFilename("abc", out, sizeof(out)));
}

void test_sanitize_ssid_truncates_on_cap() {
    char out[6];  // room for 5 chars + nul
    TEST_ASSERT_TRUE(sanitizeSsidForFilename("abcdefgh", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("abcde", out);
}

void test_build_whitelist_path_prefix() {
    char path[128];
    TEST_ASSERT_TRUE(buildWhitelistPath("home", path, sizeof(path)));
    TEST_ASSERT_EQUAL_STRING("/adversary/lan/whitelist/home.json", path);
}

void test_build_whitelist_path_fails_on_overflow() {
    char path[8];
    TEST_ASSERT_FALSE(buildWhitelistPath("home", path, sizeof(path)));
}

void test_find_entry_absent_returns_neg_one() {
    LanWhitelist wl{};
    strncpy(wl.ssid, "x", sizeof(wl.ssid));
    uint8_t mac[6] = {1, 2, 3, 4, 5, 6};
    TEST_ASSERT_EQUAL_INT(-1, findWhitelistEntry(wl, mac));
}

void test_find_entry_present_returns_index() {
    LanWhitelist wl{};
    wl.count = 2;
    uint8_t a[6] = {1, 2, 3, 4, 5, 6};
    uint8_t b[6] = {7, 8, 9, 0xA, 0xB, 0xC};
    memcpy(wl.entries[0].mac, a, 6);
    memcpy(wl.entries[1].mac, b, 6);
    TEST_ASSERT_EQUAL_INT(1, findWhitelistEntry(wl, b));
    TEST_ASSERT_EQUAL_INT(0, findWhitelistEntry(wl, a));
}

void test_serialize_and_parse_round_trip() {
    LanWhitelist wl{};
    strncpy(wl.ssid, "my-ssid", sizeof(wl.ssid) - 1);
    wl.count = 2;
    uint8_t a[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t b[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    memcpy(wl.entries[0].mac, a, 6);
    wl.entries[0].ip_at_entry = 0xC0A80101;
    strncpy(wl.entries[0].note, "router", LAN_WHITELIST_NOTE_MAX - 1);
    wl.entries[0].added_at_epoch = 1700000000u;
    memcpy(wl.entries[1].mac, b, 6);
    wl.entries[1].ip_at_entry = 0xC0A8010A;
    strncpy(wl.entries[1].note, "", LAN_WHITELIST_NOTE_MAX - 1);
    wl.entries[1].added_at_epoch = 1700001234u;

    char buf[1024];
    size_t n = serializeWhitelist(wl, buf, sizeof(buf));
    TEST_ASSERT_GREATER_THAN(0, n);

    LanWhitelist parsed{};
    TEST_ASSERT_TRUE(parseWhitelist(buf, &parsed));
    TEST_ASSERT_EQUAL_STRING("my-ssid", parsed.ssid);
    TEST_ASSERT_EQUAL_UINT32(2, parsed.count);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(a, parsed.entries[0].mac, 6);
    TEST_ASSERT_EQUAL_UINT32(0xC0A80101, parsed.entries[0].ip_at_entry);
    TEST_ASSERT_EQUAL_STRING("router", parsed.entries[0].note);
    TEST_ASSERT_EQUAL_UINT32(1700000000u, parsed.entries[0].added_at_epoch);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(b, parsed.entries[1].mac, 6);
    TEST_ASSERT_EQUAL_UINT32(0xC0A8010A, parsed.entries[1].ip_at_entry);
    TEST_ASSERT_EQUAL_UINT32(1700001234u, parsed.entries[1].added_at_epoch);
}

void test_parse_rejects_garbage() {
    LanWhitelist parsed{};
    parsed.count = 7;  // ensure it gets zeroed
    TEST_ASSERT_FALSE(parseWhitelist("not json at all", &parsed));
    TEST_ASSERT_EQUAL_UINT32(0, parsed.count);
}

void test_parse_rejects_bad_mac_entry() {
    // slice-0208 / C5: a single malformed MAC fails the whole parse so the
    // caller cannot silently save a shrunk list back to SD.
    const char* json =
        "{\"ssid\":\"x\",\"entries\":["
        "{\"mac\":\"zz:not:a:mac\",\"ip_at_entry\":\"10.0.0.1\","
        "\"note\":\"bad\",\"added_at\":0}]}";
    LanWhitelist parsed{};
    parsed.count = 7;
    TEST_ASSERT_FALSE(parseWhitelist(json, &parsed));
    TEST_ASSERT_EQUAL_UINT32(0, parsed.count);
}

void test_parse_rejects_mixed_good_and_bad_mac() {
    // A two-entry list where one MAC is garbage must not round-trip as the
    // good entry alone; the whole parse must fail so the save path refuses.
    const char* json =
        "{\"ssid\":\"x\",\"entries\":["
        "{\"mac\":\"AA:BB:CC:DD:EE:FF\",\"ip_at_entry\":\"10.0.0.1\","
        "\"note\":\"good\",\"added_at\":0},"
        "{\"mac\":\"XX:YY\",\"ip_at_entry\":\"10.0.0.2\","
        "\"note\":\"bad\",\"added_at\":0}]}";
    LanWhitelist parsed{};
    TEST_ASSERT_FALSE(parseWhitelist(json, &parsed));
    TEST_ASSERT_EQUAL_UINT32(0, parsed.count);
}

void test_serialize_rejects_undersized_buffer() {
    // slice-0208 / C5: serializeJson truncates silently; measureJson pre-check
    // must trip so the caller treats "too small" as fail rather than writing
    // a prefix that re-parses as a shorter whitelist.
    LanWhitelist wl{};
    strncpy(wl.ssid, "a-long-enough-ssid-to-force-overflow", sizeof(wl.ssid) - 1);
    wl.count = 10;
    for (size_t i = 0; i < wl.count; ++i) {
        for (int b = 0; b < 6; ++b) wl.entries[i].mac[b] = static_cast<uint8_t>(i * 6 + b);
        wl.entries[i].ip_at_entry = 0x0A000001u + static_cast<uint32_t>(i);
        strncpy(wl.entries[i].note, "note-text", LAN_WHITELIST_NOTE_MAX - 1);
        wl.entries[i].added_at_epoch = 1700000000u + static_cast<uint32_t>(i);
    }
    char buf[64];
    TEST_ASSERT_EQUAL_UINT32(0u, serializeWhitelist(wl, buf, sizeof(buf)));
}

void test_serialize_round_trip_with_tight_buffer() {
    // Buffer sized to exactly what the JSON needs still succeeds (no false
    // positive from the measure guard).
    LanWhitelist wl{};
    strncpy(wl.ssid, "s", sizeof(wl.ssid) - 1);
    wl.count = 1;
    uint8_t m[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01};
    memcpy(wl.entries[0].mac, m, 6);
    wl.entries[0].ip_at_entry = 0x0A000001u;
    strncpy(wl.entries[0].note, "n", LAN_WHITELIST_NOTE_MAX - 1);
    wl.entries[0].added_at_epoch = 1u;

    char probe[512];
    size_t n = serializeWhitelist(wl, probe, sizeof(probe));
    TEST_ASSERT_GREATER_THAN(0, n);

    char tight[512];
    size_t m2 = serializeWhitelist(wl, tight, n + 1);
    TEST_ASSERT_EQUAL_UINT32(n, m2);
    LanWhitelist parsed{};
    TEST_ASSERT_TRUE(parseWhitelist(tight, &parsed));
    TEST_ASSERT_EQUAL_UINT32(1u, parsed.count);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(m, parsed.entries[0].mac, 6);
}

void test_parse_accepts_uppercase_mac() {
    const char* json =
        "{\"ssid\":\"x\",\"entries\":["
        "{\"mac\":\"AA:BB:CC:DD:EE:FF\",\"ip_at_entry\":\"10.0.0.1\","
        "\"note\":\"\",\"added_at\":0}]}";
    LanWhitelist parsed{};
    TEST_ASSERT_TRUE(parseWhitelist(json, &parsed));
    TEST_ASSERT_EQUAL_UINT32(1, parsed.count);
    uint8_t expect[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expect, parsed.entries[0].mac, 6);
    TEST_ASSERT_EQUAL_UINT32(0x0A000001, parsed.entries[0].ip_at_entry);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_sanitize_ssid_passes_through_safe_chars);
    RUN_TEST(test_sanitize_ssid_replaces_slash_and_backslash);
    RUN_TEST(test_sanitize_ssid_collapses_dotdot_traversal);
    RUN_TEST(test_sanitize_ssid_rejects_empty);
    RUN_TEST(test_sanitize_ssid_rejects_too_small_buffer);
    RUN_TEST(test_sanitize_ssid_truncates_on_cap);
    RUN_TEST(test_build_whitelist_path_prefix);
    RUN_TEST(test_build_whitelist_path_fails_on_overflow);
    RUN_TEST(test_find_entry_absent_returns_neg_one);
    RUN_TEST(test_find_entry_present_returns_index);
    RUN_TEST(test_serialize_and_parse_round_trip);
    RUN_TEST(test_parse_rejects_garbage);
    RUN_TEST(test_parse_rejects_bad_mac_entry);
    RUN_TEST(test_parse_rejects_mixed_good_and_bad_mac);
    RUN_TEST(test_serialize_rejects_undersized_buffer);
    RUN_TEST(test_serialize_round_trip_with_tight_buffer);
    RUN_TEST(test_parse_accepts_uppercase_mac);
    return UNITY_END();
}
