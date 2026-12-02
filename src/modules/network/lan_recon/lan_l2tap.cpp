/**
 * @file lan_l2tap.cpp
 * @brief Compatibility shim: lwIP-etharp pivot (slice-0178, LEDGER item).
 *
 * ADR-0176 chose esp_vfs_l2tap for the L2 path, but the Arduino-ESP32 prebuilt
 * libs this build links against strip that VFS (CONFIG_ESP_NETIF_L2_TAP is off
 * in their sdkconfig). The raw-tap approach is still the preferred long-term
 * mechanism (needed for Phase 2 responders and Phase 3 MITM frame rewrite);
 * rebuilding our libs fork with it enabled is tracked in LEDGER. For now, this
 * class is a no-op shim: the engine does its ARP work via lwIP etharp directly
 * and does not call sendRaw/recvRaw here. Kept so the header's include surface
 * stays stable until the pivot back lands.
 */

#include "lan_l2tap.h"

#ifdef ESP32
#include <esp_wifi.h>
#endif

namespace adversary {

LanL2Tap::LanL2Tap() : fd_(-1) {}
LanL2Tap::~LanL2Tap() {}

bool LanL2Tap::open() { return false; }
void LanL2Tap::close() { fd_ = -1; }
size_t LanL2Tap::sendRaw(const uint8_t*, size_t) { return 0; }
int LanL2Tap::recvRaw(uint8_t*, size_t, uint32_t) { return -1; }

bool LanL2Tap::getStationMac(uint8_t out[6]) {
    if (!out) return false;
#ifdef ESP32
    return esp_wifi_get_mac(WIFI_IF_STA, out) == ESP_OK;
#else
    return false;
#endif
}

} // namespace adversary
