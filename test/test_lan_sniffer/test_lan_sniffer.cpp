/**
 * @file test_lan_sniffer.cpp
 * @brief LanSniffer 802.11 header-offset detector + SPSC ring semantics (slice-0186).
 */

#include <unity.h>
#include "modules/network/lan_sniffer/lan_sniffer.h"
#include <cstdint>
#include <cstring>
#include <vector>

using namespace adversary;

namespace {

/// Build a hand-rolled Data frame whose FC bytes describe a specific 802.11
/// header shape, followed by LLC/SNAP + ARP ethertype + minimal ARP reply
/// payload. `body_at` is where LLC/SNAP must land; FC is set so the sniffer's
/// macHeaderLen() computes exactly that value from the FC bits alone.
std::vector<uint8_t> makeArpReplyFrame(uint8_t fc0, uint8_t fc1, int body_at) {
    std::vector<uint8_t> f(body_at + 8 + 28, 0x00);
    f[0] = fc0;
    f[1] = fc1;
    // LLC/SNAP + ARP ethertype at body_at
    f[body_at + 0] = 0xAA;
    f[body_at + 1] = 0xAA;
    f[body_at + 2] = 0x03;
    f[body_at + 3] = 0x00;
    f[body_at + 4] = 0x00;
    f[body_at + 5] = 0x00;
    f[body_at + 6] = 0x08;
    f[body_at + 7] = 0x06;
    // ARP payload: HTYPE=1, PTYPE=IPv4, HLEN=6, PLEN=4, OPER=reply
    uint8_t* arp = f.data() + body_at + 8;
    arp[0] = 0x00; arp[1] = 0x01;
    arp[2] = 0x08; arp[3] = 0x00;
    arp[4] = 0x06; arp[5] = 0x04;
    arp[6] = 0x00; arp[7] = 0x02;  // reply
    arp[8]  = 0xAA; arp[9]  = 0xBB; arp[10] = 0xCC;
    arp[11] = 0xDD; arp[12] = 0xEE; arp[13] = 0xFF;
    arp[14] = 0xC0; arp[15] = 0xA8; arp[16] = 0x01; arp[17] = 0x2A;
    return f;
}

// FC byte 0 encodings for Data frames:
//   plain Data:     type=10, subtype=0000 → 0x08
//   QoS Data:       type=10, subtype=1000 → 0x88
constexpr uint8_t kFc0Data     = 0x08;
constexpr uint8_t kFc0QosData  = 0x88;
// FC byte 1 flags:
//   none                        → 0x00
//   Protected                   → 0x40
//   ToDS+FromDS (4-addr)        → 0x03
//   QoS + Order (HT Control)    → 0x80 on QoS Data

} // namespace

void setUp()    {}
void tearDown() {}

// Plain Data frame, no QoS, no 4-address, no CCMP → 24-byte header.
void test_detects_offset_24_data() {
    auto f = makeArpReplyFrame(kFc0Data, 0x00, 24);
    TEST_ASSERT_EQUAL_INT(24, LanSniffer::detectArpBodyOffset(f.data(), f.size()));
}

// QoS Data, no CCMP → 26-byte header (24 + 2 QoS Ctl).
void test_detects_offset_26_qos() {
    auto f = makeArpReplyFrame(kFc0QosData, 0x00, 26);
    TEST_ASSERT_EQUAL_INT(26, LanSniffer::detectArpBodyOffset(f.data(), f.size()));
}

// Plain Data + Protected → 32-byte header (24 + 8 CCMP).
void test_detects_offset_32_data_ccmp() {
    auto f = makeArpReplyFrame(kFc0Data, 0x40, 32);
    TEST_ASSERT_EQUAL_INT(32, LanSniffer::detectArpBodyOffset(f.data(), f.size()));
}

// QoS Data + Protected → 34-byte header (24 + 2 QoS + 8 CCMP). This is the
// common shape on a WPA2 STA; missing this variant was the slice-0186 bring-up
// bug that hid every real ARP reply.
void test_detects_offset_34_qos_ccmp() {
    auto f = makeArpReplyFrame(kFc0QosData, 0x40, 34);
    TEST_ASSERT_EQUAL_INT(34, LanSniffer::detectArpBodyOffset(f.data(), f.size()));
}

// 4-address frame without QoS or CCMP → 30-byte header (24 + 6 A4). Rare on
// STA but included so WDS/mesh traffic does not slip the filter.
void test_detects_offset_30_four_addr() {
    auto f = makeArpReplyFrame(kFc0Data, 0x03, 30);
    TEST_ASSERT_EQUAL_INT(30, LanSniffer::detectArpBodyOffset(f.data(), f.size()));
}

