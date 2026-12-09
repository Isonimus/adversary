/**
 * @file lan_sniffer.h
 * @brief Promiscuous-mode WiFi sniffer with static dispatch (slice-0186, slice-0234).
 *
 * Owns a WiFi promiscuous rx callback that runs in the driver's task context.
 * The callback classifies each 802.11 Data frame by ethertype and UDP destination
 * port against a constexpr dispatch table, copies the raw L4 payload into a
 * tagged LanSniffEntry, and pushes it onto a lock-free SPSC ring. The LAN recon
 * worker drains the ring and runs protocol-specific parsers off the ISR path.
 *
 * Dispatched kinds (slice-0234): ARP replies, DHCP (UDP 67/68), NBNS (UDP 137),
 * SSDP (UDP 1900), mDNS (UDP 5353), LLMNR (UDP 5355). ADR-0233 records the
 * design decisions (static table, single ring, parsers in worker).
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef ESP32
#include <esp_wifi_types.h>
#endif

namespace adversary {

/// Protocol class of a sniffed frame. One ring entry per captured frame carries
/// one of these tags (slice-0234, ADR-0233).
enum class LanSniffKind : uint8_t {
    kArp,
    kDhcp,     ///< UDP 67 or 68
    kNbns,     ///< UDP 137
    kSsdp,     ///< UDP 1900
    kMdns,     ///< UDP 5353
    kLlmnr,    ///< UDP 5355
};

/// Payload byte-ceiling per ring entry. Covers the 95th-percentile size of the
/// widest dispatched protocol (SSDP NOTIFY, mDNS announces). Larger frames are
/// truncated to this boundary; the identifying headers for every dispatched
/// protocol live in the first ~100 bytes, so truncation loses metadata but keeps
/// the headline field (hostname / service type / USER-AGENT). ADR-0233.
inline constexpr size_t kLanSniffMaxPayload = 512;

/// One sniffed frame ready for the worker. The rx callback writes this; the
/// worker reads it. Size: 14 B header + 2 B pad + 512 B payload = 528 B.
struct LanSniffEntry {
    LanSniffKind kind;
    uint8_t      sender_mac[6];  ///< L2 source MAC
    uint16_t     payload_len;    ///< Valid bytes in payload[]; <= kLanSniffMaxPayload
    uint32_t     sender_ip_be;   ///< ARP SPA (kArp) or UDP src IP (kDhcp...); 0 if unavailable
    uint8_t      payload[kLanSniffMaxPayload];
};
static_assert(sizeof(LanSniffEntry) == 528, "LanSniffEntry must stay 528 bytes for the .bss math");

/// ARP-only view of a LanSniffEntry, for callers that want the original
/// 2-field shape. Populated from a kArp entry via the extractArp() free function.
/// Kept as a convenience + legacy native-test hook, not a separate ring type.
struct LanSniffArpEntry {
    uint8_t  reply_mac[6];
    uint32_t reply_ip_be;
};
static_assert(sizeof(LanSniffArpEntry) == 12, "LanSniffArpEntry must stay 12 bytes");

/// Extract the ARP-specific fields from a kArp entry. Returns false if the
/// entry's kind is not kArp.
bool extractArp(const LanSniffEntry& in, LanSniffArpEntry* out);

class LanSniffer {
public:
    /// SPSC ring capacity. 32 entries × 528 B = 16,896 B static (~16.5 KB). ADR-0233
    /// heap analysis: fits comfortably under the ~43 KB post-WiFi-init contiguous
    /// ceiling (CLAUDE.md §Memory). Was 64 in slice-0186's ARP-only ring (768 B);
    /// the 5x per-entry growth made the depth choice load-bearing.
    static constexpr size_t kCapacity = 32;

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

    /// Pop one sniffed frame from the ring. Returns false if empty. The caller
    /// switches on `out->kind` to pick the right parser.
    bool pop(LanSniffEntry* out);

    /// ARP-only convenience: pops the next entry and, if it is kArp, extracts
    /// the (mac, ip) pair. Returns false if the ring is empty OR the next entry
    /// is not kArp (in which case the entry is NOT consumed). Kept for
    /// back-compat with the slice-0186 ARP-only API and the existing native
    /// tests; new code should prefer the kind-aware pop().
    bool popArp(LanSniffArpEntry* out);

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
    bool testPush(const LanSniffEntry& e);
    /// Legacy ARP-only shim: convenience for the slice-0186 tests.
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
    void push(const LanSniffEntry& e);

    LanSniffEntry         ring_[kCapacity]{};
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
