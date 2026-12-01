/**
 * @file test_lan_host_table.cpp
 * @brief LanHostTable: insert/update, port-mask merge, flag flip, size pin (slice-0177).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_host.h"
#include <cstring>

using namespace adversary;

static uint8_t MAC_A[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static uint8_t MAC_B[6] = {0x06, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};

void setUp(void) {}
void tearDown(void) {}

void test_host_size_pinned() {
    // Grew from 88 to 92 B in slice-0179 with the addition of `last_probed_ms` (4 B)
    // and `probing` (1 B, with 2 B tail padding reclaimed by shrinking the trailing
    // `_pad` block). 64 slots * 92 B = 5888 B host table, still well inside budget.
    TEST_ASSERT_EQUAL_UINT32(92, sizeof(LanHost));
}

void test_upsert_arp_inserts_on_first_sight() {
    LanHostTable t;
    TEST_ASSERT_TRUE(t.empty());
    auto r = t.upsertArp(MAC_A, 0xC0A80001, 1000);
    TEST_ASSERT_EQUAL_INT(0, r.index);
    TEST_ASSERT_TRUE(r.inserted);
    TEST_ASSERT_EQUAL_UINT32(1, t.size());
    TEST_ASSERT_EQUAL_UINT32(1000, t.at(0).first_seen_ms);
    TEST_ASSERT_EQUAL_UINT32(1000, t.at(0).last_seen_ms);
    TEST_ASSERT_EQUAL_UINT32(0xC0A80001, t.at(0).ip);
}

void test_upsert_arp_updates_existing_last_seen_and_ip() {
    LanHostTable t;
    t.upsertArp(MAC_A, 0xC0A80001, 1000);
    auto r = t.upsertArp(MAC_A, 0xC0A80099, 2500);
    TEST_ASSERT_FALSE(r.inserted);
    TEST_ASSERT_EQUAL_INT(0, r.index);
    TEST_ASSERT_EQUAL_UINT32(1, t.size());
    TEST_ASSERT_EQUAL_UINT32(1000, t.at(0).first_seen_ms);  // first_seen frozen
    TEST_ASSERT_EQUAL_UINT32(2500, t.at(0).last_seen_ms);
    TEST_ASSERT_EQUAL_UINT32(0xC0A80099, t.at(0).ip);       // IP refreshed
}

void test_find_by_mac_returns_negative_when_absent() {
    LanHostTable t;
    t.upsertArp(MAC_A, 0xC0A80001, 1000);
    TEST_ASSERT_EQUAL_INT(-1, t.findByMac(MAC_B));
    TEST_ASSERT_EQUAL_INT(0, t.findByMac(MAC_A));
}

void test_merge_probe_ors_port_bit_and_overwrites_banner() {
    LanHostTable t;
    auto r = t.upsertArp(MAC_A, 0xC0A80001, 1000);
    t.mergeProbe(r.index, LAN_PORT_HTTP, "nginx", 1500);
    TEST_ASSERT_EQUAL_UINT32(1u << LAN_PORT_HTTP, t.at(0).ports_mask);
    TEST_ASSERT_EQUAL_STRING("nginx", t.at(0).banner);
    TEST_ASSERT_EQUAL_UINT32(1500, t.at(0).last_seen_ms);

    t.mergeProbe(r.index, LAN_PORT_SSH, "OpenSSH_8.9", 1700);
    TEST_ASSERT_EQUAL_UINT32((1u << LAN_PORT_HTTP) | (1u << LAN_PORT_SSH),
                             t.at(0).ports_mask);
    TEST_ASSERT_EQUAL_STRING("OpenSSH_8.9", t.at(0).banner);  // last-writer-wins
    TEST_ASSERT_EQUAL_UINT32(1700, t.at(0).last_seen_ms);
}

void test_merge_probe_ignores_invalid_index() {
    LanHostTable t;
    t.mergeProbe(-1, LAN_PORT_HTTP, "x", 100);   // no crash
    t.mergeProbe(5, LAN_PORT_HTTP, "x", 100);    // out of range, no crash
    TEST_ASSERT_TRUE(t.empty());
}

void test_merge_probe_empty_banner_keeps_old() {
    LanHostTable t;
    auto r = t.upsertArp(MAC_A, 0xC0A80001, 1000);
    t.mergeProbe(r.index, LAN_PORT_HTTP, "nginx", 1500);
    t.mergeProbe(r.index, LAN_PORT_SSH, "", 1700);
    TEST_ASSERT_EQUAL_STRING("nginx", t.at(0).banner);
}

void test_flags_set_clear_check() {
    LanHostTable t;
    auto r = t.upsertArp(MAC_A, 0xC0A80001, 1000);
    TEST_ASSERT_FALSE(t.hasFlag(r.index, LAN_HOST_FLAG_GATEWAY));
    t.setFlag(r.index, LAN_HOST_FLAG_GATEWAY, true);
    TEST_ASSERT_TRUE(t.hasFlag(r.index, LAN_HOST_FLAG_GATEWAY));
    t.setFlag(r.index, LAN_HOST_FLAG_WHITELISTED, true);
    TEST_ASSERT_TRUE(t.hasFlag(r.index, LAN_HOST_FLAG_WHITELISTED));
    TEST_ASSERT_TRUE(t.hasFlag(r.index, LAN_HOST_FLAG_GATEWAY));   // untouched
    t.setFlag(r.index, LAN_HOST_FLAG_GATEWAY, false);
    TEST_ASSERT_FALSE(t.hasFlag(r.index, LAN_HOST_FLAG_GATEWAY));
    TEST_ASSERT_TRUE(t.hasFlag(r.index, LAN_HOST_FLAG_WHITELISTED));
}

void test_clear_empties_table() {
    LanHostTable t;
    t.upsertArp(MAC_A, 0xC0A80001, 1000);
    t.upsertArp(MAC_B, 0xC0A80002, 1000);
    TEST_ASSERT_EQUAL_UINT32(2, t.size());
    t.clear();
    TEST_ASSERT_TRUE(t.empty());
    TEST_ASSERT_EQUAL_INT(-1, t.findByMac(MAC_A));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_host_size_pinned);
    RUN_TEST(test_upsert_arp_inserts_on_first_sight);
    RUN_TEST(test_upsert_arp_updates_existing_last_seen_and_ip);
    RUN_TEST(test_find_by_mac_returns_negative_when_absent);
    RUN_TEST(test_merge_probe_ors_port_bit_and_overwrites_banner);
    RUN_TEST(test_merge_probe_ignores_invalid_index);
    RUN_TEST(test_merge_probe_empty_banner_keeps_old);
    RUN_TEST(test_flags_set_clear_check);
    RUN_TEST(test_clear_empties_table);
    return UNITY_END();
}
