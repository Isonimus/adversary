/**
 * @file lan_recon_engine.cpp
 * @brief ARP sweep + bounded TCP probes over an already-joined STA
 *        (slice-0178 structure, slice-0186 promiscuous sweep path).
 */

#include "lan_recon_engine.h"

#include "lan_probe.h"
#include "../lan_sniffer/lan_sniffer_parsers.h"
#include "utils/oui_lookup.h"
#include "core/event_bus.h"
#include "core/event_data.h"

#include <cstring>

#ifdef ESP32
#include <Arduino.h>
#include <esp_wifi.h>
#include <lwip/ip_addr.h>
#include <lwip/etharp.h>
#include <lwip/netif.h>
#include "utils/log.h"
#endif

namespace adversary {

namespace {
constexpr uint32_t ARP_REPLY_TIMEOUT_MS = 150;
constexpr uint32_t PROBE_INTER_PORT_DELAY_MS = 5;

// Task-sizing constants. 6 KB stack because the worker nests a 1 KB misses[] buffer with
// lwIP socket call frames (connect/select/getsockopt) from netTcpOpen/netHttpGet; 4 KB
// was flagged as tight by the adversarial pass. stop() spins for kStopBudgetMs then gives
// up, so every cancel path must bound its latency under that number.
constexpr uint32_t kLanReconTaskStackBytes = 6144;
constexpr uint32_t kStopBudgetMs           = 1500;

struct ProbePort { uint16_t port; LanProbedPort tag; bool http; };
constexpr ProbePort kProbePorts[] = {
    { 22,    LAN_PORT_SSH,          false },
    { 23,    LAN_PORT_TELNET,       false },
    { 80,    LAN_PORT_HTTP,         true  },
    { 443,   LAN_PORT_HTTPS,        false },  // banner grab over TLS is out of scope for Phase 1
    { 445,   LAN_PORT_SMB,          false },
    { 3389,  LAN_PORT_RDP,          false },
    { 8080,  LAN_PORT_HTTP_ALT,     true  },
    { 62078, LAN_PORT_LOCKDOWN,     false },  // iOS lockdownd (slice-0180)
    { 9100,  LAN_PORT_PRINTER_RAW,  false },  // JetDirect raw print (slice-0180)
    { 554,   LAN_PORT_RTSP,         false },  // IP camera RTSP (slice-0183)
    { 5900,  LAN_PORT_VNC,          false },  // VNC remote-control (slice-0183)
};

// A single-port cancel latency (one iteration of the probe loop) must fit inside the
// stop() budget so stop() returning does not race with a still-running worker that
// g_engine.reset() would then free. The banner path is TCP connect + one HTTP select;
// the SSDP follow-up is TCP connect + the drain loop capped at LAN_HTTP_TOTAL_CAP_MS
// (slice-0201). Both cases fit within kStopBudgetMs with margin.
static_assert(LAN_PROBE_TCP_TIMEOUT_MS + LAN_PROBE_HTTP_TIMEOUT_MS < kStopBudgetMs,
              "per-port banner probe latency can exceed stop() cancel budget: raise "
              "kStopBudgetMs or lower the probe timeouts");
static_assert(LAN_PROBE_TCP_TIMEOUT_MS + LAN_HTTP_TOTAL_CAP_MS < kStopBudgetMs,
              "SSDP follow-up HTTP drain cap can exceed stop() cancel budget: raise "
              "kStopBudgetMs or lower LAN_HTTP_TOTAL_CAP_MS");

// slice-0182 adds an SSDP follow-up HTTP GET on the LOCATION URL. Worst-case cancel
// latency on that path is one TCP connect + one HTTP recv (we check cancel_probe_ at
// the start of the follow-up, so a prior UDP timeout does not stack). Same bound as
// the per-port TCP iteration already asserted above; no new invariant required.

// slice-0234 amendment (parser hygiene): guards applied to every parsed name before it
// lands in h.name. mDNS service instances (Sonos, Spotify Connect, Google Cast) often use
// a bare UUID as the instance label; SSDP USN carries `uuid:...`. Match the standard
// 8-4-4-4-12 hex pattern and treat the h.name[24] truncation case (8-4-4-4 = 23 chars)
// identically: if the first 19 chars look like `xxxxxxxx-xxxx-xxxx-`, it is a UUID.
bool isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
bool looksLikeUuidPrefix(const char* s) {
    if (s == nullptr) return false;
    if (std::strlen(s) < 19) return false;
    for (int i = 0; i < 8;  ++i) if (!isHexDigit(s[i])) return false;
    if (s[8] != '-') return false;
    for (int i = 9; i < 13; ++i) if (!isHexDigit(s[i])) return false;
    if (s[13] != '-') return false;
    for (int i = 14; i < 18; ++i) if (!isHexDigit(s[i])) return false;
    if (s[18] != '-') return false;
    return true;
}
/// slice-0242: AirPlay / Chromecast per-device instance ids land as
/// `<>=8 hex>-<>=8 hex>` with no further dashes or dots (field-observed
/// 2026-12-10: `00008150-00474503C99`). `looksLikeUuidPrefix` requires the
/// full 8-4-4-dash structure and misses these. This predicate closes the gap
/// without re-matching the UUID shape (so the two remain independent). A
/// trailing `.local` on a legitimate hostname fails the tight tail check and
/// is kept; broaden only if a dotted variant is field-observed (rule of
/// three).
bool looksLikeHexInstanceId(const char* s) {
    if (s == nullptr) return false;
    size_t i = 0;
    while (s[i] != '\0' && isHexDigit(s[i])) ++i;
    if (i < 8) return false;
    if (s[i] != '-') return false;
    size_t j = i + 1;
    while (s[j] != '\0' && isHexDigit(s[j])) ++j;
    if (j - (i + 1) < 8) return false;
    if (s[j] != '\0') return false;
    return true;
}
/// A decoded DNS label of pure digits ("192") is almost always a reverse-DNS
/// or IP-literal leak, never a hostname. Reject the whole name when the first
/// label (up to the first '.') is all digits.
bool firstLabelIsAllDigits(const char* s) {
    if (s == nullptr || s[0] == '\0') return false;
    for (const char* p = s; *p != '\0' && *p != '.'; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}
/// slice-0236 round-3: Android Nearby Share and other opportunistic-presence
/// mDNS instances publish labels like `nearby-presence-nsd-820` on every
/// scan. These are per-session service instance ids, not host names; the
/// trailing digits are an ephemeral session nonce and `-nsd-` marks the
/// NsdManager-published class. Reject any label that contains either
/// marker outright.
bool looksLikeServiceInstanceLabel(const char* s) {
    if (s == nullptr || s[0] == '\0') return false;
    if (std::strstr(s, "nearby-presence") != nullptr) return true;
    if (std::strstr(s, "-nsd-") != nullptr) return true;
    return false;
}
} // namespace

LanReconEngine::HostsLock::HostsLock(LanReconEngine* engine) : engine_(engine) {
#ifdef ESP32
    if (engine_ && engine_->hosts_mutex_) {
        xSemaphoreTake(engine_->hosts_mutex_, portMAX_DELAY);
    }
#else
    (void)engine_;
#endif
}

LanReconEngine::HostsLock::~HostsLock() {
#ifdef ESP32
    if (engine_ && engine_->hosts_mutex_) {
        xSemaphoreGive(engine_->hosts_mutex_);
    }
#endif
}

LanReconEngine::LanReconEngine()
    : hosts_(),
      sniffer_(),
      ssid_{0},
      self_mac_{0},
      ap_bssid_{0},
      self_ip_(0),
      gateway_ip_(0),
      netmask_(0),
      swept_(0),
      sweep_total_(0),
      sat_dropped_(0),
      cancel_(false),
      cancel_probe_(false),
      probe_request_tcp_(-1),
      probe_request_udp_(-1),
      running_(false),
      leaked_(false),
      state_(LanReconState::IDLE)
#ifdef ESP32
      , task_(nullptr), hosts_mutex_(nullptr)
#endif
{
#ifdef ESP32
    hosts_mutex_ = xSemaphoreCreateMutex();
#endif
}

LanReconEngine::~LanReconEngine() {
    stop();
#ifdef ESP32
    if (leaked_.load()) {
        // Worker was still running when stop()'s budget expired. Deleting
        // hosts_mutex_ now races with probeHostAt's HostsLock → FreeRTOS
        // aborts on a destroyed-mutex take. Leak the mutex deliberately;
        // the LOG_E in stop() is the audit trail (slice-0201, A3).
        LOG_E("LANENG", "~LanReconEngine: leaking hosts_mutex_ (task still running)");
        return;
    }
    if (hosts_mutex_) {
        vSemaphoreDelete(hosts_mutex_);
        hosts_mutex_ = nullptr;
    }
#endif
}

bool LanReconEngine::start(const char* ssid, uint32_t self_ip_be, uint32_t gateway_ip_be,
                           uint32_t netmask_be) {
    if (running_.load()) {
#ifdef ESP32
        LOG_W("LANENG", "start refused: already running");
#endif
        return false;
    }
    hosts_.clear();
    cancel_.store(false);
    cancel_probe_.store(false);
    probe_request_tcp_.store(-1);
    probe_request_udp_.store(-1);
    swept_ = 0;
    sweep_total_ = 0;
    sat_dropped_ = 0;
    self_ip_    = self_ip_be;
    gateway_ip_ = gateway_ip_be;
    netmask_    = netmask_be;
    strncpy(ssid_, ssid ? ssid : "", sizeof(ssid_) - 1);
    ssid_[sizeof(ssid_) - 1] = '\0';

#ifdef ESP32
    if (esp_wifi_get_mac(WIFI_IF_STA, self_mac_) != ESP_OK) {
        LOG_W("LANENG", "start: esp_wifi_get_mac failed");
        return false;
    }
    // slice-0243: cache our connected AP's BSSID to refuse non-DHCP passive
    // frames whose 802.11 addr2 is the gateway BSSID (bridged wired client
    // with sender_ip == 0 that would otherwise paint the gateway row).
    std::memset(ap_bssid_, 0, sizeof(ap_bssid_));
    wifi_ap_record_t ap_info{};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        std::memcpy(ap_bssid_, ap_info.bssid, 6);
    }
    // slice-0186: promiscuous sniffer runs for the engine's lifetime so hosts that
    // announce themselves after the sweep (gratuitous ARP, delayed replies) land in
    // the table without a re-sweep. Fail loud if the driver refuses promiscuous mode:
    // the sweep cannot see replies without it.
    if (!sniffer_.start()) {
        LOG_W("LANENG", "start: sniffer_.start() failed");
        return false;
    }

