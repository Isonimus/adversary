/**
 * @file lan_l2tap.h
 * @brief Thin wrapper over esp_vfs_l2tap for raw ARP I/O (slice-0178, ADR-0176).
 *
 * Opens an L2 tap bound to the default STA netif, filters for ETHERTYPE_ARP, and exposes
 * blocking-with-timeout send/recv. Compiles on native as a no-op stub so unit tests that
 * include this header stay buildable; the real implementation is ESP32-only.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

constexpr uint16_t LAN_L2TAP_ETHERTYPE_ARP = 0x0806;

class LanL2Tap {
public:
    LanL2Tap();
    ~LanL2Tap();

    /// Open the tap fd and bind it to the STA netif and ARP ethertype.
    bool open();

    /// Close the fd if open.
    void close();

    bool isOpen() const { return fd_ >= 0; }

    /// Write one Ethernet II frame. Returns the number of bytes written (0 on failure).
    size_t sendRaw(const uint8_t* frame, size_t len);

    /**
     * Read one Ethernet II frame with a bounded timeout. Returns the number of bytes read,
     * 0 on timeout, -1 on error.
     */
    int recvRaw(uint8_t* out, size_t out_len, uint32_t timeout_ms);

    /**
     * Read the STA netif's MAC address into out[6]. False when the netif is unavailable.
     */
    static bool getStationMac(uint8_t out[6]);

private:
    int fd_;
};

} // namespace adversary
