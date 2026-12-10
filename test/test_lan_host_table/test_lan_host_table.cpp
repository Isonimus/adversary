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
    // Grew from 88 to 92 B in slice-0179 (last_probed_ms + probing), then from
    // 92 to 116 B in slice-0182 with the addition of `name[24]` for SSDP
    // friendly-name harvest. 64 slots * 116 B = 7424 B, still well inside budget.
    TEST_ASSERT_EQUAL_UINT32(116, sizeof(LanHost));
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

void test_upsert_arp_returns_negative_index_when_full_on_new_mac() {
    // slice-0205 / C2: engine relies on {-1, false} to count saturation drops.
    LanHostTable t;
    // Fill to capacity with distinct MACs.
    for (size_t i = 0; i < LAN_HOST_TABLE_CAPACITY; ++i) {
        uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00,
                          static_cast<uint8_t>(i >> 8),
                          static_cast<uint8_t>(i & 0xff)};
        auto r = t.upsertArp(mac, 0xC0A80000u | static_cast<uint32_t>(i), 1000);
        TEST_ASSERT_TRUE(r.inserted);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(i), r.index);
    }
    TEST_ASSERT_TRUE(t.full());

    uint8_t new_mac[6] = {0x02, 0xff, 0xff, 0xff, 0xff, 0xff};
    auto r = t.upsertArp(new_mac, 0xC0A80099, 2000);
    TEST_ASSERT_EQUAL_INT(-1, r.index);
    TEST_ASSERT_FALSE(r.inserted);
    TEST_ASSERT_EQUAL_UINT32(LAN_HOST_TABLE_CAPACITY, t.size());  // no growth past cap
}

void test_upsert_arp_existing_mac_refreshes_in_place_at_capacity() {
    // slice-0205 / C2: existing-MAC refresh at capacity must NOT look like a
    // saturation drop. Must return the slot index with inserted=false.
    LanHostTable t;
    for (size_t i = 0; i < LAN_HOST_TABLE_CAPACITY; ++i) {
        uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00,
                          static_cast<uint8_t>(i >> 8),
                          static_cast<uint8_t>(i & 0xff)};
        t.upsertArp(mac, 0xC0A80000u | static_cast<uint32_t>(i), 1000);
    }
    TEST_ASSERT_TRUE(t.full());

    // Re-announce the first-inserted MAC with a new IP + later timestamp.
    uint8_t mac0[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
    auto r = t.upsertArp(mac0, 0xC0A8DEAD, 3000);
    TEST_ASSERT_EQUAL_INT(0, r.index);          // original slot
    TEST_ASSERT_FALSE(r.inserted);               // not a new insert
    TEST_ASSERT_EQUAL_UINT32(0xC0A8DEAD, t.at(0).ip);
    TEST_ASSERT_EQUAL_UINT32(3000, t.at(0).last_seen_ms);
    TEST_ASSERT_EQUAL_UINT32(1000, t.at(0).first_seen_ms);  // frozen
}

// --- slice-0237: row dedup across IP-seed and CHADDR codepaths -------------

static uint8_t ZERO_MAC[6] = {0, 0, 0, 0, 0, 0};

/// Helper: insert a zero-MAC IP-seed row at `ip` and stamp a `name` onto it,
/// mirroring what the engine's IP-seed path does for a bridged DHCP/mDNS frame.
static int seedByIp(LanHostTable& t, uint32_t ip_be, uint32_t when,
                    const char* name = nullptr) {
    auto r = t.upsertArp(ZERO_MAC, ip_be, when);
    if (r.index >= 0 && name) {
        // reach through the mergeProbe path's banner slot? no - name lives on the
        // row directly. Use mergeProbe to stamp a port-less "something" is too
        // indirect; instead write via a short const_cast idiom the engine already
        // relies on (lan_recon_engine.cpp:688). The table is pure-data in tests.
        LanHost& h = const_cast<LanHost&>(t.at(static_cast<size_t>(r.index)));
        std::strncpy(h.name, name, sizeof(h.name) - 1);
        h.name[sizeof(h.name) - 1] = '\0';
    }
    return r.index;
}

