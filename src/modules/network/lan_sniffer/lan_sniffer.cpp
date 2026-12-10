/**
 * @file lan_sniffer.cpp
 * @brief ARP-scoped promiscuous sniffer (slice-0186).
 */

#include "lan_sniffer.h"

#include <cstring>

#ifdef ESP32
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_wifi.h>
#include <esp_wifi_types.h>
#include "utils/log.h"
#else
// IRAM_ATTR is a no-op on the native build: no flash cache, no RX ISR context.
#define IRAM_ATTR
#endif

namespace adversary {

namespace {

/// LLC/SNAP header prefix: AA AA 03 00 00 00 (DSAP/SSAP/UI + RFC-1042 OUI).
/// The ethertype follows at offset +6 (2 bytes, big-endian).
constexpr uint8_t kSnapPrefix[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };

/// LLC/SNAP + ARP ethertype signature: AA AA 03 00 00 00 08 06.
/// Kept as a named constant for the ARP fast-path and the native tests.
constexpr uint8_t kArpSnap[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x06 };

/// ARP OPER=reply at frame[sig_at + 8 + 6/7] (16-bit big-endian field).
constexpr uint16_t kArpOpReply = 0x0002;

/// Ethertypes.
constexpr uint16_t kEthertypeArp  = 0x0806;
constexpr uint16_t kEthertypeIpv4 = 0x0800;

/// IPv4 protocol numbers.
constexpr uint8_t kIpProtoUdp = 17;

/// IPv4 UDP destination port → LanSniffKind dispatch table. constexpr so the
/// compiler folds this into a tight switch. Keep entries sorted by port for
/// readability. ADR-0233.
struct PortDispatch {
    uint16_t     dst_port;
    LanSniffKind kind;
};
constexpr PortDispatch kUdpDispatch[] = {
    {   67, LanSniffKind::kDhcp  },  // DHCP server
    {   68, LanSniffKind::kDhcp  },  // DHCP client
    {  137, LanSniffKind::kNbns  },  // NetBIOS Name Service
    { 1900, LanSniffKind::kSsdp  },  // SSDP (UPnP)
    { 5353, LanSniffKind::kMdns  },  // mDNS
    { 5355, LanSniffKind::kLlmnr },  // LLMNR
};

/// Look up a UDP destination port in the dispatch table. Returns true and sets
/// *out_kind on a hit. constexpr so the lookup is compile-time for literals.
inline bool IRAM_ATTR lookupUdpKind(uint16_t dst_port, LanSniffKind* out_kind) {
    for (const auto& e : kUdpDispatch) {
        if (e.dst_port == dst_port) {
            *out_kind = e.kind;
            return true;
        }
    }
    return false;
}

/// Read a big-endian 16-bit value from an unaligned pointer.
inline uint16_t IRAM_ATTR be16(const uint8_t* p) {
    return (static_cast<uint16_t>(p[0]) << 8) | p[1];
}

/// Parse the 802.11 Frame Control to compute the MAC-header length for a Data
/// frame. Returns -1 if the frame is not a Data frame. All variants we care
/// about on a WiFi STA are covered; the driver delivers the HW-decrypted body
/// in place but leaves the MAC header (and the CCMP header when Protected is
/// set) intact, so the LLC/SNAP signature lives at exactly this offset.
///
/// Base header (FC+Dur+A1+A2+A3+SeqCtl) is 24 bytes. Add:
///   +6 if 4-address frame  (ToDS=1 AND FromDS=1)
///   +2 if QoS Data subtype (bit 3 of subtype set)
///   +4 if QoS Data + Order=1 (HT Control field)
///   +8 if Protected=1       (CCMP header carried after QoS, before body)
// IRAM-resident: called from the IRAM-attributed rxTrampoline, so it must stay out
// of flash to survive a cache-off window (SD/NVS write underway). slice-0212.
inline int IRAM_ATTR macHeaderLen(uint8_t fc0, uint8_t fc1) {
    if (((fc0 >> 2) & 0x03) != 0x02) return -1;        // type must be Data
    int len = 24;
    if ((fc1 & 0x03) == 0x03) len += 6;                // ToDS && FromDS
    bool qos = ((fc0 >> 4) & 0x08) != 0;               // subtype bit 3
    if (qos)                 len += 2;                 // QoS Ctl field
    if (qos && (fc1 & 0x80)) len += 4;                 // HT Control (Order)
    if (fc1 & 0x40)          len += 8;                 // CCMP header
    return len;
}

} // namespace

LanSniffer* LanSniffer::g_instance_ = nullptr;

LanSniffer::LanSniffer() = default;

LanSniffer::~LanSniffer() { stop(); }

int IRAM_ATTR LanSniffer::detectArpBodyOffset(const uint8_t* frame, size_t len) {
    if (frame == nullptr || len < 24) return -1;
    // Do NOT short-circuit on the FC Protected flag: the ESP32 WiFi driver
    // delivers the body HW-decrypted but leaves the FC byte (and the CCMP
    // header) intact. Confirmed 2026-12-03 on a WPA2 /24: sig at offset 34
    // (QoS Data + CCMP = 26 + 8), signature is 8 bytes of cleartext right
    // after the CCMP header. macHeaderLen() computes that offset from FC.
    int hlen = macHeaderLen(frame[0], frame[1]);
    if (hlen < 0) return -1;
    if (static_cast<size_t>(hlen) + 8 + 28 > len) return -1;  // need LLC/SNAP + full ARP
    if (std::memcmp(frame + hlen, kArpSnap, 8) != 0) return -1;
    return hlen;
}

void IRAM_ATTR LanSniffer::push(const LanSniffEntry& e) {
    uint32_t h    = head_.load(std::memory_order_relaxed);
    uint32_t next = (h + 1) % kCapacity;
    if (next == tail_.load(std::memory_order_acquire)) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ring_[h] = e;
    head_.store(next, std::memory_order_release);
    pushed_.fetch_add(1, std::memory_order_relaxed);
}

bool LanSniffer::pop(LanSniffEntry* out) {
    if (out == nullptr) return false;
    uint32_t t = tail_.load(std::memory_order_relaxed);
    if (t == head_.load(std::memory_order_acquire)) return false;
    *out = ring_[t];
    tail_.store((t + 1) % kCapacity, std::memory_order_release);
    return true;
}

bool LanSniffer::popArp(LanSniffArpEntry* out) {
    if (out == nullptr) return false;
    uint32_t t = tail_.load(std::memory_order_relaxed);
    if (t == head_.load(std::memory_order_acquire)) return false;
    // Peek without consuming: a non-kArp entry belongs to another consumer path.
    if (ring_[t].kind != LanSniffKind::kArp) return false;
    LanSniffEntry peek = ring_[t];
    tail_.store((t + 1) % kCapacity, std::memory_order_release);
    return extractArp(peek, out);
}

bool extractArp(const LanSniffEntry& in, LanSniffArpEntry* out) {
    if (out == nullptr || in.kind != LanSniffKind::kArp) return false;
    std::memcpy(out->reply_mac, in.sender_mac, 6);
    out->reply_ip_be = in.sender_ip_be;
    return true;
}

#ifdef ESP32

// Runs in the WiFi driver's task context. Fast-path only: ethertype classify,
// dispatch, memcpy payload, ring push. No logging, no allocation. ADR-0233.
void IRAM_ATTR LanSniffer::rxTrampoline(void* buf, wifi_promiscuous_pkt_type_t type) {
    if (type != WIFI_PKT_DATA) return;
    LanSniffer* self = g_instance_;
    if (self == nullptr) return;

    auto* pkt = static_cast<wifi_promiscuous_pkt_t*>(buf);
    int len = pkt->rx_ctrl.sig_len;
    if (len < 24 + 8) return;  // MAC header + minimum LLC/SNAP

    const uint8_t* p = pkt->payload;
    int hlen = macHeaderLen(p[0], p[1]);
    if (hlen < 0) return;
    if (static_cast<size_t>(hlen) + 8 > static_cast<size_t>(len)) return;

    // LLC/SNAP prefix check (DSAP/SSAP/UI + RFC-1042 OUI). Any 802.1h/other
    // encapsulation we do not handle.
    if (std::memcmp(p + hlen, kSnapPrefix, 6) != 0) return;
    uint16_t ethertype = be16(p + hlen + 6);

    // L2 source: 802.11 address 2 (transmitter). Address layout varies by
    // ToDS/FromDS, but address 2 is the TX MAC in every non-4-address data frame
    // we see on a STA interface, which is the right identity for "the host on
    // the LAN this frame came from".
    const uint8_t* src_mac = p + 10;

    const uint8_t* payload = p + hlen + 8;
    int payload_len = len - (hlen + 8);
    if (payload_len <= 0) return;

    if (ethertype == kEthertypeArp) {
        if (payload_len < 28) return;  // ARP body: HTYPE(2)+PTYPE(2)+HLEN+PLEN+OP(2)+SHA(6)+SPA(4)+THA(6)+TPA(4)
        uint16_t oper = be16(payload + 6);
        if (oper != kArpOpReply) return;
        if (payload[0] != 0x00 || payload[1] != 0x01) return;  // HTYPE = Ethernet
        if (payload[2] != 0x08 || payload[3] != 0x00) return;  // PTYPE = IPv4
        if (payload[4] != 6    || payload[5] != 4)    return;  // HLEN=6, PLEN=4

        LanSniffEntry e{};
        e.kind = LanSniffKind::kArp;
        std::memcpy(e.sender_mac, payload + 8, 6);     // ARP SHA
        std::memcpy(&e.sender_ip_be, payload + 14, 4); // ARP SPA (network order)
        e.payload_len = 0;
        self->push(e);
        return;
    }

    if (ethertype == kEthertypeIpv4) {
        if (payload_len < 20) return;  // minimum IPv4 header
        uint8_t ihl_bytes = (payload[0] & 0x0F) * 4;
        if (ihl_bytes < 20 || ihl_bytes > payload_len) return;
        if (payload[9] != kIpProtoUdp) return;

        const uint8_t* udp = payload + ihl_bytes;
        int udp_len = payload_len - ihl_bytes;
        if (udp_len < 8) return;  // minimum UDP header

        uint16_t dst_port = be16(udp + 2);
        LanSniffKind kind;
        if (!lookupUdpKind(dst_port, &kind)) return;

        const uint8_t* udp_payload = udp + 8;
        int udp_payload_len = udp_len - 8;
        if (udp_payload_len <= 0) return;

        LanSniffEntry e{};
        e.kind = kind;
        std::memcpy(e.sender_mac, src_mac, 6);
        std::memcpy(&e.sender_ip_be, payload + 12, 4);  // IPv4 src addr (network order)
        int copy_bytes = udp_payload_len > static_cast<int>(kLanSniffMaxPayload)
                           ? static_cast<int>(kLanSniffMaxPayload)
                           : udp_payload_len;
        std::memcpy(e.payload, udp_payload, copy_bytes);
        e.payload_len = static_cast<uint16_t>(copy_bytes);
        self->push(e);
        return;
    }

    // Any other ethertype: not dispatched. Silently drop.
}

bool LanSniffer::start() {
    if (active_.load()) return true;

    head_.store(0);
    tail_.store(0);
    dropped_.store(0);
    pushed_.store(0);
    g_instance_ = this;

    wifi_promiscuous_filter_t f{};
    f.filter_mask = WIFI_PROMIS_FILTER_MASK_DATA;
    esp_err_t rc = esp_wifi_set_promiscuous_filter(&f);
    if (rc != ESP_OK) {
        LOG_W("LAN_SNIFF", "set_promiscuous_filter failed: %d", static_cast<int>(rc));
        g_instance_ = nullptr;
        return false;
    }
    rc = esp_wifi_set_promiscuous(true);
    if (rc != ESP_OK) {
        LOG_W("LAN_SNIFF", "set_promiscuous(true) failed: %d", static_cast<int>(rc));
        g_instance_ = nullptr;
        return false;
    }
    rc = esp_wifi_set_promiscuous_rx_cb(&LanSniffer::rxTrampoline);
    if (rc != ESP_OK) {
        LOG_W("LAN_SNIFF", "set_rx_cb failed: %d", static_cast<int>(rc));
        esp_wifi_set_promiscuous(false);
        g_instance_ = nullptr;
        return false;
    }

    active_.store(true);
    return true;
}

void LanSniffer::stop() {
    if (!active_.load()) return;
    // Fail-loud on teardown: a driver error here leaves the radio in promiscuous
    // mode or the cb still registered while we flip active_=false, which would
    // mask a real bug behind the next start()'s misleading error. We cannot
    // meaningfully retry during shutdown, but the log line is the only trail.
    //
    // ESP_ERR_WIFI_NOT_INIT is treated as a benign no-op (slice-0215): the only
    // path that triggers it is an upstream WiFi deinit tearing the radio down
    // before our hide() runs (observed on the second LAN recon session of a
    // boot). The cb pointer and promiscuous bit have no state to clear on a
    // dead driver. Any other failure code still logs LOG_W so a real teardown
    // bug stays visible.
    esp_err_t rc_cb = esp_wifi_set_promiscuous_rx_cb(nullptr);
    if (rc_cb == ESP_ERR_WIFI_NOT_INIT) {
        LOG_D("LAN_SNIFF", "stop: set_rx_cb(nullptr) on deinit'd driver (benign)");
    } else if (rc_cb != ESP_OK) {
        LOG_W("LAN_SNIFF", "stop: set_rx_cb(nullptr) failed: %d", static_cast<int>(rc_cb));
    }
    esp_err_t rc_pr = esp_wifi_set_promiscuous(false);
    if (rc_pr == ESP_ERR_WIFI_NOT_INIT) {
        LOG_D("LAN_SNIFF", "stop: set_promiscuous(false) on deinit'd driver (benign)");
    } else if (rc_pr != ESP_OK) {
        LOG_W("LAN_SNIFF", "stop: set_promiscuous(false) failed: %d", static_cast<int>(rc_pr));
    }
    uint32_t d = dropped_.load();
    if (d > 0) {
        LOG_W("LAN_SNIFF", "dropped %u frames (ring overflow)", static_cast<unsigned>(d));
    }
    g_instance_ = nullptr;
    active_.store(false);
}

#else   // native build: no WiFi driver, promiscuous is a no-op

bool LanSniffer::start() {
    if (active_.load()) return true;
    head_.store(0);
    tail_.store(0);
    dropped_.store(0);
    pushed_.store(0);
    g_instance_ = this;
    active_.store(true);
    return true;
}

void LanSniffer::stop() {
    if (!active_.load()) return;
    g_instance_ = nullptr;
    active_.store(false);
}

bool LanSniffer::testPush(const LanSniffEntry& e) {
    uint32_t h    = head_.load(std::memory_order_relaxed);
    uint32_t next = (h + 1) % kCapacity;
    if (next == tail_.load(std::memory_order_acquire)) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    ring_[h] = e;
    head_.store(next, std::memory_order_release);
    pushed_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool LanSniffer::testPush(const LanSniffArpEntry& arp) {
    LanSniffEntry e{};
    e.kind = LanSniffKind::kArp;
    std::memcpy(e.sender_mac, arp.reply_mac, 6);
    e.sender_ip_be = arp.reply_ip_be;
    e.payload_len = 0;
    return testPush(e);
}

void LanSniffer::rxTrampoline(void*, int) {}  // unused on native

#endif

} // namespace adversary
