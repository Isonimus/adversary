/**
 * @file test_oui_lookup.cpp
 * @brief Native tests for the slice-0184 placeholder OUI table and lookup.
 */

#include <unity.h>
#include "utils/oui_lookup.h"

#include <cstdint>
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

// --- table invariants -------------------------------------------------------

void test_table_non_empty() {
    TEST_ASSERT_GREATER_THAN_UINT(0, ouiTableSize());
}

void test_table_sorted_ascending() {
    size_t n = ouiTableSize();
    for (size_t i = 1; i < n; ++i) {
        const uint8_t* prev = ouiTablePrefixAt(i - 1);
        const uint8_t* cur  = ouiTablePrefixAt(i);
        TEST_ASSERT_NOT_NULL(prev);
        TEST_ASSERT_NOT_NULL(cur);
        int cmp = std::memcmp(prev, cur, 3);
        TEST_ASSERT_TRUE_MESSAGE(cmp < 0, "OUI table must be strictly ascending");
    }
}

void test_table_tags_fit_vendor_tag_field() {
    size_t n = ouiTableSize();
    for (size_t i = 0; i < n; ++i) {
        const char* tag = ouiTableTagAt(i);
        TEST_ASSERT_NOT_NULL(tag);
        // LanHost::vendor_tag is 12 bytes including nul → 11 printable chars max.
        TEST_ASSERT_TRUE_MESSAGE(std::strlen(tag) <= 11,
                                 "vendor tag longer than 11 chars overflows LanHost field");
    }
}

// --- lookup happy paths -----------------------------------------------------

void test_lookup_apple_mac_hits() {
    uint8_t mac[6] = { 0x3C, 0x22, 0xFB, 0xDE, 0xAD, 0xBE };
    char tag[12]{};
    TEST_ASSERT_TRUE(lookupOui(mac, tag, sizeof(tag)));
    TEST_ASSERT_EQUAL_STRING("Apple", tag);
}

void test_lookup_raspberry_pi_hits() {
    uint8_t mac[6] = { 0xB8, 0x27, 0xEB, 0x01, 0x02, 0x03 };
    char tag[12]{};
    TEST_ASSERT_TRUE(lookupOui(mac, tag, sizeof(tag)));
    TEST_ASSERT_EQUAL_STRING("RaspberryPi", tag);
}

void test_lookup_espressif_hits() {
    uint8_t mac[6] = { 0x24, 0x0A, 0xC4, 0x00, 0x00, 0x01 };
    char tag[12]{};
    TEST_ASSERT_TRUE(lookupOui(mac, tag, sizeof(tag)));
    TEST_ASSERT_EQUAL_STRING("Espressif", tag);
}

// --- lookup misses ----------------------------------------------------------

void test_lookup_unknown_prefix_misses() {
    uint8_t mac[6] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x00 };
    char tag[12];
    std::strcpy(tag, "SENTINEL");
    TEST_ASSERT_FALSE(lookupOui(mac, tag, sizeof(tag)));
    // out buffer left untouched on miss (contract).
    TEST_ASSERT_EQUAL_STRING("SENTINEL", tag);
}

void test_lookup_all_zero_mac_misses() {
    uint8_t mac[6] = { 0 };
    char tag[12]{};
    TEST_ASSERT_FALSE(lookupOui(mac, tag, sizeof(tag)));
}

// --- edge cases -------------------------------------------------------------

void test_lookup_small_buffer_truncates_safely() {
    uint8_t mac[6] = { 0xB8, 0x27, 0xEB, 0x00, 0x00, 0x00 };  // "RaspberryPi"
    char tag[4]{};
    TEST_ASSERT_TRUE(lookupOui(mac, tag, sizeof(tag)));
    TEST_ASSERT_EQUAL_CHAR('\0', tag[sizeof(tag) - 1]);
    TEST_ASSERT_TRUE(std::strlen(tag) <= sizeof(tag) - 1);
}

void test_lookup_rejects_null_buffer() {
    uint8_t mac[6] = { 0x3C, 0x22, 0xFB, 0x00, 0x00, 0x00 };
    TEST_ASSERT_FALSE(lookupOui(mac, nullptr, 16));
}

void test_lookup_rejects_zero_len_buffer() {
    uint8_t mac[6] = { 0x3C, 0x22, 0xFB, 0x00, 0x00, 0x00 };
    char tag[1] = { 'x' };
    TEST_ASSERT_FALSE(lookupOui(mac, tag, 0));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_table_non_empty);
    RUN_TEST(test_table_sorted_ascending);
    RUN_TEST(test_table_tags_fit_vendor_tag_field);
    RUN_TEST(test_lookup_apple_mac_hits);
    RUN_TEST(test_lookup_raspberry_pi_hits);
    RUN_TEST(test_lookup_espressif_hits);
    RUN_TEST(test_lookup_unknown_prefix_misses);
    RUN_TEST(test_lookup_all_zero_mac_misses);
    RUN_TEST(test_lookup_small_buffer_truncates_safely);
    RUN_TEST(test_lookup_rejects_null_buffer);
    RUN_TEST(test_lookup_rejects_zero_len_buffer);
    return UNITY_END();
}