void test_upsertArp_absorbs_zero_mac_row_on_same_ip() {
    // The IP-seed path (slice-0234) created a (0-MAC, X) row with a name harvested
    // from mDNS. The CHADDR-bind path (slice-0236) then arrives with the real MAC
    // and the same IP. Pre-slice-0237 this inserted a duplicate row; the dedup
    // seam absorbs the IP-seed row in place.
    LanHostTable t;
    int seed_idx = seedByIp(t, 0xC0A8012A, 1000, "office-printer");
    TEST_ASSERT_EQUAL_INT(0, seed_idx);
    TEST_ASSERT_EQUAL_UINT32(1, t.size());

    auto r = t.upsertArp(MAC_A, 0xC0A8012A, 2000);
    TEST_ASSERT_EQUAL_INT(0, r.index);               // same slot, not a new one
    TEST_ASSERT_FALSE(r.inserted);                   // not a fresh insert
    TEST_ASSERT_TRUE(r.absorbed);                    // but row just learned its MAC
    TEST_ASSERT_EQUAL_UINT32(1, t.size());           // no growth
    TEST_ASSERT_EQUAL_MEMORY(MAC_A, t.at(0).mac, 6); // MAC now set
    TEST_ASSERT_EQUAL_STRING("office-printer", t.at(0).name);  // harvested name preserved
    TEST_ASSERT_EQUAL_UINT32(2000, t.at(0).last_seen_ms);
}

void test_upsertArp_does_not_absorb_when_caller_mac_is_zero() {
    // The IP-seed path itself calls upsertArp(zero_mac, ip). Absorb must not
    // trigger for that caller or every IP-seed re-ingest would collapse onto
    // itself in a confusing way.
    LanHostTable t;
    seedByIp(t, 0xC0A8012A, 1000);
    auto r = t.upsertArp(ZERO_MAC, 0xC0A8012A, 2000);
    TEST_ASSERT_FALSE(r.absorbed);
    TEST_ASSERT_FALSE(r.inserted);                   // findByMac(zero) matches the seed row
    TEST_ASSERT_EQUAL_INT(0, r.index);
}

void test_upsertArp_does_not_absorb_when_row_mac_already_set() {
    // Two rows with different MACs happen to land at the same IP (DHCP reassign,
    // or just a corner case): absorb must only touch rows whose MAC is zero.
    LanHostTable t;
    t.upsertArp(MAC_A, 0xC0A8012A, 1000);
    auto r = t.upsertArp(MAC_B, 0xC0A8012A, 2000);
    // MAC_B is new, no zero-MAC row at this IP → fresh insert.
    TEST_ASSERT_TRUE(r.inserted);
    TEST_ASSERT_FALSE(r.absorbed);
    TEST_ASSERT_EQUAL_UINT32(2, t.size());
}

