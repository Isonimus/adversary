/**
 * @file settings_screen.h
 * @brief Settings configuration screen
 * 
 * Implements IScreen interface for ScreenManager integration.
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include "config/config.h"
#include "../theme.h"
#include "../components/status_bar.h"
#include "../components/toast_manager.h"
#include "../components/status_bar.h"
#include "../components/toast_manager.h"
#include "../components/action_menu.h"
#include "../components/footer_hints.h"
#include "../components/text_input_popup.h"
#include "../components/list_scroll_model.h"
#include "../components/scrollable_list.h"
#include "../theme_manager.h"
#include "modules/storage/settings_manager.h"
#include "modules/notification/notification_manager.h"
#include "modules/wifi/wifi_connection.h"
#include "screen_interface.h"

namespace adversary {

/**
 * @brief Settings item types
 */
enum class SettingType : uint8_t {
    HEADER,         // Section header (not editable)
    NUMBER,         // Numeric value with min/max
    TOGGLE,         // Boolean on/off
    INFO,           // Read-only info text
    ACTION,         // Triggerable action (button)
    SEPARATOR
};

/**
 * @brief Settings screen state
 */
enum class SettingsScreenState : uint8_t {
    BROWSING,       // Scrolling through items
    EDITING         // Editing selected value
};

/**
 * @brief Individual setting item
 */
struct SettingItem {
    const char* label;
    SettingType type;
    int32_t* valuePtr;      // Pointer to the value (cast as needed)
    int32_t minVal;
    int32_t maxVal;
    int32_t step;
    const char* suffix;     // e.g., "ms", "%", ""
    /// Live availability gate, mirroring MenuItem::enabledFn (slice-0042): when set it is
    /// consulted every frame so an SD/hardware-gated action reflects the current state (e.g.
    /// after a Retry SD Mount) instead of a boot-frozen flag. Unset = always enabled.
    std::function<bool()> enabledFn;
    const char* disabledHint;  ///< Right-aligned reason shown greyed when the gate is off (e.g. "No SD")

    // Default constructor for array initialization
    SettingItem()
        : label(""), type(SettingType::SEPARATOR), valuePtr(nullptr), minVal(0), maxVal(0), step(1), suffix(""), disabledHint(nullptr) {}

    SettingItem(const char* lbl, SettingType t)
        : label(lbl), type(t), valuePtr(nullptr), minVal(0), maxVal(0), step(1), suffix(""), disabledHint(nullptr) {}

    SettingItem(const char* lbl, int32_t* val, int32_t min, int32_t max, int32_t stp = 1, const char* sfx = "")
        : label(lbl), type(SettingType::NUMBER), valuePtr(val), minVal(min), maxVal(max), step(stp), suffix(sfx), disabledHint(nullptr) {}

    /// True when the action is currently available: a live gate wins, otherwise always enabled.
    /// Mirrors MenuItem::isEnabled so navigation and rendering share one notion of "available".
    bool isEnabled() const { return !enabledFn || enabledFn(); }

    static SettingItem header(const char* lbl) {
        return SettingItem(lbl, SettingType::HEADER);
    }
    
    static SettingItem toggle(const char* lbl, int32_t* val) {
        SettingItem item(lbl, SettingType::TOGGLE);
        item.valuePtr = val;
        return item;
    }
    
    static SettingItem separator() {
        return SettingItem("", SettingType::SEPARATOR);
    }
    
    static SettingItem info(const char* lbl) {
        return SettingItem(lbl, SettingType::INFO);
    }
    
    static SettingItem action(const char* lbl) {
        return SettingItem(lbl, SettingType::ACTION);
    }

    /// Live-gated action (slice-0120): selectable and shown normally while enabledFn() holds;
    /// otherwise greyed, unselectable (skip-nav steps over it), with disabledHint shown as the
    /// right-aligned reason. Re-evaluated every frame, so a card mounted after boot un-greys it.
    static SettingItem gatedAction(const char* lbl, const char* disabledHint, std::function<bool()> enabledFn) {
        SettingItem item(lbl, SettingType::ACTION);
        item.disabledHint = disabledHint;
        item.enabledFn = std::move(enabledFn);
        return item;
    }
};

/**
 * @brief Settings configuration screen
 * 
 * Implements IScreen for ScreenManager compatibility.
 */
class SettingsScreen : public IScreen {
public:
    SettingsScreen();
    ~SettingsScreen() override;
    
    // =========================================================================
    // IScreen Interface
    // =========================================================================
    
    void show() override;
    void hide() override;
    bool isVisible() const override { return visible_; }
    
    void update() override;
    void render(Canvas& canvas) override;
    void requestRedraw() override { needsRedraw_ = true; }
    
    bool handleInput(char key) override;
    
    bool shouldExitToMenu() const override { return shouldExit_; }
    void resetExitFlag() override { shouldExit_ = false; }
    
