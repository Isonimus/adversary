/**
 * @file ble_scanner.cpp
 * @brief BLEScanner implementation
 */

#include "ble_scanner.h"
#include "ble_utils.h"
#include "../system/system_manager.h"
#include "utils/log.h"
#include "utils/surveillance_classifier.h"
#include "core/event_bus.h"

#include <cstring>
#include <esp_bt.h>   // esp_bt_controller_get_status() + status enum for teardown fail-loud

namespace adversary {

BLEScanner::BLEScanner() 
    : m_scanning(false)
    , m_scanStartTime(0) {
}

// static bool s_bleInitialized = false; // Removed: Use NimBLEDevice::getInitialized()

void BLEScanner::init() {
    if (NimBLEDevice::getInitialized()) return;
    
    LOG_I("BLE", "Starting NimBLE init (Heap: %u)", (unsigned int)ESP.getFreeHeap());
    NimBLEDevice::init("ADV-BLE");
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    
    // CRITICAL: Explicitly set own address type to PUBLIC.
    // This prevents rc=530 (HCI 0x12) errors when switching from BLE Spam (which uses RANDOM)
    // because NimBLEDevice::m_ownAddrType persists across soft-deinit/re-init cycles.
    NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_PUBLIC);
    
    LOG_I("BLE", "NimBLE initialized (Heap: %u)", (unsigned int)ESP.getFreeHeap());
}

bool BLEScanner::isInitialized() {
    return NimBLEDevice::getInitialized();
}

void BLEScanner::deinit()     { teardown(/*releaseHost=*/false); }
void BLEScanner::deinitFull() { teardown(/*releaseHost=*/true);  }

void BLEScanner::teardown(bool releaseHost) {
    // Never brought up this session: nothing to release.
    if (!NimBLEDevice::getInitialized()) {
        return;
    }

    stopScan();
    delay(50); // Transition time
    clearDevices();

    // Clear internal NimBLE results to free memory before shutdown.
    NimBLEScan* pScan = NimBLEDevice::getScan();
    if (pScan) {
        pScan->clearResults();
    }

    // Teardown noise: NimBLEDevice::deinit chains nimble_port_deinit() ahead
    // of esp_nimble_hci_and_controller_deinit(); in this NimBLE-Arduino
    // version the first call leaves the controller past ENABLED mid-chain,
    // so the second returns ESP_ERR_INVALID_STATE (259) and logs E on the
    // "NimBLEDevice" tag. The cleanup is still functionally complete (the
    // idempotent esp_bt_controller_disable/_deinit later in the chain do
    // run), so the error is purely cosmetic noise on serial.
    //
    // We cannot cheaply suppress it: the arduino-esp32 build lacks
    // CONFIG_LOG_DYNAMIC_LEVEL_CONTROL, so esp_log_level_set is a silent
    // no-op (confirmed 2026-12-06 smoke). A vprintf-filter workaround is
    // intrusive for one cosmetic line. See LEDGER audit "Measure flash
    // cost of enabling CONFIG_LOG_DYNAMIC_LEVEL_CONTROL" for the potential
    // one-flip fix. Until then the E 259 line stays on serial and
    // operators learn to ignore it.
    //
    // What we DO control: our own success INFO line must only fire when
    // the ESP-IDF controller state confirms a real teardown. That is the
    // fail-loud fix below.
    LOG_I("BLE", "Releasing controller radio (deinit %s)...",
          releaseHost ? "true" : "false");

    NimBLEDevice::deinit(releaseHost);

    // Fail-loud oracle grounded in ESP-IDF, not NimBLE's lying init flag.
    // Expected post-state:
    //   releaseHost=true  -> IDLE (fully torn down, host objects freed)
    //   releaseHost=false -> IDLE or INITED (radio released, host may stay)
    // Anything else (ENABLED post-teardown) means the cleanup chain broke.
    const esp_bt_controller_status_t post = esp_bt_controller_get_status();
    const bool okTrue  = (releaseHost  && post == ESP_BT_CONTROLLER_STATUS_IDLE);
    const bool okFalse = (!releaseHost && (post == ESP_BT_CONTROLLER_STATUS_IDLE
                                        || post == ESP_BT_CONTROLLER_STATUS_INITED));
    if (!okTrue && !okFalse) {
        LOG_W("BLE", "deinit(%s) incomplete - controller status=%d after call",
              releaseHost ? "true" : "false", static_cast<int>(post));
        return;
    }

    if (releaseHost) {
        LOG_I("BLE", "Scanner shut down (radio + host objects released)");
    } else {
        LOG_I("BLE", "Scanner shut down (radio released, host objects retained)");
    }
}

