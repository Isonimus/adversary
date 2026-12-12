/**
 * @file settings_screen.cpp
 * @brief SettingsScreen implementation - converted from header-only template
 */

#include "settings_screen.h"
#include "modules/system/system_manager.h"
#include "modules/system/time_manager.h"
#include "modules/storage/capture_registry.h"
#include "hal/storage/sd_manager.h"
#include "core/module_detection.h"  // adversary::initializeMenu() — rebuild menu on retry-mount
#include "utils/time_format.h"      // utils::formatUtcOffset — Time Zone row label (ADR-0118)

#ifdef ESP32
#include <Arduino.h>
#include <M5Unified.h>
#endif

namespace adversary {

// Human-readable name for the multi-radio cap override values (slice-0002).
static const char* capOverrideName(int32_t v) {
    switch (v) {
        case static_cast<int32_t>(hal::CapOverride::ForceNone):       return "None";
        case static_cast<int32_t>(hal::CapOverride::ForceMultiRadio): return "Multi-Radio";
        default:                                                      return "Auto";
    }
}

namespace {
// Settings-row layout for the single-line LIST_ROW_HEIGHT rows. Named so the right-aligned
// value column visibly clears the scrollbar the shared list component now draws (slice-0069).
constexpr int16_t ROW_TEXT_X = 8;          // x of a normal row's label
constexpr int16_t HEADER_TEXT_X = 4;       // x of a section-header label (indented less)
constexpr int16_t ROW_TEXT_DY = 3;         // text baseline offset within a 14px row
constexpr int16_t VALUE_RIGHT_MARGIN = 8;  // gap from the right edge; wider than the scrollbar
}  // namespace

// A row the cursor can land on: headers and separators are display-only (slice-0069).
static bool isSelectableRow(SettingType t) {
    return t != SettingType::HEADER && t != SettingType::SEPARATOR;
}

// A row the cursor can land on *right now*: structurally selectable and, for a live-gated
// action, currently enabled. One notion shared by the selection predicate, the selectable
// tally, and the scrollbar position scan, so a greyed-off row is uniformly skipped (slice-0120).
static bool isSelectableItem(const SettingItem& item) {
    return isSelectableRow(item.type) && item.isEnabled();
}

SettingsScreen::SettingsScreen()
    : visible_(false)
    , shouldExit_(false)
    , needsRedraw_(true)
    , screenState_(SettingsScreenState::BROWSING)
    , itemCount_(0)
{
}

SettingsScreen::~SettingsScreen() {
    hide();
}

void SettingsScreen::buildSettingsList() {
    // Load current values into temp variables
    auto& settings = SettingsManager::getInstance().getMutable();
    tempKarmaChannel_ = settings.wireless.karmaChannel;
    tempKarmaAutoRotate_ = settings.wireless.karmaAutoRotate ? 1 : 0;
    tempKarmaRotationSpeed_ = settings.wireless.karmaRotationSpeed;
    tempKarmaCooldown_ = settings.wireless.karmaCooldownMin;
    tempDeauthBurst_ = settings.wireless.deauthBurstCount;
    tempDeauthInterval_ = settings.wireless.deauthIntervalMs;
    tempBeaconInterval_ = settings.wireless.beaconIntervalMs;
    tempWardrivingScanInterval_ = settings.wireless.wardrivingScanIntervalMs;
    tempWardrivingRadioMode_ = settings.wireless.wardrivingRadioMode;
    tempBrightness_ = settings.display.brightness;
    tempScreenDimAfterSec_ = settings.display.screenDimAfterSec;
    tempScreenOffAfterSec_ = settings.display.screenOffAfterSec;
    tempToastPosition_ = settings.display.toastPosition;
    tempThemePreset_ = settings.display.themePreset;
    tempCapOverride_ = static_cast<int32_t>(settings.wireless.capOverride);
    tempSerialDebug_ = settings.system.serialDebug ? 1 : 0;
    tempNotifySounds_ = settings.system.notifySounds ? 1 : 0;
    tempAlertsVolumePercent_ = settings.system.alertsVolumePercent;
    tempNotifyLeds_ = settings.system.notifyLeds ? 1 : 0;
    tempShowHeapBadge_ = settings.system.showHeapBadge ? 1 : 0;
    tempShowHeapLargestBlock_ = settings.system.showHeapLargestBlock ? 1 : 0;
    tempTzOffsetMinutes_ = settings.system.tzOffsetMinutes;
    tempDashboardAuthEnabled_ = settings.system.dashboardAuthEnabled ? 1 : 0;
    
    // Build items list
    itemCount_ = 0;
    
    // Wireless section
    items_[itemCount_++] = SettingItem::header("-- Wireless --");
    items_[itemCount_++] = SettingItem("Karma Channel", &tempKarmaChannel_, 1, 14, 1, "");
    items_[itemCount_++] = SettingItem::toggle("Karma Auto-Rotate", &tempKarmaAutoRotate_);
    items_[itemCount_++] = SettingItem("Rotation Speed", &tempKarmaRotationSpeed_, 0, 2, 1, "");
    items_[itemCount_++] = SettingItem("SSID Cooldown", &tempKarmaCooldown_, 0, 10, 1, "min");
    items_[itemCount_++] = SettingItem("Deauth Burst", &tempDeauthBurst_, 1, 20, 1, "");
    items_[itemCount_++] = SettingItem("Deauth Interval", &tempDeauthInterval_, 50, 500, 50, "ms");
    items_[itemCount_++] = SettingItem("Beacon Interval", &tempBeaconInterval_, 50, 500, 50, "ms");

    // Multi-radio expansion-cap detection override (slice-0002)
    snprintf(capOverrideLabelBuf_, sizeof(capOverrideLabelBuf_), "Cap: %s",
             capOverrideName(tempCapOverride_));
    items_[itemCount_++] = SettingItem(capOverrideLabelBuf_, &tempCapOverride_, 0, 2, 1, "");
    
    // BLE Configuration
    items_[itemCount_++] = SettingItem::header("-- BLE Configuration --");
    
    // Fixed MAC Item
    const char* fixedMac = settings.wireless.fixedBleMac;
    if (strlen(fixedMac) > 0) {
        snprintf(macLabelBuf_, sizeof(macLabelBuf_), "Fixed MAC: %s", fixedMac);
    } else {
        // Empty = the ADR-0134 default: a fresh random BLE identity each BadBLE session.
        snprintf(macLabelBuf_, sizeof(macLabelBuf_), "Fixed MAC: Auto (random)");
    }
    items_[itemCount_++] = SettingItem::action(macLabelBuf_);
    
    // BLE Name Item
    const char* bleName = settings.wireless.bleName;
    snprintf(bleNameLabelBuf_, sizeof(bleNameLabelBuf_), "Name: %s", bleName[0] ? bleName : "Universal Key");
    items_[itemCount_++] = SettingItem::action(bleNameLabelBuf_);
    
    // Wardriving section
    items_[itemCount_++] = SettingItem::header("-- Wardriving --");
    items_[itemCount_++] = SettingItem("Scan Interval", &tempWardrivingScanInterval_, 1000, 10000, 500, "ms");
    items_[itemCount_++] = SettingItem("Radio Mode", &tempWardrivingRadioMode_, 0, 2, 1, "");

    // Display section
    items_[itemCount_++] = SettingItem::header("-- Display --");
    items_[itemCount_++] = SettingItem("Brightness", &tempBrightness_, 10, 100, 10, "%");
    items_[itemCount_++] = SettingItem("Dim After", &tempScreenDimAfterSec_, 0, 300, 30, "s");
    items_[itemCount_++] = SettingItem("Screen Off", &tempScreenOffAfterSec_, 0, 600, 30, "s");
    items_[itemCount_++] = SettingItem("Toast Position", &tempToastPosition_, 0, 2, 1, "");
    
    // Theme selector with label showing current theme name. Max is the last non-custom
    // preset (CUSTOM is a disabled placeholder), derived from the enum so a new preset is
    // selectable without re-counting here.
    static constexpr int lastSelectableTheme = static_cast<int>(ThemePreset::CUSTOM) - 1;
    snprintf(themeLabelBuf_, sizeof(themeLabelBuf_), "Theme: %s", getThemeName(static_cast<ThemePreset>(tempThemePreset_)));
    items_[itemCount_++] = SettingItem(themeLabelBuf_, &tempThemePreset_, 0, lastSelectableTheme, 1, "");
    
    // WiFi Connection section
    items_[itemCount_++] = SettingItem::header("-- WiFi Connection --");
    items_[itemCount_++] = SettingItem::action("Saved Networks");
    
    // System section
    items_[itemCount_++] = SettingItem::header("-- System --");

    // On-demand re-read of the release notes auto-shown once after an update (slice-0122).
    items_[itemCount_++] = SettingItem::action("What's New");


    // Device Name (editable via text input popup)
    auto& sysSettings = SettingsManager::getInstance().getMutable();
    snprintf(deviceNameLabel_, sizeof(deviceNameLabel_), "Device: %s", sysSettings.system.deviceName);
    items_[itemCount_++] = SettingItem::action(deviceNameLabel_);
    
    items_[itemCount_++] = SettingItem::toggle("Sound Alerts", &tempNotifySounds_);
    // Alerts volume (issue #80): independent of the mute toggle above, so the level is
    // preserved while muted and takes effect again the moment Sound Alerts is re-enabled.
    items_[itemCount_++] = SettingItem("Alerts Volume", &tempAlertsVolumePercent_, 0, 100, 10, "%");
    items_[itemCount_++] = SettingItem::toggle("LED Alerts", &tempNotifyLeds_);
    items_[itemCount_++] = SettingItem::toggle("Heap Badge", &tempShowHeapBadge_);
    items_[itemCount_++] = SettingItem::toggle("Heap Largest Blk", &tempShowHeapLargestBlock_);
    items_[itemCount_++] = SettingItem::toggle("Serial Debug", &tempSerialDebug_);
    
    // Dashboard Server section
    items_[itemCount_++] = SettingItem::header("-- Dashboard Server --");
    items_[itemCount_++] = SettingItem::toggle("Enable Auth", &tempDashboardAuthEnabled_);
    
    snprintf(dashboardUserLabel_, sizeof(dashboardUserLabel_), "Username: %s", 
             sysSettings.system.dashboardUsername);
    items_[itemCount_++] = SettingItem::action(dashboardUserLabel_);
    
    if (strlen(sysSettings.system.dashboardPassword) > 0) {
        snprintf(dashboardPassLabel_, sizeof(dashboardPassLabel_), "Password: ******");
    } else {
        snprintf(dashboardPassLabel_, sizeof(dashboardPassLabel_), "Password: (not set)");
    }
    items_[itemCount_++] = SettingItem::action(dashboardPassLabel_);

    // WPA2 key for the AP link itself (slice-0036). Shown masked; auto-generated on
    // first AP start when empty, so "(auto)" means one will be created on next start.
    if (strlen(sysSettings.system.dashboardApPassword) > 0) {
        snprintf(dashboardApKeyLabel_, sizeof(dashboardApKeyLabel_), "AP Key: ******");
    } else {
        snprintf(dashboardApKeyLabel_, sizeof(dashboardApKeyLabel_), "AP Key: (auto)");
    }
    items_[itemCount_++] = SettingItem::action(dashboardApKeyLabel_);

    // API Keys section
    items_[itemCount_++] = SettingItem::header("-- API Keys --");
    
    auto& sm = SettingsManager::getInstance();
    if (sm.hasWpaSecKey()) {
        snprintf(wpaSecKeyLabel_, sizeof(wpaSecKeyLabel_), "WPA-SEC: %.8s...", sm.getWpaSecKey());
    } else {
        snprintf(wpaSecKeyLabel_, sizeof(wpaSecKeyLabel_), "WPA-SEC: Not Set");
    }
    items_[itemCount_++] = SettingItem::action(wpaSecKeyLabel_);
    
    if (sm.hasWigleKey()) {
        snprintf(wigleKeyLabel_, sizeof(wigleKeyLabel_), "WiGLE: %.8s...", sm.getWigleKey());
    } else {
        snprintf(wigleKeyLabel_, sizeof(wigleKeyLabel_), "WiGLE: Not Set");
    }
    items_[itemCount_++] = SettingItem::action(wigleKeyLabel_);

    if (sm.hasPwncrackKey()) {
        snprintf(pwncrackKeyLabel_, sizeof(pwncrackKeyLabel_), "pwncrack: %.8s...", sm.getPwncrackKey());
    } else {
        snprintf(pwncrackKeyLabel_, sizeof(pwncrackKeyLabel_), "pwncrack: Not Set");
    }
    items_[itemCount_++] = SettingItem::action(pwncrackKeyLabel_);
    
    // Time Sync section
    items_[itemCount_++] = SettingItem::header("-- Time Management --");
    snprintf(timeSyncLabelBuf_, sizeof(timeSyncLabelBuf_), "Source: %s", 
             TimeManager::getInstance().getSourceName());
    items_[itemCount_++] = SettingItem::info(timeSyncLabelBuf_);
    items_[itemCount_++] = SettingItem::action("Sync Time (NTP)");
    // Display-only local offset, 15-min steps across UTC-12:00..+14:00 (ADR-0118).
    items_[itemCount_++] = SettingItem("Time Zone", &tempTzOffsetMinutes_, -720, 840, 15, "");

    // Storage section
    items_[itemCount_++] = SettingItem::header("-- Storage --");
    // Rebuild Index is a pure SD operation: greyed + unselectable with no card so the operator
    // sees it is unavailable instead of triggering a scan that reports a false "Index rebuilt: 0"
    // success (slice-0120). Same isReady() bool the root menu gates on. Retry SD Mount stays
    // ungated: it is the recovery path, so gating it on SD presence would be a deadlock.
    items_[itemCount_++] = SettingItem::gatedAction(
        "Rebuild Index", "No SD", []{ return SDManager::getInstance().isReady(); });
    items_[itemCount_++] = SettingItem::action("Retry SD Mount");

    // Count selectable items (non-headers)
    selectableCount_ = 0;
    for (int i = 0; i < itemCount_; i++) {
        if (isSelectableItem(items_[i])) {
            selectableCount_++;
        }
    }

    // Keep the shared list model's row count in sync on every rebuild (slice-0069), and let the
    // model skip the structural header/separator rows itself via a selectable predicate instead
    // of the screen's own skip-nav (ADR-0104). The predicate reads the live row type, so it
    // stays correct across rebuilds.
    itemList_.setItemCount(itemCount_);
    itemList_.setSelectablePredicate([this](int i) {
        return i >= 0 && i < itemCount_ && isSelectableItem(items_[i]);
    });
}

void SettingsScreen::init() {
    buildSettingsList();
}

void SettingsScreen::show() {
    visible_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;
    screenState_ = SettingsScreenState::BROWSING;
    init();  // builds the list and syncs itemList_'s row count
    // Land the cursor past the leading section header. The real viewport is only known once
    // drawItems measures the list rect, so assume every row fits here (viewport = itemCount):
    // that pins the scroll offset at 0, so selecting row 1 does not scroll the header off the
    // top (setSelectedIndex can only scroll down to reveal the cursor, never back up). The
    // first render then sets the true viewport over this already-correct offset (slice-0069).
    itemList_.setViewport(itemCount_);
    itemList_.setSelectedIndex(0);  // predicate snaps forward to the first selectable row
}

void SettingsScreen::hide() {
    if (visible_) {
        // Save settings on exit
        auto& settings = SettingsManager::getInstance().getMutable();
        settings.wireless.karmaChannel = tempKarmaChannel_;
        settings.wireless.karmaAutoRotate = (tempKarmaAutoRotate_ != 0);
        settings.wireless.karmaRotationSpeed = tempKarmaRotationSpeed_;
        settings.wireless.karmaCooldownMin = tempKarmaCooldown_;
        settings.wireless.deauthBurstCount = tempDeauthBurst_;
        settings.wireless.deauthIntervalMs = tempDeauthInterval_;
        settings.wireless.beaconIntervalMs = tempBeaconInterval_;
        settings.wireless.wardrivingScanIntervalMs = tempWardrivingScanInterval_;
        settings.wireless.wardrivingRadioMode = tempWardrivingRadioMode_;
        settings.display.brightness = tempBrightness_;
        settings.display.screenDimAfterSec = static_cast<uint16_t>(tempScreenDimAfterSec_);
        // Keep OFF at or after DIM so the readable stage is never skipped (ADR-0116); a
        // nonzero off below dim is clamped up to dim (the two stages then coincide).
        {
            const int32_t off = tempScreenOffAfterSec_;
            settings.display.screenOffAfterSec = static_cast<uint16_t>(
                (off != 0 && off < tempScreenDimAfterSec_) ? tempScreenDimAfterSec_ : off);
        }
        settings.display.toastPosition = tempToastPosition_;
        settings.display.themePreset = tempThemePreset_;
        settings.wireless.capOverride = static_cast<hal::CapOverride>(
            static_cast<uint8_t>(tempCapOverride_));
        settings.system.serialDebug = (tempSerialDebug_ != 0);
        settings.system.notifySounds = (tempNotifySounds_ != 0);
        settings.system.alertsVolumePercent = static_cast<uint8_t>(tempAlertsVolumePercent_);
        settings.system.notifyLeds = (tempNotifyLeds_ != 0);
        settings.system.showHeapBadge = (tempShowHeapBadge_ != 0);
        settings.system.showHeapLargestBlock = (tempShowHeapLargestBlock_ != 0);
        settings.system.tzOffsetMinutes = static_cast<int16_t>(tempTzOffsetMinutes_);
        settings.system.dashboardAuthEnabled = (tempDashboardAuthEnabled_ != 0);
        
        // Apply notification settings immediately
        NotificationManager::getInstance().setAudioEnabled(settings.system.notifySounds);
        NotificationManager::getInstance().setVolume(settings.system.alertsVolumePercent);
        NotificationManager::getInstance().setLedEnabled(settings.system.notifyLeds);
        
        // Apply toast position setting
        ToastManager::getInstance().setPosition(static_cast<ToastPosition>(tempToastPosition_));
        
        // Apply theme (already applied via live preview)
        ThemeManager::getInstance().setTheme(static_cast<ThemePreset>(tempThemePreset_));
        
        SettingsManager::getInstance().save();
        applyBrightness();
    }
    visible_ = false;
}

void SettingsScreen::applyBrightness() {
    SystemManager::getInstance().setDisplayBrightness(tempBrightness_);
}

void SettingsScreen::update() {
    if (!visible_) return;

    // Deferred manifest rebuild: armed by the Rebuild Index confirm dialog. Wait
    // one full render (so the "Rebuilding index..." toast is on screen) before
    // running the blocking ~20s dir scan, then report the result.
    if (rebuildPendingFrames_ > 0) {
        if (--rebuildPendingFrames_ == 0) {
            int total = CaptureRegistry::getInstance().rebuildIndex();
            char msg[32];
            snprintf(msg, sizeof(msg), "Index rebuilt: %d", total);
            ToastManager::getInstance().show(msg, ToastType::SUCCESS,
                                             ToastPriority::PRIORITY_HIGH, 2500);
            buildSettingsList();
            needsRedraw_ = true;
        }
    }
}

bool SettingsScreen::handleInput(char key) {
    needsRedraw_ = true;
    
    // Route input to popup if visible
    if (deviceNamePopup_.isVisible()) {
        return deviceNamePopup_.handleInput(key);
    }
    if (macPopup_.isVisible()) {
        return macPopup_.handleInput(key);
    }
    if (bleNamePopup_.isVisible()) {
        return bleNamePopup_.handleInput(key);
    }
    if (dashboardUserPopup_.isVisible()) {
        return dashboardUserPopup_.handleInput(key);
    }
    if (dashboardPassPopup_.isVisible()) {
        return dashboardPassPopup_.handleInput(key);
    }
    if (dashboardApPassPopup_.isVisible()) {
        return dashboardApPassPopup_.handleInput(key);
    }
    if (wpaSecKeyPopup_.isVisible()) {
        return wpaSecKeyPopup_.handleInput(key);
    }
    if (wigleKeyPopup_.isVisible()) {
        return wigleKeyPopup_.handleInput(key);
    }
    if (pwncrackKeyPopup_.isVisible()) {
        return pwncrackKeyPopup_.handleInput(key);
    }

    // Route input to ActionMenu if visible
    if (actionMenu_.isVisible()) {
        if (actionMenu_.handleInput(key)) {
            needsRedraw_ = true;
            return true;
        }
    }
    
    // Footer hints: focus navigation + action dispatch
    {
        char footerAction = 0;
        if (footerHints_.handleInputWithDispatch(key, footerAction)) {
            if (footerAction) return handleInput(footerAction);  // Dispatch action
            needsRedraw_ = true;
            return true;  // Consumed (navigation/toggle)
        }
    }
    
    if (screenState_ == SettingsScreenState::BROWSING) {
        switch (key) {
            case ';':  // Up (wraps to last); the model skips headers/separators and scrolls
                itemList_.moveUp();
                return true;

            case '.':  // Down (wraps to first)
                itemList_.moveDown();
                return true;

            case '\n':
            case '\r': {
                int idx = itemList_.selectedIndex();
                if (items_[idx].type == SettingType::TOGGLE) {
                    if (items_[idx].valuePtr) {
                        *items_[idx].valuePtr = !(*items_[idx].valuePtr);
                    }
                } else if (items_[idx].type == SettingType::NUMBER) {
                    screenState_ = SettingsScreenState::EDITING;
                } else if (items_[idx].type == SettingType::ACTION) {
                    const char* label = items_[idx].label;
                    
                    if (strcmp(label, "Saved Networks") == 0) {
                        if (onSavedNetworksRequested_) {
                            onSavedNetworksRequested_();
                        }
                    } else if (strcmp(label, "What's New") == 0) {
                        if (onWhatsNewRequested_) {
                            onWhatsNewRequested_();
                        }
                    } else if (strncmp(label, "Device:", 7) == 0) {
                        auto& settings = SettingsManager::getInstance().getMutable();
                        deviceNamePopup_.show("Device Name", settings.system.deviceName, false, 31);
                        deviceNamePopup_.setOnSubmit([this](const char* text) {
                            auto& settings = SettingsManager::getInstance().getMutable();
                            strncpy(settings.system.deviceName, text, 31);
                            settings.system.deviceName[31] = '\0';
                            buildSettingsList();
                            needsRedraw_ = true;
                        });
                        deviceNamePopup_.setOnCancel([this]() {
                            needsRedraw_ = true;
                        });
                    } else if (strcmp(label, "Sync Time (NTP)") == 0) {
                        if (WiFiConnection::getInstance().isConnected()) {
                            ToastManager::getInstance().show("Syncing with NTP...", ToastType::INFO, ToastPriority::PRIORITY_HIGH);
                            if (TimeManager::getInstance().syncFromNTP()) {
                                ToastManager::getInstance().show("Time synced!", ToastType::SUCCESS, ToastPriority::PRIORITY_HIGH);
                            } else {
                                ToastManager::getInstance().show("NTP sync failed", ToastType::ERROR, ToastPriority::PRIORITY_HIGH);
                            }
                        } else {
                            ToastManager::getInstance().show("WiFi required", ToastType::ERROR, ToastPriority::PRIORITY_HIGH);
                        }
                        buildSettingsList(); // Update source info label
                        needsRedraw_ = true;
                    } else if (strcmp(label, "Rebuild Index") == 0) {
                        // Re-sync the manifest with the .pcap files on the SD card
                        // (for captures added/removed off-device). Confirm first —
                        // it re-scans the whole dir and can take ~20s.
                        actionMenu_.setTitle("Rebuild capture index?");
                        actionMenu_.setSubtitle("Re-scans SD (~20s, screen busy)");
                        actionMenu_.clearItems();
                        actionMenu_.addItem('1', "Rebuild now");
                        actionMenu_.addItem('2', "Cancel");
                        actionMenu_.setOnAction([this](char key) {
                            actionMenu_.hide();
                            needsRedraw_ = true;
                            if (key != '1') return;
                            // Show the toast now; defer the blocking ~20s rebuild
                            // a couple of frames (run in update()) so the render
                            // loop paints "Rebuilding index..." before the freeze.
                            ToastManager::getInstance().show("Rebuilding index...", ToastType::INFO,
                                                             ToastPriority::PRIORITY_HIGH, 30000);
                            rebuildPendingFrames_ = 2;
                        });
                        actionMenu_.show();
                    } else if (strcmp(label, "Retry SD Mount") == 0) {
                        // Explicit operator retry: clear any cached no-card verdict
                        // and attempt a real mount, so a card inserted after a
                        // cardless boot works without a reboot (slice-0020). Bounded
                        // (~5.6s worst case) and operator-initiated, so run inline.
                        bool mounted = SDManager::getInstance().remount(true);
                        if (mounted) {
                            // A cardless boot skipped SettingsManager::load(), so
                            // in-memory settings are compiled defaults. Reconcile the
                            // whole settings struct with the now-mounted card BEFORE
                            // this screen's exit autosave writes those defaults over
                            // the card's real values (which clobbered a saved theme).
                            // Reload every setting, re-apply the runtime-applied ones,
                            // and reseed this screen's edit buffer so hide() persists
                            // the card's values, not stale defaults.
                            SettingsManager& sm = SettingsManager::getInstance();
                            sm.load();
                            sm.loadWhitelist();
                            sm.checkApiKeyFile();
                            const auto& s = sm.get();
                            ThemeManager::getInstance().setTheme(
                                static_cast<ThemePreset>(s.display.themePreset));
                            SystemManager::getInstance().setDisplayBrightness(s.display.brightness);
                            NotificationManager::getInstance().setAudioEnabled(s.system.notifySounds);
                            NotificationManager::getInstance().setLedEnabled(s.system.notifyLeds);
                            ToastManager::getInstance().setPosition(
                                static_cast<ToastPosition>(s.display.toastPosition));
                            buildSettingsList();  // reseed temp*_ from the reloaded settings
                            // Rebuild the menu so the SD-blocked entries (Captures,
                            // BadBLE, SERVER) un-grey without a reboot — both menu
                            // layers gate at build time, so a rebuild is how the new
                            // SD state reaches them (slice-0021).
                            initializeMenu();
                        }
                        ToastManager::getInstance().show(
                            mounted ? "SD mounted, settings reloaded" : "No SD card found",
                            mounted ? ToastType::SUCCESS : ToastType::WARNING,
                            ToastPriority::PRIORITY_HIGH);
                        needsRedraw_ = true;
                    } else if (strncmp(label, "Fixed MAC:", 10) == 0) {
                         actionMenu_.setTitle("Configure BLE MAC");
                         actionMenu_.clearItems();
                         actionMenu_.addItem('1', "Manual Input");
                         actionMenu_.addItem('2', "Pin Random MAC");
                         actionMenu_.addItem('3', "Auto (random/session)");
                         
                         actionMenu_.setOnAction([this](char key) {
                             auto& settings = SettingsManager::getInstance().getMutable();
                             
                             if (key == '1') { // Manual
                                 actionMenu_.hide();
                                 macPopup_.show("Enter MAC Address", settings.wireless.fixedBleMac[0] ? settings.wireless.fixedBleMac : "00:11:22:33:44:55", false, 17);
                                 macPopup_.setOnSubmit([this](const char* text) {
                                     if (strlen(text) == 17) {
                                         auto& settings = SettingsManager::getInstance().getMutable();
                                         strncpy(settings.wireless.fixedBleMac, text, 17);
                                         settings.wireless.fixedBleMac[17] = '\0';
                                         ToastManager::getInstance().show("MAC Updated", ToastType::SUCCESS);
                                     } else {
                                         ToastManager::getInstance().show("Invalid MAC Format", ToastType::ERROR);
                                     }
                                     buildSettingsList();
                                     needsRedraw_ = true;
                                 });
                                 macPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                             } 
                             else if (key == '2') { // Randomize
                                 uint8_t mac[6];
                                 for(int i=0; i<6; i++) mac[i] = rand() % 256;
                                 mac[0] = (mac[0] & 0xFE) | 0x02; // Unicast | Local
                                 char macStr[18];
                                 snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X", 
                                          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
                                 strncpy(settings.wireless.fixedBleMac, macStr, 17);
                                 settings.wireless.fixedBleMac[17] = '\0';
                                 ToastManager::getInstance().show("Random MAC Set", ToastType::SUCCESS);
                                 actionMenu_.hide();
                                 buildSettingsList();
                                 needsRedraw_ = true;
                             }
                             else if (key == '3') { // Auto: fresh random identity each session (ADR-0134)
                                 settings.wireless.fixedBleMac[0] = '\0';
                                 ToastManager::getInstance().show("BLE: random each session", ToastType::SUCCESS);
                                 actionMenu_.hide();
                                 buildSettingsList();
                                 needsRedraw_ = true;
                             }
                         });
                         
                         actionMenu_.setOnDismiss([this]() {
                             needsRedraw_ = true;
                         });
                         
                         actionMenu_.show();
                         needsRedraw_ = true;
                    } else if (strncmp(label, "Name:", 5) == 0) {
                         auto& settings = SettingsManager::getInstance().getMutable();
                         bleNamePopup_.show("BLE Device Name", settings.wireless.bleName, false, 31);
                         bleNamePopup_.setOnSubmit([this](const char* text) {
                             auto& settings = SettingsManager::getInstance().getMutable();
                             strncpy(settings.wireless.bleName, text, 32);
                             settings.wireless.bleName[32] = '\0';
                             buildSettingsList();
                             needsRedraw_ = true;
                             ToastManager::getInstance().show("Name Updated", ToastType::SUCCESS);
                         });
                         bleNamePopup_.setOnCancel([this]() {
                             needsRedraw_ = true;
                         });
                    } else if (strncmp(label, "Username:", 9) == 0) {
                         auto& settings = SettingsManager::getInstance().getMutable();
                         dashboardUserPopup_.show("Dashboard Username", settings.system.dashboardUsername, false, 31);
                         dashboardUserPopup_.setOnSubmit([this](const char* text) {
                             auto& settings = SettingsManager::getInstance().getMutable();
                             strncpy(settings.system.dashboardUsername, text, 32);
                             settings.system.dashboardUsername[32] = '\0';
                             buildSettingsList();
                             needsRedraw_ = true;
                             ToastManager::getInstance().show("Username Updated", ToastType::SUCCESS);
                         });
                         dashboardUserPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                    } else if (strncmp(label, "AP Key:", 7) == 0) {
                         // WPA2 link key for the dashboard AP. Masked entry; accept only
                         // empty (= regenerate on next start) or a valid 8..63 char key.
                         // A 1..7 char key would make the IDF silently open the AP, so it
                         // is rejected rather than saved (slice-0036).
                         dashboardApPassPopup_.show("AP WPA2 Key (8-63)", "", true, 63);
                         dashboardApPassPopup_.setOnSubmit([this](const char* text) {
                             size_t len = strlen(text);
                             if (len > 0 && len < 8) {
                                 ToastManager::getInstance().show("AP key: 8-63 chars", ToastType::ERROR);
                                 needsRedraw_ = true;
                                 return;
                             }
                             auto& settings = SettingsManager::getInstance().getMutable();
                             strncpy(settings.system.dashboardApPassword, text, 63);
                             settings.system.dashboardApPassword[63] = '\0';
                             SettingsManager::getInstance().save();
                             buildSettingsList();
                             needsRedraw_ = true;
                             ToastManager::getInstance().show(
                                 len == 0 ? "AP key auto on restart" : "AP key set - restart server",
                                 ToastType::SUCCESS);
                         });
                         dashboardApPassPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                    } else if (strncmp(label, "Password:", 9) == 0) {
                         dashboardPassPopup_.show("Dashboard Password", "", true, 31);
                         dashboardPassPopup_.setOnSubmit([this](const char* text) {
                             auto& settings = SettingsManager::getInstance().getMutable();
                             strncpy(settings.system.dashboardPassword, text, 32);
                             settings.system.dashboardPassword[32] = '\0';
                             buildSettingsList();
                             needsRedraw_ = true;
                             ToastManager::getInstance().show("Password Updated", ToastType::SUCCESS);
                         });
                         dashboardPassPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                    } else if (strncmp(label, "WPA-SEC:", 8) == 0) {
                         auto& sm = SettingsManager::getInstance();
                         wpaSecKeyPopup_.show("WPA-SEC Key", sm.getWpaSecKey(), false, 32);
                         wpaSecKeyPopup_.setOnSubmit([this](const char* text) {
                             if (strlen(text) == 0) {
                                 SettingsManager::getInstance().setWpaSecKey(nullptr);
                                 ToastManager::getInstance().show("Key Cleared", ToastType::INFO);
                             } else {
                                 SettingsManager::getInstance().setWpaSecKey(text);
                                 ToastManager::getInstance().show("Key Updated", ToastType::SUCCESS);
                             }
                             buildSettingsList();
                             needsRedraw_ = true;
                         });
                         wpaSecKeyPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                    } else if (strncmp(label, "WiGLE:", 6) == 0) {
                         auto& sm = SettingsManager::getInstance();
                         wigleKeyPopup_.show("WiGLE API Key", sm.getWigleKey(), false, 128);
                         wigleKeyPopup_.setOnSubmit([this](const char* text) {
                             if (strlen(text) == 0) {
                                 SettingsManager::getInstance().setWigleKey(nullptr);
                                 ToastManager::getInstance().show("Key Cleared", ToastType::INFO);
                             } else {
                                 SettingsManager::getInstance().setWigleKey(text);
                                 ToastManager::getInstance().show("Key Updated", ToastType::SUCCESS);
                             }
                             buildSettingsList();
                             needsRedraw_ = true;
                         });
                         wigleKeyPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                    } else if (strncmp(label, "pwncrack:", 9) == 0) {
                         auto& sm = SettingsManager::getInstance();
                         pwncrackKeyPopup_.show("pwncrack Key", sm.getPwncrackKey(), false, 96);
                         pwncrackKeyPopup_.setOnSubmit([this](const char* text) {
                             if (strlen(text) == 0) {
                                 SettingsManager::getInstance().setPwncrackKey(nullptr);
                                 ToastManager::getInstance().show("Key Cleared", ToastType::INFO);
                             } else {
                                 SettingsManager::getInstance().setPwncrackKey(text);
                                 ToastManager::getInstance().show("Key Updated", ToastType::SUCCESS);
                             }
                             buildSettingsList();
                             needsRedraw_ = true;
                         });
                         pwncrackKeyPopup_.setOnCancel([this]() { needsRedraw_ = true; });
                    }
                }
                return true;
            }
                
            case '`':
                shouldExit_ = true;
                return true;
        }
    } else if (screenState_ == SettingsScreenState::EDITING) {
        int idx = itemList_.selectedIndex();
        auto& item = items_[idx];
        switch (key) {
            case ';':  // Decrease
                if (item.valuePtr && *item.valuePtr > item.minVal) {
                    *item.valuePtr -= item.step;
                    if (*item.valuePtr < item.minVal) *item.valuePtr = item.minVal;
                    if (item.valuePtr == &tempThemePreset_) {
                        ThemeManager::getInstance().setTheme(static_cast<ThemePreset>(tempThemePreset_));
                        snprintf(themeLabelBuf_, sizeof(themeLabelBuf_), "Theme: %s", getThemeName(static_cast<ThemePreset>(tempThemePreset_)));
                    }
                    if (item.valuePtr == &tempCapOverride_) {
                        snprintf(capOverrideLabelBuf_, sizeof(capOverrideLabelBuf_), "Cap: %s", capOverrideName(tempCapOverride_));
                    }
                    if (item.valuePtr == &tempBrightness_) {
                        applyBrightness();
                    }
                    if (item.valuePtr == &tempAlertsVolumePercent_) {
                        // Audition the new level immediately (issue #80), same live-preview
                        // pattern as Brightness/Theme above.
                        NotificationManager::getInstance().setVolume(
                            static_cast<uint8_t>(tempAlertsVolumePercent_));
                    }
                }
                return true;

            case '.':  // Increase
                if (item.valuePtr && *item.valuePtr < item.maxVal) {
                    *item.valuePtr += item.step;
                    if (*item.valuePtr > item.maxVal) *item.valuePtr = item.maxVal;
                    if (item.valuePtr == &tempThemePreset_) {
                        ThemeManager::getInstance().setTheme(static_cast<ThemePreset>(tempThemePreset_));
                        snprintf(themeLabelBuf_, sizeof(themeLabelBuf_), "Theme: %s", getThemeName(static_cast<ThemePreset>(tempThemePreset_)));
                    }
                    if (item.valuePtr == &tempCapOverride_) {
                        snprintf(capOverrideLabelBuf_, sizeof(capOverrideLabelBuf_), "Cap: %s", capOverrideName(tempCapOverride_));
                    }
                    if (item.valuePtr == &tempBrightness_) {
                        applyBrightness();
                    }
                    if (item.valuePtr == &tempAlertsVolumePercent_) {
                        NotificationManager::getInstance().setVolume(
                            static_cast<uint8_t>(tempAlertsVolumePercent_));
                    }
                }
                return true;

            case '\n':
            case '\r':
            case '`':
                screenState_ = SettingsScreenState::BROWSING;
                return true;
        }
    }
    
    return false;
}

void SettingsScreen::render(Canvas& canvas) {
    if (!visible_) return;
    
#ifdef ESP32
    if (!needsRedraw_) return;
    needsRedraw_ = false;
    
    canvas.fillScreen(theme::BG_PRIMARY());
    
    drawHeader(canvas, "SETTINGS");
    drawItems(canvas);
    drawFooter(canvas);
    
    // Render popup on top if visible
    deviceNamePopup_.render(canvas);
    macPopup_.render(canvas);
    bleNamePopup_.render(canvas);
    dashboardUserPopup_.render(canvas);
    dashboardPassPopup_.render(canvas);
    dashboardApPassPopup_.render(canvas);
    wpaSecKeyPopup_.render(canvas);
    wigleKeyPopup_.render(canvas);
    pwncrackKeyPopup_.render(canvas);
    actionMenu_.render(canvas);
#else
    (void)canvas;
#endif
}

void SettingsScreen::drawHeader(Canvas& canvas, const char* title) {
    ui::StatusBar::render(canvas, title, nullptr, theme::BG_SECONDARY(), theme::TEXT_PRIMARY());
}

void SettingsScreen::drawFooter(Canvas& canvas) {
    footerHints_.setHints({});
    
    static char countBuf[16];
    int sel = itemList_.selectedIndex();
    int selectablePos = 0;
    for (int i = 0; i < sel && i < itemCount_; i++) {
        if (isSelectableItem(items_[i])) selectablePos++;
    }
    if (isSelectableItem(items_[sel])) selectablePos++;
    snprintf(countBuf, sizeof(countBuf), "%d/%d", selectablePos, selectableCount_);
    footerHints_.setRightContent(countBuf);
    
    footerHints_.render(canvas);
}

void SettingsScreen::drawItems(Canvas& canvas) {
    const int16_t screenWidth = canvas.width();
    const int16_t listTop = HEADER_HEIGHT + 2;
    const int16_t listH =
        static_cast<int16_t>(canvas.height() - ui::FOOTER_HEIGHT - listTop);
    const bool editing = (screenState_ == SettingsScreenState::EDITING);

    canvas.setTextSize(1);

    // The shared list core derives the viewport from this live rect (no more hardcoded count,
    // no dead space under the list), paints the selection band, and draws the one proportional
    // scrollbar thumb. The callback draws row content only; the selected header never gets a
    // band because the cursor never lands on one (slice-0069).
    ScrollableList::render(
        canvas, itemList_, 0, listTop, screenWidth, listH, theme::LIST_ROW_HEIGHT,
        [this, screenWidth, editing](Canvas& c, int itemIndex, int16_t rowTopY,
                                     bool isSelected) {
            drawSettingRow(c, items_[itemIndex], rowTopY, isSelected, editing, screenWidth);
        },
        !footerHints_.hasFocus());  // dim the band when the footer holds focus
}

void SettingsScreen::drawSettingRow(Canvas& canvas, const SettingItem& item, int16_t rowTopY,
                                    bool isSelected, bool editing, int16_t screenWidth) {
    const bool rowEditing = isSelected && editing;
    if (rowEditing) {
        // Reuse the selected row's band in WARNING while editing: a semantic cue (not the
        // normal selection colour) that ;/. now change the value, not the cursor (slice-0069).
        canvas.fillRect(0, rowTopY, screenWidth, theme::LIST_ROW_HEIGHT, theme::WARNING());
    }
    const int16_t textY = rowTopY + ROW_TEXT_DY;

    switch (item.type) {
        case SettingType::HEADER:
            canvas.setTextColor(theme::ACCENT());
            canvas.setCursor(HEADER_TEXT_X, textY);
            canvas.print(item.label);
            break;

        case SettingType::NUMBER: {
            canvas.setTextColor(theme::TEXT_PRIMARY());
            canvas.setCursor(ROW_TEXT_X, textY);
            canvas.print(item.label);

            char valStr[20];
            formatNumberValue(item, valStr, sizeof(valStr));
            const int16_t valWidth = static_cast<int16_t>(strlen(valStr)) * theme::FONT_CELL_WIDTH;
            canvas.setCursor(screenWidth - VALUE_RIGHT_MARGIN - valWidth, textY);
            canvas.setTextColor(rowEditing ? theme::BG_PRIMARY() : theme::TEXT_SECONDARY());
            canvas.print(valStr);
            break;
        }

        case SettingType::TOGGLE: {
            canvas.setTextColor(theme::TEXT_PRIMARY());
            canvas.setCursor(ROW_TEXT_X, textY);
            canvas.print(item.label);

            const bool isOn = item.valuePtr && (*item.valuePtr != 0);
            const char* valStr = isOn ? "ON" : "OFF";
            const int16_t valWidth = static_cast<int16_t>(strlen(valStr)) * theme::FONT_CELL_WIDTH;
            canvas.setCursor(screenWidth - VALUE_RIGHT_MARGIN - valWidth, textY);
            canvas.setTextColor(isOn ? theme::SUCCESS() : theme::TEXT_DISABLED());
            canvas.print(valStr);
            break;
        }

        case SettingType::INFO:
        case SettingType::ACTION: {
            // A live-gated action that is currently off (e.g. "Rebuild Index" with no SD, slice-0120)
            // greys its label and shows the reason right-aligned in the value slot; the selection
            // predicate already keeps the cursor off it. INFO rows carry no gate, so isEnabled() is
            // always true for them and this renders exactly as before.
            const bool enabled = item.isEnabled();
            canvas.setTextColor(!enabled ? theme::TEXT_DISABLED()
                                         : (rowEditing ? theme::BG_PRIMARY() : theme::TEXT_PRIMARY()));
            canvas.setCursor(ROW_TEXT_X, textY);
            canvas.print(item.label);
            if (!enabled && item.disabledHint) {
                char hint[24];
                snprintf(hint, sizeof(hint), "(%s)", item.disabledHint);
                const int16_t hintWidth = static_cast<int16_t>(strlen(hint)) * theme::FONT_CELL_WIDTH;
                canvas.setCursor(screenWidth - VALUE_RIGHT_MARGIN - hintWidth, textY);
                canvas.setTextColor(theme::TEXT_DISABLED());
                canvas.print(hint);
            }
            break;
        }

        case SettingType::SEPARATOR:
            break;
    }
}

void SettingsScreen::formatNumberValue(const SettingItem& item, char* out,
                                       size_t outSize) const {
    // A few NUMBER rows are small enums shown as words, matched by the temp*_ pointer they
    // edit (slice-0002/ADR-0060); everything else prints its number plus suffix.
    const int idx = item.valuePtr ? static_cast<int>(*item.valuePtr) : 0;
    const char* word = nullptr;
    if (item.valuePtr == &tempToastPosition_) {
        static const char* kLabels[] = {"Top", "Center", "Bottom"};
        if (idx >= 0 && idx <= 2) word = kLabels[idx];
    } else if (item.valuePtr == &tempKarmaRotationSpeed_) {
        static const char* kLabels[] = {"Fast", "Normal", "Slow"};
        if (idx >= 0 && idx <= 2) word = kLabels[idx];
    } else if (item.valuePtr == &tempWardrivingRadioMode_) {
        static const char* kLabels[] = {"WiFi", "BLE", "Both"};
        if (idx >= 0 && idx <= 2) word = kLabels[idx];
    } else if (item.valuePtr == &tempScreenDimAfterSec_ ||
               item.valuePtr == &tempScreenOffAfterSec_) {
        // 0 = Off; whole minutes read as "Nm", otherwise seconds (ADR-0116).
        if (idx <= 0) {
            strncpy(out, "Off", outSize - 1);
            out[outSize - 1] = '\0';
        } else if (idx % 60 == 0) {
            snprintf(out, outSize, "%dm", idx / 60);
        } else {
            snprintf(out, outSize, "%ds", idx);
        }
        return;
    } else if (item.valuePtr == &tempTzOffsetMinutes_) {
        // Signed minute offset shown as "UTC" / "UTC+5:30" / "UTC-3:00" (ADR-0118).
        utils::formatUtcOffset(static_cast<int16_t>(idx), out, outSize);
        return;
    }
    if (word) {
        strncpy(out, word, outSize - 1);
        out[outSize - 1] = '\0';
    } else {
        snprintf(out, outSize, "%d%s", idx, item.suffix ? item.suffix : "");
    }
}

} // namespace adversary