void test_merge_row_folds_fields_and_tombstones_src() {
    LanHostTable t;
    // dst: MAC-bound row, empty name
    auto dst = t.upsertArp(MAC_A, 0xC0A80101, 1000);
    // src: zero-MAC row with a name. Force same IP later.
    int src_idx = seedByIp(t, 0xC0A80102, 500, "guest-laptop");
    // Nudge src's ports_mask and first_seen for the merge assertions.
    LanHost& src = const_cast<LanHost&>(t.at(static_cast<size_t>(src_idx)));
    src.ports_mask   = (1u << LAN_PORT_SSDP);
    src.first_seen_ms = 400;
    src.last_probed_ms = 900;
    // dst has its own distinct state.
    LanHost& dst_ref = const_cast<LanHost&>(t.at(static_cast<size_t>(dst.index)));
    dst_ref.ports_mask     = (1u << LAN_PORT_HTTP);
    dst_ref.last_seen_ms   = 1500;
    dst_ref.last_probed_ms = 800;
    std::strncpy(dst_ref.vendor_tag, "Apple", sizeof(dst_ref.vendor_tag) - 1);

    TEST_ASSERT_TRUE(t.mergeRow(dst.index, src_idx));

    // dst now carries src's non-empty fields where dst's were empty.
    TEST_ASSERT_EQUAL_STRING("guest-laptop", t.at(0).name);
    TEST_ASSERT_EQUAL_STRING("Apple", t.at(0).vendor_tag);  // dst's non-empty wins
    // Ports ORed.
    TEST_ASSERT_EQUAL_UINT32((1u << LAN_PORT_HTTP) | (1u << LAN_PORT_SSDP),
                             t.at(0).ports_mask);
    // first_seen = min, last_seen = max, last_probed = max.
    TEST_ASSERT_EQUAL_UINT32(400,  t.at(0).first_seen_ms);
    TEST_ASSERT_EQUAL_UINT32(1500, t.at(0).last_seen_ms);
    TEST_ASSERT_EQUAL_UINT32(900,  t.at(0).last_probed_ms);
    // src is tombstoned.
    TEST_ASSERT_TRUE(t.hasFlag(src_idx, LAN_HOST_FLAG_DELETED));
    // dst is not tombstoned.
    TEST_ASSERT_FALSE(t.hasFlag(dst.index, LAN_HOST_FLAG_DELETED));
}

void test_merge_row_preserves_sticky_hidden() {
    LanHostTable t;
    auto dst = t.upsertArp(MAC_A, 0xC0A80101, 1000);
    int src_idx = seedByIp(t, 0xC0A80102, 1000);
    t.setFlag(src_idx, LAN_HOST_FLAG_HIDDEN, true);  // operator hid src earlier
    TEST_ASSERT_TRUE(t.mergeRow(dst.index, src_idx));
    TEST_ASSERT_TRUE(t.hasFlag(dst.index, LAN_HOST_FLAG_HIDDEN));
}

void test_merge_row_rejects_invalid_or_same() {
    LanHostTable t;
    t.upsertArp(MAC_A, 0xC0A80101, 1000);
    t.upsertArp(MAC_B, 0xC0A80102, 1000);
    TEST_ASSERT_FALSE(t.mergeRow(0, 0));     // dst == src
    TEST_ASSERT_FALSE(t.mergeRow(-1, 1));    // bad dst
    TEST_ASSERT_FALSE(t.mergeRow(0, 5));     // out-of-range src
    TEST_ASSERT_FALSE(t.mergeRow(5, 0));     // out-of-range dst
    // Tombstoned src is rejected.
    TEST_ASSERT_TRUE(t.mergeRow(0, 1));
    TEST_ASSERT_FALSE(t.mergeRow(0, 1));     // src already tombstoned
}

void test_find_by_mac_and_ip_skip_tombstone() {
    LanHostTable t;
    auto a = t.upsertArp(MAC_A, 0xC0A80101, 1000);
    auto b = t.upsertArp(MAC_B, 0xC0A80102, 1000);
    TEST_ASSERT_TRUE(t.mergeRow(a.index, b.index));  // b tombstoned
    TEST_ASSERT_EQUAL_INT(-1, t.findByMac(MAC_B));
    TEST_ASSERT_EQUAL_INT(-1, t.findByIp(0xC0A80102));
    // dst still findable.
    TEST_ASSERT_EQUAL_INT(0, t.findByMac(MAC_A));
}

void test_merge_probe_skips_tombstone() {
    LanHostTable t;
    auto a = t.upsertArp(MAC_A, 0xC0A80101, 1000);
    auto b = t.upsertArp(MAC_B, 0xC0A80102, 1000);
    // Capture b's index as if a probe dispatched earlier.
    int probe_idx = b.index;
    TEST_ASSERT_TRUE(t.mergeRow(a.index, b.index));
    // Completing probe on tombstoned slot is discarded, not painted.
    t.mergeProbe(probe_idx, LAN_PORT_HTTP, "nginx", 2000);
    // b's slot keeps its tombstone and no banner.
    TEST_ASSERT_TRUE(t.hasFlag(probe_idx, LAN_HOST_FLAG_DELETED));
    TEST_ASSERT_EQUAL_STRING("", t.at(static_cast<size_t>(probe_idx)).banner);
}

