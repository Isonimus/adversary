/**
 * @file scanner_screen.h
 * @brief WiFi Scanner UI screen
 * 
 * Displays a list of discovered WiFi networks with
 * detailed information and interaction capabilities.
 * 
 * Implements IScreen interface for ScreenManager integration.
 */

#pragma once

#include "modules/wifi/wifi_scanner.h"
#include "modules/storage/capture_registry.h"
#include "modules/storage/settings_manager.h"
#include "core/event_bus.h"
#include "ui/theme.h"
#include "ui/components/action_menu.h"
#include "ui/components/status_bar.h"
#include "ui/components/footer_hints.h"
#include "ui/components/text_input_popup.h"
#include "ui/components/list_scroll_model.h"
#include "ui/components/scrollable_list.h"
#include "modules/wifi/wifi_connection.h"
#include "screen_interface.h"
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#ifdef ESP32
#include <M5GFX.h>
#endif

namespace adversary {

/**
 * @brief Sort mode for network list
 */
enum class SortMode : uint8_t {
    SIGNAL,
    CHANNEL,
    SSID
};

/**
 * @brief Session-local filter over the scanner's row set (slice-0275).
 *
 * Cycled from the action menu's "Filter" entry. Reset to `ALL` on screen exit
 * so the next engagement starts with everything visible; not persisted via
 * SettingsManager because the filter is an engagement-time lens, not a
 * preference.
 */
enum class ScannerFilter : uint8_t {
    ALL,
    HARD,
    VULN
};

/**
 * @brief Scanner screen UI component
 * 
 * Implements IScreen for ScreenManager compatibility.
 */
class ScannerScreen : public IScreen {
public:
    ScannerScreen();
    ~ScannerScreen() override;
    
    // =========================================================================
    // IScreen Interface
    // =========================================================================
    
    void show() override;
    void hide() override;
    bool isVisible() const override { return m_active; }
    
    void update() override;
    void render(Canvas& canvas) override;
    void requestRedraw() override { m_needsRedraw = true; }
    
    bool handleInput(char key) override;
    
    bool shouldExitToMenu() const override { return m_shouldExit; }
    void resetExitFlag() override { m_shouldExit = false; }
    
    const char* getName() const override { return "WiFi Scanner"; }
    ScreenId getId() const override { return ScreenId::SCANNER; }
    
    // =========================================================================
    // Screen-specific methods
    // =========================================================================
    
    void init() override;
    void deinit();
    
    void navigateUp();
    void navigateDown();
    void selectCurrent();
    void toggleScan();
    void cycleSortMode();
    void cycleFilterMode();
    
    size_t getSelectedIndex() const { return static_cast<size_t>(m_list.selectedIndex()); }
    bool isActive() const { return m_active; }
    void setActive(bool active);

private:
    void startScan();
    void stopScan();
    
    void drawNetworkEntry(Canvas& canvas, const NetworkInfo& net, int16_t y, bool selected);
    void drawSignalBars(Canvas& canvas, int16_t x, int16_t y, int8_t rssi, uint16_t color);
    void drawHeader(Canvas& canvas);
    
    void applySort();
    void setupActionMenu();
    void handleAction(char action);
    void launchLanReconForSelectedNetwork();
    void queueLanReconTarget(const char* password);
    /// Populate `m_filteredIndices` with scanner-row indices that pass the
    /// current `m_filterMode`. Cheap (~50 rows); called from both the render
    /// path and from selectCurrent so the two always agree on the view.
    void rebuildFilteredIndices();
    
    WiFiScanner& m_scanner;
    // Selection + scroll window for the network list (slice-0062). Item count is kept in sync
    // with the live scanner results; the renderer supplies the viewport each frame.
    ListScrollModel m_list;
    // Index view into m_scanner.getNetworks() selected by m_filterMode. Rebuilt
    // once per render; kept as a member so the input handler and the draw
    // callback agree on which rows are visible (slice-0275).
    std::vector<uint16_t> m_filteredIndices;
    SortMode m_sortMode;
    ScannerFilter m_filterMode = ScannerFilter::ALL;
    bool m_active;
    bool m_shouldExit;
    bool m_scanning;
    bool m_needsRedraw;
    uint32_t m_lastUpdate;
    size_t m_lastNetworkCount;
    uint32_t m_scanHandlerId = 0;
    
    // Action menu for network selection
    ui::ActionMenu m_actionMenu;
    TextInputPopup m_passwordPopup;
    ui::FooterHints footerHints_;
    NetworkInfo m_selectedNetwork;
    
#ifdef ESP32
    // Double buffer canvas for flicker-free rendering
    M5Canvas* m_canvas;
    bool m_canvasInitialized;
#endif
    
    static constexpr int16_t HEADER_HEIGHT = 20;
    static constexpr int16_t STATUS_HEIGHT = 16;
    static constexpr int16_t ENTRY_HEIGHT = 24;
    static constexpr uint32_t REDRAW_INTERVAL_MS = 500;
};

} // namespace adversary
