/**
 * @file ble_scanner.h
 * @brief Singleton for BLE device scanning using NimBLE
 */

#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <vector>
#include <mutex>

#include "ble_name_cache.h"
#include "utils/passive_classifier.h"

namespace adversary {

/**
 * @struct BLEDeviceInfo
 * @brief Simplified structure to hold discovered BLE device data
 */
struct BLEDeviceInfo {
    NimBLEAddress address;
    std::string name;
    int rssi;
    bool isFastPair;
    uint16_t manufacturerId;
    std::string serviceData;
    uint32_t lastSeen;

    // Service UUID capture for passive classifiers (ADR-0189).
    // Bounded arrays keep the row copyable and the classifier pure (no NimBLE dep).
    static constexpr size_t kMaxServiceUuid16 = 8;
    uint16_t service_uuid16[kMaxServiceUuid16] = {0};
    uint8_t  service_uuid16_count = 0;
    uint8_t  service_uuid128[16] = {0};   // first 128-bit service UUID seen (big-endian bytes)
    bool     has_service_uuid128 = false;

    BadgeVerdict badges;                  ///< Passive-classifier verdict (ADR-0189); default NONE.
};

// Placeholder stored in BLEDeviceInfo::name when the advertiser broadcasts no name (NimBLE
// haveName() is false). It is a display stand-in, not a real name, so most advertisers carry
// it; a consumer that wants to show the address instead must test hasAdvertisedName() rather
// than name.empty(), which never fires while this stand-in is in force.
constexpr const char* BLE_NAME_UNKNOWN = "Unknown";

// True when the device advertised a usable name (not absent, not the BLE_NAME_UNKNOWN stand-in).
inline bool hasAdvertisedName(const BLEDeviceInfo& device) {
    return !device.name.empty() && device.name != BLE_NAME_UNKNOWN;
}

class BLEScanner : public NimBLEAdvertisedDeviceCallbacks {
public:
    static BLEScanner& getInstance() {
        static BLEScanner instance;
        return instance;
    }

    /**
     * @brief Initialize NimBLE and local state
     */
    void init();

    /**
     * @brief Release the radio but keep the NimBLE host objects.
     *
     * Use this when another path may re-arm BLE shortly (the wardriving
     * mid-session WIFI_ONLY flip): the ~5-10 KB of host state stays
     * allocated so the next `init()` is cheap. Pair with `deinitFull()`
     * at genuine teardown where keeping the host state is wasted.
     */
    void deinit();

    /**
     * @brief Fully tear down NimBLE and release host objects too.
     *
     * Same prelude as `deinit()`, but calls `NimBLEDevice::deinit(true)`
     * so the host state (~5-10 KB) is also freed. Use at session end
     * (`WardrivingManager::stopSession`, etc.), not mid-session.
     */
    void deinitFull();

    /**
     * @brief Check if NimBLE is currently initialized
     */
    static bool isInitialized();

    /**
     * @brief Start an asynchronous scan
     * @param durationSeconds 0 for continuous (manual stop)
     * @param activeScan true sends SCAN_REQ to collect scan-response data (names,
     *        services); false is passive (listen only). Passive is required for a
     *        long *continuous* scan, because active + continuous + legacy ADV_IND makes
     *        NimBLE retain a NimBLEAdvertisedDevice per unique address while it waits for
     *        a scan response, and the maxResults=0 erase only runs after the callback
     *        fires (NimBLEScan.cpp:143-158); DISC_COMPLETE, which would flush them, never
     *        fires in continuous mode. Under BLE MAC randomization that vector grows
     *        unbounded and exhausts the heap (ADR-0103 phase 3). Passive scan reports each
     *        advertisement immediately, so the device is erased at once and memory stays
     *        flat, at the cost of scan-response-only fields.
     */
    void startScan(uint32_t durationSeconds = 0, bool activeScan = true);

    /**
     * @brief Stop current scan
     */
    void stopScan();

    /**
     * @brief Check if scanning is active
     */
    bool isScanning() const { return m_scanning; }

    /**
     * @brief Get a copy of discovered devices
     */
    std::vector<BLEDeviceInfo> getDevices();

    /**
     * @brief Clear results list
     */
    void clearDevices();

    /**
     * @brief Get count of discovered devices
     */
    size_t getDeviceCount();

    /**
     * @brief Mark an address as pinned so the eviction loop in onResult() will
     *        never replace that slot when the list is full. BleTrackerScreen
     *        sets this to its locked target on show() and clears on hide().
     *
     * Rationale (issue #87): in a BLE-dense environment (phones, earbuds,
     * tags, randomised MACs), the 50-slot list fills in seconds. The locked
     * target's own silent window of 1-2 s makes it the oldest-lastSeen entry;
     * without a pin, the eviction loop replaces it with the next unknown
     * advertiser, and the tracker's memcmp-poll then finds nothing and
     * flips to Lost at the 3 s staleMs mark on every device.
     */
    void setPinnedAddress(const uint8_t addr[6]);
    void clearPinnedAddress();

    // NimBLE callback implementation
    void onResult(NimBLEAdvertisedDevice* advertisedDevice) override;

private:
    BLEScanner();
    ~BLEScanner() = default;
    BLEScanner(const BLEScanner&) = delete;
    BLEScanner& operator=(const BLEScanner&) = delete;

    // Shared body of deinit()/deinitFull(). releaseHost=true calls
    // NimBLEDevice::deinit(true) so host objects are freed too.
    void teardown(bool releaseHost);

    std::vector<BLEDeviceInfo> m_devices;
    mutable std::mutex m_mutex;
    bool m_scanning;
    uint32_t m_scanStartTime;

    // Eviction pin (issue #87). Guarded by m_mutex; written only via
    // set/clearPinnedAddress(), read only by onResult()'s eviction path.
    bool m_hasPinnedAddr = false;
    uint8_t m_pinnedAddr[6] = {};

    // Carries names across NimBLE's forgetful setMaxResults(0) mode, so devices
    // that advertise their name in a scan-response packet don't stick on
    // BLE_NAME_UNKNOWN (slice-0192).
    BleNameCache m_nameCache;
    
    static const size_t MAX_DEVICES = 50;
};

} // namespace adversary
