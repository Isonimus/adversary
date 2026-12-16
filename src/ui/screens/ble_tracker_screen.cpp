/**
 * @file ble_tracker_screen.cpp
 * @brief BleTrackerScreen implementation (ADR-0128, slice-0129).
 */

#include "ble_tracker_screen.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "config/config.h"
#include "ui/theme.h"
#include "ui/components/status_bar.h"
#include "modules/ble/ble_utils.h"
#include "modules/system/system_manager.h"

namespace adversary {

namespace {

// Re-poll the scanner's device list at this cadence. Advertisements arrive faster than this,
// but a tighter poll just copies the list more often for no visible gain; the EWMA and age
// counter are driven off the sample timestamps, not the poll rate.
constexpr uint32_t POLL_INTERVAL_MS = 200;

const char* stateLabel(ProximityState state) {
    switch (state) {
        case ProximityState::Acquiring: return "ACQUIRING";
        case ProximityState::Tracking:  return "TRACKING";
        case ProximityState::Lost:      return "SIGNAL LOST";
        case ProximityState::Dropped:   return "LOST";
    }
    return "";
}

const char* bandLabel(ProximityBand band) {
    switch (band) {
        case ProximityBand::Close: return "CLOSE";
        case ProximityBand::Mid:   return "MID";
        case ProximityBand::Far:   return "FAR";
    }
    return "";
}

const char* trendLabel(ProximityTrend trend) {
    switch (trend) {
        case ProximityTrend::Approaching: return "GETTING CLOSER";
        case ProximityTrend::Receding:    return "GETTING FARTHER";
        case ProximityTrend::Steady:      return "HOLDING STEADY";
    }
    return "";
}

} // namespace

BleTrackerScreen::BleTrackerScreen()
    : m_scanner(BLEScanner::getInstance())
    , m_tracker(kDefaultProximityConfig)
    , m_targetAddr{}
    , m_haveTarget(false)
    , m_targetHasName(false)
    , m_lastRssi(0)
    , m_lastFedSeen(0)
    , m_active(false)
    , m_shouldExit(false)
    , m_needsRedraw(true)
    , m_isInitializing(false)
    , m_scanStartFailed(false)
    , m_rotated(false)
    , m_rotatedAt(0)
    , m_pendingInit(0)
    , m_lastPoll(0) {
}

void BleTrackerScreen::setParams(const ScreenParams& params) {
    memcpy(m_targetAddr, params.bssid, 6);
    // Canonical MAC string: getNative() order is little-endian, so print high byte first
    // (matches ble::addressToString).
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             m_targetAddr[5], m_targetAddr[4], m_targetAddr[3],
             m_targetAddr[2], m_targetAddr[1], m_targetAddr[0]);
    m_targetMac = mac;
    const bool nameFromAdvert = params.ssid[0] != '\0'
                                && std::string(params.ssid) != BLE_NAME_UNKNOWN;
    m_targetName = nameFromAdvert ? params.ssid : m_targetMac;
    m_targetHasName = nameFromAdvert;
    m_haveTarget = true;
    m_lastFedSeen = 0;
    m_lastRssi = 0;
    m_rotated = false;
    m_rotatedAt = 0;
    m_tracker.reset();
}

void BleTrackerScreen::show() {
    m_active = true;
    m_shouldExit = false;
    m_needsRedraw = true;
    m_lastPoll = 0;
    m_scanStartFailed = false;

    footerHints_.setHints({
        {'`', "Back", true}
    });
    footerHints_.setFocus(false);

    // Only free memory for the BLE session if it is not already up: navigating here from the
    // BLE scanner leaves NimBLE initialized, and a destructive deinit/init cycle is wasteful
    // (same optimization as BleScannerScreen::show).
    if (!BLEScanner::isInitialized()) {
        SystemManager::getInstance().prepareForMemoryIntensiveTask(false);
    }

    // Pin our locked target in the scanner's device list so the 50-slot eviction
    // cannot replace it with the next unknown advertiser during the target's own
    // silent window (issue #87).
    if (m_haveTarget) {
        m_scanner.setPinnedAddress(m_targetAddr);
    }

    // Defer radio init to update() to flatten the call stack (WindowOverflow avoidance),
    // exactly as the scanner does.
    m_isInitializing = true;
    m_pendingInit = 2;
}

