/**
 * @file test_lan_host_label.cpp
 * @brief Native tests for the LAN recon row-text helpers (slice-0188).
 *
 * Covers `lanHostPrimaryLabel`: the primary list-row text that reads
 * "<IP>  <name>" when a host name is known and "<IP>  <MAC>" otherwise.
 * The MAC fallback kept the pre-0188 shape so a host with no reported name
 * still renders a stable identifier. `lanHostPortsLabel` keeps its own
 * coverage elsewhere (test_lan_host_table).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_host.h"

#include <cstdint>
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

namespace {

// Build a host at 1.2.3.4 with MAC AA:BB:CC:DD:EE:FF.
LanHost makeHost(const char* name) {
    LanHost h{};
    const uint8_t ip_bytes[4] = {1, 2, 3, 4};
    std::memcpy(&h.ip, ip_bytes, 4);
    const uint8_t mac[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    std::memcpy(h.mac, mac, 6);
    if (name) {
        std::strncpy(h.name, name, sizeof(h.name) - 1);
        h.name[sizeof(h.name) - 1] = '\0';
    }
    return h;
}

} // namespace

void test_lanHostPrimaryLabel_rendersNameWhenPresent() {
    LanHost h = makeHost("DESKTOP-ABC");
    char out[48] = {0};
    size_t n = lanHostPrimaryLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("1.2.3.4  DESKTOP-ABC", out);
    TEST_ASSERT_EQUAL_size_t(std::strlen(out), n);
}

void test_lanHostPrimaryLabel_fallsBackToMacWhenNameEmpty() {
    LanHost h = makeHost(nullptr);
    char out[48] = {0};
    size_t n = lanHostPrimaryLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("1.2.3.4  AA:BB:CC:DD:EE:FF", out);
    TEST_ASSERT_EQUAL_size_t(std::strlen(out), n);
}

void test_lanHostPrimaryLabel_truncatesLongNameWithoutOverrun() {
    // Pathological name near the full `name[24]` slot; destination buffer is
    // small enough to force truncation mid-string. The helper must nul-terminate
    // and must not write past `out_len - 1`.
    LanHost h = makeHost("VERY-LONG-COMPUTER-NAME");
    char out[16] = {0};
    size_t n = lanHostPrimaryLabel(h, out, sizeof(out));
    // snprintf writes up to out_len-1 bytes + nul.
    TEST_ASSERT_EQUAL_UINT8('\0', out[sizeof(out) - 1]);
    TEST_ASSERT_LESS_OR_EQUAL_size_t(sizeof(out) - 1, n);
    // Prefix is still the IP-and-separator segment.
    TEST_ASSERT_EQUAL_STRING_LEN("1.2.3.4  VERY-", out, 14);
}

void test_lanHostPrimaryLabel_rejectsNullOrZeroLenOut() {
    LanHost h = makeHost("X");
    TEST_ASSERT_EQUAL_size_t(0, lanHostPrimaryLabel(h, nullptr, 32));
    char out[8];
    TEST_ASSERT_EQUAL_size_t(0, lanHostPrimaryLabel(h, out, 0));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_lanHostPrimaryLabel_rendersNameWhenPresent);
    RUN_TEST(test_lanHostPrimaryLabel_fallsBackToMacWhenNameEmpty);
    RUN_TEST(test_lanHostPrimaryLabel_truncatesLongNameWithoutOverrun);
    RUN_TEST(test_lanHostPrimaryLabel_rejectsNullOrZeroLenOut);
    return UNITY_END();
}