void test_backfillMacByIp_merges_two_existing_rows() {
    // The engine's out-of-order case: a MAC-bound row already exists (because
    // CHADDR-bind arrived first with a stale IP seed), and separately an
    // IP-seed row exists for the same IP. ARP learns the MAC-IP binding and
    // calls backfillMacByIp; dedup merges IP-seed into the MAC-bound row.
    LanHostTable t;
    // MAC-bound row at a different IP (will be rewritten below to force the
    // two-rows-one-host state).
    auto mac_row = t.upsertArp(MAC_A, 0xC0A80111, 1000);
    // IP-seed row at the target IP, with a mDNS-harvested name.
    int ip_row = seedByIp(t, 0xC0A80101, 1500, "sergio-pc");
    // Force the MAC-bound row's IP to the target IP to simulate the collision.
    const_cast<LanHost&>(t.at(static_cast<size_t>(mac_row.index))).ip = 0xC0A80101;

    int survivor = t.backfillMacByIp(MAC_A, 0xC0A80101, 2000);
    TEST_ASSERT_EQUAL_INT(mac_row.index, survivor);
    // Name folded onto survivor.
    TEST_ASSERT_EQUAL_STRING("sergio-pc", t.at(static_cast<size_t>(survivor)).name);
    // IP-seed row tombstoned.
    TEST_ASSERT_TRUE(t.hasFlag(ip_row, LAN_HOST_FLAG_DELETED));
    // findByMac/findByIp converge on the survivor.
    TEST_ASSERT_EQUAL_INT(survivor, t.findByMac(MAC_A));
    TEST_ASSERT_EQUAL_INT(survivor, t.findByIp(0xC0A80101));
}

// --- slice-0241: adversarial-pass fixes -------------------------------------

void test_backfill_merge_picks_authoritative_ip() {
    // DHCP re-lease scenario (adversarial finding A#1).
    //  - client's old row: (MAC_A, 192.168.1.42) — a prior ARP/OFFER result.
    //  - IP-seed row created from an mDNS frame off the NEW lease IP:
    //    (0-MAC, 192.168.1.80).
    //  - DHCP OFFER arrives: CHADDR = MAC_A, yiaddr = 192.168.1.80.
    //    Engine calls backfillMacByIp(MAC_A, 0xC0A80150, now).
    // Expected survivor: MAC_A at the NEW IP 192.168.1.80, not the stale 0.42.
    LanHostTable t;
    auto mac_row = t.upsertArp(MAC_A, 0xC0A8012A, 1000);  // old lease
    int ip_row   = seedByIp(t, 0xC0A80150, 1500, "sergio-pc");

    int survivor = t.backfillMacByIp(MAC_A, 0xC0A80150, 2000);
    TEST_ASSERT_EQUAL_INT(mac_row.index, survivor);
    TEST_ASSERT_EQUAL_UINT32(0xC0A80150, t.at(static_cast<size_t>(survivor)).ip);
    TEST_ASSERT_EQUAL_STRING("sergio-pc",
                             t.at(static_cast<size_t>(survivor)).name);
    TEST_ASSERT_TRUE(t.hasFlag(ip_row, LAN_HOST_FLAG_DELETED));
    TEST_ASSERT_EQUAL_INT(survivor, t.findByIp(0xC0A80150));
    TEST_ASSERT_EQUAL_INT(-1, t.findByIp(0xC0A8012A));  // old IP gone
}

