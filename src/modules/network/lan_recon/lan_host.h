/**
 * @file lan_host.h
 * @brief LAN host record and host table (slice-0177, ADR-0176).
 *
 * Pure-data layer of LAN recon Phase 1: the per-host struct the ARP sweep and port
 * probes merge into, and a bounded /24 table that owns the rows. No radio, no SD,
 * no sockets here, so this layer compiles on native and is unit-tested directly.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace adversary {

/// Phase 1 TCP ports probed per host. Bit index in `LanHost::ports_mask`.
enum LanProbedPort : uint8_t {
    LAN_PORT_SSH     = 0,  // 22
    LAN_PORT_TELNET  = 1,  // 23
    LAN_PORT_HTTP    = 2,  // 80
    LAN_PORT_HTTPS   = 3,  // 443
    LAN_PORT_SMB     = 4,  // 445
    LAN_PORT_RDP     = 5,  // 3389
    LAN_PORT_HTTP_ALT = 6, // 8080
    LAN_PORT_COUNT   = 7
};

/// Flags bitfield for LanHost::flags.
enum LanHostFlag : uint8_t {
    LAN_HOST_FLAG_GATEWAY     = 1u << 0,
    LAN_HOST_FLAG_SELF        = 1u << 1,
    LAN_HOST_FLAG_WHITELISTED = 1u << 2,
};

/**
 * One host on the current /24. Size pinned at 88 B so a worst-case /24 table of
 * 254 hosts stays under ~22.4 KB (ADR-0176 RAM budget).
 */
struct LanHost {
    uint32_t ip;                 // 4   host-order IPv4
    uint8_t  mac[6];             // 6
    char     vendor_tag[12];     // 12  short OUI vendor tag, nul-terminated
    uint32_t first_seen_ms;      // 4   millis()
    uint32_t last_seen_ms;       // 4
    uint32_t ports_mask;         // 4   bit per LanProbedPort
    char     banner[48];         // 48  first banner snippet (Server header / title)
    uint8_t  flags;              // 1   LanHostFlag bitfield
    uint8_t  _pad[3];            // 3   align the record to 88 B
};
// Layout: ip(4) mac(6) vendor_tag(12) <implicit 2 B pad for uint32_t align>
//         first_seen(4) last_seen(4) ports_mask(4) banner(48) flags(1) _pad(3) = 88 B.
static_assert(sizeof(LanHost) == 88, "LanHost size pinned for /24 RAM budget");

/// Hard cap on hosts in a single scan session. /24 worst case is 254 usable
/// addresses, so 256 covers that plus a small safety margin without risking
/// the 24 KB envelope.
constexpr size_t LAN_HOST_TABLE_CAPACITY = 256;

/**
 * Bounded host table. Keyed by MAC on insert; IP alone is advisory because DHCP
 * can reassign it. Storage is a plain array to keep the memory shape predictable
 * on the ESP32 heap.
 */
class LanHostTable {
public:
    LanHostTable() : count_(0) { memset(hosts_, 0, sizeof(hosts_)); }

    size_t size() const { return count_; }
    bool   empty() const { return count_ == 0; }
    bool   full() const  { return count_ >= LAN_HOST_TABLE_CAPACITY; }

    const LanHost* data() const { return hosts_; }
    const LanHost& at(size_t index) const { return hosts_[index]; }

    void clear() { count_ = 0; memset(hosts_, 0, sizeof(hosts_)); }

    /**
     * Find host index by MAC. Returns -1 if absent.
     */
    int findByMac(const uint8_t mac[6]) const {
        for (size_t i = 0; i < count_; ++i) {
            if (memcmp(hosts_[i].mac, mac, 6) == 0) return static_cast<int>(i);
        }
        return -1;
    }

    /**
     * Upsert from an ARP discovery. Returns {index, inserted}: inserted=true
     * when this MAC is first-seen. first_seen_ms is set only on insert;
     * last_seen_ms and ip are always refreshed. Returns index=-1 if the table
     * is full and the MAC is not already present.
     */
    struct UpsertResult { int index; bool inserted; };
    UpsertResult upsertArp(const uint8_t mac[6], uint32_t ip, uint32_t now_ms) {
        int existing = findByMac(mac);
        if (existing >= 0) {
            hosts_[existing].ip = ip;
            hosts_[existing].last_seen_ms = now_ms;
            return { existing, false };
        }
        if (full()) return { -1, false };
        LanHost& h = hosts_[count_];
        memcpy(h.mac, mac, 6);
        h.ip = ip;
        h.first_seen_ms = now_ms;
        h.last_seen_ms = now_ms;
        h.ports_mask = 0;
        h.flags = 0;
        h.banner[0] = '\0';
        h.vendor_tag[0] = '\0';
        int idx = static_cast<int>(count_);
        ++count_;
        return { idx, true };
    }

    /**
     * Merge a probe result into an existing host. OR the port bit into the mask;
     * last-writer-wins on the banner (the field is small, so the latest probe's
     * snippet is fine). No-op if the index is out of range.
     */
    void mergeProbe(int index, LanProbedPort port, const char* banner, uint32_t now_ms) {
        if (index < 0 || static_cast<size_t>(index) >= count_) return;
        LanHost& h = hosts_[index];
        h.ports_mask |= (1u << static_cast<uint32_t>(port));
        h.last_seen_ms = now_ms;
        if (banner && banner[0] != '\0') {
            strncpy(h.banner, banner, sizeof(h.banner) - 1);
            h.banner[sizeof(h.banner) - 1] = '\0';
        }
    }

    void setFlag(int index, LanHostFlag flag, bool on) {
        if (index < 0 || static_cast<size_t>(index) >= count_) return;
        if (on)  hosts_[index].flags |= static_cast<uint8_t>(flag);
        else     hosts_[index].flags &= static_cast<uint8_t>(~flag);
    }

    bool hasFlag(int index, LanHostFlag flag) const {
        if (index < 0 || static_cast<size_t>(index) >= count_) return false;
        return (hosts_[index].flags & static_cast<uint8_t>(flag)) != 0;
    }

private:
    LanHost hosts_[LAN_HOST_TABLE_CAPACITY];
    size_t  count_;
};

} // namespace adversary
