/**
 * @file lan_arp_frame.cpp
 * @brief ARP frame builder/parser (slice-0177).
 */

#include "lan_arp_frame.h"

#include <cstring>

namespace adversary {

namespace {

inline void writeU16Be(uint8_t* dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[1] = static_cast<uint8_t>(v & 0xFF);
}

inline uint16_t readU16Be(const uint8_t* src) {
    return static_cast<uint16_t>((src[0] << 8) | src[1]);
}

inline void writeU32Be(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[3] = static_cast<uint8_t>(v & 0xFF);
}

inline uint32_t readU32Be(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
            static_cast<uint32_t>(src[3]);
}

} // namespace

size_t buildArpRequest(uint8_t* out, size_t out_len,
                       const uint8_t sender_mac[6], uint32_t sender_ip,
                       uint32_t target_ip) {
    if (out_len < ARP_FRAME_SIZE || out == nullptr) return 0;

    // Ethernet II header: dst MAC (broadcast), src MAC, ethertype.
    memset(out, 0xFF, 6);
    memcpy(out + 6, sender_mac, 6);
    writeU16Be(out + 12, ETHERTYPE_ARP);

    // ARP payload.
    uint8_t* arp = out + 14;
    writeU16Be(arp + 0, 1);              // HTYPE = Ethernet
    writeU16Be(arp + 2, 0x0800);         // PTYPE = IPv4
    arp[4] = 6;                          // HLEN
    arp[5] = 4;                          // PLEN
    writeU16Be(arp + 6, ARP_OP_REQUEST); // OPER = request
    memcpy(arp + 8, sender_mac, 6);      // SHA
    writeU32Be(arp + 14, sender_ip);     // SPA
    memset(arp + 18, 0x00, 6);           // THA (unknown)
    writeU32Be(arp + 24, target_ip);     // TPA

    return ARP_FRAME_SIZE;
}

bool parseArpReply(const uint8_t* frame, size_t frame_len,
                   uint8_t reply_mac[6], uint32_t* reply_ip) {
    if (frame == nullptr || frame_len < ARP_FRAME_SIZE) return false;
    if (readU16Be(frame + 12) != ETHERTYPE_ARP) return false;

    const uint8_t* arp = frame + 14;
    if (readU16Be(arp + 0) != 1)        return false;  // Ethernet HTYPE
    if (readU16Be(arp + 2) != 0x0800)   return false;  // IPv4 PTYPE
    if (arp[4] != 6 || arp[5] != 4)     return false;
    if (readU16Be(arp + 6) != ARP_OP_REPLY) return false;

    memcpy(reply_mac, arp + 8, 6);
    if (reply_ip) *reply_ip = readU32Be(arp + 14);
    return true;
}

} // namespace adversary
