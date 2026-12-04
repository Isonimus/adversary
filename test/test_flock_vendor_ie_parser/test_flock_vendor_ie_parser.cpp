/**
 * @file test_flock_vendor_ie_parser.cpp
 * @brief Native tests for the Flock vendor-IE predicate (slice-0195).
 */

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "utils/flock_vendor_ie_parser.h"

using namespace adversary::utils;

void setUp() {}
void tearDown() {}

namespace {

// Append a tagged IE [tag][len][payload...] to a byte vector.
void appendIe(std::vector<uint8_t>& out, uint8_t tag,
              const std::vector<uint8_t>& payload) {
    out.push_back(tag);
    out.push_back(static_cast<uint8_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
}

const std::vector<uint8_t> kFlockIeAPayload = {
    0x50, 0x6f, 0x9a, 0x16, 0x03, 0x01, 0x03,
    0xaa, 0xbb, 0xcc  // some trailing bytes are fine
};
const std::vector<uint8_t> kFlockIeBPayload = {
    0x00, 0x50, 0xf2, 0x08, 0x00, 0x00, 0x00
};

}  // namespace

void test_parse_both_vendor_ies_present() {
    std::vector<uint8_t> buf;
    appendIe(buf, 0x00, {'A', 'P'});                  // SSID
    appendIe(buf, 0xDD, kFlockIeAPayload);
    appendIe(buf, 0x01, {0x82, 0x84, 0x8b, 0x96});    // Rates
    appendIe(buf, 0xDD, kFlockIeBPayload);
    TEST_ASSERT_TRUE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_both_vendor_ies_reversed_order() {
    std::vector<uint8_t> buf;
    appendIe(buf, 0xDD, kFlockIeBPayload);
    appendIe(buf, 0xDD, kFlockIeAPayload);
    TEST_ASSERT_TRUE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_only_ie_a_present() {
    std::vector<uint8_t> buf;
    appendIe(buf, 0xDD, kFlockIeAPayload);
    appendIe(buf, 0xDD, {0x00, 0x50, 0xf2, 0x04, 0x10, 0x4a});  // non-matching WPS IE
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_only_ie_b_present() {
    std::vector<uint8_t> buf;
    appendIe(buf, 0xDD, kFlockIeBPayload);
    appendIe(buf, 0xDD, {0x50, 0x6f, 0x9a, 0x99, 0x01});  // 50:6f:9a OUI but wrong subtype
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_malformed_length_overflow() {
    // Tag 0xDD declares length 50 but only one byte of payload is present.
    std::vector<uint8_t> buf = {0xDD, 0x32, 0x50};
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_malformed_overflow_after_partial_match() {
    // IE A matched; then a tag declares length that walks past the buffer.
    std::vector<uint8_t> buf;
    appendIe(buf, 0xDD, kFlockIeAPayload);
    buf.push_back(0xDD);
    buf.push_back(0x7F);   // declares 127 bytes but only 0 follow
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_no_vendor_ies() {
    std::vector<uint8_t> buf;
    appendIe(buf, 0x00, {'H', 'o', 'm', 'e'});
    appendIe(buf, 0x01, {0x82, 0x84, 0x8b, 0x96});
    appendIe(buf, 0x30, {0x01, 0x00, 0x00, 0x0f, 0xac, 0x04});  // RSN IE stub
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

void test_parse_rejects_null_buffer() {
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(nullptr, 100));
}

void test_parse_rejects_tiny_buffer() {
    uint8_t tiny[1] = {0xDD};
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(tiny, 1));
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(tiny, 0));
}

void test_parse_vendor_ie_too_short_for_prefix() {
    std::vector<uint8_t> buf;
    // IE A prefix is 7 bytes; give only 5.
    appendIe(buf, 0xDD, {0x50, 0x6f, 0x9a, 0x16, 0x03});
    appendIe(buf, 0xDD, kFlockIeBPayload);
    TEST_ASSERT_FALSE(scanBeaconForFlockVendorIes(buf.data(), buf.size()));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_both_vendor_ies_present);
    RUN_TEST(test_parse_both_vendor_ies_reversed_order);
    RUN_TEST(test_parse_only_ie_a_present);
    RUN_TEST(test_parse_only_ie_b_present);
    RUN_TEST(test_parse_malformed_length_overflow);
    RUN_TEST(test_parse_malformed_overflow_after_partial_match);
    RUN_TEST(test_parse_no_vendor_ies);
    RUN_TEST(test_parse_rejects_null_buffer);
    RUN_TEST(test_parse_rejects_tiny_buffer);
    RUN_TEST(test_parse_vendor_ie_too_short_for_prefix);
    return UNITY_END();
}
