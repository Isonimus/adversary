/**
 * @file lan_sniffer.h
 * @brief Promiscuous-mode WiFi sniffer scoped to ARP replies (slice-0186).
 *
 * Owns a WiFi promiscuous rx callback that runs in the driver's task context,
 * filters 802.11 Data frames for the LLC/SNAP + ARP ethertype signature,
 * drops anything that is not an ARP reply, and pushes the parsed
 * (sender_mac, sender_ip) pair into a lock-free SPSC ring that the LAN recon
 * worker drains. Replaces the slice-0178 lwIP etharp_find_addr stopgap and
 * supersedes the slice-0185 L2TAP attempt that failed on upstream-ESP-IDF
 * WiFi RX glue (see ADR-0176 amendment and the reflog of f4c1fb5).
 *
 * Scope-boundary: ARP-only. The ring entry shape and the dispatch would
 * generalise to DHCP/mDNS/SSDP/NBNS, deferred per LEDGER until a second
 * consumer lands (rule of three).
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef ESP32
#include <esp_wifi_types.h>
#endif

namespace adversary {

/// One parsed ARP reply, as pushed from the rx callback onto the worker ring.
/// Compiler inserts 2 bytes of padding after `reply_mac` to align `reply_ip_be`
/// on a 4-byte boundary; total size is 12 bytes, 64 entries fit in 768 B static.
struct LanSniffArpEntry {
    uint8_t  reply_mac[6];   ///< ARP SHA: the MAC of the host that replied
    uint32_t reply_ip_be;    ///< ARP SPA, network byte order (matches parseArpReply)
};
static_assert(sizeof(LanSniffArpEntry) == 12, "LanSniffArpEntry must stay 12 bytes");

class LanSniffer {
public:
    /// SPSC ring capacity. 64 entries × 12 bytes = 768 B static. Rationale in
    /// slice-0186 "Ring buffer sizing": peak sweep backlog measured ~260 ARP
    /// frames/sec, worker drains in batches of 64 per iteration, so steady-state
    /// occupancy stays well under capacity.
    static constexpr size_t kCapacity = 64;

    LanSniffer();
    ~LanSniffer();

    LanSniffer(const LanSniffer&)            = delete;
    LanSniffer& operator=(const LanSniffer&) = delete;

    /// Enable promiscuous mode on the STA interface, filter to Data frames,
    /// register the rx callback. Idempotent: a second start() is a no-op and
    /// returns true if the sniffer is already active.
    /// Returns false on any ESP-IDF error (promiscuous refused, cb reg failed).
    bool start();

    /// Disable promiscuous, un-register the callback, drain the ring.
    /// Safe to call when not started.
    void stop();

    /// Pop one ARP reply from the ring. Returns false if empty.
    bool pop(LanSniffArpEntry* out);

    /// Diagnostic: number of frames the rx callback had to drop because the
    /// ring was full at the time. Reset on start(). Logged by the engine at
    /// stop() so an ARP flood that overflows the ring is visible.
    uint32_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

    /// Diagnostic: total ARP reply frames the rx callback has accepted and
    /// pushed onto the ring (lifetime of this start/stop cycle). Reset on
    /// start(). Logged by the engine at sweep end.
    uint32_t pushed() const { return pushed_.load(std::memory_order_relaxed); }

    /// Detect the 8-byte LLC/SNAP + ARP ethertype signature at any of the
    /// known 802.11 header offsets (24, 26, 30, 32). Returns the offset of
    /// the signature's first byte, or -1 if not found. Public for the native
    /// unit tests; the production rx cb inlines the same logic.
    static int detectArpBodyOffset(const uint8_t* frame, size_t len);

    /// Native-only test hook: pushes an entry straight onto the ring, as if
    /// the rx callback had fired. Lets tests exercise ring semantics without
    /// a WiFi driver.
#ifndef ESP32
    bool testPush(const LanSniffArpEntry& e);
#endif

private:
    /// WiFi promiscuous rx callback (IRAM on device). Reads the active
    /// instance from g_instance_, runs the signature + ARP-op filter, and
    /// pushes one LanSniffArpEntry per matching reply. Device signature must
    /// match wifi_promiscuous_cb_t exactly; native build keeps a stub.
#ifdef ESP32
    static void rxTrampoline(void* buf, wifi_promiscuous_pkt_type_t type);
#else
    static void rxTrampoline(void* buf, int type);
#endif

    /// Enqueue from the rx callback. Lock-free SPSC: producer-only writes
    /// head_, consumer-only writes tail_. Full → drop + bump counter.
    void push(const LanSniffArpEntry& e);

    LanSniffArpEntry      ring_[kCapacity]{};
    std::atomic<uint32_t> head_{0};       ///< producer index (rx cb)
    std::atomic<uint32_t> tail_{0};       ///< consumer index (worker)
    std::atomic<uint32_t> dropped_{0};
    std::atomic<uint32_t> pushed_{0};
    std::atomic<bool>     active_{false};

    /// There is only one WiFi radio, so only one LanSniffer at a time. The
    /// rx callback is a C function pointer with no user_data slot, so it has
    /// to find the instance through a static. start() installs; stop() clears.
    static LanSniffer* g_instance_;
};

} // namespace adversary