    const char* getName() const override { return "Settings"; }
    ScreenId getId() const override { return ScreenId::SETTINGS; }
    
    // =========================================================================
    // Settings-specific methods
    // =========================================================================
    
    void init() override;
    
    using SavedNetworksCallback = std::function<void()>;
    void setOnSavedNetworksRequested(SavedNetworksCallback callback) {
        onSavedNetworksRequested_ = callback;
    }

    using WhatsNewCallback = std::function<void()>;
    void setOnWhatsNewRequested(WhatsNewCallback callback) {
        onWhatsNewRequested_ = callback;
    }

private:
    void drawHeader(Canvas& canvas, const char* title);
    void drawFooter(Canvas& canvas);
    void drawItems(Canvas& canvas);
    // One visible row's content (no band: the shared list component paints the selection
    // band; this overpaints WARNING only while editing). slice-0069.
    void drawSettingRow(Canvas& canvas, const SettingItem& item, int16_t rowTopY,
                        bool isSelected, bool editing, int16_t screenWidth);
    void formatNumberValue(const SettingItem& item, char* out, size_t outSize) const;
    void buildSettingsList();
    void applyBrightness();
    
    bool visible_;
    bool shouldExit_;
    bool needsRedraw_;
    SettingsScreenState screenState_;
    
    // Selection + scroll window for the one settings list. The screen keeps its own
    // non-selectable-row skip navigation and EDITING routing and drives this model by index;
    // drawItems feeds it the live viewport each frame, so the cursor and scroll offset cannot
    // drift and the viewport is no longer a hardcoded count (slice-0069).
    ListScrollModel itemList_;
    
    // Settings items
    static constexpr int MAX_ITEMS = 50;  // API keys + Storage section
    SettingItem items_[MAX_ITEMS];
    int itemCount_;
    int selectableCount_;  // Count of non-header items

    // Deferred manifest rebuild: armed by the Rebuild Index confirm dialog so the
    // "Rebuilding index..." toast renders before the blocking ~20s dir scan.
    int rebuildPendingFrames_ = 0;
    
    // UI Components
    ui::FooterHints footerHints_;
    ui::ActionMenu actionMenu_;
    TextInputPopup deviceNamePopup_;
    TextInputPopup macPopup_;
    SavedNetworksCallback onSavedNetworksRequested_;
    WhatsNewCallback onWhatsNewRequested_;
    
    // Temporary values for editing (cast from Settings fields)
    int32_t tempKarmaChannel_;
    int32_t tempKarmaAutoRotate_;
    int32_t tempKarmaRotationSpeed_;
    int32_t tempKarmaCooldown_;
    int32_t tempDeauthBurst_;
    int32_t tempDeauthInterval_;
    int32_t tempBeaconInterval_;
    int32_t tempWardrivingScanInterval_;
    int32_t tempWardrivingRadioMode_;   // 0=WiFi, 1=BLE, 2=Both (ADR-0060)
    int32_t tempBrightness_;
    int32_t tempScreenDimAfterSec_;   // stage-1 dim delay, 0 = Off (ADR-0116)
    int32_t tempScreenOffAfterSec_;   // stage-2 off delay, 0 = dim-only (ADR-0116)
    int32_t tempSerialDebug_;
    int32_t tempNotifySounds_;
    int32_t tempAlertsVolumePercent_;  // Alert chime volume, 0-100, step 10 (issue #80)
    int32_t tempNotifyLeds_;
    int32_t tempShowHeapBadge_;
    int32_t tempShowHeapLargestBlock_;
    int32_t tempTzOffsetMinutes_;  // display-only local-time offset, signed minutes (ADR-0118)
    int32_t tempToastPosition_;
    int32_t tempThemePreset_;
    char themeLabelBuf_[32];
    int32_t tempCapOverride_;        // multi-radio cap detection override (slice-0002)
    char capOverrideLabelBuf_[32];
    char timeSyncLabelBuf_[48];
    
    static constexpr int16_t HEADER_HEIGHT = 20;
    
    // Buffer for dynamic labels
    char savedSSIDLabel_[48];
    char deviceNameLabel_[48];
    char macLabelBuf_[48];
    
    // BLE Name
    TextInputPopup bleNamePopup_;
    char bleNameLabelBuf_[48];
    
    // Dashboard Server settings
    int32_t tempDashboardAuthEnabled_;
    TextInputPopup dashboardUserPopup_;
    TextInputPopup dashboardPassPopup_;
    TextInputPopup dashboardApPassPopup_;
    char dashboardUserLabel_[48];
    char dashboardPassLabel_[48];
    char dashboardApKeyLabel_[48];
    
    // API Key popups
    TextInputPopup wpaSecKeyPopup_;
    TextInputPopup wigleKeyPopup_;
    TextInputPopup pwncrackKeyPopup_;
    char wpaSecKeyLabel_[48];
    char wigleKeyLabel_[48];
    char pwncrackKeyLabel_[48];
};

} // namespace adversary
