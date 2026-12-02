/**
 * @file scanner_screen.cpp
 * @brief WiFi Scanner screen implementation
 */

#include "scanner_screen.h"
#include <algorithm>
#include <cstring>
#include "core/event_bus.h"
#include "core/event_data.h"
#include "utils/log.h"
#include "ui/screen_manager.h"
#include "ui/components/toast_manager.h"
#include "ui/screens/lan_recon_screen.h"
#include "modules/storage/capture_registry.h"
#include "modules/storage/handshake_metadata.h"

namespace adversary {

// Announce the operator's attack choice on a scanned network. The navigator (subscribed in
// main.cpp) tears down the scanner and launches `target` on this network — the screen never
// reaches into the attack screens itself, which is why no concrete-type coupling remains.
static void publishAttackTarget(ScreenId target, const NetworkInfo& net) {
    EventData evt(EventType::ATTACK_TARGET_SELECTED);
    evt.payload.attackTarget.targetScreen = static_cast<int16_t>(target);
    memcpy(evt.payload.attackTarget.bssid, net.bssid, 6);
    strncpy(evt.payload.attackTarget.ssid, net.ssid.c_str(), 32);
    evt.payload.attackTarget.ssid[32] = '\0';
    evt.payload.attackTarget.channel = net.channel;
    EventBus::getInstance().publish(evt);
}

// Hand the selected AP to the proximity tracker. Queued, not published: the main loop drains
// it after this input unwinds, so navigating away cannot delete this screen mid-call (the
// UAF the published attack path above is latent for, tracked separately). ADR-0130/slice-0131.
static void queueTrackTarget(const NetworkInfo& net) {
    EventData evt(EventType::WIFI_TRACK_TARGET_SELECTED);
    evt.payload.attackTarget.targetScreen = static_cast<int16_t>(ScreenId::WIFI_AP_TRACKER);
    memcpy(evt.payload.attackTarget.bssid, net.bssid, 6);
    strncpy(evt.payload.attackTarget.ssid, net.ssid.c_str(), 32);
    evt.payload.attackTarget.ssid[32] = '\0';
    evt.payload.attackTarget.channel = net.channel;
    EventBus::getInstance().queue(evt);
}

ScannerScreen::ScannerScreen()
    : m_scanner(WiFiScanner::getInstance())
    , m_sortMode(SortMode::SIGNAL)
    , m_active(false)
    , m_shouldExit(false)
    , m_scanning(false)
    , m_needsRedraw(true)
    , m_lastUpdate(0)
    , m_lastNetworkCount(0)
#ifdef ESP32
    , m_canvas(nullptr)
    , m_canvasInitialized(false)
#endif
{
}

ScannerScreen::~ScannerScreen() {
    deinit();
}

void ScannerScreen::deinit() {
    hide();
    if (m_canvas) {
        m_canvas->deleteSprite();
        delete m_canvas;
        m_canvas = nullptr;
    }
}

void ScannerScreen::init() {
    m_scanner.init();
    m_list.setItemCount(0);  // fresh screen: no results yet, selection and scroll reset to top
    m_needsRedraw = true;
    m_lastNetworkCount = 0;
    m_lastUpdate = 0;  // Force redraw on next render
    
    // Delete old canvas to force recreation with fresh display reference
    if (m_canvas) {
        m_canvas->deleteSprite();
        delete m_canvas;
        m_canvas = nullptr;
    }
    m_canvasInitialized = false;
}

void ScannerScreen::setActive(bool active) {
    if (active) {
        startScan();
    } else {
        stopScan();
    }
}

void ScannerScreen::show() {
    m_active = true;
    m_shouldExit = false;
    m_needsRedraw = true;
    m_list.setItemCount(0);  // fresh screen: no results yet, selection and scroll reset to top
    
    // Initialize footer hints (Enter/Back are universal, not shown)
    footerHints_.setHints({
        {'R', "Rescan", true},
        {'S', "Sort:Signal", true}
    });
    footerHints_.setFocus(false);
    
    // Subscribe to scan completion event
    if (m_scanHandlerId == 0) {
        m_scanHandlerId = EventBus::getInstance().subscribe(
            EventType::WIFI_SCAN_COMPLETED,
            [this](const EventData& evt) {
                if (m_active) {
                    m_scanning = false;
                    applySort();
                    m_needsRedraw = true;
                    
                    // Sync the list to the new result count; the model clamps the selection
                    // (and scroll) back into range if the list shrank.
                    m_list.setItemCount((int)m_scanner.getNetworkCount());
                }
            }
        );
    }
    
    startScan();
}

void ScannerScreen::hide() {
    stopScan();

    // Unsubscribe from EventBus
    if (m_scanHandlerId != 0) {
        EventBus::getInstance().unsubscribe(m_scanHandlerId);
        m_scanHandlerId = 0;
    }

    // Release the WiFiScanner singleton's AP list — it outlives this screen and
    // would otherwise stay pinned in heap until the next scan. The Scanner→attack
    // handoff (Deauth/Handshake/Evil Twin) copies the chosen target into
    // ScreenParams, so it doesn't need the list after we navigate away. Mirrors
    // WardrivingScreen::hide().
    m_scanner.deinit();
}

void ScannerScreen::update() {
    if (!m_active) return;
    
    m_scanner.update();
    
    // Check if network count changed (e.g. from continuous scanning)
    if (m_scanner.getNetworkCount() != m_lastNetworkCount) {
        m_lastNetworkCount = m_scanner.getNetworkCount();
        m_needsRedraw = true;
    }
    
    m_scanning = m_scanner.isScanning();
}

bool ScannerScreen::handleInput(char key) {
    m_needsRedraw = true;
    
    // Handle password popup input
    if (m_passwordPopup.isVisible()) {
        return m_passwordPopup.handleInput(key);
    }
    
    // Handle action menu input
    if (m_actionMenu.isVisible()) {
        if (m_actionMenu.handleInput(key)) {
            return true;
        }
    }
    
    // Footer hints: focus navigation + action dispatch
    {
        char footerAction = 0;
        if (footerHints_.handleInputWithDispatch(key, footerAction)) {
            if (footerAction) return handleInput(footerAction);  // Dispatch action
            m_needsRedraw = true;
            return true;  // Consumed (navigation/toggle)
        }
    }
    
    switch (key) {
        case ';':  // Up navigation (Cardputer keyboard)
        case 'w':
        case 'W':
            navigateUp();
            return true;
        
        case '.':  // Down navigation (Cardputer keyboard)    
            navigateDown();
            return true;
            
        case 'r':  // Rescan
        case 'R':
            toggleScan();
            return true;
            
        case 's':  // Sort
        case 'S':
            cycleSortMode();
            return true;
            
        case '\n':
        case '\r':
            selectCurrent();
            return true;
            
        // Arrow key handling (if using raw key codes)
        case 0x1B: // ESC - exit to menu
        case '`':  // Backtick (Cardputer ESC)
            if (!m_actionMenu.isVisible()) {
                m_shouldExit = true;
                return true;
            }
            return false;
            
        default:
            // Navigation with number keys for quick jump
            if (key >= '0' && key <= '9') {
                size_t target = (key == '0') ? 9 : (key - '1');
                if (target < m_scanner.getNetworkCount()) {
                    m_list.setItemCount((int)m_scanner.getNetworkCount());
                    m_list.setSelectedIndex((int)target);  // scrolls it into view
                }
                return true;
            }
            break;
    }
    
    return false;
}

void ScannerScreen::navigateUp() {
    m_list.setItemCount((int)m_scanner.getNetworkCount());
    m_list.moveUp();  // wraps to last; model keeps the selection on screen
    m_needsRedraw = true;
}

void ScannerScreen::navigateDown() {
    m_list.setItemCount((int)m_scanner.getNetworkCount());
    m_list.moveDown();  // wraps to first; model keeps the selection on screen
    m_needsRedraw = true;
}

void ScannerScreen::selectCurrent() {
    const NetworkInfo* net = m_scanner.getNetwork(static_cast<size_t>(m_list.selectedIndex()));
    if (net) {
        // Store selected network for use when action is chosen
        m_selectedNetwork = *net;
        
        // Setup and show the action menu
        setupActionMenu();
        m_actionMenu.show();
        m_needsRedraw = true;
    }
}

void ScannerScreen::setupActionMenu() {
    m_actionMenu.clearItems();
    
    // Use network info as title (no subtitle)
    static char titleStr[48];
    snprintf(titleStr, sizeof(titleStr), "%s (CH:%d)", 
             m_selectedNetwork.ssid.c_str(), m_selectedNetwork.channel);
    m_actionMenu.setTitle(titleStr);
    m_actionMenu.setSubtitle(nullptr);
    
    // Add available attack options
    m_actionMenu.addItem('D', "Deauth", true);
    m_actionMenu.addItem('H', "Handshake Capture", true);
    m_actionMenu.addItem('K', "Clientless PMKID", true);
    m_actionMenu.addItem('T', "Evil Twin AP", true);
    m_actionMenu.addItem('P', "Probe Flood", true);
    m_actionMenu.addItem('L', "Locate AP", true);
    m_actionMenu.addItem('N', "LAN recon", true);

    // Connect/Disconnect option
    bool isConnected = WiFiConnection::getInstance().isConnectedTo(m_selectedNetwork.ssid.c_str());
    if (isConnected) {
        m_actionMenu.addItem('C', "Disconnect", true);
    } else {
        m_actionMenu.addItem('C', "Connect", true);
    }
    
    // Set action callback
    m_actionMenu.setOnAction([this](char action) {
        handleAction(action);
    });
    
    // Set dismiss callback to force redraw
    m_actionMenu.setOnDismiss([this]() {
        m_needsRedraw = true;
    });
}

void ScannerScreen::handleAction(char action) {
    m_needsRedraw = true;
    
    switch (action) {
        case 'D':  // Deauth Attack
        case 'd':
            LOG_I("SCANNER", "Deauth selected for %s", m_selectedNetwork.ssid.c_str());
            publishAttackTarget(ScreenId::DEAUTH, m_selectedNetwork);
            break;
            
        case 'H':  // Handshake Capture
        case 'h':
            LOG_I("SCANNER", "Handshake capture selected for %s", m_selectedNetwork.ssid.c_str());
            publishAttackTarget(ScreenId::HANDSHAKE_MANUAL, m_selectedNetwork);
            break;

        case 'K':  // Clientless PMKID (ADR-0138): solicit M1, no client/deauth needed
        case 'k':
            LOG_I("SCANNER", "Clientless PMKID selected for %s", m_selectedNetwork.ssid.c_str());
            publishAttackTarget(ScreenId::HANDSHAKE_CLIENTLESS, m_selectedNetwork);
            break;

        case 'T':  // Evil Twin
        case 't':
            LOG_I("SCANNER", "Evil Twin selected for %s", m_selectedNetwork.ssid.c_str());
            publishAttackTarget(ScreenId::EVIL_TWIN, m_selectedNetwork);
            break;
            
        case 'P':  // Probe Flood
        case 'p':
            LOG_I("SCANNER", "Probe Flood selected for %s", m_selectedNetwork.ssid.c_str());
            publishAttackTarget(ScreenId::PROBE_FLOOD, m_selectedNetwork);
            break;

        case 'L':  // Locate AP (proximity tracker)
        case 'l':
            LOG_I("SCANNER", "Locate selected for %s", m_selectedNetwork.ssid.c_str());
            queueTrackTarget(m_selectedNetwork);
            break;

        case 'N':  // LAN recon (slice-0178): resolve PSK, kick STA join, queue navigation
        case 'n': {
            LOG_I("SCANNER", "LAN recon selected for %s", m_selectedNetwork.ssid.c_str());
            if (m_selectedNetwork.security == WiFiSecurity::WPA2_ENTERPRISE) {
                ToastManager::getInstance().show("LAN recon: enterprise AP not supported");
                break;
            }
            launchLanReconForSelectedNetwork();
            break;
        }

        case 'C':  // Connect/Disconnect
        case 'c': {
            bool isConnected = WiFiConnection::getInstance().isConnectedTo(m_selectedNetwork.ssid.c_str());
            if (isConnected) {
                WiFiConnection::getInstance().disconnect();
                m_needsRedraw = true;
            } else {
                // Check if network is open (no password needed)
                if (m_selectedNetwork.security == WiFiSecurity::OPEN) {
                    LOG_I("SCANNER", "Auto-connecting to open network: %s", m_selectedNetwork.ssid.c_str());
                    WiFiConnection::getInstance().connect(
                        m_selectedNetwork.ssid.c_str(), 
                        "", 
                        m_selectedNetwork.channel
                    );
                    break;
                }
                
                // Check if we have saved credentials for this network
                if (SettingsManager::getInstance().hasCredentialForSSID(m_selectedNetwork.ssid.c_str())) {
                    const char* savedPass = SettingsManager::getInstance().getPasswordForSSID(m_selectedNetwork.ssid.c_str());
                    if (savedPass && savedPass[0] != '\0') {
                        LOG_I("SCANNER", "Auto-connecting with saved credentials: %s", m_selectedNetwork.ssid.c_str());
                        WiFiConnection::getInstance().connect(
                            m_selectedNetwork.ssid.c_str(), 
                            savedPass, 
                            m_selectedNetwork.channel
                        );
                        break;
                    }
                }
                
                // No saved password - show password popup
                static char popupTitle[48];
                snprintf(popupTitle, sizeof(popupTitle), "Connect to %s", m_selectedNetwork.ssid.c_str());
                
                // Configure callbacks before showing
                m_passwordPopup.setOnSubmit([this](const char* password) {
                    LOG_I("SCANNER", "Connecting to %s", m_selectedNetwork.ssid.c_str());
                    WiFiConnection::getInstance().connect(
                        m_selectedNetwork.ssid.c_str(), 
                        password, 
                        m_selectedNetwork.channel
                    );
                });
                
                m_passwordPopup.setOnCancel([this]() {
                    m_needsRedraw = true;
                });
                
                m_passwordPopup.show(popupTitle, "", true); // isPassword=true
            }
            break;
        }
            
        case 'I':  // Info
        case 'i':
            LOG_I("SCANNER", "Network Info: SSID=%s, BSSID=%02X:%02X:%02X:%02X:%02X:%02X, CH=%d, RSSI=%d",
                  m_selectedNetwork.ssid.c_str(),
                  m_selectedNetwork.bssid[0], m_selectedNetwork.bssid[1],
                  m_selectedNetwork.bssid[2], m_selectedNetwork.bssid[3],
                  m_selectedNetwork.bssid[4], m_selectedNetwork.bssid[5],
                  m_selectedNetwork.channel, m_selectedNetwork.rssi);
            // INFO is not an attack: the line above is the whole behaviour. No event.
            break;
    }
}

void ScannerScreen::queueLanReconTarget(const char* password) {
    // Stash the resolved PSK + channel into the pending target and queue the navigation
    // event. The LAN screen's show() calls WiFiConnection::connect AFTER this screen's
    // hide() has fully torn down: calling connect here instead races with WiFiScanner's
    // deinit (which calls WiFi.disconnect mid-association), leaving dangling task_wdt
    // entries that crash IDLE0 when the AP is out of range. Using queue() (not publish())
    // also ensures the main loop drains the event after this input stack unwinds — so
    // navigateWithParams does not delete the scanner screen out from under us.
    const char* ssid = m_selectedNetwork.ssid.c_str();

    LanReconTarget t{};
    strncpy(t.ssid, ssid, sizeof(t.ssid) - 1);
    if (password) {
        strncpy(t.password, password, sizeof(t.password) - 1);
    }
    t.channel = m_selectedNetwork.channel;
    t.valid = true;
    LanReconScreen::setPendingTarget(t);

    EventData evt(EventType::LAN_RECON_TARGET_SELECTED);
    evt.payload.attackTarget.targetScreen = static_cast<int16_t>(ScreenId::LAN_RECON);
    memcpy(evt.payload.attackTarget.bssid, m_selectedNetwork.bssid, 6);
    strncpy(evt.payload.attackTarget.ssid, ssid, 32);
    evt.payload.attackTarget.ssid[32] = '\0';
    evt.payload.attackTarget.channel = m_selectedNetwork.channel;
    EventBus::getInstance().queue(evt);
}

void ScannerScreen::launchLanReconForSelectedNetwork() {
    // Resolve the PSK from, in order:
    //   1. SettingsManager (manually-saved credentials),
    //   2. CaptureRegistry: the WPA-SEC-cracked password stored on the capture's metadata,
    //   3. CaptureRegistry: the pwncrack-cracked password on the same record.
    // Only if none of those are present do we fall back to the manual password popup.
    const char* ssid = m_selectedNetwork.ssid.c_str();

    if (m_selectedNetwork.security == WiFiSecurity::OPEN) {
        queueLanReconTarget("");
        return;
    }

    if (SettingsManager::getInstance().hasCredentialForSSID(ssid)) {
        const char* saved = SettingsManager::getInstance().getPasswordForSSID(ssid);
        if (saved && saved[0] != '\0') {
            LOG_I("SCANNER", "LAN recon using saved PSK for %s", ssid);
            queueLanReconTarget(saved);
            return;
        }
    }

    // Filenames are derived per-summary: walk the handshake summaries for this SSID and
    // read the matching record's metadata once we have the filename.
    auto& reg = CaptureRegistry::getInstance();
    const auto& summaries = reg.getHandshakeSummaries();
    for (const auto& s : summaries) {
        if (strncmp(s.ssid, ssid, sizeof(s.ssid)) != 0) continue;
        char filename[64];
        s.getFilename(filename, sizeof(filename));
        const auto* meta = reg.getMetadata(filename);
        if (!meta) continue;
        if (meta->wpaSecPassword[0] != '\0') {
            LOG_I("SCANNER", "LAN recon using WPA-SEC PSK for %s", ssid);
            queueLanReconTarget(meta->wpaSecPassword);
            return;
        }
        if (meta->pwncrackPassword[0] != '\0') {
            LOG_I("SCANNER", "LAN recon using pwncrack PSK for %s", ssid);
            queueLanReconTarget(meta->pwncrackPassword);
            return;
        }
    }

    // No stored PSK anywhere — ask the operator. The popup's onSubmit never calls
    // setActiveScreen directly: it queues the navigation event so the scanner survives
    // the callback (slice-0178).
    static char popupTitle[48];
    snprintf(popupTitle, sizeof(popupTitle), "Connect to %s", ssid);
    m_passwordPopup.setOnSubmit([this](const char* password) {
        if (!password || password[0] == '\0') {
            ToastManager::getInstance().show("LAN recon: password required");
            m_needsRedraw = true;
            return;
        }
        queueLanReconTarget(password);
    });
    m_passwordPopup.setOnCancel([this]() { m_needsRedraw = true; });
    m_passwordPopup.show(popupTitle, "", true);
}

void ScannerScreen::toggleScan() {
    if (m_scanning) {
        stopScan();
    } else {
        startScan();
    }
}

void ScannerScreen::startScan() {
    m_active = true;
    m_needsRedraw = true;
    
    if (m_scanning) return; // Idempotent
    
    // Start scan without callback - we listen for EventBus event
    if (m_scanner.startScan()) {
        m_scanning = true;
    }
}

void ScannerScreen::stopScan() {
    m_active = false;
    m_scanning = false;
    m_scanner.stopScan();
    m_scanner.clearResults();
    
    // CRITICAL MEMORY MANAGEMENT:
    // Turn WiFi OFF completely to release ~30KB driver memory.
    WiFi.mode(WIFI_OFF);
    delay(50); 
    
    m_needsRedraw = true;
}

void ScannerScreen::cycleSortMode() {
    switch (m_sortMode) {
        case SortMode::SIGNAL:
            m_sortMode = SortMode::CHANNEL;
            break;
        case SortMode::CHANNEL:
            m_sortMode = SortMode::SSID;
            break;
        case SortMode::SSID:
            m_sortMode = SortMode::SIGNAL;
            break;
    }
    applySort();
    m_needsRedraw = true;
}

void ScannerScreen::applySort() {
    switch (m_sortMode) {
        case SortMode::SIGNAL:
            m_scanner.sortBySignal();
            break;
        case SortMode::CHANNEL:
            m_scanner.sortByChannel();
            break;
        case SortMode::SSID:
            m_scanner.sortBySSID();
            break;
    }
}

// =============================================================================
// Rendering
// =============================================================================

void ScannerScreen::render(Canvas& canvas) {
    if (!m_active) return;
    
#ifdef ESP32
    uint32_t now = millis();
    if (!m_needsRedraw && (now - m_lastUpdate) < REDRAW_INTERVAL_MS) {
        return;
    }
    
    m_lastUpdate = now;
    m_needsRedraw = false;
    
    int16_t screenWidth = canvas.width();
    int16_t screenHeight = canvas.height();
    
    const auto& networks = m_scanner.getNetworks();
    
    canvas.fillScreen(theme::BG_PRIMARY());
    
    drawHeader(canvas);
    
    int16_t contentY = HEADER_HEIGHT;
    int16_t footerHeight = ui::FOOTER_HEIGHT;
    int16_t contentHeight = screenHeight - HEADER_HEIGHT - footerHeight;

    m_list.setItemCount((int)networks.size());

    if (networks.empty()) {
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setTextSize(1);
        
        const char* msg = m_scanning ? "Scanning..." : "No networks found";
        int16_t textWidth = static_cast<int16_t>(strlen(msg) * theme::FONT_CELL_WIDTH);
        canvas.setCursor((screenWidth - textWidth) / 2, contentY + contentHeight / 2 - 4);
        canvas.print(msg);
        
        if (m_scanning) {
            static uint8_t spin = 0;
            const char spinChars[] = "|/-\\";
            canvas.setCursor((screenWidth - textWidth) / 2 - 12, contentY + contentHeight / 2 - 4);
            canvas.print(spinChars[spin++ % 4]);
        }
    } else {
        // The shared component derives the visible-row count from the content rect, keeps the
        // selection on screen, and draws the unified thumb (replacing the up/down triangles).
        ScrollableList::render(canvas, m_list, 0, contentY, screenWidth, contentHeight, ENTRY_HEIGHT,
            [this, &networks](Canvas& c, int idx, int16_t entryY, bool isSelected) {
                drawNetworkEntry(c, networks[idx], entryY, isSelected);
            });
    }
    
    // Update sort hint label with current criteria
    const char* sortLabel;
    switch (m_sortMode) {
        case SortMode::SIGNAL:  sortLabel = "Sort:Signal"; break;
        case SortMode::CHANNEL: sortLabel = "Sort:Channel"; break;
        case SortMode::SSID:    sortLabel = "Sort:ABC"; break;
        default:                sortLabel = "Sort:???"; break;
    }
    footerHints_.setHints({
        {'R', "Rescan", true},
        {'S', sortLabel, true}
    });
    footerHints_.render(canvas);
    
    // Overlays
    if (m_actionMenu.isVisible()) {
        m_actionMenu.render(canvas);
    }
    if (m_passwordPopup.isVisible()) {
        m_passwordPopup.render(canvas);
    }
#else
    (void)canvas;
#endif
}

void ScannerScreen::drawHeader(Canvas& canvas) {
#ifdef ESP32
    char centerStr[24];
    if (m_scanning) {
        snprintf(centerStr, sizeof(centerStr), "* %d APs", (int)m_scanner.getNetworkCount());
    } else {
        snprintf(centerStr, sizeof(centerStr), "%d APs", (int)m_scanner.getNetworkCount());
    }
    
    ui::StatusBar::render(canvas, "WiFi Scanner", centerStr);
#else
    (void)canvas;
#endif
}

// drawStatusBar removed - replaced by FooterHints component

void ScannerScreen::drawNetworkEntry(Canvas& canvas, const NetworkInfo& net,
                                      int16_t y, bool selected) {
#ifdef ESP32
    int16_t screenWidth = canvas.width();
    (void)selected;  // selection band is drawn by ScrollableList; rows are content-coloured

    drawSignalBars(canvas, 4, y + 4, net.rssi, theme::ACCENT());

    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.setTextSize(1);
    canvas.setCursor(24, y + 4);

    if (net.isHidden || net.ssid.empty()) {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.print("<Hidden>");
    } else {
        if (net.ssid.length() > 18) {
            canvas.print(net.ssid.substr(0, 15).c_str());
            canvas.print("...");
        } else {
            canvas.print(net.ssid.c_str());
        }
    }
    
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(24, y + 14);

    char info[32];
    snprintf(info, sizeof(info), "CH:%02d %s %ddBm", 
             net.channel, net.getSecurityString(), net.rssi);
    canvas.print(info);
    
    // Lock icon for encrypted
    if (net.security != WiFiSecurity::OPEN) {
        canvas.setCursor(screenWidth - 10, y + 8);
        canvas.setTextColor(theme::WARNING());
        canvas.print("*");
    }
    
    // Capture indicators
    int16_t badgeY = y + (ENTRY_HEIGHT - 8) / 2;
    int indicatorX = screenWidth - 40;
    
    if (!net.isHidden && !net.ssid.empty()) {
        // Whitelisted - white W
        if (SettingsManager::getInstance().isWhitelisted(net.bssid, net.ssid.c_str())) {
            canvas.setCursor(indicatorX, badgeY);
            canvas.setTextColor(theme::TEXT_PRIMARY());
            canvas.print("W");
            indicatorX += 8;
        }
        
        // Saved password - green C
        if (SettingsManager::getInstance().hasCredentialForSSID(net.ssid.c_str())) {
            canvas.setCursor(indicatorX, badgeY);
            canvas.setTextColor(theme::SUCCESS());
            canvas.print("C");
            indicatorX += 8;
        }
        
        const auto& registry = CaptureRegistry::getInstance();
        // Handshake - orange H
        if (registry.hasHandshake(net.ssid.c_str())) {
            canvas.setCursor(indicatorX, badgeY);
            canvas.setTextColor(theme::WARNING());
            canvas.print("H");
            indicatorX += 8;
        }
        // Sniffed credentials - orange S
        if (registry.hasCredentials(net.ssid.c_str())) {
            canvas.setCursor(indicatorX, badgeY);
            canvas.setTextColor(theme::WARNING());
            canvas.print("S");
            indicatorX += 8;
        }
        // PMF required - advisory P in theme-stable INFO (cyan).
        // ACCENT would reskin per theme (Cyberpunk accent is neon pink);
        // W/C/H/S already use semantic status colours for the same reason.
        // (ADR-0153 / slice-0154.)
        if (net.pmfRequired) {
            canvas.setCursor(indicatorX, badgeY);
            canvas.setTextColor(theme::INFO());
            canvas.print("P");
        }
    }
#else
    (void)canvas;
    (void)net;
    (void)y;
    (void)selected;
#endif
}

void ScannerScreen::drawSignalBars(Canvas& canvas, int16_t x, int16_t y,
                                    int8_t rssi, uint16_t color) {
#ifdef ESP32
    uint8_t quality = 0;
    if (rssi >= -60) quality = 4;
    else if (rssi >= -70) quality = 3;
    else if (rssi >= -80) quality = 2;
    else if (rssi >= -90) quality = 1;
    
    for (int i = 0; i < 4; i++) {
        int16_t barHeight = 4 + i * 3;
        int16_t barY = y + 12 - barHeight;
        uint16_t barColor = (i < static_cast<int>(quality)) ? color : theme::TEXT_DISABLED();
        canvas.fillRect(x + i * 4, barY, 3, barHeight, barColor);
    }
#else
    (void)canvas;
    (void)x;
    (void)y;
    (void)rssi;
    (void)color;
#endif
}

} // namespace adversary
