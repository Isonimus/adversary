/**
 * @file lan_recon_engine.cpp
 * @brief ARP sweep + bounded TCP probes over an already-joined STA (slice-0178).
 */

#include "lan_recon_engine.h"

#include "lan_probe.h"
#include "utils/oui_lookup.h"
#include "core/event_bus.h"
#include "core/event_data.h"

#include <cstring>

#ifdef ESP32
#include <Arduino.h>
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
// g_engine.reset() would then free. The 300 + 600 = 900 ms worst case fits in 1500 ms;
// a future bump to either timeout would be caught here instead of surfacing as UAF.
static_assert(LAN_PROBE_TCP_TIMEOUT_MS + LAN_PROBE_HTTP_TIMEOUT_MS < kStopBudgetMs,
              "per-port probe latency can exceed stop() cancel budget: raise kStopBudgetMs "
              "or lower the probe timeouts");

// slice-0182 adds an SSDP follow-up HTTP GET on the LOCATION URL. Worst-case cancel
// latency on that path is one TCP connect + one HTTP recv (we check cancel_probe_ at
// the start of the follow-up, so a prior UDP timeout does not stack). Same bound as
// the per-port TCP iteration already asserted above; no new invariant required.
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
      tap_(),
      ssid_{0},
      self_mac_{0},
      self_ip_(0),
      gateway_ip_(0),
      netmask_(0),
      swept_(0),
      sweep_total_(0),
      cancel_(false),
      cancel_probe_(false),
      probe_request_tcp_(-1),
      probe_request_udp_(-1),
      running_(false),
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
    self_ip_    = self_ip_be;
    gateway_ip_ = gateway_ip_be;
    netmask_    = netmask_be;
    strncpy(ssid_, ssid ? ssid : "", sizeof(ssid_) - 1);
    ssid_[sizeof(ssid_) - 1] = '\0';

#ifdef ESP32
    if (!LanL2Tap::getStationMac(self_mac_)) {
        LOG_W("LANENG", "start: getStationMac failed");
        return false;
    }
    // tap_.open() is currently a no-op shim (esp_vfs_l2tap missing from the libs); the
    // etharp-based sweep below does not need it. See ADR-0176 pivot note / LEDGER.

    state_.store(LanReconState::SWEEPING);
    running_.store(true);
    BaseType_t rc = xTaskCreatePinnedToCore(
        taskTrampoline, "LanRecon", kLanReconTaskStackBytes, this,
        /*priority*/ 1, &task_, /*core*/ 0);
    if (rc != pdPASS) {
        LOG_W("LANENG", "start: xTaskCreate failed: %d", (int)rc);
        tap_.close();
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
    tap_.close();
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
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    state_.store(LanReconState::CANCELLED);
    running_.store(false);
}

namespace {
constexpr uint32_t ARP_GATEWAY_TIMEOUT_MS = 400;  // longer first dibs for the gateway
} // namespace

