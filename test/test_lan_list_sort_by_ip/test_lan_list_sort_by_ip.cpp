/**
 * @file test_lan_list_sort_by_ip.cpp
 * @brief Presentation-layer sort of the LAN recon visible list (slice-0238).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_host.h"
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

/// Seed a MAC-bound row for `ip` (little-endian host-order dotted-quad as
/// `a.b.c.d` -> network-order `uint32_t`). Returns the inserted index.
static int seed(LanHostTable& t, uint8_t a, uint8_t b, uint8_t c, uint8_t d,
                uint32_t when, uint8_t tag) {
    uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, tag};
    uint32_t ip_be = (static_cast<uint32_t>(a))        |
                     (static_cast<uint32_t>(b) <<  8)  |
                     (static_cast<uint32_t>(c) << 16)  |
                     (static_cast<uint32_t>(d) << 24);
    auto r = t.upsertArp(mac, ip_be, when);
    return r.index;
}

/// Build a visibleIndex_ array holding every non-tombstoned row in insertion order.
static int buildVisible(const LanHostTable& t, int* out) {
    int n = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t.hasFlag(static_cast<int>(i), LAN_HOST_FLAG_DELETED)) continue;
        out[n++] = static_cast<int>(i);
    }
    return n;
}

void test_sorts_ascending_by_ip() {
    LanHostTable t;
    // Insert in reverse IP order.
    seed(t, 192, 168, 1, 254, 1000, 0xA1);  // idx 0, ip .254
    seed(t, 192, 168, 1,   1, 1001, 0xA2);  // idx 1, ip .1
    seed(t, 192, 168, 1,  17, 1002, 0xA3);  // idx 2, ip .17
    seed(t, 192, 168, 1,  42, 1003, 0xA4);  // idx 3, ip .42

    int vis[LAN_HOST_TABLE_CAPACITY];
    int n = buildVisible(t, vis);
    TEST_ASSERT_EQUAL_INT(4, n);
    sortVisibleByIp(vis, n, t);

    // Expected: .1 (idx 1), .17 (idx 2), .42 (idx 3), .254 (idx 0)
    TEST_ASSERT_EQUAL_INT(1, vis[0]);
    TEST_ASSERT_EQUAL_INT(2, vis[1]);
    TEST_ASSERT_EQUAL_INT(3, vis[2]);
    TEST_ASSERT_EQUAL_INT(0, vis[3]);
}

void test_already_sorted_is_stable() {
    LanHostTable t;
    seed(t, 10, 0, 0, 1, 1000, 0xB1);
    seed(t, 10, 0, 0, 2, 1001, 0xB2);
    seed(t, 10, 0, 0, 3, 1002, 0xB3);
    seed(t, 10, 0, 0, 4, 1003, 0xB4);

    int vis[LAN_HOST_TABLE_CAPACITY];
    int n = buildVisible(t, vis);
    sortVisibleByIp(vis, n, t);

    for (int i = 0; i < n; ++i) TEST_ASSERT_EQUAL_INT(i, vis[i]);
}

void test_zero_ip_rows_sort_to_bottom() {
    LanHostTable t;
    seed(t, 192, 168, 1, 50, 1000, 0xC1);  // idx 0
    // Zero-IP row: an IP-seed before ARP backfill is impossible via the
    // table API (upsertArp needs an IP and findByMac on zero-MAC matches any
    // existing zero-MAC row). For the test, seed a real row then zero its IP
    // out through the same const_cast idiom the engine uses in commit paths.
    seed(t, 10, 0, 0, 7, 1001, 0xC2);       // idx 1
    const_cast<LanHost&>(t.at(1)).ip = 0;
    seed(t, 192, 168, 1, 2, 1002, 0xC3);   // idx 2

    int vis[LAN_HOST_TABLE_CAPACITY];
    int n = buildVisible(t, vis);
    sortVisibleByIp(vis, n, t);

    // Real IPs sorted ascending, zero-IP row last.
    TEST_ASSERT_EQUAL_INT(2, vis[0]);  // .2
    TEST_ASSERT_EQUAL_INT(0, vis[1]);  // .50
    TEST_ASSERT_EQUAL_INT(1, vis[2]);  // zero-IP row
}

void test_sort_handles_empty_and_single() {
    LanHostTable t;
    int vis[LAN_HOST_TABLE_CAPACITY];
    sortVisibleByIp(vis, 0, t);  // no crash, nothing to do

    seed(t, 192, 168, 1, 10, 1000, 0xD1);
    int n = buildVisible(t, vis);
    TEST_ASSERT_EQUAL_INT(1, n);
    sortVisibleByIp(vis, n, t);
    TEST_ASSERT_EQUAL_INT(0, vis[0]);
}

void test_sort_preserves_insertion_order_for_duplicate_ips() {
    LanHostTable t;
    // Two rows end up at the same IP (DHCP race / transient collision).
    seed(t, 192, 168, 1, 7, 1000, 0xE1);   // idx 0
    seed(t, 192, 168, 1, 7, 1001, 0xE2);   // idx 1 (different MAC via tag)
    seed(t, 192, 168, 1, 3, 1002, 0xE3);   // idx 2

    int vis[LAN_HOST_TABLE_CAPACITY];
    int n = buildVisible(t, vis);
    sortVisibleByIp(vis, n, t);

    TEST_ASSERT_EQUAL_INT(2, vis[0]);  // .3 first
    // Duplicate .7 entries keep original relative order: idx 0 then idx 1.
    TEST_ASSERT_EQUAL_INT(0, vis[1]);
    TEST_ASSERT_EQUAL_INT(1, vis[2]);
}

void test_sort_respects_byte_order() {
    // Guard: naive little-endian uint32_t compare on network-order IP would
    // order by the LAST dotted-quad byte first. Seed IPs that cross a /8
    // boundary so a bad compare would be visible.
    LanHostTable t;
    seed(t, 10,  0, 0, 1, 1000, 0xF1);   // idx 0
    seed(t,  9,  0, 0, 2, 1001, 0xF2);   // idx 1 (lower first octet)

    int vis[LAN_HOST_TABLE_CAPACITY];
    int n = buildVisible(t, vis);
    sortVisibleByIp(vis, n, t);

    TEST_ASSERT_EQUAL_INT(1, vis[0]);  // 9.0.0.2 first
    TEST_ASSERT_EQUAL_INT(0, vis[1]);  // 10.0.0.1 second
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_sorts_ascending_by_ip);
    RUN_TEST(test_already_sorted_is_stable);
    RUN_TEST(test_zero_ip_rows_sort_to_bottom);
    RUN_TEST(test_sort_handles_empty_and_single);
    RUN_TEST(test_sort_preserves_insertion_order_for_duplicate_ips);
    RUN_TEST(test_sort_respects_byte_order);
    return UNITY_END();
}