void test_signature_mismatch_rejected() {
    auto f = makeArpReplyFrame(kFc0QosData, 0x40, 34);
    // Flip the ARP ethertype to IPv4 (0x0800). Signature no longer matches.
    f[34 + 6] = 0x08;
    f[34 + 7] = 0x00;
    TEST_ASSERT_EQUAL_INT(-1, LanSniffer::detectArpBodyOffset(f.data(), f.size()));
}

void test_non_data_frame_rejected() {
    // Beacon: type=00 (Management), subtype=1000. Base header is longer than
    // our Data path assumes, so the detector must reject by type, not scan.
    uint8_t beacon[80] = {};
    beacon[0] = 0x80;  // Management type=00, subtype=1000 → Beacon
    TEST_ASSERT_EQUAL_INT(-1, LanSniffer::detectArpBodyOffset(beacon, sizeof(beacon)));
}

void test_rejects_too_short_frame() {
    uint8_t stub[30] = {};
    stub[0] = kFc0Data;
    TEST_ASSERT_EQUAL_INT(-1, LanSniffer::detectArpBodyOffset(stub, sizeof(stub)));
}

// Regression anchor: the exact bytes captured on-device 2026-12-03 when the
// slice-0186 bring-up bug was diagnosed. QoS Data + Protected, signature at
// offset 34.
void test_detects_real_wpa2_capture() {
    static const uint8_t captured[] = {
        0x88, 0x4a, 0x6a, 0x01, 0x10, 0x51, 0xdb, 0x55, 0x7c, 0x8c, 0xe0, 0x41,
        0x36, 0xb6, 0x1b, 0x31, 0xe0, 0x41, 0x36, 0xb6, 0x1b, 0x30, 0x40, 0x00,
        0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0xAA, 0xAA,
        0x03, 0x00, 0x00, 0x00, 0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04,
        0x00, 0x02, 0xE0, 0x41, 0x36, 0xB6, 0x1B, 0x30, 0xC0, 0xA8, 0x01, 0x01,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0xA8, 0x01, 0x4D,
    };
    TEST_ASSERT_EQUAL_INT(34, LanSniffer::detectArpBodyOffset(captured, sizeof(captured)));
}

void test_ring_fifo_single_producer_single_consumer() {
    LanSniffer s;
    TEST_ASSERT_TRUE(s.start());
    for (uint32_t i = 1; i <= 5; ++i) {
        LanSniffArpEntry e{};
        e.reply_mac[5]   = static_cast<uint8_t>(i);
        e.reply_ip_be    = i;
        TEST_ASSERT_TRUE(s.testPush(e));
    }
    for (uint32_t i = 1; i <= 5; ++i) {
        LanSniffArpEntry out{};
        TEST_ASSERT_TRUE(s.popArp(&out));
        TEST_ASSERT_EQUAL_UINT32(i, out.reply_ip_be);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(i), out.reply_mac[5]);
    }
    LanSniffArpEntry out{};
    TEST_ASSERT_FALSE(s.popArp(&out));
    TEST_ASSERT_EQUAL_UINT32(0, s.dropped());
    TEST_ASSERT_EQUAL_UINT32(5, s.pushed());
    s.stop();
}

void test_ring_overflow_bumps_drop_counter() {
    LanSniffer s;
    TEST_ASSERT_TRUE(s.start());
    size_t usable = LanSniffer::kCapacity - 1;
    for (size_t i = 0; i < usable; ++i) {
        LanSniffArpEntry e{};
        e.reply_ip_be = static_cast<uint32_t>(i + 1);
        TEST_ASSERT_TRUE(s.testPush(e));
    }
    LanSniffArpEntry overflow{};
    overflow.reply_ip_be = 0xDEADBEEF;
    TEST_ASSERT_FALSE(s.testPush(overflow));
    TEST_ASSERT_EQUAL_UINT32(1, s.dropped());
    // A dropped push must not bump pushed_: pushed counts accepted frames only.
    TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(usable), s.pushed());
    for (size_t i = 0; i < usable; ++i) {
        LanSniffArpEntry out{};
        TEST_ASSERT_TRUE(s.popArp(&out));
        TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(i + 1), out.reply_ip_be);
    }
    s.stop();
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_detects_offset_24_data);
    RUN_TEST(test_detects_offset_26_qos);
    RUN_TEST(test_detects_offset_30_four_addr);
    RUN_TEST(test_detects_offset_32_data_ccmp);
    RUN_TEST(test_detects_offset_34_qos_ccmp);
    RUN_TEST(test_signature_mismatch_rejected);
    RUN_TEST(test_non_data_frame_rejected);
    RUN_TEST(test_rejects_too_short_frame);
    RUN_TEST(test_detects_real_wpa2_capture);
    RUN_TEST(test_ring_fifo_single_producer_single_consumer);
    RUN_TEST(test_ring_overflow_bumps_drop_counter);
    return UNITY_END();
}
