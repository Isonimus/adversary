#pragma once

/**
 * @file handshake_save.h
 * @brief Unified handshake saving with toast feedback and error logging
 * 
 * Consolidates handshake save logic to ensure consistent behavior:
 * - PCAP file creation with radiotap headers
 * - Metadata JSON generation
 * - Capture registry updates
 * - User feedback via toasts
 * - Error logging to SD card
 */

#include <cstdint>
#include <cstring>
#include <string>

#include "../modules/capture/handshake_capture.h"
#include "../modules/storage/handshake_metadata.h"
#include "../modules/storage/capture_registry.h"
#include "../modules/pcap/pcap_writer.h"
#include "../modules/gps/gps_manager.h"
#include "../modules/system/time_manager.h"
#include "../config/config.h"
#include "handshake_utils.h"
#include "handshake_quality.h"
#include "error_logger.h"
#include "filename_utils.h"
#include "hc22000_format.h"
#include "utils/log.h"
#include "core/event_bus.h"
#include "core/event_data.h"

#ifdef ESP32
#include "../ui/components/toast_manager.h"
#include "../ui/components/status_bar.h"  // declares adversary::ui::g_gpsDetected (used below)
#endif

namespace adversary {
namespace handshake_save {

// ============================================================================
// hashcat 22000 (.hc22000) line generation
//
// pwncrack accepts .22000 lines (PMKID WPA*01 and 4-way WPA*02) — not raw
// .pcap — so we synthesise them on-device at capture time from the data we
// already keep in CapturedHandshake. WPA-SEC takes the .pcap; pwncrack takes
// the .22000; the two services are complementary. The line builders live in
// hc22000_format.h (pure + unit-tested).
// ============================================================================

/// Write the canonical "{ssid}.22000" file (same stem as the .pcap) containing
/// every hashcat line we can build for this capture: the WPA*02 4-way line and,
/// when present, the WPA*01 PMKID line. Overwrites so a re-capture regenerates.
inline bool writeHandshake22000(const char* ssid, const CapturedHandshake& hs,
                                bool hasPMKID, const CapturedPMKID& pmkid) {
#ifdef ESP32
    char eapolLine[1024];
    bool haveEapol = hc22000::buildEapolLine(hs, eapolLine, sizeof(eapolLine));
    if (!haveEapol && !hasPMKID) return false;  // nothing pwncrack can use

    if (!SD.exists(config::SD_HANDSHAKES_PATH)) {
        SD.mkdir(config::SD_HANDSHAKES_PATH);
    }
    char path[128];
    filename_utils::getHc22000Path(ssid, path, sizeof(path));  // one canonical name (ADR-0141)
    SD.remove(path);  // clean rewrite

    File file = SD.open(path, FILE_WRITE);
    if (!file) {
        LOG_E("HC22000", "Failed to open %s", path);
        return false;
    }
    if (haveEapol) {
        file.print(eapolLine);
        file.print("\n");
    }
    if (hasPMKID) {
        char pmkidLine[256];
        if (hc22000::buildPmkidLine(pmkid, pmkidLine, sizeof(pmkidLine))) {
            file.print(pmkidLine);
            file.print("\n");
        }
    }
    file.close();
    LOG_I("HC22000", "Wrote %s (eapol=%d pmkid=%d)", path, haveEapol, hasPMKID);
    return true;
#else
    (void)ssid; (void)hs; (void)hasPMKID; (void)pmkid;
    return false;
#endif
}

/**
 * @brief Result of a handshake save operation
 */
struct SaveResult {
    bool success;
    char filename[128];
    char message[64];
    
