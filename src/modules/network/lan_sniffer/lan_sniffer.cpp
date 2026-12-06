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

/// LLC/SNAP + ARP ethertype signature: AA AA 03 00 00 00 08 06.
/// First 3 bytes are the 802.2 LLC (DSAP 0xAA, SSAP 0xAA, control 0x03 = UI),
/// next 3 bytes are the SNAP OUI (00 00 00 = RFC 1042 / ethernet pass-through),
/// final 2 bytes are the ethertype (0x0806 = ARP).
constexpr uint8_t kArpSnap[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x06 };

/// ARP OPER=reply at frame[sig_at + 8 + 6/7] (16-bit big-endian field).
constexpr uint16_t kArpOpReply = 0x0002;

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

void IRAM_ATTR LanSniffer::push(const LanSniffArpEntry& e) {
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

bool LanSniffer::pop(LanSniffArpEntry* out) {
    if (out == nullptr) return false;
    uint32_t t = tail_.load(std::memory_order_relaxed);
    if (t == head_.load(std::memory_order_acquire)) return false;
    *out = ring_[t];
    tail_.store((t + 1) % kCapacity, std::memory_order_release);
    return true;
}

#ifdef ESP32

// Runs in the WiFi driver's task context. Fast-path only: signature check,
// op filter, field extraction, ring push. No logging, no allocation.
void IRAM_ATTR LanSniffer::rxTrampoline(void* buf, wifi_promiscuous_pkt_type_t type) {
    if (type != WIFI_PKT_DATA) return;
    LanSniffer* self = g_instance_;
    if (self == nullptr) return;

    auto* pkt = static_cast<wifi_promiscuous_pkt_t*>(buf);
    int len = pkt->rx_ctrl.sig_len;
    if (len < 24 + 8 + 28) return;

    const uint8_t* p = pkt->payload;
    int sig_at = detectArpBodyOffset(p, static_cast<size_t>(len));
    if (sig_at < 0) return;

    // ARP header starts at sig_at + 8. OPER is 2B big-endian at offset +6/+7.
    const uint8_t* arp = p + sig_at + 8;
    uint16_t oper = (static_cast<uint16_t>(arp[6]) << 8) | arp[7];
    if (oper != kArpOpReply) return;

    // Belt-and-braces: confirm the ARP magic matches IPv4-over-Ethernet. Guards
    // against a stray LLC/SNAP + 0x0806 match in an oddly-framed non-ARP body.
    if (arp[0] != 0x00 || arp[1] != 0x01) return;       // HTYPE = 1
    if (arp[2] != 0x08 || arp[3] != 0x00) return;       // PTYPE = IPv4
    if (arp[4] != 6    || arp[5] != 4)    return;       // HLEN, PLEN

    LanSniffArpEntry e{};
    std::memcpy(e.reply_mac, arp + 8, 6);               // SHA
    std::memcpy(&e.reply_ip_be, arp + 14, 4);           // SPA, network order on the wire
    self->push(e);
}

bool LanSniffer::start() {
    if (active_.load()) return true;

    head_.store(0);
    tail_.store(0);
    dropped_.store(0);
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
    g_instance_ = this;
    active_.store(true);
    return true;
}

void LanSniffer::stop() {
    if (!active_.load()) return;
    g_instance_ = nullptr;
    active_.store(false);
}

bool LanSniffer::testPush(const LanSniffArpEntry& e) {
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

void LanSniffer::rxTrampoline(void*, int) {}  // unused on native

#endif

} // namespace adversary