void BLEScanner::startScan(uint32_t durationSeconds, bool activeScan) {
    if (m_scanning) return;

    NimBLEScan* pScan = NimBLEDevice::getScan();
    pScan->setAdvertisedDeviceCallbacks(this);
    // Active scan collects scan-response data but, in a continuous scan, leaks a retained
    // device per unique address (see startScan doc / ADR-0103 phase 3); passive keeps the
    // long wardriving scan's memory flat. Interactive, time-boxed scans keep active.
    pScan->setActiveScan(activeScan);
    pScan->setInterval(100);
    pScan->setWindow(99);
    // Callback-only: after onResult fires, NimBLE erases the device instead of
    // retaining it in its internal results vector. Without this the vector defaults
    // to "store all" (maxResults 0xFF) and grows unbounded on a long scan -- fatal
    // during wardriving BOTH mode, where BLE MAC randomization feeds a constant
    // stream of new addresses and the free-heap floor is already low (both radios up).
    // We keep our own capped m_devices list, so NimBLE needs to store nothing.
    pScan->setMaxResults(0);

    // Start asynchronous scan
    if (pScan->start(durationSeconds, nullptr, false)) {
        m_scanning = true;
        m_scanStartTime = millis();
        LOG_I("BLE", "Scan started for %u seconds", (unsigned int)durationSeconds);
    } else {
        LOG_E("BLE", "Failed to start scan");
    }
}

void BLEScanner::stopScan() {
    if (!m_scanning) return;
    
    NimBLEScan* pScan = NimBLEDevice::getScan();
    if (pScan) {
        pScan->stop();
    }
    m_scanning = false;
    LOG_I("BLE", "Scan stopped");
}

std::vector<BLEDeviceInfo> BLEScanner::getDevices() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_devices;
}

void BLEScanner::clearDevices() {
    std::lock_guard<std::mutex> lock(m_mutex);
    bool hadDevices = !m_devices.empty();
    m_devices.clear();
    m_devices.shrink_to_fit(); // CRITICAL: Release memory capacity back to heap
    bleNameCacheReset(m_nameCache);
    if (hadDevices) {
        LOG_I("BLE", "Results cleared (RAM freed)");
    }
}

size_t BLEScanner::getDeviceCount() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_devices.size();
}

void BLEScanner::setPinnedAddress(const uint8_t addr[6]) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::memcpy(m_pinnedAddr, addr, 6);
    m_hasPinnedAddr = true;
}

void BLEScanner::clearPinnedAddress() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_hasPinnedAddr = false;
}

namespace {

// Copy the advertised device's service UUIDs into the passive-classifier slots
// on BLEDeviceInfo (ADR-0189, slice-0190). Fills all 16-bit UUIDs up to the
// bounded array; keeps the first 128-bit UUID seen. 32-bit UUIDs are ignored
// (no classifier consumes them today).
void captureServiceUuids(NimBLEAdvertisedDevice* adv, BLEDeviceInfo& info) {
    info.service_uuid16_count = 0;
    info.has_service_uuid128 = false;
    const size_t count = adv->getServiceUUIDCount();
    for (size_t i = 0; i < count; ++i) {
        NimBLEUUID u = adv->getServiceUUID(i);
        const uint8_t bits = u.bitSize();
        if (bits == 16 && info.service_uuid16_count < BLEDeviceInfo::kMaxServiceUuid16) {
            info.service_uuid16[info.service_uuid16_count++] = static_cast<uint16_t>(
                u.getNative()->u16.value);
        } else if (bits == 128 && !info.has_service_uuid128) {
            const uint8_t* src = u.getNative()->u128.value;
            // NimBLE stores 128-bit UUIDs little-endian; our signature table
            // is the canonical big-endian text form, so reverse on copy.
            for (int b = 0; b < 16; ++b) {
                info.service_uuid128[b] = src[15 - b];
            }
            info.has_service_uuid128 = true;
        }
    }
}

// Publish a BADGE_HIT event for a BLE row with a non-NONE verdict.
void publishBleBadgeHit(const BLEDeviceInfo& dev, const BadgeVerdict& v) {
    adversary::EventData ev(adversary::EventType::BADGE_HIT);
    ev.payload.badgeHit.kind = static_cast<uint8_t>(v.kind);
    ev.payload.badgeHit.tier = static_cast<uint8_t>(v.tier);
    ev.payload.badgeHit.target_kind = static_cast<uint8_t>(BadgeTargetKind::BLE);
    const auto* mac = dev.address.getNative();
    memcpy(ev.payload.badgeHit.target_mac, mac, 6);
    strncpy(ev.payload.badgeHit.label, v.label,
            sizeof(ev.payload.badgeHit.label) - 1);
    ev.payload.badgeHit.label[sizeof(ev.payload.badgeHit.label) - 1] = '\0';
    strncpy(ev.payload.badgeHit.reason, v.reason,
            sizeof(ev.payload.badgeHit.reason) - 1);
    ev.payload.badgeHit.reason[sizeof(ev.payload.badgeHit.reason) - 1] = '\0';
    adversary::EventBus::getInstance().queue(ev);  // ISR-safe path
}

} // namespace