    SaveResult() : success(false) {
        filename[0] = '\0';
        message[0] = '\0';
    }
};

/**
 * @brief Save a captured handshake to SD card with full metadata
 * 
 * This is the unified save function that should be used everywhere.
 * It handles:
 * - Validation
 * - PCAP creation with radiotap headers
 * - Metadata JSON generation
 * - Capture registry update
 * - Toast feedback to user
 * - Error logging
 * 
 * @param capture The handshake capture module
 * @param pcapWriter PcapWriter instance to use for writing
 * @param showToast Whether to show toast notifications (default: true)
 * @return SaveResult with success status and filename
 */
/**
 * @brief A cracked password worth carrying across a re-save of the same network.
 */
struct PreservedCrack {
    bool found = false;
    char password[65] = {0};
    uint32_t crackedAt = 0;
};

/**
 * @brief Look up a prior CRACKED password for (bssid, ssid) to preserve across a re-save.
 *
 * BSSID-gated (ADR-0139 discussion): the cracked password is only carried over when the
 * re-captured AP has the SAME BSSID, so two different APs sharing an SSID cannot inherit each
 * other's PSK. Same-BSSID PSK rotation stays the one documented staleness vector, which is not
 * detectable on-device (there is no local WPA PSK verification; cracking is off-device).
 * Keyed by SSID through getMetadata (which extracts the SSID from the canonical filename), so
 * it works whether the prior capture was a 4-way .pcap or a PMKID .22000.
 */
inline PreservedCrack lookupCrackedForResave(const uint8_t bssid[6], const char* ssid) {
    PreservedCrack out;
#ifdef ESP32
    if (!ssid || ssid[0] == '\0') return out;
    char path[80];
    filename_utils::getHandshakePath(ssid, path, sizeof(path));
    const char* base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    const HandshakeMetadata* m = CaptureRegistry::getInstance().getMetadata(base);
    if (!m) return out;
    if (m->wpaSecStatus != WpaSecStatus::CRACKED) return out;
    if (memcmp(m->bssid, bssid, 6) != 0) return out;  // BSSID gate: same AP only
    out.found = true;
    strncpy(out.password, m->wpaSecPassword, sizeof(out.password) - 1);
    out.crackedAt = m->wpaSecCrackedAt;
#else
    (void)bssid;
    (void)ssid;
#endif
    return out;
}

inline SaveResult saveHandshakeToPcap(HandshakeCapture& capture,
                                       PcapWriter& pcapWriter,
                                       bool showToast = true) {
    SaveResult result;
    const auto& hs = capture.getHandshake();
    
    // Validate handshake
    if (!hs.isMinimumValid()) {
        logger::logWarning("HandshakeSave", "Handshake incomplete - not saving");
        strncpy(result.message, "Handshake incomplete", sizeof(result.message) - 1);
        return result;
    }
    
    // Generate filename using simplified SSID-based naming
    char filename[80];
    filename_utils::getHandshakePath(hs.ssid, filename, sizeof(filename));
    
    // Carry a prior CRACKED password across this re-save, but only for the same BSSID
    // (ADR-0139 discussion): an SSID collision must not inherit another AP's PSK.
    const PreservedCrack preserved = lookupCrackedForResave(hs.apBssid, hs.ssid);
#ifdef ESP32
    if (preserved.found) LOG_D("HSSAVE", "Preserving cracked password for %s", hs.ssid);
#endif

    // Open PCAP file
    if (!pcapWriter.open(filename, PcapLinkType::IEEE802_11_RADIOTAP)) {
        logger::logError("HandshakeSave", "Failed to open PCAP file");
#ifdef ESP32
        if (showToast) {
            ToastManager::getInstance().show("SD Write Failed!", ToastType::ERROR, ToastPriority::PRIORITY_HIGH, 3000);
        }
#endif
        strncpy(result.message, "SD Write Failed", sizeof(result.message) - 1);
        return result;
    }
    
    // Set channel for radiotap header
    pcapWriter.setChannel(hs.channel);
    
    // Write frames in order: Beacon -> M1 -> M2 -> M3 -> M4
    uint32_t timestamp = 0;
    int packetsWritten = 0;
    
#ifdef ESP32
    LOG_D("HSSAVE", "hasBeacon=%d beaconLen=%u", hs.hasBeacon(), (unsigned)hs.beaconLen);
    LOG_D("HSSAVE", "hasM1=%d M1Len=%u, hasM2=%d M2Len=%u", hs.hasMsg1, hs.msg1Len, hs.hasMsg2, hs.msg2Len);
    LOG_D("HSSAVE", "hasM3=%d M3Len=%u, hasM4=%d M4Len=%u", hs.hasMsg3, hs.msg3Len, hs.hasMsg4, hs.msg4Len);
#endif

    if (hs.hasBeacon()) {
        const size_t beaconLen = hs.beaconLen;
        // Sanity check beacon size (slice-0244: ceiling raised to 1024 B for 11n/ac/ax)
        if (beaconLen > CapturedHandshake::BEACON_MAX_LEN || beaconLen < 10) {
            LOG_W("HSSAVE", "Suspicious beacon len: %u", (unsigned)beaconLen);
        }
        pcapWriter.writePacketWithRadiotap(hs.beaconData, (uint16_t)beaconLen, timestamp++);
        packetsWritten++;
    }
    if (hs.hasMsg1 && hs.msg1Len > 0) {
        pcapWriter.writePacketWithRadiotap(hs.msg1Data, hs.msg1Len, timestamp++);
        packetsWritten++;
    }
    if (hs.hasMsg2 && hs.msg2Len > 0) {
        pcapWriter.writePacketWithRadiotap(hs.msg2Data, hs.msg2Len, timestamp++);
        packetsWritten++;
    }
    if (hs.hasMsg3 && hs.msg3Len > 0) {
        pcapWriter.writePacketWithRadiotap(hs.msg3Data, hs.msg3Len, timestamp++);
        packetsWritten++;
    }
    if (hs.hasMsg4 && hs.msg4Len > 0) {
        pcapWriter.writePacketWithRadiotap(hs.msg4Data, hs.msg4Len, timestamp++);
        packetsWritten++;
    }
    
    pcapWriter.close();
    
#ifdef ESP32
    LOG_D("HSSAVE", "Wrote %d packets, %u bytes", packetsWritten, pcapWriter.getBytesWritten());
#endif
    
    // Prepare metadata
    HandshakeMetadata metadata;
    strncpy(metadata.ssid, hs.ssid, sizeof(metadata.ssid) - 1);
    memcpy(metadata.bssid, hs.apBssid, 6);
    metadata.channel = hs.channel;
    strncpy(metadata.type, utils::getHandshakeTypeString(hs, capture.hasPMKID()), sizeof(metadata.type) - 1);
    
#ifdef ESP32
    // Real Unix epoch once NTP/GPS/SD time is available — this value now persists
    // into the manifest record, so avoid baking in seconds-since-boot.
    metadata.capturedAt = TimeManager::getInstance().isSynced()
                              ? (uint32_t)TimeManager::getInstance().now()
                              : (uint32_t)(millis() / 1000);
#else
    metadata.capturedAt = 0;
#endif
    
    metadata.hasMsg1 = hs.hasMsg1;
    metadata.hasMsg2 = hs.hasMsg2;
    metadata.hasMsg3 = hs.hasMsg3;
    metadata.hasMsg4 = hs.hasMsg4;
    metadata.hasPMKID = capture.hasPMKID();

    // Crackability-based tier shared with the list render (slice-0173): the stored
    // byte and the displayed percent come from the same helper, so they can't drift.
    metadata.quality = utils::computeHandshakeQuality(utils::HandshakeQualityFlags{
        hs.hasMsg1, hs.hasMsg2, hs.hasMsg3, hs.hasMsg4, metadata.hasPMKID});
    metadata.signalStrength = hs.signalStrength;  // Use captured signal strength
    metadata.wpaSecStatus = hs.isWpaSecValid() ? WpaSecStatus::NOT_UPLOADED : WpaSecStatus::INCOMPLETE;
    
    // GPS geolocation (if module detected and has valid fix)
#ifdef ESP32
    LOG_D("HSSAVE", "g_gpsDetected=%d", adversary::ui::g_gpsDetected);
    if (adversary::ui::g_gpsDetected) {
        const auto& gpsData = GPSManager::getInstance().getCurrentData();
        LOG_D("HSSAVE", "GPS lastUpdate=%lu, valid=%d, sats=%d, fix=%d",
              gpsData.lastUpdateMs, gpsData.coordinate.valid,
              gpsData.coordinate.satellites, gpsData.coordinate.fixQuality);
        LOG_D("HSSAVE", "GPS lat=%.6f, lon=%.6f, alt=%.1f",
              gpsData.coordinate.latitude, gpsData.coordinate.longitude,
              gpsData.coordinate.altitude);

        if (gpsData.coordinate.valid) {
            metadata.hasGPS = true;
            metadata.latitude = gpsData.coordinate.latitude;
            metadata.longitude = gpsData.coordinate.longitude;
            metadata.altitude = gpsData.coordinate.altitude;
            metadata.satellites = gpsData.coordinate.satellites;
            LOG_D("HSSAVE", "GPS data saved to metadata!");
        } else {
            LOG_D("HSSAVE", "GPS fix not valid - not saving");
        }
    } else {
        LOG_D("HSSAVE", "GPS module not detected");
    }
#endif
    
    // Apply preserved password if we had a cracked password before (same BSSID only).
    if (preserved.found && preserved.password[0] != '\0') {
        metadata.wpaSecStatus = WpaSecStatus::CRACKED;
        strncpy(metadata.wpaSecPassword, preserved.password, sizeof(metadata.wpaSecPassword) - 1);
        metadata.wpaSecCrackedAt = preserved.crackedAt;
    }
    
    // Emit the canonical "{ssid}.22000" (hashcat lines) next to the .pcap so the
    // capture can be uploaded to pwncrack (which takes .22000, not .pcap). Includes
    // the WPA*02 4-way line and, if present, the WPA*01 PMKID line. Done BEFORE the
    // manifest write so the record records whether a .22000 exists (drives the
    // pwncrack sync count without per-file SD checks).
    metadata.has22000 = writeHandshake22000(hs.ssid, hs, capture.hasPMKID(), capture.getPMKID());

    // Persist via the registry only: addHandshake() writes a full BSSID-bearing
    // record to the manifest (the single source of truth). The per-file .json
    // sidecar was retired in the storage rework — no more dual-write/staleness.
    CaptureRegistry::getInstance().addHandshake(hs.ssid, &metadata, 0, metadata.wpaSecStatus);
    
    // Copy results
    strncpy(result.filename, filename, sizeof(result.filename) - 1);
    snprintf(result.message, sizeof(result.message), "Saved: %s", hs.ssid);
    result.success = true;

    // Report-worthy save marker for the raw session log (ADR-0033 / slice-0193).
    // Fires AFTER the SD write + manifest commit succeeded, so a subscriber can
    // trust the artifact exists.
    {
        EventData savedEvt(EventType::HANDSHAKE_SAVED);
        strncpy(savedEvt.payload.handshake.filename, filename,
                sizeof(savedEvt.payload.handshake.filename) - 1);
        savedEvt.payload.handshake.filename[sizeof(savedEvt.payload.handshake.filename) - 1] = '\0';
        strncpy(savedEvt.payload.handshake.ssid, hs.ssid,
                sizeof(savedEvt.payload.handshake.ssid) - 1);
        savedEvt.payload.handshake.ssid[sizeof(savedEvt.payload.handshake.ssid) - 1] = '\0';
        memcpy(savedEvt.payload.handshake.bssid, hs.apBssid, 6);
        savedEvt.payload.handshake.channel = hs.channel;
        savedEvt.payload.handshake.type = 0;  // 4WAY
        EventBus::getInstance().publish(savedEvt);
    }

    // Show success toast
#ifdef ESP32
    if (showToast) {
        char toastMsg[48];
        snprintf(toastMsg, sizeof(toastMsg), "Saved: %.20s.pcap", hs.ssid);
        ToastManager::getInstance().show(toastMsg, ToastType::SUCCESS, ToastPriority::PRIORITY_MEDIUM, 2500);
    }
    
    LOG_I("HSSAVE", "Saved: %s (%d packets)", filename, packetsWritten);
#endif
    
    return result;
}

/**
 * @brief Save PMKID in hashcat 22000 format
 * 
 * @param pmkid CapturedPMKID data structure from HandshakeCapture
 * @param showToast Whether to show toast notification
 * @return SaveResult with success status and filename
 */
inline SaveResult savePMKIDToFile(const CapturedPMKID& pmkid, bool showToast = true) {
    SaveResult result;
    
    // Generate the canonical "{sanitize(ssid)}.22000" path (ADR-0141): the SAME name the 4-way
    // producer and the Captures pwncrack sync build, so the sync actually finds this file.
    // (The old "{ssid}_{bssid}.22000" suffix was unknown to the sync, so every PMKID upload
    // failed SD.open and stayed NOT SENT. Same-SSID/different-AP file collision is the
    // pre-existing SSID-file-keyed store limitation, shared with the .pcap path.)
    char filename[128];
    filename_utils::getHc22000Path(pmkid.ssid, filename, sizeof(filename));
    
#ifdef ESP32
    // Create directory if needed
    if (!SD.exists(config::SD_HANDSHAKES_PATH)) {
        SD.mkdir(config::SD_HANDSHAKES_PATH);
    }
    
    // Open file. FILE_WRITE on Arduino ESP32 SD is append semantics, which on
    // re-capture of the same SSID would accumulate duplicate PMKID lines that
    // pwncrack then ingests as dupes. Match the 4-way path (saveHc22000File):
    // remove first so each open is a clean rewrite.
    SD.remove(filename);
    File file = SD.open(filename, FILE_WRITE);
    if (!file) {
        logger::logError("PMKIDSave", "Failed to open file for PMKID");
        if (showToast) {
            ToastManager::getInstance().show("SD Write Failed!", ToastType::ERROR, ToastPriority::PRIORITY_HIGH, 3000);
        }
        strncpy(result.message, "SD Write Failed", sizeof(result.message) - 1);
        return result;
    }
    
    // Write the hashcat 22000 PMKID line (mode 01 = PMKID only).
    char pmkidLine[256];
    if (!hc22000::buildPmkidLine(pmkid, pmkidLine, sizeof(pmkidLine))) {
        logger::logError("PMKIDSave", "Failed to build PMKID hc22000 line");
        file.close();
        SD.remove(filename);  // don't leave an empty .22000 behind
        strncpy(result.message, "PMKID encode failed", sizeof(result.message) - 1);
        return result;
    }
    file.print(pmkidLine);
    file.print("\n");

    file.close();

    // Register a full BSSID-bearing record, exactly like the 4-way path (ADR-0139): a bare
    // addHandshake(ssid) only creates an in-memory summary, which skips the network this
    // session but is NOT persisted to the manifest, so after a reboot the registry rebuilds
    // without it and Auto Hunt/scanner retarget an AP we already have a PMKID for. Passing
    // metadata persists it and marks has22000 so the pwncrack sync sees the .22000.
    HandshakeMetadata metadata;
    strncpy(metadata.ssid, pmkid.ssid, sizeof(metadata.ssid) - 1);
    memcpy(metadata.bssid, pmkid.bssid, 6);
    metadata.channel = pmkid.channel;
    strncpy(metadata.type, "PMKID", sizeof(metadata.type) - 1);
    metadata.hasPMKID = true;
    metadata.has22000 = true;  // the WPA*01 PMKID line was just written above
    metadata.quality = utils::computeHandshakeQuality(utils::HandshakeQualityFlags{
        false, false, false, false, true});    // PMKID-only path: helper returns 100
    // PMKID-only has no beacon+M1+M2 pcap, so it is not WPA-SEC (pcap) uploadable; it is
    // pwncrack-uploadable via the .22000. Mark WPA-SEC INCOMPLETE, matching the 4-way path's
    // treatment of a capture that is not WPA-SEC valid.
    metadata.wpaSecStatus = WpaSecStatus::INCOMPLETE;
    // Carry a prior CRACKED password across this re-save, same-BSSID only (ADR-0139). Looked up
    // before addHandshake below overwrites the record. Parity with the 4-way path.
    const PreservedCrack preserved = lookupCrackedForResave(pmkid.bssid, pmkid.ssid);
    if (preserved.found && preserved.password[0] != '\0') {
        metadata.wpaSecStatus = WpaSecStatus::CRACKED;
        strncpy(metadata.wpaSecPassword, preserved.password, sizeof(metadata.wpaSecPassword) - 1);
        metadata.wpaSecCrackedAt = preserved.crackedAt;
    }
    metadata.capturedAt = TimeManager::getInstance().isSynced()
                              ? (uint32_t)TimeManager::getInstance().now()
                              : (uint32_t)(millis() / 1000);
    // GPS geolocation (same source and guard as the 4-way path above).
    if (adversary::ui::g_gpsDetected) {
        const auto& gpsData = GPSManager::getInstance().getCurrentData();
        if (gpsData.coordinate.valid) {
            metadata.hasGPS = true;
            metadata.latitude = gpsData.coordinate.latitude;
            metadata.longitude = gpsData.coordinate.longitude;
            metadata.altitude = gpsData.coordinate.altitude;
            metadata.satellites = gpsData.coordinate.satellites;
        }
    }
    CaptureRegistry::getInstance().addHandshake(pmkid.ssid, &metadata, 0, metadata.wpaSecStatus);

    // Success
    strncpy(result.filename, filename, sizeof(result.filename) - 1);
    snprintf(result.message, sizeof(result.message), "PMKID: %s", pmkid.ssid);
    result.success = true;

    // Report-worthy save marker for the raw session log (ADR-0033 / slice-0193).
    {
        EventData savedEvt(EventType::HANDSHAKE_SAVED);
        strncpy(savedEvt.payload.handshake.filename, filename,
                sizeof(savedEvt.payload.handshake.filename) - 1);
        savedEvt.payload.handshake.filename[sizeof(savedEvt.payload.handshake.filename) - 1] = '\0';
        strncpy(savedEvt.payload.handshake.ssid, pmkid.ssid,
                sizeof(savedEvt.payload.handshake.ssid) - 1);
        savedEvt.payload.handshake.ssid[sizeof(savedEvt.payload.handshake.ssid) - 1] = '\0';
        memcpy(savedEvt.payload.handshake.bssid, pmkid.bssid, 6);
        savedEvt.payload.handshake.channel = pmkid.channel;
        savedEvt.payload.handshake.type = 1;  // PMKID
        EventBus::getInstance().publish(savedEvt);
    }
    
    if (showToast) {
        char toastMsg[48];
        snprintf(toastMsg, sizeof(toastMsg), "PMKID: %.20s", pmkid.ssid);
        ToastManager::getInstance().show(toastMsg, ToastType::SUCCESS, ToastPriority::PRIORITY_MEDIUM, 2500);
    }
    
    LOG_I("PMKIDSAVE", "Saved: %s", filename);
#else
    // Native build - just mark success
    strncpy(result.filename, filename, sizeof(result.filename) - 1);
    result.success = true;
#endif
    
    return result;
}

} // namespace handshake_save
} // namespace adversary