bool LanReconEngine::probeOneArp(void* netif_handle, uint32_t target_be,
                                  uint32_t timeout_ms) {
    auto* nif = static_cast<struct netif*>(netif_handle);
    ip4_addr_t tgt;
    tgt.addr = target_be;
    etharp_request(nif, &tgt);

    uint32_t t0 = millis();
    struct eth_addr* mac_ret = nullptr;
    const ip4_addr_t* ip_ret = nullptr;
    while ((millis() - t0) < timeout_ms && !cancel_.load()) {
        if (etharp_find_addr(nif, &tgt, &mac_ret, &ip_ret) >= 0 && mac_ret) {
            uint8_t reply_mac[6];
            memcpy(reply_mac, mac_ret->addr, 6);
            bool inserted = false;
            int  res_index = -1;
            {
                HostsLock lock(this);
                auto res = hosts_.upsertArp(reply_mac, target_be, millis());
                res_index = res.index;
                inserted  = res.inserted;
                if (res_index >= 0 && target_be == gateway_ip_) {
                    hosts_.setFlag(res_index, LAN_HOST_FLAG_GATEWAY, true);
                }
                // slice-0184: OUI vendor tag on first-insert. Lookup is pure
                // and ~30-entry bsearch, so running it under the hosts lock
                // is cheap. Miss leaves the field empty; UI omits the Vendor
                // line when empty. Real SD-backed table ships with the
                // surveillance-detector epic.
                if (inserted && res_index >= 0) {
                    char vendor[12];
                    if (lookupOui(reply_mac, vendor, sizeof(vendor))) {
                        hosts_.setVendor(res_index, vendor);
                    }
                }
            }
            if (inserted) {
                EventData ev(EventType::LAN_HOST_DISCOVERED);
                strncpy(ev.payload.lanHost.ssid, ssid_,
                        sizeof(ev.payload.lanHost.ssid) - 1);
                ev.payload.lanHost.ssid[sizeof(ev.payload.lanHost.ssid) - 1] = '\0';
                memcpy(ev.payload.lanHost.mac, reply_mac, 6);
                ev.payload.lanHost.ip = target_be;
                ev.payload.lanHost.ports_mask = 0;
                ev.payload.lanHost.banner[0] = '\0';
                EventBus::getInstance().queue(ev);
            }
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

void LanReconEngine::sweepArp() {
    // Compute the host range from self_ip and netmask. All values are network-order.
    uint32_t network_be   = self_ip_ & netmask_;
    uint32_t broadcast_be = network_be | ~netmask_;
    uint32_t net_h  = ntohl(network_be);
    uint32_t bcst_h = ntohl(broadcast_be);
    if (bcst_h <= net_h + 1) return;  // /31 or /32: nothing to sweep
    sweep_total_ = bcst_h - net_h - 1;

    // lwIP etharp pivot: we drive the STA netif's ARP table directly rather than crafting
    // raw Ethernet frames through esp_vfs_l2tap (ADR-0176's original path; unavailable in
    // the current Arduino-ESP32 prebuilt libs). After WiFi association the STA is lwIP's
    // default netif, so netif_default is the right handle to drive etharp.
    struct netif* nif = netif_default;
    if (!nif) {
        LOG_W("LANENG", "sweepArp: netif_default is null");
        return;
    }

    // Gateway early-ping (improvement 2): the gateway is the most interesting /24 member
    // and almost always up, so we probe it first with a longer timeout. A cached entry
    // from DHCP typically returns on the first poll.
    if (gateway_ip_ != 0 && gateway_ip_ != self_ip_) {
        probeOneArp(nif, gateway_ip_, ARP_GATEWAY_TIMEOUT_MS);
    }

    // First pass: broad walk. Track misses so the retry pass can catch transient losses
    // (ARP broadcast can drop under load / in power-save). The buffer must span the FULL
    // /24 range, not the host-table cap: a quiet /24 with a single live host at .200
    // produces ~250 misses, and a buffer sized to the (capped) host table would discard
    // the only address we needed to retry. 254 uint32 = 1 KB on the 4 KB task stack,
    // well inside budget.
    uint32_t misses[254];
    size_t   miss_count = 0;
    for (uint32_t h = net_h + 1; h < bcst_h && !cancel_.load(); ++h) {
        uint32_t target_be = htonl(h);
        if (target_be == self_ip_) { ++swept_; continue; }
        if (target_be == gateway_ip_) { ++swept_; continue; }  // done above

        if (!probeOneArp(nif, target_be, ARP_REPLY_TIMEOUT_MS)) {
            if (miss_count < (sizeof(misses) / sizeof(misses[0]))) {
                misses[miss_count++] = target_be;
            }
        }
        ++swept_;
    }

    // Second pass (improvement 1): retry the misses once. ARP replies that round-trip
    // under <20 ms when the host is actually up often lose a single broadcast and
    // come back on the second try.
    for (size_t i = 0; i < miss_count && !cancel_.load(); ++i) {
        probeOneArp(nif, misses[i], ARP_REPLY_TIMEOUT_MS);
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
    EventBus::getInstance().queue(ev);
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
    {
        HostsLock lock(this);
        LanHost& host = const_cast<LanHost&>(hosts_.at(static_cast<size_t>(index)));
        target_ip             = host.ip;
        host.ports_mask      &= ~scope_mask;
        preserved_other_mask  = host.ports_mask;
        if (scope == LanProbeScope::TCP) {
            // Banner is a TCP-derived field; wipe it only when running the TCP leg.
            host.banner[0] = '\0';
        } else {
            // Name is a UDP-leg (SSDP) derived field; wipe on UDP rescan so a host
            // that stops advertising UPnP does not keep a stale name.
            host.name[0] = '\0';
        }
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
                            if (parseHttpUrl(url, &up_ip_be, &up_port,
                                             up_path, sizeof(up_path))) {
                                char xml[768];
                                size_t xml_n = netHttpGetBody(
                                    up_ip_be, up_port, up_path,
                                    xml, sizeof(xml),
                                    LAN_PROBE_HTTP_TIMEOUT_MS);
                                if (xml_n > 0) {
                                    parseUpnpFriendlyName(xml, xml_n,
                                        local_name, sizeof(local_name));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Commit (or revert on cancel) under the lock in one coherent write.
    {
        HostsLock lock(this);
        LanHost& host = const_cast<LanHost&>(hosts_.at(static_cast<size_t>(index)));
        const bool cancelled = cancel_probe_.load() || cancel_.load();
        if (cancelled) {
            // Restore the other-scope bits that were live before the probe wipe.
            host.ports_mask = preserved_other_mask;
            if (scope == LanProbeScope::TCP) {
                host.banner[0] = '\0';
            }
            // last_probed_ms is not advanced on cancel.
        } else {
            host.ports_mask = preserved_other_mask | local_mask;
            if (scope == LanProbeScope::TCP) {
                strncpy(host.banner, local_banner, sizeof(host.banner) - 1);
                host.banner[sizeof(host.banner) - 1] = '\0';
            } else if (scope == LanProbeScope::UDP && local_name[0]) {
                // SSDP friendly-name harvest (slice-0182). Name is a UDP-leg
                // derived field; only touch it on a UDP probe, and only when
                // we actually got one (silent hosts keep whatever was there).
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
    if (index < 0 || static_cast<size_t>(index) >= hosts_.size()) return false;
    int expected = -1;
    return probe_request_tcp_.compare_exchange_strong(expected, index);
}

bool LanReconEngine::requestUdpProbe(int index) {
    if (!running_.load()) return false;
    if (index < 0 || static_cast<size_t>(index) >= hosts_.size()) return false;
    int expected = -1;
    return probe_request_udp_.compare_exchange_strong(expected, index);
}

void LanReconEngine::cancelProbe() {
    cancel_probe_.store(true);
}

} // namespace adversary