void test_upsert_reuses_tombstoned_slot_at_capacity() {
    // Adversarial finding A#2: a merge-saturated table must not permanently
    // refuse new hosts. upsertArp walks for a tombstoned slot before -1.
    LanHostTable t;
    // Fill to cap.
    for (size_t i = 0; i < LAN_HOST_TABLE_CAPACITY; ++i) {
        uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00,
                          static_cast<uint8_t>(i >> 8),
                          static_cast<uint8_t>(i & 0xff)};
        auto r = t.upsertArp(mac, 0xC0A80000u | static_cast<uint32_t>(i), 1000);
        TEST_ASSERT_TRUE(r.inserted);
    }
    TEST_ASSERT_TRUE(t.full());
    // Tombstone slot 7 via a merge (dst = slot 0, src = slot 7). Both carry
    // distinct MACs, so mergeRow is valid.
    TEST_ASSERT_TRUE(t.mergeRow(0, 7));
    TEST_ASSERT_TRUE(t.hasFlag(7, LAN_HOST_FLAG_DELETED));

    // New host arrives. Pre-slice-0241 this returned {-1, false, false};
    // now it reuses slot 7.
    uint8_t new_mac[6] = {0x02, 0xff, 0xff, 0xff, 0xff, 0xaa};
    auto r = t.upsertArp(new_mac, 0xC0A8DEAD, 3000);
    TEST_ASSERT_EQUAL_INT(7, r.index);
    TEST_ASSERT_TRUE(r.inserted);
    TEST_ASSERT_FALSE(r.absorbed);
    TEST_ASSERT_FALSE(t.hasFlag(7, LAN_HOST_FLAG_DELETED));  // reclaimed
    TEST_ASSERT_EQUAL_MEMORY(new_mac, t.at(7).mac, 6);
    TEST_ASSERT_EQUAL_UINT32(0xC0A8DEAD, t.at(7).ip);
    TEST_ASSERT_EQUAL_UINT32(3000, t.at(7).first_seen_ms);
}

void test_upsert_returns_negative_only_when_no_tombstone_available() {
    // Regression guard: pre-slice-0241 behaviour at saturation with NO
    // tombstones still fires. Calling code (sat_dropped_ counter) depends
    // on it.
    LanHostTable t;
    for (size_t i = 0; i < LAN_HOST_TABLE_CAPACITY; ++i) {
        uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00,
                          static_cast<uint8_t>(i >> 8),
                          static_cast<uint8_t>(i & 0xff)};
        t.upsertArp(mac, 0xC0A80000u | static_cast<uint32_t>(i), 1000);
    }
    TEST_ASSERT_TRUE(t.full());
    uint8_t new_mac[6] = {0x02, 0xff, 0xff, 0xff, 0xff, 0xaa};
    auto r = t.upsertArp(new_mac, 0xC0A8DEAD, 3000);
    TEST_ASSERT_EQUAL_INT(-1, r.index);
    TEST_ASSERT_FALSE(r.inserted);
    TEST_ASSERT_FALSE(r.absorbed);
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
    RUN_TEST(test_upsert_arp_returns_negative_index_when_full_on_new_mac);
    RUN_TEST(test_upsert_arp_existing_mac_refreshes_in_place_at_capacity);
    // slice-0237 dedup
    RUN_TEST(test_upsertArp_absorbs_zero_mac_row_on_same_ip);
    RUN_TEST(test_upsertArp_does_not_absorb_when_caller_mac_is_zero);
    RUN_TEST(test_upsertArp_does_not_absorb_when_row_mac_already_set);
    RUN_TEST(test_merge_row_folds_fields_and_tombstones_src);
    RUN_TEST(test_merge_row_preserves_sticky_hidden);
    RUN_TEST(test_merge_row_rejects_invalid_or_same);
    RUN_TEST(test_find_by_mac_and_ip_skip_tombstone);
    RUN_TEST(test_merge_probe_skips_tombstone);
    RUN_TEST(test_backfillMacByIp_merges_two_existing_rows);
    // slice-0241 adversarial-pass fixes
    RUN_TEST(test_backfill_merge_picks_authoritative_ip);
    RUN_TEST(test_upsert_reuses_tombstoned_slot_at_capacity);
    RUN_TEST(test_upsert_returns_negative_only_when_no_tombstone_available);
    RUN_TEST(test_clear_empties_table);
    return UNITY_END();
}
