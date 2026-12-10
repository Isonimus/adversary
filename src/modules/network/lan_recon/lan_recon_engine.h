/**
 * @file lan_recon_engine.h
 * @brief Orchestrator for LAN recon: promiscuous ARP sweep + TCP probes
 *        (slice-0178 structure, slice-0186 sweep path).
 *
 * The engine owns one LanHostTable, one LanSniffer, and one worker. The worker fires
 * etharp_request broadcasts across the local /24; the sniffer runs in promiscuous mode
 * and feeds parsed ARP replies into a ring the worker drains. The sniffer stays active
 * for the engine's lifetime so hosts that announce themselves after the initial sweep
 * also land in the table (slice-0186 passive refresh). All work stops promptly when
 * stop() is called. Events are queued through EventBus so the UI renders from main loop.
 */

#pragma once

#include "lan_host.h"
#include "modules/network/lan_sniffer/lan_sniffer.h"

#include <atomic>
#include <cstdint>

#ifdef ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#endif

namespace adversary {

/**
 * Compute the sweep window for sweepArp() from the station's own IP + netmask
 * (both network byte order). Pure arithmetic, no lwIP dependency, host-testable.
 *
 * - If the native netmask spans more than 256 addresses the window is clamped to
 *   the /24 that contains self_ip_be (the common-case home LAN size). An ISP CPE
 *   reporting /16 (netmask 255.255.0.0) would otherwise fan out ~65 k ARPs and
 *   starve the shared radio for minutes. See slice-0199.
 * - Narrower masks (/25 and smaller) are honored unchanged.
 * - `clamped_out` reports whether the native window was wider than /24; callers
 *   use it to emit one WARN so the operator sees the truncation.
 *
 * Outputs are host byte order to match the walk variables in sweepArp.
 */
inline void computeSweepWindow(uint32_t self_ip_be, uint32_t netmask_be,
                               uint32_t* net_h_out, uint32_t* bcst_h_out,
                               bool* clamped_out) {
    uint32_t network_be   = self_ip_be & netmask_be;
    uint32_t broadcast_be = network_be | ~netmask_be;
    uint32_t net_h  = __builtin_bswap32(network_be);
    uint32_t bcst_h = __builtin_bswap32(broadcast_be);
    if (bcst_h - net_h > 255u) {
        uint32_t self_h = __builtin_bswap32(self_ip_be);
        net_h  = self_h & 0xFFFFFF00u;
        bcst_h = net_h | 0x000000FFu;
        *clamped_out = true;
    } else {
        *clamped_out = false;
    }
    *net_h_out  = net_h;
    *bcst_h_out = bcst_h;
}

enum class LanReconState : uint8_t {
    IDLE,
    SWEEPING,     // ARP sweep across /24
    PROBING,      // TCP/HTTP probes per host
    DONE,
    CANCELLED,
};

/// Which protocol family a probe request targets. The host's port bitmap holds
/// both at once; a per-scope rescan wipes only its own bits (slice-0180).
enum class LanProbeScope : uint8_t {
    TCP,
    UDP,
};

class LanReconEngine {
public:
    LanReconEngine();
    ~LanReconEngine();

    /**
     * Spawn the worker task. The parent context must already be associated to the given
     * SSID; the engine never joins on its own. self_ip, gateway_ip, netmask are
     * network-order IPv4.
     */
    bool start(const char* ssid, uint32_t self_ip_be, uint32_t gateway_ip_be,
               uint32_t netmask_be);

    /// Signal cancel and wait briefly for the worker to drop out (<= 1500 ms).
    void stop();

    /**
     * Request a TCP port-probe against the host at `index`. Single-slot per scope:
     * if a TCP request is already pending the new one is dropped and returns false.
     * The worker drains the TCP slot before the UDP slot, so a TCP request posted
     * while a UDP probe is in flight waits for the current probe to finish.
     * Returns true if the request was accepted.
     */
    bool requestTcpProbe(int index);

    /**
     * Request a UDP port-probe (mDNS/5353, SSDP/1900) against the host at `index`.
     * Independent single-slot from `requestTcpProbe`; both can be pending at once
     * and the worker services TCP first.
     */
    bool requestUdpProbe(int index);

    /// Cancel the currently-running per-host probe, if any. The sweep is unaffected.
    void cancelProbe();

    LanReconState state() const { return state_; }
    const LanHostTable& hosts() const { return hosts_; }
    LanHostTable& hostsMutable() { return hosts_; }
    const char* ssid() const { return ssid_; }

    /**
     * RAII scope lock around the host table. The worker task on core 0 writes LanHost
     * fields (ports_mask, banner, probing, last_probed_ms, flags); the UI task on core 1
     * reads them during drawList / selection / action dispatch. Without synchronization
     * both tearing and reordering are observable (confirmed by independent review).
     * Every read or write of a LanHost field in device code must be held under this lock.
     * Native builds have no second thread and the lock is a no-op.
     */
    class HostsLock {
    public:
        explicit HostsLock(LanReconEngine* engine);
        ~HostsLock();
        HostsLock(const HostsLock&) = delete;
        HostsLock& operator=(const HostsLock&) = delete;
    private:
        LanReconEngine* engine_;
    };

