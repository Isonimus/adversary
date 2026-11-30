/**
 * @file test_lan_arp_frame.cpp
 * @brief ARP frame builder/parser tested against reference bytes (slice-0177).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_arp_frame.h"
#include <cstring>

using namespace adversary;

static const uint8_t SENDER_MAC[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static constexpr uint32_t SENDER_IP = 0xC0A80164;   // 192.168.1.100
static constexpr uint32_t TARGET_IP = 0xC0A80101;   // 192.168.1.1

// Captured reference bytes for the ARP request above:
//   dst = ff:ff:ff:ff:ff:ff, src = 02:11:22:33:44:55, type = 0x0806
//   htype=1, ptype=0x0800, hlen=6, plen=4, oper=1
//   sha = 02:11:22:33:44:55, spa = 192.168.1.100
//   tha = 00:00:00:00:00:00, tpa = 192.168.1.1
static const uint8_t REFERENCE_REQUEST[ARP_FRAME_SIZE] = {
    // Ethernet II
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
    0x08, 0x06,
    // ARP
    0x00, 0x01,             // HTYPE Ethernet
    0x08, 0x00,             // PTYPE IPv4
    0x06, 0x04,             // HLEN, PLEN
    0x00, 0x01,             // OPER request
    0x02, 0x11, 0x22, 0x33, 0x44, 0x55,  // SHA
    0xC0, 0xA8, 0x01, 0x64,              // SPA
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // THA
    0xC0, 0xA8, 0x01, 0x01,              // TPA
};

void setUp(void) {}
void tearDown(void) {}

void test_build_arp_request_matches_reference_bytes() {
    uint8_t buf[ARP_FRAME_SIZE];
    size_t n = buildArpRequest(buf, sizeof(buf), SENDER_MAC, SENDER_IP, TARGET_IP);
    TEST_ASSERT_EQUAL_UINT32(ARP_FRAME_SIZE, n);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(REFERENCE_REQUEST, buf, ARP_FRAME_SIZE);
}

void test_build_arp_request_rejects_short_buffer() {
    uint8_t buf[ARP_FRAME_SIZE - 1];
    TEST_ASSERT_EQUAL_UINT32(0,
        buildArpRequest(buf, sizeof(buf), SENDER_MAC, SENDER_IP, TARGET_IP));
}

void test_parse_arp_reply_extracts_mac_and_ip() {
    // Build a reply frame by hand: swap sender/target, op=2.
    uint8_t frame[ARP_FRAME_SIZE] = {0};
    // Ethernet dst/src: dst=our MAC, src=replier MAC. Not read by parser.
    memset(frame, 0x00, 6);
    const uint8_t REPLIER_MAC[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    memcpy(frame + 6, REPLIER_MAC, 6);
    frame[12] = 0x08; frame[13] = 0x06;
    uint8_t* arp = frame + 14;
    arp[0] = 0x00; arp[1] = 0x01;                 // HTYPE
    arp[2] = 0x08; arp[3] = 0x00;                 // PTYPE
    arp[4] = 0x06; arp[5] = 0x04;                 // HLEN/PLEN
    arp[6] = 0x00; arp[7] = 0x02;                 // OPER reply
    memcpy(arp + 8, REPLIER_MAC, 6);              // SHA (owner)
    arp[14] = 0xC0; arp[15] = 0xA8; arp[16] = 0x01; arp[17] = 0x01;  // SPA
    // THA/TPA: our values, ignored.

    uint8_t out_mac[6];
    uint32_t out_ip = 0;
    TEST_ASSERT_TRUE(parseArpReply(frame, sizeof(frame), out_mac, &out_ip));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(REPLIER_MAC, out_mac, 6);
    TEST_ASSERT_EQUAL_UINT32(0xC0A80101, out_ip);
}

void test_parse_arp_reply_rejects_request_opcode() {
    // The reference request has OPER=1; parser must reject it as a reply.
    uint8_t out_mac[6];
    uint32_t out_ip = 0;
    TEST_ASSERT_FALSE(parseArpReply(REFERENCE_REQUEST, ARP_FRAME_SIZE, out_mac, &out_ip));
}

void test_parse_arp_reply_rejects_wrong_ethertype() {
    uint8_t frame[ARP_FRAME_SIZE] = {0};
    memcpy(frame, REFERENCE_REQUEST, ARP_FRAME_SIZE);
    frame[12] = 0x08; frame[13] = 0x00;  // IPv4 instead of ARP
    frame[14 + 7] = 0x02;                 // bump to reply, still should fail on ethertype
    uint8_t out_mac[6]; uint32_t out_ip = 0;
    TEST_ASSERT_FALSE(parseArpReply(frame, ARP_FRAME_SIZE, out_mac, &out_ip));
}

void test_parse_arp_reply_rejects_short_frame() {
    uint8_t out_mac[6]; uint32_t out_ip = 0;
    TEST_ASSERT_FALSE(parseArpReply(REFERENCE_REQUEST, ARP_FRAME_SIZE - 1, out_mac, &out_ip));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_build_arp_request_matches_reference_bytes);
    RUN_TEST(test_build_arp_request_rejects_short_buffer);
    RUN_TEST(test_parse_arp_reply_extracts_mac_and_ip);
    RUN_TEST(test_parse_arp_reply_rejects_request_opcode);
    RUN_TEST(test_parse_arp_reply_rejects_wrong_ethertype);
    RUN_TEST(test_parse_arp_reply_rejects_short_frame);
    return UNITY_END();
}
