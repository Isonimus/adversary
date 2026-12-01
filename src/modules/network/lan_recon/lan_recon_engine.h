/**
 * @file lan_recon_engine.h
 * @brief Orchestrator for LAN recon Phase 1b: ARP sweep + TCP probes (slice-0178).
 *
 * The engine owns one LanHostTable, one LanL2Tap, and one worker. The worker sweeps the
 * local /24 with ARP, then probes a small fixed port set per discovered host. All work
 * stops promptly when stop() is called. Events are queued through EventBus so the UI
 * screen renders from the main loop context.
 */

#pragma once

#include "lan_host.h"
#include "lan_l2tap.h"

#include <atomic>
#include <cstdint>

#ifdef ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#endif

namespace adversary {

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

private:
#ifdef ESP32
    static void taskTrampoline(void* arg);
    void runTask();
    void sweepArp();
    bool probeOneArp(void* netif_handle, uint32_t target_be, uint32_t timeout_ms);
    void probeHostAt(int index, LanProbeScope scope);
    void publishHostUpdate(const LanHost& host);
#endif

    LanHostTable      hosts_;
    LanL2Tap          tap_;
    char              ssid_[33];
    uint8_t           self_mac_[6];
    uint32_t          self_ip_;
    uint32_t          gateway_ip_;
    uint32_t          netmask_;
    uint32_t          swept_;
    uint32_t          sweep_total_;
    std::atomic<bool> cancel_;             // terminate the whole engine (stop())
    std::atomic<bool> cancel_probe_;       // cancel just the current per-host probe
    std::atomic<int>  probe_request_tcp_;  // single-slot TCP probe request, -1 = none
    std::atomic<int>  probe_request_udp_;  // single-slot UDP probe request, -1 = none
    std::atomic<bool> running_;
    std::atomic<LanReconState> state_;
#ifdef ESP32
    TaskHandle_t      task_;
    SemaphoreHandle_t hosts_mutex_;
#endif
};

} // namespace adversary
