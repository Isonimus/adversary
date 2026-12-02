/**
 * @file lan_arp_frame.h
 * @brief Pure ARP frame builder/parser for LAN recon Phase 1 (slice-0177).
 *
 * Builds and parses ARP-over-Ethernet-II frames at the raw-bytes layer, so the
 * esp_vfs_l2tap wrapper that runs on device only has to do send/recv. Keeping
 * the frame logic pure means it is unit-tested against captured reference
 * bytes on native, and the device layer stays trivial.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

/// EtherType for ARP.
constexpr uint16_t ETHERTYPE_ARP = 0x0806;

/// Full ARP-over-Ethernet-II frame size (14 B Ethernet header + 28 B ARP).
constexpr size_t ARP_FRAME_SIZE = 42;

/// ARP operation codes.
enum ArpOp : uint16_t {
    ARP_OP_REQUEST = 1,
    ARP_OP_REPLY   = 2,
};

/**
 * Build an ARP request ("who has target_ip, tell sender_ip") into `out`.
 * - Destination MAC is broadcast FF:FF:FF:FF:FF:FF.
 * - Target MAC inside the ARP payload is zeroed.
 * - All multi-byte fields are network byte order on the wire.
 *
 * @return ARP_FRAME_SIZE on success, 0 if out_len < ARP_FRAME_SIZE.
 */
size_t buildArpRequest(uint8_t* out, size_t out_len,
                       const uint8_t sender_mac[6], uint32_t sender_ip,
                       uint32_t target_ip);

/**
 * Parse an ARP reply frame. On success, fills `reply_mac` (the MAC that owns
 * `reply_ip`) and `reply_ip`. Returns false on:
 *   - frame shorter than ARP_FRAME_SIZE,
 *   - EtherType != ARP,
 *   - ARP op != reply,
 *   - hardware/protocol type mismatch (not Ethernet/IPv4).
 */
bool parseArpReply(const uint8_t* frame, size_t frame_len,
                   uint8_t reply_mac[6], uint32_t* reply_ip);

} // namespace adversary
