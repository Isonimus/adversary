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
#include <cstdio>
#include <cstring>

namespace adversary {

/// Ports probed per host. Bit index in `LanHost::ports_mask`. TCP bits are
/// probed by `Scan TCP`, UDP bits by `Scan UDP` (slice-0180); the two sets
/// are orthogonal and the mask holds both at once.
enum LanProbedPort : uint8_t {
    // --- TCP ports (bits 0..8) ---
    LAN_PORT_SSH         = 0,   // 22/tcp
    LAN_PORT_TELNET      = 1,   // 23/tcp
    LAN_PORT_HTTP        = 2,   // 80/tcp
    LAN_PORT_HTTPS       = 3,   // 443/tcp
    LAN_PORT_SMB         = 4,   // 445/tcp
    LAN_PORT_RDP         = 5,   // 3389/tcp
    LAN_PORT_HTTP_ALT    = 6,   // 8080/tcp
    LAN_PORT_LOCKDOWN    = 7,   // 62078/tcp  iOS lockdownd (slice-0180)
    LAN_PORT_PRINTER_RAW = 8,   // 9100/tcp   JetDirect/raw print (slice-0180)
    LAN_PORT_RTSP        = 9,   // 554/tcp    IP camera RTSP (slice-0183)
    LAN_PORT_VNC         = 10,  // 5900/tcp   VNC remote-control (slice-0183)
    LAN_PORT_TCP_LAST    = 10,  // highest TCP bit index (inclusive)
    // --- UDP ports (bits 11..13) ---
    LAN_PORT_MDNS        = 11,  // 5353/udp   mDNS (slice-0180)
    LAN_PORT_SSDP        = 12,  // 1900/udp   SSDP (slice-0180)
    LAN_PORT_NBNS        = 13,  // 137/udp    NBNS NBSTAT (slice-0187)
    LAN_PORT_COUNT       = 14
};

/// Mask of all TCP port bits; `Scan TCP` wipes these before accumulating.
constexpr uint32_t LAN_PORT_TCP_MASK =
    (1u << LAN_PORT_SSH)      | (1u << LAN_PORT_TELNET)   | (1u << LAN_PORT_HTTP) |
    (1u << LAN_PORT_HTTPS)    | (1u << LAN_PORT_SMB)      | (1u << LAN_PORT_RDP)  |
    (1u << LAN_PORT_HTTP_ALT) | (1u << LAN_PORT_LOCKDOWN) | (1u << LAN_PORT_PRINTER_RAW) |
    (1u << LAN_PORT_RTSP)     | (1u << LAN_PORT_VNC);

/// Mask of all UDP port bits; `Scan UDP` wipes these before accumulating.
constexpr uint32_t LAN_PORT_UDP_MASK =
    (1u << LAN_PORT_MDNS) | (1u << LAN_PORT_SSDP) | (1u << LAN_PORT_NBNS);

/// slice-0240: reverse lookup from an advertised-service port (mDNS SRV rtype 33)
/// to the `LanProbedPort` bit the engine should set in `ports_mask`. Returns true
/// and writes to `*out` on a hit, false otherwise. Unmapped ports are a silent
/// no-op at the caller. Linear scan is faster than a hash on this small fixed
/// table and allocates nothing.
inline bool srvPortToBit(uint16_t port, LanProbedPort* out) {
    struct Entry { uint16_t port; LanProbedPort bit; };
    static constexpr Entry kTable[] = {
        {   22, LAN_PORT_SSH },
        {   23, LAN_PORT_TELNET },
        {   80, LAN_PORT_HTTP },
        {  443, LAN_PORT_HTTPS },
        {  445, LAN_PORT_SMB },
        {  554, LAN_PORT_RTSP },
        { 3389, LAN_PORT_RDP },
        { 5900, LAN_PORT_VNC },
        { 8080, LAN_PORT_HTTP_ALT },
        { 9100, LAN_PORT_PRINTER_RAW },
        {62078, LAN_PORT_LOCKDOWN },
    };
    for (const auto& e : kTable) {
        if (e.port == port) { if (out) *out = e.bit; return true; }
    }
    return false;
}

/// Flags bitfield for LanHost::flags.
enum LanHostFlag : uint8_t {
    LAN_HOST_FLAG_GATEWAY     = 1u << 0,
    LAN_HOST_FLAG_SELF        = 1u << 1,
    LAN_HOST_FLAG_WHITELISTED = 1u << 2,
    /// Operator-chosen "Remove from session": the row is kept in the table (so a
    /// later ARP reply for the same MAC still de-dupes to the same slot rather
    /// than growing a duplicate), but hidden from the list and selection path.
    /// The flag persists for the full session lifetime: `upsertArp` on the
    /// existing-host branch only refreshes `ip` + `last_seen_ms` and deliberately
    /// does NOT clear HIDDEN, so continued ARP traffic from the same MAC keeps
    /// the row hidden as the operator asked. Only `LanHostTable::clear` (fresh
    /// scan / new SSID) resets it. Dedicated flag so LAN_HOST_FLAG_SELF keeps its
    /// original "this is our own station" semantics without overload.
    LAN_HOST_FLAG_HIDDEN      = 1u << 3,
    /// slice-0237: tombstone. Set by `mergeRow` on the src slot after folding its
    /// state into dst. The table does not compact on delete because stable slot
    /// indices are a load-bearing invariant for in-flight probes that captured a
    /// `host_index` at dispatch time; a compaction between dispatch and completion
    /// would land the result on the wrong host. `findByMac` / `findByIp` / UI
    /// iteration all skip tombstoned rows. `clear()` resets the whole table, so
    /// this bit is naturally wiped at the start of every scan session.
    LAN_HOST_FLAG_DELETED     = 1u << 4,
};

/**
 * One host on the current /24. Size pinned at 92 B. The capacity below (not 254)
 * caps the table at a safe heap slot — see LAN_HOST_TABLE_CAPACITY for why.
 */
struct LanHost {
    uint32_t ip;                 // 4   network-order IPv4 (stored as target_be; UI reads via byte-pointer)
    uint8_t  mac[6];             // 6
    char     vendor_tag[12];     // 12  short OUI vendor tag, nul-terminated
    uint32_t first_seen_ms;      // 4   millis()
    uint32_t last_seen_ms;       // 4
    uint32_t ports_mask;         // 4   bit per LanProbedPort
    uint32_t last_probed_ms;     // 4   millis() of the last probe completion, 0 if never
    char     banner[48];         // 48  first banner snippet (Server header / title)
    char     name[24];           // 24  SSDP friendly name / mDNS instance (slice-0182)
    uint8_t  flags;              // 1   LanHostFlag bitfield
    uint8_t  probing;            // 1   non-zero while a probe is in flight for this host
    uint8_t  _pad[2];            // 2   align the record to 116 B
};
// Layout: ip(4) mac(6) vendor_tag(12) <implicit 2 B pad for uint32_t align>
//         first_seen(4) last_seen(4) ports_mask(4) last_probed_ms(4) banner(48)
//         name(24) flags(1) probing(1) _pad(2) = 116 B.
static_assert(sizeof(LanHost) == 116, "LanHost size pinned for /24 RAM budget (slice-0182)");

/// Hard cap on hosts in a single scan session. A full /24 (254 usable addresses)
/// would want 254 slots, but 254 × 88 B = 22.4 KB and reserving that inline as a
/// screen-owned member fights a freshly-released canvas and the WiFi stack for a
/// 22 KB contiguous heap slot — on the real device that slot overlaps memory the
/// task_wdt list still owns, and zeroing it in the ctor corrupts IDLE0 (observed
/// as a Stack-canary panic the moment LanReconScreen is created). 64 is enough
/// for every home /24 we have ever seen; hosts past that are dropped with the
/// "table full" signal from upsertArp.
constexpr size_t LAN_HOST_TABLE_CAPACITY = 64;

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
     * Find host index by MAC. Returns -1 if absent. Tombstoned rows (slice-0237)
     * are skipped: their MAC still matches but they have been collapsed into
     * another row already.
     */
    int findByMac(const uint8_t mac[6]) const {
        for (size_t i = 0; i < count_; ++i) {
            if (hosts_[i].flags & static_cast<uint8_t>(LAN_HOST_FLAG_DELETED)) continue;
            if (memcmp(hosts_[i].mac, mac, 6) == 0) return static_cast<int>(i);
        }
        return -1;
    }