void BleTrackerScreen::hide() {
    m_active = false;
    m_scanner.stopScan();
    m_scanner.clearPinnedAddress();
    m_scanner.clearDevices();
    SystemManager::getInstance().restoreFromMemoryIntensiveTask();
}

void BleTrackerScreen::update() {
    if (!m_active) return;

    if (m_isInitializing && m_pendingInit > 0) {
        if (--m_pendingInit == 0) {
            m_scanner.init();
            m_isInitializing = false;
            // Passive + continuous: required for a long single-target lock without the
            // unbounded heap growth active+continuous scans cause (ADR-0103).
            m_scanner.startScan(0, false);
            // Fail-loud: if NimBLE refused to start, m_scanning stays false and the
            // tracker would otherwise sit on ACQUIRING forever. render() reads this
            // and surfaces a visible error state.
            if (!m_scanner.isScanning()) {
                m_scanStartFailed = true;
            }
        }
        m_needsRedraw = true;
        return;
    }

    if (!m_haveTarget) return;

    if (millis() - m_lastPoll >= POLL_INTERVAL_MS) {
        m_lastPoll = millis();

        // Feed the tracker every fresh advertisement from the locked address (onResult
        // refreshes rssi + lastSeen per advert; a repeated lastSeen means no new advert).
        std::vector<BLEDeviceInfo> devices = m_scanner.getDevices();
        bool matched = false;
        for (auto& dev : devices) {
            if (memcmp(dev.address.getNative(), m_targetAddr, 6) == 0) {
                matched = true;
                if (dev.lastSeen != m_lastFedSeen) {
                    m_tracker.addSample(dev.rssi, dev.lastSeen);
                    m_lastFedSeen = dev.lastSeen;
                    m_lastRssi = dev.rssi;
                }
                break;
            }
        }

        // Soft re-latch: when the pinned slot has been silent past kRelatchSilenceMs,
        // the physical device is most likely still advertising under a rotated MAC
        // (iOS RPA / modern Android). Try to find a unique fresh candidate and re-pin.
        //
        // Priority: a unique advertised-name match beats an RSSI-close match (names
        // survive MAC rotation on iOS/Android). Any ambiguity (two candidates, or no
        // signal to narrow by) aborts: a wrong re-latch silently pins the operator to
        // a neighbour's phone, which reads worse than an honest stale lock + hint.
        constexpr uint32_t kRelatchSilenceMs = 5000;
        constexpr uint32_t kRelatchFreshMs   = 2000;
        constexpr int kRelatchRssiTolerance  = 8;
        const uint32_t now = millis();
        if (matched && (now - m_lastFedSeen) >= kRelatchSilenceMs) {
            const BLEDeviceInfo* candidate = nullptr;
            bool ambiguous = false;

            if (m_targetHasName) {
                for (auto& dev : devices) {
                    if (memcmp(dev.address.getNative(), m_targetAddr, 6) == 0) continue;
                    if (!hasAdvertisedName(dev)) continue;
                    if (dev.name != m_targetName) continue;
                    if ((now - dev.lastSeen) > kRelatchFreshMs) continue;
                    if (candidate) { ambiguous = true; break; }
                    candidate = &dev;
                }
            }
            if (!candidate && !ambiguous && m_lastRssi != 0) {
                for (auto& dev : devices) {
                    if (memcmp(dev.address.getNative(), m_targetAddr, 6) == 0) continue;
                    if ((now - dev.lastSeen) > kRelatchFreshMs) continue;
                    if (std::abs(dev.rssi - m_lastRssi) > kRelatchRssiTolerance) continue;
                    if (candidate) { ambiguous = true; candidate = nullptr; break; }
                    candidate = &dev;
                }
            }

            if (candidate && !ambiguous) {
                std::memcpy(m_targetAddr, candidate->address.getNative(), 6);
                m_scanner.setPinnedAddress(m_targetAddr);
                char mac[18];
                snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                         m_targetAddr[5], m_targetAddr[4], m_targetAddr[3],
                         m_targetAddr[2], m_targetAddr[1], m_targetAddr[0]);
                m_targetMac = mac;
                m_tracker.addSample(candidate->rssi, candidate->lastSeen);
                m_lastFedSeen = candidate->lastSeen;
                m_lastRssi = candidate->rssi;
                m_rotated = true;
                m_rotatedAt = now;
            }
        }

        // The target went silent past the drop timeout: release the lock and let the main
        // loop return us to the scanner (slice-0031 breadcrumb set at launch).
        if (m_tracker.evaluate(now).state == ProximityState::Dropped) {
            m_shouldExit = true;
        }
        m_needsRedraw = true;
    }
}