    /// Total /24 hosts scanned so far (progress for the footer).
    uint32_t swept() const { return swept_; }
    uint32_t sweepTotal() const { return sweep_total_; }
    /// Count of ARP replies dropped at ingest because the host table was full
    /// and the MAC was not already present. 0 when the table never saturated.
    /// Surfaced in the footer so the operator knows a "DONE N hosts" result
    /// was in fact capped (slice-0205 / release-blocker C2).
    uint32_t saturationDropped() const { return sat_dropped_; }

    /// True when `stop()` timed out with the worker still running. The owner
    /// must then leak the engine object (release without delete); freeing it
    /// would UAF through the still-running worker's `this` (slice-0209).
    bool leaked() const { return leaked_.load(); }

    /// True when `start()` succeeded and the worker has not exited. UI-side
    /// helpers read this to distinguish "engine stopped (session ended)"
    /// from "probe slot busy", both of which `requestTcpProbe` /
    /// `requestUdpProbe` currently collapse into a `false` return
    /// (slice-0211 / final-pass finding).
    bool running() const { return running_.load(); }

private:
#ifdef ESP32
    static void taskTrampoline(void* arg);
    void runTask();
    void sweepArp();
    /// Emit one ARP request broadcast for target_be (network byte order) through
    /// the default netif. The reply (if any) is picked up by the sniffer, not here.
    void sendArpRequest(void* netif_handle, uint32_t target_be);
    /// Drain the sniffer ring in a tight loop until empty.
    void drainSnifferOnce();
    /// Drain the sniffer ring for window_ms, yielding between empty pops so the
    /// WiFi task can keep feeding the ring. Cancel-checked at loop head.
    void drainSnifferWindow(uint32_t window_ms);
    /// Upsert one parsed ARP reply into hosts_ with OUI tag + event emit.
    void ingestArpReply(const LanSniffArpEntry& reply);
    /// Route one sniffed frame to the right ingest path based on `entry.kind`.
    /// kArp → ingestArpReply; everything else → ingestDispatched. slice-0234.
    void ingestSniffEntry(const LanSniffEntry& entry);
    /// Parse and fold a non-ARP sniffed frame (DHCP/mDNS/NBNS/SSDP/LLMNR) into
    /// the LanHost record identified by the sender MAC. No-op if the MAC is not
    /// yet in the table (ARP discovery seeds the host; the dispatched protocols
    /// enrich an existing entry). slice-0234.
    void ingestDispatched(const LanSniffEntry& entry);
    /// slice-0235: push an IP to the targeted-ARP backfill queue. Single-producer
    /// (worker task only), drop-on-full. Called when ingestDispatched IP-seeds a
    /// fresh row so the MAC lands within one drain tick instead of waiting for
    /// the next sweep.
    void queueBackfillArp(uint32_t ip_be);
    /// slice-0235: fire one broadcast ARP request per queued IP, through the
    /// netif the caller already holds. Called from the drain callers after each
    /// pass so the request goes out before the reply window closes.
    void flushBackfillArpQueue(void* netif_handle);
    void probeHostAt(int index, LanProbeScope scope);
    void publishHostUpdate(const LanHost& host);
#endif

    LanHostTable      hosts_;
    LanSniffer        sniffer_;
    char              ssid_[33];
    uint8_t           self_mac_[6];
    uint8_t           ap_bssid_[6];          // slice-0243: cached on start, used to refuse
                                             // non-DHCP frames whose 802.11 addr2 is the
                                             // gateway BSSID on a bridged wired host
    uint32_t          self_ip_;
    uint32_t          gateway_ip_;
    uint32_t          netmask_;
    uint32_t          swept_;
    uint32_t          sweep_total_;
    uint32_t          sat_dropped_;        // host-table-full drops, slice-0205 / C2
    std::atomic<bool> cancel_;             // terminate the whole engine (stop())
    std::atomic<bool> cancel_probe_;       // cancel just the current per-host probe
    std::atomic<int>  probe_request_tcp_;  // single-slot TCP probe request, -1 = none
    std::atomic<int>  probe_request_udp_;  // single-slot UDP probe request, -1 = none
    std::atomic<bool> running_;
    /// Set by stop() if the task was still running when the cancel budget
    /// expired. The destructor reads it and refuses to delete hosts_mutex_
    /// (which the still-running probeHostAt would otherwise take → abort in
    /// FreeRTOS → UAF). Deliberate ~100-byte leak with a LOG_E audit trail;
    /// slice-0201 / release-blocker A3.
    std::atomic<bool> leaked_;
    std::atomic<LanReconState> state_;
    /// slice-0235 targeted ARP backfill queue. Fixed 8 slots, same-task producer
    /// and consumer so no atomics. Drop-on-full is fine: a dropped IP will be
    /// re-pushed only if a later passive frame IP-seeds a *new* row for it, which
    /// cannot happen (the first push already did).
    static constexpr size_t kBackfillArpQueueCap = 8;
    uint32_t          backfill_arp_queue_[kBackfillArpQueueCap] = {};
    uint8_t           backfill_arp_head_ = 0;
    uint8_t           backfill_arp_tail_ = 0;
#ifdef ESP32
    TaskHandle_t      task_;
    SemaphoreHandle_t hosts_mutex_;
#endif
};

} // namespace adversary