    state_.store(LanReconState::SWEEPING);
    running_.store(true);
    BaseType_t rc = xTaskCreatePinnedToCore(
        taskTrampoline, "LanRecon", kLanReconTaskStackBytes, this,
        /*priority*/ 1, &task_, /*core*/ 0);
    if (rc != pdPASS) {
        LOG_W("LANENG", "start: xTaskCreate failed: %d", (int)rc);
        sniffer_.stop();
        running_.store(false);
        state_.store(LanReconState::IDLE);
        return false;
    }
    return true;
#else
    (void)self_ip_be; (void)gateway_ip_be; (void)netmask_be;
    return false;
#endif
}

void LanReconEngine::stop() {
    cancel_.store(true);
    // Also kick the per-host probe cancel: the worker checks this between ports, so a
    // probe in flight exits on the next port boundary (<= 1 iteration of the probe loop,
    // bounded by the static_assert above). Without this, stop()'s kStopBudgetMs timer can
    // expire while probeHostAt is still waiting on a slow socket, and the subsequent
    // g_engine.reset() frees the task's object from under it (adversarial pass A#1).
    cancel_probe_.store(true);
#ifdef ESP32
    uint32_t t0 = millis();
    while (running_.load() && (millis() - t0) < kStopBudgetMs) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (running_.load()) {
        // Worker did not exit within budget. Something downstream (a slow-drip
        // peer in netHttpGetBody, a wedged socket) is holding the probe loop.
        // Flag the destructor to leak hosts_mutex_ rather than delete it from
        // under the still-running task (slice-0201 / release-blocker A3).
        leaked_.store(true);
        LOG_E("LANENG", "stop: budget expired, task still running (leaking)");
    }
    sniffer_.stop();
    task_ = nullptr;
#endif
}

#ifdef ESP32

void LanReconEngine::taskTrampoline(void* arg) {
    static_cast<LanReconEngine*>(arg)->runTask();
    vTaskDelete(nullptr);
}

void LanReconEngine::runTask() {
    sweepArp();

    // Gateway-only auto-probe (slice-0179): the one host that is almost always worth
    // probing on first glance. TCP-only on sweep complete; the operator picks UDP from
    // the action menu if they want it.
    if (!cancel_.load()) {
        for (size_t i = 0; i < hosts_.size(); ++i) {
            if (hosts_.hasFlag(static_cast<int>(i), LAN_HOST_FLAG_GATEWAY)) {
                probe_request_tcp_.store(static_cast<int>(i));
                break;
            }
        }
    }

    state_.store(cancel_.load() ? LanReconState::CANCELLED : LanReconState::DONE);

    // Idle request-wait loop: the worker lives until stop() so operator-triggered probes
    // can run on this same task. TCP slot is drained first (ordering by convenience:
    // the gateway auto-probe and most manual Inspect flows are TCP, so the typical
    // case finishes with no UDP wait).
    while (!cancel_.load()) {
        int idx = probe_request_tcp_.exchange(-1);
        LanProbeScope scope = LanProbeScope::TCP;
        if (idx < 0) {
            idx = probe_request_udp_.exchange(-1);
            scope = LanProbeScope::UDP;
        }
        if (idx >= 0 && static_cast<size_t>(idx) < hosts_.size()) {
            state_.store(LanReconState::PROBING);
            cancel_probe_.store(false);
            probeHostAt(idx, scope);
            state_.store(LanReconState::DONE);
        } else {
            // slice-0234 amendment (adversarial-pass finding #1): drain the sniffer
            // ring every idle tick so passive dispatch keeps feeding ingestDispatched
            // for the engine's lifetime, not only during the ~2 s sweep window. Without
            // this the 32-slot ring overflows within seconds on any live LAN and the
            // DHCP/mDNS/SSDP/NBNS enrichment never fires outside the sweep.
            drainSnifferOnce();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    state_.store(LanReconState::CANCELLED);
    running_.store(false);
}

namespace {
constexpr uint32_t ARP_INTER_TX_DELAY_MS = 2;     // pace the broadcasts so the TX queue breathes
constexpr uint32_t ARP_SWEEP_DRAIN_MS    = 1500;  // final window for straggling replies
constexpr uint32_t ARP_RETRY_DRAIN_MS    = 1000;  // retry window after re-firing unseen IPs
/// Drain + yield every N TX during the sweep fan-out and retry pass. 8 keeps ring
/// occupancy well under its 64-entry cap at the measured ~50 replies/s peak and still
/// gives the WiFi TX queue room to breathe between bursts. Must be a power of two so
/// the hot-path check stays a mask, not a modulo.
constexpr uint32_t ARP_TX_DRAIN_EVERY    = 8;
static_assert((ARP_TX_DRAIN_EVERY & (ARP_TX_DRAIN_EVERY - 1)) == 0,
              "ARP_TX_DRAIN_EVERY must be a power of two (used as a bit mask below)");
} // namespace

void LanReconEngine::sendArpRequest(void* netif_handle, uint32_t target_be) {
    auto* nif = static_cast<struct netif*>(netif_handle);
    ip4_addr_t tgt;
    tgt.addr = target_be;
    etharp_request(nif, &tgt);
}

void LanReconEngine::ingestArpReply(const LanSniffArpEntry& reply) {
    // Drop our own echoed broadcasts: we send with self_mac_ as the sender, and the
    // sniffer sees those on the air too. parseArpReply has already filtered to OPER=reply,
    // but a reply with our own MAC would be a device impersonating us (rare but possible).
    if (memcmp(reply.reply_mac, self_mac_, 6) == 0) return;
    if (reply.reply_ip_be == self_ip_) return;

    bool inserted   = false;
    bool backfilled = false;  // slice-0237: row existed (IP-seed or MAC-bound), now dedup'd
    int  res_index  = -1;
    {
        HostsLock lock(this);
        // Backfill path: an IP-seeded row (from a bridged DHCP/mDNS/SSDP/NBNS frame)
        // exists with a zeroed MAC, or (slice-0237) a MAC-bound row and an IP-seed
        // row for the same host both exist and get merged. Either way, the host
        // was already DISCOVERED by its earlier codepath; emit UPDATED here.
        int backfill = hosts_.backfillMacByIp(reply.reply_mac, reply.reply_ip_be, millis());
        if (backfill >= 0) {
            res_index  = backfill;
            backfilled = true;
        } else {
            auto res = hosts_.upsertArp(reply.reply_mac, reply.reply_ip_be, millis());
            res_index = res.index;
            inserted  = res.inserted;
        }
        // slice-0205 / C2: table-full saturation on a new MAC. res.index == -1
        // only on {full && MAC not already present}; existing-MAC refresh at
        // capacity still returns its slot index with inserted=false. Count the
        // true drops so the footer can surface them.
        if (res_index < 0 && !inserted) ++sat_dropped_;
        // slice-0234 amendment (parser hygiene): gateway_ip_ == 0 means we
        // never learned the gateway from the STA. An ARP reply with
        // reply_ip_be == 0 (ARP probe / ACD per RFC 5227) would otherwise
        // falsely flag that row as the gateway when both sides compare 0 == 0.
        if (res_index >= 0 && gateway_ip_ != 0 && reply.reply_ip_be == gateway_ip_) {
            hosts_.setFlag(res_index, LAN_HOST_FLAG_GATEWAY, true);
        }
        // slice-0184: OUI vendor tag on first-insert. slice-0237 extends to the
        // backfill path: a row that just learned its real MAC also wants OUI if
        // it is still empty. Miss leaves the vendor field empty; the UI omits
        // that line.
        if (res_index >= 0 && (inserted || backfilled) &&
            hosts_.at(static_cast<size_t>(res_index)).vendor_tag[0] == '\0') {
            char vendor[12];
            if (lookupOui(reply.reply_mac, vendor, sizeof(vendor))) {
                hosts_.setVendor(res_index, vendor);
            }
        }
    }
    if (inserted || backfilled) {
        EventData ev(inserted ? EventType::LAN_HOST_DISCOVERED
                              : EventType::LAN_HOST_UPDATED);
        strncpy(ev.payload.lanHost.ssid, ssid_, sizeof(ev.payload.lanHost.ssid) - 1);
        ev.payload.lanHost.ssid[sizeof(ev.payload.lanHost.ssid) - 1] = '\0';
        memcpy(ev.payload.lanHost.mac, reply.reply_mac, 6);
        ev.payload.lanHost.ip         = reply.reply_ip_be;
        ev.payload.lanHost.ports_mask = 0;
        ev.payload.lanHost.banner[0]  = '\0';
        if (!EventBus::getInstance().queue(ev)) {
            LOG_W("LANENG", "event queue full, dropped LAN_HOST event");
        }
    }
}

void LanReconEngine::drainSnifferOnce() {
    LanSniffEntry e;
    while (sniffer_.pop(&e)) ingestSniffEntry(e);
    // slice-0235: flush any IP-seeded rows produced this pass. netif_default is
    // null before Wi-Fi is up; the flush is a no-op in that window.
    flushBackfillArpQueue(netif_default);
}

void LanReconEngine::drainSnifferWindow(uint32_t window_ms) {
    uint32_t t0 = millis();
    while ((millis() - t0) < window_ms && !cancel_.load()) {
        LanSniffEntry e;
        if (sniffer_.pop(&e)) {
            ingestSniffEntry(e);
        } else {
            // slice-0235: flush before the sleep so the ARP request goes out
            // during the reply window, not after it closes.
            flushBackfillArpQueue(netif_default);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    // slice-0235 amendment (adversarial-pass finding #10): skip the final flush
    // on cancel. stop() runs during WiFi teardown; netif_default may be racing
    // its own dismantle. The queue drains naturally on the next session's start.
    if (!cancel_.load()) {
        flushBackfillArpQueue(netif_default);
    }
}

void LanReconEngine::queueBackfillArp(uint32_t ip_be) {
    if (ip_be == 0) return;
    uint8_t next = static_cast<uint8_t>((backfill_arp_head_ + 1) % kBackfillArpQueueCap);
    if (next == backfill_arp_tail_) return;  // drop on full
    backfill_arp_queue_[backfill_arp_head_] = ip_be;
    backfill_arp_head_ = next;
}

void LanReconEngine::flushBackfillArpQueue(void* netif_handle) {
    if (!netif_handle) return;
    while (backfill_arp_tail_ != backfill_arp_head_) {
        uint32_t ip_be = backfill_arp_queue_[backfill_arp_tail_];
        backfill_arp_tail_ = static_cast<uint8_t>(
            (backfill_arp_tail_ + 1) % kBackfillArpQueueCap);
        sendArpRequest(netif_handle, ip_be);
    }
}

void LanReconEngine::ingestSniffEntry(const LanSniffEntry& entry) {
    if (entry.kind == LanSniffKind::kArp) {
        LanSniffArpEntry arp;
        if (extractArp(entry, &arp)) ingestArpReply(arp);
        return;
    }
    ingestDispatched(entry);
}

void LanReconEngine::ingestDispatched(const LanSniffEntry& entry) {
    // Drop frames from our own station. We never want to ingest ourselves.
    if (memcmp(entry.sender_mac, self_mac_, 6) == 0) return;
    if (entry.sender_ip_be != 0 && entry.sender_ip_be == self_ip_) return;

    // slice-0234 amendment (adversarial-pass finding #3): parse into stack-locals first,
    // OUTSIDE the hosts lock. The parsers walk entry.payload only (stack memory, no table
    // access), and the lock is only needed to commit the extracted fields. Keeps the UI
    // task on core 1 from stalling on a deep mDNS pointer chase.
    bool have_name     = false;
    bool have_banner   = false;
    // slice-0240: SRV-inferred port bits to OR into the host's `ports_mask`
    // at commit. Populated only by the mDNS/LLMNR branch; zero otherwise.
    uint32_t parsed_srv_ports_mask = 0;
    // slice-0239: TXT `md`/`model` is more authoritative than the
    // service-type placeholder that currently lands in banner from mDNS PTR,
    // so when it fires we allow it to overwrite a banner that is currently a
    // service-type (`_svc._tcp.local`). The flag propagates to the commit site;
    // other sources (SSDP, DHCP vendor class) do not set it.
    bool force_banner_overwrite_when_service_type = false;
    char parsed_name[64];
    char parsed_banner[64];
    bool have_server_ip = false;
    uint32_t parsed_server_ip_be = 0;
    parsed_name[0]   = '\0';
    parsed_banner[0] = '\0';
    // slice-0236: authoritative (MAC, IP) from BOOTP CHADDR + yiaddr.
    // Populated only by the DHCP branch when both fields pass the parser's
    // htype/hlen gate. When set, the commit path binds by (chaddr, yiaddr)
    // instead of the IP-keyed zero-MAC seed, skipping one ARP round-trip
    // per DHCP-leased host.
    bool have_chaddr_bind = false;
    uint8_t chaddr_bind[6] = {0};
    uint32_t yiaddr_bind_be = 0;
    // slice-0236 round-3: set when a client-sent DHCP frame carries CHADDR
    // but no yiaddr (DISCOVER/REQUEST). We refuse to commit anything for
    // these frames: the 802.11 addr2 is the gateway BSSID on a bridged
    // wired client, so any MAC-keyed fallback would paint the gateway row.
    // The matching OFFER/ACK carries yiaddr and lands on have_chaddr_bind.
    bool drop_commit = false;

    switch (entry.kind) {
        case LanSniffKind::kDhcp: {
            DhcpParseResult r;
            if (parseDhcp(entry.payload, entry.payload_len, &r)) {
                if (r.has_chaddr && r.has_yiaddr) {
                    // slice-0236: CHADDR is the client MAC and yiaddr is the IP the
                    // server is assigning. Authoritative on OFFER/ACK where the
                    // sender IP is the gateway's. Hostname + vendor class may be
                    // trusted here because the row is keyed on the client, not on
                    // the sender.
                    have_chaddr_bind = true;
                    std::memcpy(chaddr_bind, r.chaddr, 6);
                    yiaddr_bind_be = r.yiaddr_be;
                    if (r.has_hostname) {
                        strncpy(parsed_name, r.host_name, sizeof(parsed_name) - 1);
                        parsed_name[sizeof(parsed_name) - 1] = '\0';
                        have_name = true;
                    }
                    if (r.has_vendor_class) {
                        strncpy(parsed_banner, r.vendor_class, sizeof(parsed_banner) - 1);
                        parsed_banner[sizeof(parsed_banner) - 1] = '\0';
                        have_banner = true;
                    }
                } else if (r.has_chaddr) {
                    // slice-0236 round-3: client-sent DHCP with CHADDR but no
                    // yiaddr (DISCOVER/REQUEST). Round-2 created a MAC-only row
                    // with event_ip=0 here, which left an orphan at 0.0.0.0 and
                    // a duplicate at the real IP once OFFER/ACK's
                    // backfillMacByIp filled a different (IP-seeded) row. Drop
                    // the parse on the floor and refuse the MAC-keyed fallback:
                    // on a bridged wired client, entry.sender_mac is the
                    // gateway BSSID, and painting any field there repeats the
                    // Sergio-PC bug. The OFFER/ACK that follows carries yiaddr
                    // and lands on the have_chaddr_bind path above.
                    bool from_client = (r.message_type == 1 || r.message_type == 3 ||
                                        r.message_type == 4 || r.message_type == 7 ||
                                        r.message_type == 8);
                    if (from_client) drop_commit = true;
                } else {
                    // slice-0234 amendment (parser hygiene): fallback for messages
                    // that do not pass the CHADDR trust check (htype != 1, relayed
                    // with sentinel bytes). DHCP server-sent messages (OFFER=2,
                    // ACK=5, NAK=6) have sender_ip == server_ip, so the client's
                    // Option 12 hostname echoed back in the ACK would paint onto
                    // the gateway row. Keep the client-only gate here.
                    bool from_client = (r.message_type == 1 || r.message_type == 3 ||
                                        r.message_type == 4 || r.message_type == 7 ||
                                        r.message_type == 8);
                    if (from_client && r.has_hostname) {
                        strncpy(parsed_name, r.host_name, sizeof(parsed_name) - 1);
                        parsed_name[sizeof(parsed_name) - 1] = '\0';
                        have_name = true;
                    }
                    if (from_client && r.has_vendor_class) {
                        strncpy(parsed_banner, r.vendor_class, sizeof(parsed_banner) - 1);
                        parsed_banner[sizeof(parsed_banner) - 1] = '\0';
                        have_banner = true;
                    }
                }
                // slice-0243: a sniffed DHCP Server Identifier is only
                // authoritative on an ACK whose yiaddr matches our own
                // station IP (the server that just bound us). A rogue
                // OFFER on the segment would otherwise seed gateway_ip_
                // with the rogue IP, and ARP replies would then tag the
                // wrong row as GATEWAY.
                constexpr uint8_t kDhcpMsgtypeAck = 5;
                if (r.has_server_ip && r.message_type == kDhcpMsgtypeAck &&
                    r.has_yiaddr && r.yiaddr_be == self_ip_) {
                    have_server_ip = true;
                    parsed_server_ip_be = r.server_ip_be;
                }
            }
            break;
        }
        case LanSniffKind::kMdns:
        case LanSniffKind::kLlmnr: {
            DnsWireParseResult r;
            if (parseDnsWire(entry.payload, entry.payload_len, &r)) {
                if (r.has_host_name) {
                    strncpy(parsed_name, r.host_name, sizeof(parsed_name) - 1);
                    parsed_name[sizeof(parsed_name) - 1] = '\0';
                    have_name = true;
                }
                if (r.has_service_type) {
                    strncpy(parsed_banner, r.service_type, sizeof(parsed_banner) - 1);
                    parsed_banner[sizeof(parsed_banner) - 1] = '\0';
                    have_banner = true;
                }
                // slice-0239: TXT friendly-name overrides the PTR-decoded
                // service-instance label when the latter would be rejected by
                // the sanity filter anyway (UUID-like, numeric, nsd-shaped).
                // Otherwise it fills an empty name slot.
                if (r.has_txt_friendly) {
                    if (!have_name ||
                        looksLikeUuidPrefix(parsed_name) ||
                        looksLikeHexInstanceId(parsed_name) ||
                        firstLabelIsAllDigits(parsed_name) ||
                        looksLikeServiceInstanceLabel(parsed_name)) {
                        strncpy(parsed_name, r.txt_friendly, sizeof(parsed_name) - 1);
                        parsed_name[sizeof(parsed_name) - 1] = '\0';
                        have_name = true;
                    }
                }
                // slice-0239: TXT model identifier is more authoritative than
                // the service-type placeholder; write to parsed_banner and
                // flag the commit site to allow overwriting a prior
                // service-type-shaped banner.
                if (r.has_txt_model) {
                    strncpy(parsed_banner, r.txt_model, sizeof(parsed_banner) - 1);
                    parsed_banner[sizeof(parsed_banner) - 1] = '\0';
                    have_banner = true;
                    force_banner_overwrite_when_service_type = true;
                }
                // slice-0240: SRV-inferred port bits ride along; commit ORs
                // them into the row's ports_mask.
                parsed_srv_ports_mask = r.srv_ports_mask;
            }
            break;
        }
        case LanSniffKind::kSsdp: {
            SsdpParseResult r;
            if (parseSsdp(entry.payload, entry.payload_len, &r)) {
                const char* best = r.has_server     ? r.server
                                 : r.has_user_agent ? r.user_agent
                                                     : "";
                if (best[0] != '\0') {
                    strncpy(parsed_banner, best, sizeof(parsed_banner) - 1);
                    parsed_banner[sizeof(parsed_banner) - 1] = '\0';
                    have_banner = true;
                }
            }
            break;
        }
        case LanSniffKind::kNbns: {
            NbnsParseResult r;
            if (parseNbns(entry.payload, entry.payload_len, &r) && r.has_name) {
                // slice-0234 amendment (parser hygiene): drop NetBIOS group names.
                // Suffixes 0x1B (domain master), 0x1C (domain group), 0x1D (master
                // browser), 0x1E (browser election) are always group-scoped.
                // Suffix 0x00 is ambiguous between a workstation (unique) and a
                // workgroup (group); the NB_FLAGS G bit parsed by parseNbns is the
                // only reliable discriminator, which is why `r.is_group` exists.
                bool suffix_group_only = (r.suffix == 0x1B || r.suffix == 0x1C ||
                                          r.suffix == 0x1D || r.suffix == 0x1E);
                // slice-0242: `__MSBROWSE__<01>` is the 15-char magic
                // registration used in NetBIOS master-browser elections, not
                // a real host. Some stacks register it unique (G bit off) so
                // it slips through the group-only filter above.
                bool is_msbrowse =
                    std::strcmp(r.netbios_name, "__MSBROWSE__") == 0;
                if (!r.is_group && !suffix_group_only && !is_msbrowse) {
                    strncpy(parsed_name, r.netbios_name, sizeof(parsed_name) - 1);
                    parsed_name[sizeof(parsed_name) - 1] = '\0';
                    have_name = true;
                    // slice-0240: append " [TAG]" (role) when there is room
                    // inside the destination LanHost::name cap. Drop the tag
                    // silently rather than truncate the base name if not.
                    const char* tag = nbnsSuffixTag(r.suffix);
                    if (tag[0] != '\0') {
                        constexpr size_t kNameDstCap = sizeof(LanHost{}.name);
                        size_t have = std::strlen(parsed_name);
                        size_t need = 2 + std::strlen(tag) + 1;  // " [" + tag + "]"
                        if (have + need < kNameDstCap &&
                            have + need < sizeof(parsed_name)) {
                            parsed_name[have++] = ' ';
                            parsed_name[have++] = '[';
                            for (const char* p = tag; *p != '\0'; ++p) parsed_name[have++] = *p;
                            parsed_name[have++] = ']';
                            parsed_name[have]   = '\0';
                        }
                    }
                }
            }
            break;
        }
        case LanSniffKind::kArp:
            break;  // handled by ingestSniffEntry caller path
    }

    // slice-0234 amendment (parser hygiene): final sanity filter on the parsed name
    // before commit. UUID instance labels (mDNS Sonos / Spotify Connect, SSDP USN) and
    // numeric-leading labels (reverse-DNS leaks, IP literals) are never host names.
    if (have_name && (looksLikeUuidPrefix(parsed_name) ||
                      looksLikeHexInstanceId(parsed_name) ||
                      firstLabelIsAllDigits(parsed_name) ||
                      looksLikeServiceInstanceLabel(parsed_name))) {
        have_name = false;
        parsed_name[0] = '\0';
    }

    // slice-0236 round-3: refuse to commit anything for a client-sent DHCP
    // DISCOVER/REQUEST. entry.sender_mac is the gateway BSSID and
    // entry.sender_ip is 0, so every commit path below would attribute the
    // client's frame to the gateway row.
    if (drop_commit) return;

    // Commit: take HostsLock, upsert/find the row, write the extracted fields.
    // slice-0236: when CHADDR + yiaddr are trusted (DHCP), bind by the real
    // client (MAC, IP) directly; the on-air sender fields belong to the DHCP
    // server, not the client. No zero-MAC seed, no ARP RTT.
    int index;
    bool inserted   = false;
    bool backfilled = false;  // slice-0237: row existed under a different path, now dedup'd
    uint8_t row_mac[6] = {0};
    uint32_t event_ip_be = entry.sender_ip_be;
    {
        HostsLock lock(this);
        if (have_chaddr_bind) {
            int backfill = hosts_.backfillMacByIp(chaddr_bind, yiaddr_bind_be, millis());
            if (backfill >= 0) {
                index      = backfill;
                backfilled = true;
            } else {
                auto res = hosts_.upsertArp(chaddr_bind, yiaddr_bind_be, millis());
                index      = res.index;
                inserted   = res.inserted;
                // slice-0237 dedup: `absorbed` means an existing zero-MAC IP-seed
                // row at this IP just learned its MAC. Emit UPDATED (DISCOVERED
                // already fired for this host on the IP-seed path).
                backfilled = res.absorbed;
            }
            event_ip_be = yiaddr_bind_be;
            if (index >= 0 && (inserted || backfilled) &&
                hosts_.at(static_cast<size_t>(index)).vendor_tag[0] == '\0') {
                char vendor[12];
                if (lookupOui(chaddr_bind, vendor, sizeof(vendor))) {
                    hosts_.setVendor(index, vendor);
                }
            }
        } else if (entry.sender_ip_be != 0) {
            int existing = hosts_.findByIp(entry.sender_ip_be);
            if (existing >= 0) {
                index = existing;
                // slice-0235 amendment (adversarial-pass finding #5): if an earlier
                // passive frame IP-seeded this row and ARP hasn't backfilled the MAC
                // yet (burst past queue cap, or host doesn't answer ARP), re-queue the
                // targeted ARP on every subsequent passive frame so the window keeps
                // moving. queueBackfillArp drops on full, so this is bounded.
                const LanHost& peek = hosts_.at(static_cast<size_t>(index));
                bool row_mac_zero = (peek.mac[0] | peek.mac[1] | peek.mac[2]
                                   | peek.mac[3] | peek.mac[4] | peek.mac[5]) == 0;
                if (row_mac_zero) queueBackfillArp(entry.sender_ip_be);
            } else {
                uint8_t zero_mac[6] = {0};
                auto res = hosts_.upsertArp(zero_mac, entry.sender_ip_be, millis());
                index = res.index;
                inserted = res.inserted;
                if (inserted) queueBackfillArp(entry.sender_ip_be);
            }
        } else {
            // slice-0243: sender_ip == 0 (link-local first-announce, mDNS
            // probe, etc.) with sender_mac == gateway BSSID is the
            // bridged-wired-host trap: 802.11 addr2 is the gateway BSSID,
            // not the real client's MAC. No reliable attribution, so
            // refuse the commit instead of painting the gateway row. The
            // DHCP path's own CHADDR trust check (slice-0236 round-3) is
            // the authoritative route for those frames.
            bool bssid_known = (ap_bssid_[0] | ap_bssid_[1] | ap_bssid_[2] |
                                ap_bssid_[3] | ap_bssid_[4] | ap_bssid_[5]) != 0;
            if (bssid_known && std::memcmp(entry.sender_mac, ap_bssid_, 6) == 0) {
                return;
            }
            auto res = hosts_.upsertArp(entry.sender_mac, entry.sender_ip_be, millis());
            index = res.index;
            inserted = res.inserted;
        }
        if (index < 0) return;

        if (inserted && !have_chaddr_bind && entry.sender_ip_be == 0) {
            char vendor[12];
            if (lookupOui(entry.sender_mac, vendor, sizeof(vendor))) {
                hosts_.setVendor(index, vendor);
            }
        }

        LanHost& h = const_cast<LanHost&>(hosts_.at(static_cast<size_t>(index)));
        if (have_name && h.name[0] == '\0') {
            strncpy(h.name, parsed_name, sizeof(h.name) - 1);
            h.name[sizeof(h.name) - 1] = '\0';
        }
        // slice-0239: TXT model may overwrite a banner currently holding a
        // service-type placeholder (`_svc._tcp.local`). Other banner sources
        // keep the "write only if empty" rule; the flag is only set by the
        // mDNS TXT-model path.
        bool banner_is_service_type = (h.banner[0] == '_');
        bool banner_writable = (h.banner[0] == '\0') ||
                               (force_banner_overwrite_when_service_type &&
                                banner_is_service_type);
        if (have_banner && banner_writable) {
            strncpy(h.banner, parsed_banner, sizeof(h.banner) - 1);
            h.banner[sizeof(h.banner) - 1] = '\0';
        }
        // slice-0240: SRV-inferred port bits are additive; idempotent under OR.
        // Probe-free port discovery for mDNS-advertising hosts.
        if (parsed_srv_ports_mask != 0) {
            h.ports_mask |= parsed_srv_ports_mask;
        }
        if (have_server_ip && gateway_ip_ == 0) {
            gateway_ip_ = parsed_server_ip_be;
        }
        memcpy(row_mac, h.mac, 6);
    }

    if (inserted || backfilled) {
        EventData ev(inserted ? EventType::LAN_HOST_DISCOVERED
                              : EventType::LAN_HOST_UPDATED);
        strncpy(ev.payload.lanHost.ssid, ssid_, sizeof(ev.payload.lanHost.ssid) - 1);
        ev.payload.lanHost.ssid[sizeof(ev.payload.lanHost.ssid) - 1] = '\0';
        memcpy(ev.payload.lanHost.mac, row_mac, 6);
        ev.payload.lanHost.ip         = event_ip_be;
        ev.payload.lanHost.ports_mask = 0;
        ev.payload.lanHost.banner[0]  = '\0';
        if (!EventBus::getInstance().queue(ev)) {
            LOG_W("LANENG", "event queue full, dropped LAN_HOST event (dispatched)");
        }
    }
}

void LanReconEngine::sweepArp() {
    // slice-0186: TX via etharp_request fan-out (unchanged from Phase 1), RX via the
    // promiscuous sniffer the engine owns for its lifetime. The old per-target poll of
    // lwIP's ARP cache is retired: the sniffer sees every reply on the air, including
    // ones lwIP would not cache (replies to peers, gratuitous ARPs) and the slice-0185
    // L2TAP attempt is in reflog only (ADR-0176 amended).

    uint32_t net_h  = 0;
    uint32_t bcst_h = 0;
    bool clamped   = false;
    computeSweepWindow(self_ip_, netmask_, &net_h, &bcst_h, &clamped);
    if (bcst_h <= net_h + 1) return;  // /31 or /32: nothing to sweep
    if (clamped) {
        // slice-0199: mask wider than /24 (common on ISP CPE reporting /16).
        // sweepArp is bounded to the /24 around self so the fan-out stays sane.
        LOG_W("LANENG", "sweepArp: netmask wider than /24 (%08x), clamping to /24 around self",
              static_cast<unsigned>(ntohl(netmask_)));
    }
    sweep_total_ = bcst_h - net_h - 1;

    struct netif* nif = netif_default;
    if (!nif) {
        LOG_W("LANENG", "sweepArp: netif_default is null");
        return;
    }

    // Gateway first: fire its request before the walk so its reply usually lands during
    // the broadcast fan-out and the UI sees the gateway row immediately.
    if (gateway_ip_ != 0 && gateway_ip_ != self_ip_) {
        sendArpRequest(nif, gateway_ip_);
    }

    // Fan-out: broadcast one ARP request per /24 host, pacing with a short yield so the
    // WiFi TX queue does not stall and the sniffer ring can be drained in-between. The
    // short drain every 8 requests keeps ring occupancy well under its 64-entry cap.
    for (uint32_t h = net_h + 1; h < bcst_h && !cancel_.load(); ++h) {
        uint32_t target_be = htonl(h);
        if (target_be == self_ip_)    { ++swept_; continue; }
        if (target_be == gateway_ip_) { ++swept_; continue; }  // emitted above
        sendArpRequest(nif, target_be);
        ++swept_;
        if ((swept_ & (ARP_TX_DRAIN_EVERY - 1)) == 0) {
            drainSnifferOnce();
            vTaskDelay(pdMS_TO_TICKS(ARP_INTER_TX_DELAY_MS));
        }
    }

    // Main drain: wait up to ARP_SWEEP_DRAIN_MS for straggling replies.
    drainSnifferWindow(ARP_SWEEP_DRAIN_MS);

    // Retry pass: re-fire any /24 slot that did not land in hosts_ yet. upsertArp is
    // idempotent on {mac, ip} so a re-seen host is a no-op; the retry is pure TX cost.
    // Loop termination is the /24-bounded `h < bcst_h` alone (slice-0199); the old
    // `retried < 254` cap was a vestigial sizing from the retired slice-0185 misses[]
    // buffer and is redundant now that the sweep is clamped to /24.
    uint32_t retried = 0;
    for (uint32_t h = net_h + 1; h < bcst_h && !cancel_.load(); ++h) {
        uint32_t target_be = htonl(h);
        if (target_be == self_ip_ || target_be == gateway_ip_) continue;
        bool already_seen;
        {
            // Match the HostsLock contract spelled out in lan_recon_engine.h: every
            // read of a LanHost field is lock-held. Same-task serialisation makes the
            // race window empty today, but taking the lock here keeps the invariant
            // intact for any future UI-side writer that lands during SWEEPING.
            HostsLock lock(this);
            already_seen = hosts_.findByIp(target_be) >= 0;
        }
        if (already_seen) continue;
        sendArpRequest(nif, target_be);
        ++retried;
        if ((retried & (ARP_TX_DRAIN_EVERY - 1)) == 0) {
            drainSnifferOnce();
            vTaskDelay(pdMS_TO_TICKS(ARP_INTER_TX_DELAY_MS));
        }
    }
    if (retried > 0) drainSnifferWindow(ARP_RETRY_DRAIN_MS);

    LOG_W("LANENG", "sweep done: hosts=%u pushed=%u dropped=%u sat=%u",
          static_cast<unsigned>(hosts_.size()),
          static_cast<unsigned>(sniffer_.pushed()),
          static_cast<unsigned>(sniffer_.dropped()),
          static_cast<unsigned>(sat_dropped_));
    if (sat_dropped_ > 0) {
        LOG_W("LANENG", "sweep saturation: table full, dropped %u new hosts (cap=%u)",
              static_cast<unsigned>(sat_dropped_),
              static_cast<unsigned>(LAN_HOST_TABLE_CAPACITY));
    }
}

void LanReconEngine::publishHostUpdate(const LanHost& host) {
    EventData ev(EventType::LAN_HOST_UPDATED);
    strncpy(ev.payload.lanHost.ssid, ssid_, sizeof(ev.payload.lanHost.ssid) - 1);
    ev.payload.lanHost.ssid[sizeof(ev.payload.lanHost.ssid) - 1] = '\0';
    memcpy(ev.payload.lanHost.mac, host.mac, 6);
    ev.payload.lanHost.ip = host.ip;
    ev.payload.lanHost.ports_mask = host.ports_mask;
    strncpy(ev.payload.lanHost.banner, host.banner,
            sizeof(ev.payload.lanHost.banner) - 1);
    ev.payload.lanHost.banner[sizeof(ev.payload.lanHost.banner) - 1] = '\0';
    if (!EventBus::getInstance().queue(ev)) {
        LOG_W("LANENG", "event queue full, dropped LAN_HOST_UPDATED");
    }
}

void LanReconEngine::probeHostAt(int index, LanProbeScope scope) {
    if (index < 0 || static_cast<size_t>(index) >= hosts_.size()) return;

    // Pre-probe: wipe only the bits this scope owns. The other protocol's bits + banner
    // must survive a per-protocol rescan (slice-0180). Snapshot the target under the
    // same lock. During the slow socket work below the UI observes probing=1 with the
    // target's scope-bits zeroed, which is the intended "probing..." UX state.
    const uint32_t scope_mask =
        (scope == LanProbeScope::TCP) ? LAN_PORT_TCP_MASK : LAN_PORT_UDP_MASK;
    uint32_t target_ip = 0;
    uint32_t preserved_other_mask = 0;
    // slice-0241 fix: snapshot the row's MAC alongside its IP. At commit the
    // probe re-checks both the tombstone flag and the MAC: a merge between
    // dispatch and completion would have folded this row into another slot,
    // and the stale probe's result must not paint the tombstone (silently
    // lost because UI filters tombstones) or re-route to the surviving row
    // (would corrupt it with stale data). Discard cleanly instead.
    uint8_t target_mac[6] = {0};
    {
        HostsLock lock(this);
        if (hosts_.hasFlag(index, LAN_HOST_FLAG_DELETED)) return;
        LanHost& host = const_cast<LanHost&>(hosts_.at(static_cast<size_t>(index)));
        target_ip             = host.ip;
        memcpy(target_mac, host.mac, 6);
        host.ports_mask      &= ~scope_mask;
        preserved_other_mask  = host.ports_mask;
        // slice-0236 hotfix: do NOT wipe host.name on UDP rescan, and do NOT
        // wipe host.banner on TCP rescan. The pre-slice-0234 code assumed both
        // fields were exclusively active-probe-derived (name from SSDP UPnP
        // friendlyName; banner from HTTP GET on 80/8080) and wiped them so a
        // host that stopped answering would not keep a stale value. Since
        // slice-0234 both are populated passively: h.name from DHCP hostname,
        // mDNS instance, NBNS; h.banner from DHCP Option 60 vendor-class, mDNS
        // service type, SSDP SERVER/USER-AGENT. Slice-0236 adds the DHCP
        // CHADDR path. The old wipe destroyed hard-won passive content on
        // every rescan and, combined with shouldCommitProbeName's first-wins
        // (name) and the empty-local gate (banner, see commit below), left the
        // row name-less / banner-less whenever the active probe did not find a
        // replacement. The commit path handles precedence correctly without
        // the pre-wipe.
        host.probing = 1;
        publishHostUpdate(host);
    }

    // Slow path: no shared memory touched. Locals accumulate the result so the final
    // commit is a single atomic write under the lock.
    uint32_t local_mask = 0;
    char     local_banner[sizeof(LanHost::banner)] = {0};
    char     local_name[sizeof(LanHost::name)]     = {0};

    if (scope == LanProbeScope::TCP) {
        for (const auto& pp : kProbePorts) {
            if (cancel_.load() || cancel_probe_.load()) break;
            if (netTcpOpen(target_ip, pp.port, LAN_PROBE_TCP_TIMEOUT_MS)) {
                local_mask |= (1u << pp.tag);
                if (pp.http) {
                    char banner[sizeof(local_banner)];
                    if (netHttpGet(target_ip, pp.port, "/", banner, sizeof(banner),
                                   LAN_PROBE_HTTP_TIMEOUT_MS)) {
                        strncpy(local_banner, banner, sizeof(local_banner) - 1);
                        local_banner[sizeof(local_banner) - 1] = '\0';
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(PROBE_INTER_PORT_DELAY_MS));
        }
        // slice-0188: NBNS auto-probe on SMB detection. When 445/tcp just answered,
        // the host is almost certainly a Windows box or a Samba server that will
        // reply to NBSTAT on 137/udp with its computer name. Piggybacking the probe
        // here (rather than a second full UDP leg) scopes the cost to exactly the
        // hosts that need it: one LAN_PROBE_UDP_TIMEOUT_MS worst case per SMB host.
        // The empty-name guard keeps the slice-0182 precedence rule intact so a
        // prior SSDP/mDNS friendly name is not clobbered by a later TCP rescan.
        if ((local_mask & (1u << LAN_PORT_SMB)) &&
            local_name[0] == '\0' &&
            !cancel_.load() && !cancel_probe_.load()) {
            uint8_t nbns_payload[50];
            size_t nbns_len = buildNbnsNodeStatusQuery(
                nbns_payload, sizeof(nbns_payload),
                static_cast<uint16_t>(millis() & 0xffff));
            if (nbns_len > 0) {
                uint8_t nbns_reply[512];
                size_t n = netUdpProbeCapture(target_ip, 137,
                    nbns_payload, nbns_len,
                    nbns_reply, sizeof(nbns_reply),
                    LAN_PROBE_UDP_TIMEOUT_MS);
                if (n > 0) {
                    local_mask |= (1u << LAN_PORT_NBNS);
                    char nbns_name[sizeof(local_name)];
                    if (parseNbnsComputerName(nbns_reply, n,
                                              nbns_name, sizeof(nbns_name))) {
                        strncpy(local_name, nbns_name, sizeof(local_name) - 1);
                        local_name[sizeof(local_name) - 1] = '\0';
                    }
                }
            }
        }
    } else {
        // UDP leg: two service-shaped probes. mDNS/5353 (unicast PTR for
        // _services._dns-sd._udp.local) and SSDP/1900 (M-SEARCH ssdp:all).
        // A reply of >= 1 byte that is not an ICMP unreachable sets the bit.
        if (!cancel_.load() && !cancel_probe_.load()) {
            uint8_t mdns_payload[48];
            size_t  mdns_len = buildMdnsServicesQuery(
                mdns_payload, sizeof(mdns_payload),
                static_cast<uint16_t>(millis() & 0xffff));
            if (mdns_len > 0) {
                // slice-0183: capture the reply so we can decode an instance
                // name alongside the port-presence bit. 512 B holds every real
                // mDNS reply we expect; truncation just loses optional records
                // (Additional section tail) and still leaves the Answer walk
                // valid up to the cap.
                uint8_t mdns_reply[512];
                size_t n = netUdpProbeCapture(target_ip, 5353,
                    mdns_payload, mdns_len,
                    mdns_reply, sizeof(mdns_reply),
                    LAN_PROBE_UDP_TIMEOUT_MS);
                if (n > 0) {
                    local_mask |= (1u << LAN_PORT_MDNS);
                    // mDNS runs before SSDP; SSDP's friendly name overwrites
                    // if present, giving the slice-0182 precedence rule for
                    // free (no explicit guard needed here).
                    char mdns_name[sizeof(local_name)];
                    if (parseMdnsInstanceName(mdns_reply, n,
                                              mdns_name, sizeof(mdns_name))) {
                        strncpy(local_name, mdns_name, sizeof(local_name) - 1);
                        local_name[sizeof(local_name) - 1] = '\0';
                    }
                }
            }
        }
        if (!cancel_.load() && !cancel_probe_.load()) {
            char ssdp_payload[192];
            size_t ssdp_len = buildSsdpMsearch(ssdp_payload, sizeof(ssdp_payload),
                                               target_ip);
            if (ssdp_len > 0) {
                uint8_t ssdp_reply[512];
                size_t n = netUdpProbeCapture(target_ip, 1900,
                    reinterpret_cast<const uint8_t*>(ssdp_payload), ssdp_len,
                    ssdp_reply, sizeof(ssdp_reply), LAN_PROBE_UDP_TIMEOUT_MS);
                if (n > 0) {
                    local_mask |= (1u << LAN_PORT_SSDP);
                    // SSDP follow-up: harvest the UPnP <friendlyName> from the
                    // LOCATION URL. Cancel-gated so stop() still exits inside
                    // the budget. A failed harvest falls through quietly: the
                    // SSDP port bit is already set.
                    if (!cancel_.load() && !cancel_probe_.load()) {
                        char url[160];
                        if (parseSsdpLocation(
                                reinterpret_cast<const char*>(ssdp_reply), n,
                                url, sizeof(url))) {
                            uint32_t up_ip_be = 0;
                            uint16_t up_port  = 0;
                            char     up_path[96];
                            // slice-0200 (A2): guard against SSRF. A hostile peer
                            // can craft a LOCATION URL pointing anywhere on the LAN;
                            // only follow it when the URL host equals the IP we
                            // actually probed and the port is in the UPnP allow-list.
                            const SsdpFollowupDecision d = decideSsdpHttpFollowup(
                                url, target_ip, &up_ip_be, &up_port,
                                up_path, sizeof(up_path));
                            if (d == SsdpFollowupDecision::OK) {
                                char xml[768];
                                size_t xml_n = netHttpGetBody(
                                    up_ip_be, up_port, up_path,
                                    xml, sizeof(xml),
                                    LAN_PROBE_HTTP_TIMEOUT_MS,
                                    &cancel_probe_);
                                if (xml_n > 0) {
                                    parseUpnpFriendlyName(xml, xml_n,
                                        local_name, sizeof(local_name));
                                }
                            } else if (d == SsdpFollowupDecision::CROSS_HOST) {
                                LOG_W("LANENG",
                                      "ssdp: cross-host LOCATION rejected target=%08x url_ip=%08x",
                                      static_cast<unsigned>(ntohl(target_ip)),
                                      static_cast<unsigned>(ntohl(up_ip_be)));
                            } else if (d == SsdpFollowupDecision::BAD_PORT) {
                                // slice-0200 SSRF guard working as designed: Webmin / admin-console
                                // ports (e.g. 10000) are deliberately not on the allow-list. Not a
                                // warning in the field; demoted to DEBUG so it stays silent at the
                                // INFO default and only surfaces in debug builds.
                                LOG_D("LANENG",
                                      "ssdp: LOCATION port %u outside allow-list rejected",
                                      static_cast<unsigned>(up_port));
                            }
                            // BAD_URL: fall through quietly, nothing actionable
                        }
                    }
                }
            }
        }
        if (!cancel_.load() && !cancel_probe_.load()) {
            // slice-0187: NBNS NBSTAT on 137/udp. Windows hosts typically do not
            // speak mDNS or SSDP, so this is the name source for them. Precedence:
            // SSDP > mDNS > NBNS; NBNS writes local_name only when still empty, so
            // a rare host that answers both SSDP and NBNS keeps the UPnP name.
            uint8_t nbns_payload[50];
            size_t nbns_len = buildNbnsNodeStatusQuery(
                nbns_payload, sizeof(nbns_payload),
                static_cast<uint16_t>(millis() & 0xffff));
            if (nbns_len > 0) {
                uint8_t nbns_reply[512];
                size_t n = netUdpProbeCapture(target_ip, 137,
                    nbns_payload, nbns_len,
                    nbns_reply, sizeof(nbns_reply),
                    LAN_PROBE_UDP_TIMEOUT_MS);
                if (n > 0) {
                    local_mask |= (1u << LAN_PORT_NBNS);
                    if (local_name[0] == '\0') {
                        char nbns_name[sizeof(local_name)];
                        if (parseNbnsComputerName(nbns_reply, n,
                                                  nbns_name, sizeof(nbns_name))) {
                            strncpy(local_name, nbns_name, sizeof(local_name) - 1);
                            local_name[sizeof(local_name) - 1] = '\0';
                        }
                    }
                }
            }
        }
    }

    // Commit (or revert on cancel) under the lock in one coherent write.
    {
        HostsLock lock(this);
        // slice-0241 fix: between dispatch and commit the row may have been
        // tombstoned by a `mergeRow` or had its MAC overwritten by a
        // CHADDR-bind on a different host. Discard the stale result cleanly;
        // the real surviving row (if any) will pick up a fresh probe when
        // the operator asks. Painting a tombstone is silent data loss; a MAC
        // mismatch would re-route the mask onto the wrong host.
        if (hosts_.hasFlag(index, LAN_HOST_FLAG_DELETED)) return;
        if (memcmp(hosts_.at(static_cast<size_t>(index)).mac, target_mac, 6) != 0) {
            // Slot now holds a different host. Clear the stale probing=1 we
            // set at dispatch (the UI would otherwise show "probing..." on
            // the new occupant forever) and discard the result.
            const_cast<LanHost&>(hosts_.at(static_cast<size_t>(index))).probing = 0;
            return;
        }
        LanHost& host = const_cast<LanHost&>(hosts_.at(static_cast<size_t>(index)));
        const bool cancelled = cancel_probe_.load() || cancel_.load();
        if (cancelled) {
            // Restore the other-scope bits that were live before the probe wipe.
            // slice-0236 hotfix: host.banner is no longer wiped at probe start,
            // so there is nothing to restore here either.
            host.ports_mask = preserved_other_mask;
            // last_probed_ms is not advanced on cancel.
        } else {
            host.ports_mask = preserved_other_mask | local_mask;
            if (scope == LanProbeScope::TCP && local_banner[0] != '\0') {
                // slice-0236 hotfix: only overwrite host.banner when the TCP
                // leg actually harvested one. An empty local_banner must not
                // clobber a passive banner (DHCP vendor-class / mDNS service
                // type / SSDP SERVER). Last-writer-wins among real banners is
                // preserved: a fresh HTTP banner still overrides the passive
                // text when the probe succeeds.
                strncpy(host.banner, local_banner, sizeof(host.banner) - 1);
                host.banner[sizeof(host.banner) - 1] = '\0';
            }
            // Name commit is scope-agnostic (slice-0202 / release-blocker A4):
            // the TCP leg's NBNS-on-SMB auto-probe (slice-0188) harvests
            // local_name too, and dropping it on the floor left Windows hosts
            // without a name. First-wins across probes preserves higher-
            // pedigree UDP names (SSDP/mDNS) against later TCP rescans.
            if (shouldCommitProbeName(local_name, host.name)) {
                strncpy(host.name, local_name, sizeof(host.name) - 1);
                host.name[sizeof(host.name) - 1] = '\0';
            }
            host.last_probed_ms = millis();
            host.last_seen_ms   = millis();
        }
        host.probing = 0;
        publishHostUpdate(host);
    }
}

#endif // ESP32

// Portable (native-visible) engine surface. These methods touch only atomics and the
// host table, so they build on native for unit tests even though the worker task that
// consumes them is ESP32-only.
bool LanReconEngine::requestTcpProbe(int index) {
    if (!running_.load()) return false;
    {
        // slice-0212: hosts_.size() is a cross-core read of count_ mutated under
        // HostsLock by the worker's upsertArp. Scope the lock tight; the atomic
        // compare_exchange below needs no lock.
        HostsLock lock(this);
        if (index < 0 || static_cast<size_t>(index) >= hosts_.size()) return false;
    }
    int expected = -1;
    return probe_request_tcp_.compare_exchange_strong(expected, index);
}

bool LanReconEngine::requestUdpProbe(int index) {
    if (!running_.load()) return false;
    {
        HostsLock lock(this);
        if (index < 0 || static_cast<size_t>(index) >= hosts_.size()) return false;
    }
    int expected = -1;
    return probe_request_udp_.compare_exchange_strong(expected, index);
}

void LanReconEngine::cancelProbe() {
    cancel_probe_.store(true);
}

} // namespace adversary