uint16_t BleTrackerScreen::bandColor(ProximityBand band) {
    switch (band) {
        case ProximityBand::Close: return theme::SUCCESS();  // green
        case ProximityBand::Mid:   return theme::WARNING();  // orange
        case ProximityBand::Far:   return theme::ERROR();    // red
    }
    return theme::TEXT_PRIMARY();
}

void BleTrackerScreen::render(Canvas& canvas) {
    if (!m_active || !m_needsRedraw) return;
    m_needsRedraw = false;

    ProximityReading reading = m_tracker.evaluate(millis());

    canvas.fillScreen(theme::BG_PRIMARY());
    ui::StatusBar::render(canvas, "BLE TRACKER", stateLabel(reading.state));

    if (m_isInitializing) {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setTextSize(1);
        canvas.setCursor(10, config::SCREEN_HEIGHT / 2);
        canvas.print("Initializing BLE...");
    } else if (m_scanStartFailed) {
        canvas.setTextColor(theme::ERROR());
        canvas.setTextSize(1);
        canvas.setCursor(10, config::SCREEN_HEIGHT / 2 - 6);
        canvas.print("BLE scan failed to start");
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(10, config::SCREEN_HEIGHT / 2 + 8);
        canvas.print("Back out and retry");
    } else {
        drawReading(canvas, reading);
    }

    footerHints_.render(canvas);
}