void BLEScanner::onResult(NimBLEAdvertisedDevice* advertisedDevice) {
    if (!advertisedDevice) return;

    std::lock_guard<std::mutex> lock(m_mutex);

    uint8_t addrBytes[6];
    std::memcpy(addrBytes, advertisedDevice->getAddress().getNative(), 6);
    const uint32_t nowMs = millis();
    if (advertisedDevice->haveName()) {
        bleNameCacheInsert(m_nameCache, addrBytes,
                           advertisedDevice->getName().c_str(), nowMs);
    }

    // Check if device already in list
    bool found = false;
    for (auto& dev : m_devices) {
        if (dev.address == advertisedDevice->getAddress()) {
            // Update existing entry
            dev.rssi = advertisedDevice->getRSSI();
            dev.lastSeen = nowMs;
            if (advertisedDevice->haveName()) {
                dev.name = advertisedDevice->getName();
            } else if (dev.name == BLE_NAME_UNKNOWN) {
                char cached[32];
                if (bleNameCacheLookup(m_nameCache, addrBytes, cached, sizeof(cached))) {
                    dev.name = cached;
                }
            }

            // Re-check Fast Pair status (may arrive in scan response)
            dev.isFastPair = ble::isFastPair(advertisedDevice);

            if (advertisedDevice->haveManufacturerData()) {
                std::string mData = advertisedDevice->getManufacturerData();
                if (mData.length() >= 2) {
                    dev.manufacturerId = (uint8_t)mData[0] | ((uint8_t)mData[1] << 8);
                }
            }

            captureServiceUuids(advertisedDevice, dev);
            BadgeVerdict v = classifyBleRowForSurveillance(dev);
            if (v.kind != BadgeKind::NONE && dev.badges.kind == BadgeKind::NONE) {
                dev.badges = v;
                publishBleBadgeHit(dev, v);
            }

            found = true;
            break;
        }
    }

    if (!found) {
        // Add new device
        BLEDeviceInfo info;
        info.address = advertisedDevice->getAddress();
        if (advertisedDevice->haveName()) {
            info.name = advertisedDevice->getName();
        } else {
            char cached[32];
            if (bleNameCacheLookup(m_nameCache, addrBytes, cached, sizeof(cached))) {
                info.name = cached;
            } else {
                info.name = BLE_NAME_UNKNOWN;
            }
        }
        info.rssi = advertisedDevice->getRSSI();
        info.lastSeen = nowMs;
        info.isFastPair = ble::isFastPair(advertisedDevice);

        info.manufacturerId = 0xFFFF;
        if (advertisedDevice->haveManufacturerData()) {
            std::string mData = advertisedDevice->getManufacturerData();
            if (mData.length() >= 2) {
                info.manufacturerId = (uint8_t)mData[0] | ((uint8_t)mData[1] << 8);
            }
        }

        captureServiceUuids(advertisedDevice, info);
        BadgeVerdict v = classifyBleRowForSurveillance(info);
        if (v.kind != BadgeKind::NONE) {
            info.badges = v;
            publishBleBadgeHit(info, v);
        }

        // Per-device discovery emit for the raw session log (ADR-0033 / slice-0193).
        // Fires once per newly-seen address this session (the `!found` branch), not on
        // every re-sight; m_devices already de-duplicates by address.
        {
            adversary::EventData found(adversary::EventType::BLE_DEVICE_FOUND);
            strncpy(found.payload.ble.name, info.name.c_str(),
                    sizeof(found.payload.ble.name) - 1);
            found.payload.ble.name[sizeof(found.payload.ble.name) - 1] = '\0';
            memcpy(found.payload.ble.address, addrBytes, 6);
            found.payload.ble.rssi = static_cast<int8_t>(info.rssi);
            found.payload.ble.addressType = 0;
            adversary::EventBus::getInstance().queue(found);  // ISR-safe
        }

        // Limit list size
        if (m_devices.size() < MAX_DEVICES) {
            m_devices.push_back(info);
        } else {
            // Replace oldest non-pinned (issue #87): the tracker pins its locked
            // target via setPinnedAddress() so a silent-window gap can't let a
            // flood of unknown advertisers evict it. With one pin and 50 slots,
            // a non-pinned slot always exists.
            size_t oldestIdx = 0;
            uint32_t oldestTime = 0;
            bool foundNonPinned = false;
            for (size_t i = 0; i < m_devices.size(); ++i) {
                if (m_hasPinnedAddr &&
                    std::memcmp(m_devices[i].address.getNative(), m_pinnedAddr, 6) == 0) {
                    continue;
                }
                if (!foundNonPinned || m_devices[i].lastSeen < oldestTime) {
                    oldestIdx = i;
                    oldestTime = m_devices[i].lastSeen;
                    foundNonPinned = true;
                }
            }
            if (foundNonPinned) {
                m_devices[oldestIdx] = info;
            }
            // else: every slot pinned (shouldn't happen with one pin); drop the
            // new advert rather than evict the pinned target.
        }
    }
}

} // namespace adversary
