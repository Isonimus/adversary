/**
 * @file wardriving_log_payload.h
 * @brief Pure builder for WARDRIVING_NETWORK_LOGGED payloads (slice-0196).
 *
 * The emit site sits inside WardrivingManager::writeNetworkToCSV, but the
 * non-trivial piece (wall-clock epoch reconstruction from device uptime)
 * is extracted here so native tests can verify payload shape and epoch
 * arithmetic without pulling in SD, EventBus, or Arduino. Keep the
 * reconstruction formula in lockstep with formatWigleTimestamp in
 * wardriving_manager.cpp: the recorder's row time must match the CSV row
 * time for the deliverable to reconcile.
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <ctime>

#include "core/event_data.h"
#include "modules/wardriving/wardriving_types.h"

namespace adversary {
namespace utils {

/**
 * @brief Build the payload for one row-logged event.
 *
 * @param entry          The flushed NetworkEntry (identity + radio + GPS).
 * @param currentMillis  Device uptime at emit time (millis()).
 * @param currentEpoch   Wall-clock seconds now (TimeManager::now()), or 0
 *                       if the clock is unset.
 * @return WardrivingLogEventData with firstSeenEpoch reconstructed as
 *         currentEpoch - (currentMillis - entry.firstSeenMs)/1000 when
 *         the clock is set, else 0.
 */
inline WardrivingLogEventData makeWardrivingLogPayload(
    const wardriving::NetworkEntry& entry,
    uint32_t currentMillis,
    std::time_t currentEpoch) {
    WardrivingLogEventData out{};

    std::memcpy(out.ssid, entry.ssid, sizeof(out.ssid));
    out.ssid[sizeof(out.ssid) - 1] = '\0';
    std::memcpy(out.bssid, entry.bssid, sizeof(out.bssid));
    out.rssi = entry.rssi;
    out.channel = entry.channel;
    out.security = entry.encryptionType;
    out.obsType = static_cast<uint8_t>(entry.type);
    out.latitude = entry.latitude;
    out.longitude = entry.longitude;
    out.altitude = entry.altitude;
    out.satellites = entry.satellites;
    out.hasGPS = entry.hasGPS;

    if (currentEpoch > 0 && currentMillis >= entry.firstSeenMs) {
        const uint32_t deltaSeconds = (currentMillis - entry.firstSeenMs) / 1000u;
        out.firstSeenEpoch = static_cast<uint32_t>(currentEpoch) - deltaSeconds;
    } else {
        out.firstSeenEpoch = 0;
    }

    return out;
}

}  // namespace utils
}  // namespace adversary