void BleTrackerScreen::drawReading(Canvas& canvas, const ProximityReading& reading) {
    // A Lost target is held but dimmed so the operator reads "it was just here", not a live
    // value; Acquiring has no sample yet.
    const bool dim = reading.state == ProximityState::Lost;
    const bool live = reading.state == ProximityState::Tracking;

    int y = 30;

    // Target identity.
    canvas.setTextSize(1);
    canvas.setTextColor(theme::ACCENT());
    canvas.setCursor(10, y);
    canvas.print(m_targetName.c_str());
    y += 11;
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(10, y);
    canvas.print(m_targetMac.c_str());
    y += 16;

    if (reading.state == ProximityState::Acquiring) {
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setCursor(10, y + 6);
        canvas.print("Listening for signal...");
        return;
    }

    // Dim colour for the Lost state: TEXT_DISABLED (~26% luminance) was unreadable
    // outdoors; TEXT_SECONDARY stays legible in sunlight while still reading as
    // "not live" against the live band colour.
    const uint16_t dimInk = theme::TEXT_SECONDARY();
    const uint16_t band = dim ? dimInk : bandColor(reading.band);

    // Band + dBm, prominent.
    canvas.setTextSize(2);
    canvas.setTextColor(band);
    canvas.setCursor(10, y);
    canvas.print(bandLabel(reading.band));
    char dbm[12];
    snprintf(dbm, sizeof(dbm), "%d dBm", reading.smoothedRssi);
    canvas.setTextColor(dim ? dimInk : theme::TEXT_PRIMARY());
    canvas.setCursor(130, y + 2);
    canvas.setTextSize(1);
    canvas.print(dbm);
    y += 20;

    // Signal meter bar (NOT a distance bar: labelled as signal below).
    const int barX = 10;
    const int barW = config::SCREEN_WIDTH - 20;
    const int barH = 12;
    canvas.drawRect(barX, y, barW, barH, theme::TEXT_SECONDARY());
    int fillW = (barW - 2) * reading.meterPercent / 100;
    if (fillW > 0) {
        canvas.fillRect(barX + 1, y + 1, fillW, barH - 2, band);
    }
    y += barH + 6;

    // Direction of travel + sample freshness. The trend text uses TEXT_PRIMARY so
    // "GETTING CLOSER" never renders red when the band is FAR (colour-semantic
    // honesty: band = how close, trend = direction). A compact age readout rides
    // the right half so the operator sees at a glance that the stream is live;
    // its absence masked issue #87.
    if (live) {
        canvas.setTextColor(theme::TEXT_PRIMARY());
        canvas.setCursor(10, y);
        canvas.print(trendLabel(reading.trend));
        char age[16];
        snprintf(age, sizeof(age), "%lus ago",
                 (unsigned long)(reading.ageMs / 1000));
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(160, y);
        canvas.print(age);
    } else if (dim) {
        char lostMsg[32];
        snprintf(lostMsg, sizeof(lostMsg), "No signal for %lus",
                 (unsigned long)(reading.ageMs / 1000));
        canvas.setTextColor(theme::WARNING());
        canvas.setCursor(10, y);
        canvas.print(lostMsg);
        // Silence past ~5s on a locked MAC on a modern phone is almost always the
        // address rotating (iOS RPA / Android), not the device leaving. Field
        // diagnosis 2026-12-16: pinned slot kept matching but lastSeen never
        // advanced because fresh adverts arrived under new random MACs. The soft
        // re-latch by name/RSSI is deferred (LEDGER); this hint keeps the Lost
        // state honest in the meantime.
        if (reading.ageMs >= 5000) {
            canvas.setTextColor(theme::TEXT_SECONDARY());
            canvas.setCursor(10, y + 11);
            canvas.print("Device may have rotated MAC");
            y += 11;
        }
    }
    y += 14;

    // Brief acknowledgement that a soft re-latch landed, so the operator reads the
    // "same name/close RSSI under a new MAC" case as a successful recovery, not a
    // mystery jump. ~3 s is long enough to notice without being noisy.
    if (m_rotated && (millis() - m_rotatedAt) < 3000) {
        canvas.setTextSize(1);
        canvas.setTextColor(theme::SUCCESS());
        canvas.setCursor(10, y);
        canvas.print("Re-latched (MAC rotated)");
        y += 11;
    }

    // Honest-labelling: this is relative signal, never distance.
    canvas.setTextSize(1);
    canvas.setTextColor(theme::TEXT_DISABLED());
    canvas.setCursor(10, y);
    canvas.print("Signal strength, not distance");
}

bool BleTrackerScreen::handleInput(char key) {
    char action = 0;
    if (footerHints_.handleInputWithDispatch(key, action)) {
        if (action) return handleInput(action);
        m_needsRedraw = true;
        return true;
    }

    switch (key) {
        case '`':
        case 27:   // ESC: both the Cardputer's backtick and a real ESC byte return
                   // to the BLE scanner (breadcrumb set at launch). The house rule
                   // is to wire both; backtick alone leaves USB-HID / terminal ESC
                   // paths silently stuck.
            m_shouldExit = true;
            return true;
    }
    return false;
}

} // namespace adversary