    /**
     * Find host index by IP (network byte order). Returns -1 if absent.
     * Used by slice-0186's retry pass to skip targets already resolved.
     * Tombstoned rows (slice-0237) are skipped.
     */
    int findByIp(uint32_t ip_be) const {
        for (size_t i = 0; i < count_; ++i) {
            if (hosts_[i].flags & static_cast<uint8_t>(LAN_HOST_FLAG_DELETED)) continue;
            if (hosts_[i].ip == ip_be) return static_cast<int>(i);
        }
        return -1;
    }

    /**
     * Upsert from an ARP discovery. Returns {index, inserted}: inserted=true
     * when this MAC is first-seen. first_seen_ms is set only on insert;
     * last_seen_ms and ip are always refreshed. Returns index=-1 if the table
     * is full and the MAC is not already present.
     */
    /// slice-0237: `absorbed` distinguishes the "zero-MAC IP-seed row just learned
    /// its MAC" case from a plain same-MAC refresh. Callers that want to emit
    /// UPDATED on the former (but no event on the latter) read this flag.
    struct UpsertResult { int index; bool inserted; bool absorbed; };
    UpsertResult upsertArp(const uint8_t mac[6], uint32_t ip, uint32_t now_ms) {
        int existing = findByMac(mac);
        if (existing >= 0) {
            hosts_[existing].ip = ip;
            hosts_[existing].last_seen_ms = now_ms;
            return { existing, false, false };
        }
        // slice-0237 dedup: when no row holds this MAC but an IP-seeded row with a
        // zeroed MAC exists at the same IP, absorb it in place instead of inserting
        // a duplicate. Mirrors the semantics of `backfillMacByIp` for the opposite
        // arrival order: CHADDR-bind (slice-0236) arrives after the IP-seed path
        // (slice-0234) has already created the zero-MAC row. Guard against the
        // caller passing a zero MAC itself, otherwise the IP-seed path would
        // "absorb" its own row on re-ingest.
        bool caller_zero_mac = (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
        if (!caller_zero_mac && ip != 0) {
            int ip_row = findByIp(ip);
            if (ip_row >= 0) {
                LanHost& h = hosts_[ip_row];
                bool row_mac_zero = (h.mac[0] | h.mac[1] | h.mac[2]
                                   | h.mac[3] | h.mac[4] | h.mac[5]) == 0;
                if (row_mac_zero) {
                    memcpy(h.mac, mac, 6);
                    h.last_seen_ms = now_ms;
                    return { ip_row, false, true };
                }
            }
        }
        if (full()) {
            // slice-0241 fix: a tombstoned slot (set by `mergeRow`) still
            // counts against `count_`, so without this scan a session that
            // ever dedups its way to capacity permanently refuses new hosts.
            // Reuse the first tombstoned slot in place; the slot's index is
            // stable (a probe that captured this specific index already lost
            // its result when the tombstone was set, so repurposing the slot
            // is no regression).
            for (size_t i = 0; i < count_; ++i) {
                if (hosts_[i].flags & static_cast<uint8_t>(LAN_HOST_FLAG_DELETED)) {
                    LanHost& h = hosts_[i];
                    std::memset(&h, 0, sizeof(LanHost));
                    memcpy(h.mac, mac, 6);
                    h.ip = ip;
                    h.first_seen_ms = now_ms;
                    h.last_seen_ms  = now_ms;
                    return { static_cast<int>(i), true, false };
                }
            }
            return { -1, false, false };
        }
        LanHost& h = hosts_[count_];
        memcpy(h.mac, mac, 6);
        h.ip = ip;
        h.first_seen_ms = now_ms;
        h.last_seen_ms = now_ms;
        h.ports_mask = 0;
        h.last_probed_ms = 0;
        h.flags = 0;
        h.probing = 0;
        h.banner[0] = '\0';
        h.name[0]   = '\0';
        h.vendor_tag[0] = '\0';
        int idx = static_cast<int>(count_);
        ++count_;
        return { idx, true, false };
    }

    /**
     * Backfill the MAC on an IP-seeded row (slice-0234): a row created from a
     * bridged DHCP/mDNS/SSDP/NBNS frame carries the IP but a zeroed MAC, because
     * the 802.11 addr2 TX MAC was the gateway bridge, not the host. When ARP
     * later learns the real MAC for that IP, write it onto the existing row to
     * avoid duplicating. Returns the row index on success, -1 when no IP-seeded
     * row with a zeroed MAC was found for this IP.
     */
    int backfillMacByIp(const uint8_t mac[6], uint32_t ip_be, uint32_t now_ms) {
        // Find the zero-MAC IP-seed row for this IP specifically (plain
        // findByIp would also match a MAC-bound row at the same IP, missing
        // the seed row sitting at a higher index).
        int seed_idx = -1;
        for (size_t i = 0; i < count_; ++i) {
            if (hosts_[i].flags & static_cast<uint8_t>(LAN_HOST_FLAG_DELETED)) continue;
            if (hosts_[i].ip != ip_be) continue;
            const LanHost& h = hosts_[i];
            bool zero_mac = (h.mac[0] | h.mac[1] | h.mac[2]
                           | h.mac[3] | h.mac[4] | h.mac[5]) == 0;
            if (zero_mac) { seed_idx = static_cast<int>(i); break; }
        }
        int mac_idx = findByMac(mac);
        // slice-0237 dedup: when a MAC-bound row and a zero-MAC IP-seed row
        // both exist for this host (the two codepaths produced rows in either
        // order), collapse them via `mergeRow`.
        if (seed_idx >= 0 && mac_idx >= 0 && seed_idx != mac_idx) {
            mergeRow(mac_idx, seed_idx);  // dst = MAC-bound row keeps its real MAC
            // slice-0241 fix: write the authoritative IP (caller's ip_be: DHCP
            // yiaddr or ARP reply_ip_be) onto dst unconditionally. mergeRow
            // leaves dst.ip untouched when dst.ip is non-zero, which drops a
            // fresh DHCP lease IP when the client's prior row still carries
            // the old lease IP.
            hosts_[mac_idx].ip           = ip_be;
            hosts_[mac_idx].last_seen_ms = now_ms;
            return mac_idx;
        }
        if (seed_idx < 0) return -1;
        memcpy(hosts_[seed_idx].mac, mac, 6);
        hosts_[seed_idx].last_seen_ms = now_ms;
        return seed_idx;
    }

    /**
     * slice-0237 dedup seam: fold `src` into `dst`, then tombstone `src`.
     * Caller holds HostsLock. Returns true on success; false if either index is
     * out of range, already tombstoned, or dst == src.
     *
     * Field precedence (dst wins unless noted):
     *   - ip, mac, vendor_tag, banner, name: dst keeps its non-empty value; empty
     *     dst fields are filled from src.
     *   - ports_mask: ORed.
     *   - first_seen_ms: min (treating 0 as unseen).
     *   - last_seen_ms, last_probed_ms: max.
     *   - flags: ORed (so sticky-hidden on either side survives); DELETED is
     *     cleared on dst and set on src.
     *   - probing: either side probing keeps dst probing.
     */
    bool mergeRow(int dst_idx, int src_idx) {
        if (dst_idx < 0 || src_idx < 0) return false;
        if (static_cast<size_t>(dst_idx) >= count_) return false;
        if (static_cast<size_t>(src_idx) >= count_) return false;
        if (dst_idx == src_idx) return false;
        LanHost& dst = hosts_[dst_idx];
        LanHost& src = hosts_[src_idx];
        if ((dst.flags | src.flags) & static_cast<uint8_t>(LAN_HOST_FLAG_DELETED)) return false;

        if (dst.ip == 0 && src.ip != 0) dst.ip = src.ip;
        bool dst_mac_zero = (dst.mac[0] | dst.mac[1] | dst.mac[2]
                           | dst.mac[3] | dst.mac[4] | dst.mac[5]) == 0;
        if (dst_mac_zero) memcpy(dst.mac, src.mac, 6);
        if (dst.vendor_tag[0] == '\0' && src.vendor_tag[0] != '\0') {
            strncpy(dst.vendor_tag, src.vendor_tag, sizeof(dst.vendor_tag) - 1);
            dst.vendor_tag[sizeof(dst.vendor_tag) - 1] = '\0';
        }
        if (dst.banner[0] == '\0' && src.banner[0] != '\0') {
            strncpy(dst.banner, src.banner, sizeof(dst.banner) - 1);
            dst.banner[sizeof(dst.banner) - 1] = '\0';
        }
        if (dst.name[0] == '\0' && src.name[0] != '\0') {
            strncpy(dst.name, src.name, sizeof(dst.name) - 1);
            dst.name[sizeof(dst.name) - 1] = '\0';
        }
        dst.ports_mask |= src.ports_mask;
        if (src.first_seen_ms != 0 &&
            (dst.first_seen_ms == 0 || src.first_seen_ms < dst.first_seen_ms)) {
            dst.first_seen_ms = src.first_seen_ms;
        }
        if (src.last_seen_ms   > dst.last_seen_ms)   dst.last_seen_ms   = src.last_seen_ms;
        if (src.last_probed_ms > dst.last_probed_ms) dst.last_probed_ms = src.last_probed_ms;
        dst.flags = static_cast<uint8_t>(
            (dst.flags | src.flags) & ~static_cast<uint8_t>(LAN_HOST_FLAG_DELETED));
        if (src.probing) dst.probing = 1;

        src.flags |= static_cast<uint8_t>(LAN_HOST_FLAG_DELETED);
        src.probing = 0;
        return true;
    }

    /**
     * Merge a probe result into an existing host. OR the port bit into the mask;
     * last-writer-wins on the banner (the field is small, so the latest probe's
     * snippet is fine). No-op if the index is out of range.
     */
    void mergeProbe(int index, LanProbedPort port, const char* banner, uint32_t now_ms) {
        if (index < 0 || static_cast<size_t>(index) >= count_) return;
        // slice-0237: a probe dispatched before a merge may complete afterwards with
        // the index pointing at a tombstoned slot. Discard the result rather than
        // painting the deleted row (its state has already been folded into dst).
        if (hosts_[index].flags & static_cast<uint8_t>(LAN_HOST_FLAG_DELETED)) return;
        LanHost& h = hosts_[index];
        h.ports_mask |= (1u << static_cast<uint32_t>(port));
        h.last_seen_ms = now_ms;
        if (banner && banner[0] != '\0') {
            strncpy(h.banner, banner, sizeof(h.banner) - 1);
            h.banner[sizeof(h.banner) - 1] = '\0';
        }
    }

    /**
     * Write the short OUI vendor tag onto an existing row. No-op if the
     * index is out of range or `vendor` is null. Truncates to the record's
     * 12-byte field; always nul-terminates.
     */
    void setVendor(int index, const char* vendor) {
        if (index < 0 || static_cast<size_t>(index) >= count_) return;
        if (!vendor) { hosts_[index].vendor_tag[0] = '\0'; return; }
        strncpy(hosts_[index].vendor_tag, vendor,
                sizeof(hosts_[index].vendor_tag) - 1);
        hosts_[index].vendor_tag[sizeof(hosts_[index].vendor_tag) - 1] = '\0';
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

/**
 * slice-0238: in-place insertion sort of `indices` (a presentation-layer visible-row
 * list) ascending by the host's IP as a host-order integer. Rows whose `ip == 0`
 * (IP-seed rows awaiting ARP backfill; slice-0234/0237 corner case) sort to the end
 * so they do not splinter the ascending run of real IPs. Stable: rows at the same IP
 * keep their relative order. O(n) on an already-sorted input, which is the common
 * frame-to-frame case as one new host at a time lands in the table.
 *
 * Caller owns `indices` (size `count`, each entry a valid row index in `table`).
 * The function does not allocate and does not read the table past `count` entries.
 */
inline void sortVisibleByIp(int* indices, int count, const LanHostTable& table) {
    if (!indices || count <= 1) return;
    auto key = [&table](int row_idx) -> uint32_t {
        uint32_t ip_be = table.at(static_cast<size_t>(row_idx)).ip;
        if (ip_be == 0) return 0xFFFFFFFFu;  // zero-IP rows sink to the bottom
        // Host-order compare so the IP reads left-to-right on little-endian xtensa.
        const uint8_t* b = reinterpret_cast<const uint8_t*>(&ip_be);
        return (static_cast<uint32_t>(b[0]) << 24) |
               (static_cast<uint32_t>(b[1]) << 16) |
               (static_cast<uint32_t>(b[2]) <<  8) |
                static_cast<uint32_t>(b[3]);
    };
    for (int i = 1; i < count; ++i) {
        int cur = indices[i];
        uint32_t cur_key = key(cur);
        int j = i - 1;
        while (j >= 0 && key(indices[j]) > cur_key) {
            indices[j + 1] = indices[j];
            --j;
        }
        indices[j + 1] = cur;
    }
}

/**
 * Row/details "open ports" summary text for a host, honouring probe state. Writes into
 * out and returns the number of bytes written (excluding nul). The four states slice-0179
 * ships:
 *   - probing != 0           → "probing..."
 *   - last_probed_ms == 0    → "(not probed)"
 *   - mask == 0 (and probed) → "(no open ports)"
 *   - otherwise              → comma-joined numeric port list, e.g. "22,80,443"
 */
inline size_t lanHostPortsLabel(const LanHost& host, char* out, size_t out_len) {
    if (!out || out_len == 0) return 0;
    if (host.probing) {
        int n = snprintf(out, out_len, "probing...");
        return n > 0 ? static_cast<size_t>(n) : 0;
    }
    if (host.last_probed_ms == 0) {
        int n = snprintf(out, out_len, "(not probed)");
        return n > 0 ? static_cast<size_t>(n) : 0;
    }
    if (host.ports_mask == 0) {
        int n = snprintf(out, out_len, "(no open ports)");
        return n > 0 ? static_cast<size_t>(n) : 0;
    }
    struct Entry { LanProbedPort tag; const char* name; };
    constexpr Entry kNames[] = {
        {LAN_PORT_SSH, "22"}, {LAN_PORT_TELNET, "23"}, {LAN_PORT_HTTP, "80"},
        {LAN_PORT_HTTPS, "443"}, {LAN_PORT_SMB, "445"}, {LAN_PORT_RDP, "3389"},
        {LAN_PORT_HTTP_ALT, "8080"}, {LAN_PORT_LOCKDOWN, "62078"},
        {LAN_PORT_PRINTER_RAW, "9100"}, {LAN_PORT_RTSP, "554"},
        {LAN_PORT_VNC, "5900"}, {LAN_PORT_MDNS, "mDNS"},
        {LAN_PORT_SSDP, "SSDP"}, {LAN_PORT_NBNS, "NBNS"},
    };
    size_t written = 0;
    out[0] = '\0';
    for (const auto& e : kNames) {
        if (!(host.ports_mask & (1u << e.tag))) continue;
        int n = snprintf(out + written, out_len - written, "%s%s",
                         written ? "," : "", e.name);
        if (n <= 0 || static_cast<size_t>(n) >= out_len - written) break;
        written += static_cast<size_t>(n);
    }
    return written;
}

/**
 * Primary list-row text for a host. When `host.name` is non-empty the row reads
 * "<IP>  <name>"; otherwise it falls back to "<IP>  <MAC>". MAC stays reachable
 * on the host-details screen so swapping it out of the row is not a loss of
 * information. Writes into `out` and returns the number of bytes written
 * (excluding the nul). `out` is always nul-terminated when `out_len > 0`.
 * Added in slice-0188 alongside the NBNS-on-SMB auto-probe so names populate
 * for Windows hosts without a manual `Scan UDP`.
 */
inline size_t lanHostPrimaryLabel(const LanHost& host, char* out, size_t out_len) {
    if (!out || out_len == 0) return 0;
    const uint8_t* ip = reinterpret_cast<const uint8_t*>(&host.ip);
    int n;
    if (host.name[0] != '\0') {
        n = snprintf(out, out_len, "%u.%u.%u.%u  %s",
                     ip[0], ip[1], ip[2], ip[3], host.name);
    } else {
        n = snprintf(out, out_len, "%u.%u.%u.%u  %02X:%02X:%02X:%02X:%02X:%02X",
                     ip[0], ip[1], ip[2], ip[3],
                     host.mac[0], host.mac[1], host.mac[2],
                     host.mac[3], host.mac[4], host.mac[5]);
    }
    if (n <= 0) { out[0] = '\0'; return 0; }
    if (static_cast<size_t>(n) >= out_len) return out_len - 1;  // truncated, still nul-terminated by snprintf
    return static_cast<size_t>(n);
}

} // namespace adversary
