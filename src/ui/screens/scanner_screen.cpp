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
#include "ui/screens/ap_info_screen.h"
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

// Stash the full NetworkInfo for the per-AP info screen and queue the
// navigation (slice-0275). Same "queue, don't publish" discipline as
// queueTrackTarget: the main loop drains after the scanner's input call
// stack unwinds, so the scanner cannot be deleted mid-call. The whole
// snapshot (not just bssid/ssid/channel) rides along because the info
// screen needs pmfTier, pmfCapable, pmfRequired, akmMask, security and
// surveillance_ie — none of which the ScreenParams channel carries.
static void queueInfoTarget(const NetworkInfo& net) {
    ApInfoScreen::setPendingNetwork(net);
    EventData evt(EventType::WIFI_AP_INFO_SELECTED);
    evt.payload.attackTarget.targetScreen = static_cast<int16_t>(ScreenId::AP_INFO);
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
    // Reset filter and sort on a fresh entry: both are engagement-local view
    // state, not sticky preferences (ADR-0271 §5 / slice-0275). Co-located
    // here so future-you doesn't have to guess which reset lives in the
    // constructor vs. init().
    m_filterMode = ScannerFilter::ALL;
    m_filteredIndices.clear();
    m_sortMode = SortMode::SIGNAL;
    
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
        {'S', "Sort:Signal", true},
        {'F', "Filter:All", true}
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

        case 'f':  // Filter cycle: All -> HARD -> VULN -> All (slice-0275).
        case 'F':
            cycleFilterMode();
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
    // Navigate against the filtered view size so arrow keys don't walk past
    // the end of the visible list when a filter is active (slice-0275).
    rebuildFilteredIndices();
    m_list.setItemCount(static_cast<int>(m_filteredIndices.size()));
    m_list.moveUp();  // wraps to last; model keeps the selection on screen
    m_needsRedraw = true;
}

void ScannerScreen::navigateDown() {
    rebuildFilteredIndices();
    m_list.setItemCount(static_cast<int>(m_filteredIndices.size()));
    m_list.moveDown();  // wraps to first; model keeps the selection on screen
    m_needsRedraw = true;
}

void ScannerScreen::selectCurrent() {
    // The list model indexes over the filtered view (slice-0275), so map
    // back to the underlying scanner index before fetching. A filter cycle
    // between render and select is tolerated because rebuildFilteredIndices
    // is cheap and the index is bounds-checked.
    rebuildFilteredIndices();
    const size_t viewIdx = static_cast<size_t>(m_list.selectedIndex());
    if (viewIdx >= m_filteredIndices.size()) return;
    const size_t scannerIdx = static_cast<size_t>(m_filteredIndices[viewIdx]);
    const NetworkInfo* net = m_scanner.getNetwork(scannerIdx);
    if (net) {
        // Store selected network for use when action is chosen
        m_selectedNetwork = *net;
        
        // Setup and show the action menu
        setupActionMenu();
        m_actionMenu.show();
        m_needsRedraw = true;
    }
}

void ScannerScreen::rebuildFilteredIndices() {
    const auto& networks = m_scanner.getNetworks();
    m_filteredIndices.clear();
    m_filteredIndices.reserve(networks.size());
    for (size_t i = 0; i < networks.size(); ++i) {
        const auto& net = networks[i];
        bool keep = true;
        switch (m_filterMode) {
            case ScannerFilter::ALL:  keep = true; break;
            case ScannerFilter::HARD: keep = (net.pmfTier == utils::PmfTier::HARD); break;
            case ScannerFilter::VULN: keep = (net.pmfTier == utils::PmfTier::VULN); break;
        }
        if (keep) m_filteredIndices.push_back(static_cast<uint16_t>(i));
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
    
    // Info sits first because it is read-only and never needs the operator
    // to acknowledge an attack side-effect. `I` dodges the `D`/Deauth hotkey
    // collision that an earlier naming attempt (`Details`) would have hit
    // (slice-0275, ADR-0271 §4).
    m_actionMenu.addItem('I', "Info", true);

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
            
        case 'I':  // Info (slice-0275): open the per-AP read-only info screen.
        case 'i':
            LOG_I("SCANNER", "Info selected for %s", m_selectedNetwork.ssid.c_str());
            queueInfoTarget(m_selectedNetwork);
            break;

    }
}

void ScannerScreen::cycleFilterMode() {
    switch (m_filterMode) {
        case ScannerFilter::ALL:  m_filterMode = ScannerFilter::HARD; break;
        case ScannerFilter::HARD: m_filterMode = ScannerFilter::VULN; break;
        case ScannerFilter::VULN: m_filterMode = ScannerFilter::ALL;  break;
    }
    // Reset selection so a filter change does not leave the cursor pointing
    // past the end of the shrunk view.
    m_list.setSelectedIndex(0);
    m_needsRedraw = true;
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
    rebuildFilteredIndices();

    canvas.fillScreen(theme::BG_PRIMARY());

    drawHeader(canvas);

    int16_t contentY = HEADER_HEIGHT;
    int16_t footerHeight = ui::FOOTER_HEIGHT;
    int16_t contentHeight = screenHeight - HEADER_HEIGHT - footerHeight;

    m_list.setItemCount(static_cast<int>(m_filteredIndices.size()));

    if (m_filteredIndices.empty()) {
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setTextSize(1);

        // The empty-state message tells the operator which of the three
        // reasons the list is blank: scanning, truly empty, or filtered.
        // A silent filter looks like a bug from the row's point of view.
        const char* msg;
        if (m_scanning && networks.empty()) {
            msg = "Scanning...";
        } else if (networks.empty()) {
            msg = "No networks found";
        } else if (m_filterMode == ScannerFilter::HARD) {
            msg = "No HARD networks";
        } else if (m_filterMode == ScannerFilter::VULN) {
            msg = "No VULN networks";
        } else {
            msg = "No networks found";
        }
        int16_t textWidth = static_cast<int16_t>(strlen(msg) * theme::FONT_CELL_WIDTH);
        canvas.setCursor((screenWidth - textWidth) / 2, contentY + contentHeight / 2 - 4);
        canvas.print(msg);

        if (m_scanning && networks.empty()) {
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
                const size_t scannerIdx =
                    static_cast<size_t>(m_filteredIndices[static_cast<size_t>(idx)]);
                drawNetworkEntry(c, networks[scannerIdx], entryY, isSelected);
            });
    }
    
    // Update sort hint label with current criteria
    const char* sortLabel;
    switch (m_sortMode) {
        case SortMode::SIGNAL:  sortLabel = "Sort:Signal"; break;
        // "Sort:Channel" would push the 3-hint footer 2-4 px past the 240 px
        // panel when focused; "Sort:Ch" is the shortest unambiguous form.
        case SortMode::CHANNEL: sortLabel = "Sort:Ch";     break;
        case SortMode::SSID:    sortLabel = "Sort:ABC";    break;
        default:                sortLabel = "Sort:???";    break;
    }
    // Filter is a list-wide operation so it lives on the footer next to Sort,
    // not in the per-AP action menu (which is unreachable when the filter
    // hides every row).
    const char* filterLabel;
    switch (m_filterMode) {
        case ScannerFilter::ALL:  filterLabel = "Filter:All";  break;
        case ScannerFilter::HARD: filterLabel = "Filter:HARD"; break;
        case ScannerFilter::VULN: filterLabel = "Filter:VULN"; break;
        default:                  filterLabel = "Filter:???";  break;
    }
    footerHints_.setHints({
        {'R', "Rescan", true},
        {'S', sortLabel, true},
        {'F', filterLabel, true}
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

#ifdef ESP32
namespace {

// Tier chip layout on a 24-px row (ADR-0271 §3). The chip sits at the right
// end of line 1. Width 28 px accommodates the 4-character labels at textSize
// 1 (6 px/char = 24 px) plus 2 px padding each side; height 10 px keeps it
// vertically centered within the 16 px available between the row top and
// line 2. No per-theme reskin: chip colours are the semantic SUCCESS /
// WARNING / ERROR / TEXT_SECONDARY tokens so they stay legible across
// Cyberpunk, Terminal and Mono (slice-0275).
constexpr int16_t kChipW = 28;
constexpr int16_t kChipH = 10;
constexpr int16_t kChipGap = 2;

uint16_t tierChipFill(utils::PmfTier tier) {
    switch (tier) {
        case utils::PmfTier::HARD:    return theme::SUCCESS();
        case utils::PmfTier::TRAN:    return theme::WARNING();
        case utils::PmfTier::VULN:    return theme::ERROR();
        case utils::PmfTier::OPEN:    return theme::TEXT_SECONDARY();
        case utils::PmfTier::UNKNOWN: return theme::BG_PRIMARY();  // outlined only
    }
    return theme::TEXT_SECONDARY();
}

// Draw the 4-char tier chip right-aligned at (rightX, y). UNKNOWN is drawn as
// an outlined rect with a thin "?" so an unexpected RSN shape is visible
// without being mistaken for one of the four scored tiers.
void drawTierChip(Canvas& canvas, int16_t rightX, int16_t y, utils::PmfTier tier) {
    const int16_t x = rightX - kChipW;
    const uint16_t fill = tierChipFill(tier);
    if (tier == utils::PmfTier::UNKNOWN) {
        canvas.drawRect(x, y, kChipW, kChipH, theme::TEXT_SECONDARY());
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(x + kChipW / 2 - 3, y + 2);
        canvas.print("?");
        return;
    }
    canvas.fillRect(x, y, kChipW, kChipH, fill);
    // Ink-on-paper: BG_PRIMARY against the saturated HARD/TRAN/VULN fills has
    // high contrast on every theme. OPEN's fill is TEXT_SECONDARY (grey): on
    // the Mono theme BG_PRIMARY becomes grey-on-grey and the label disappears,
    // so OPEN prints TEXT_PRIMARY instead.
    canvas.setTextColor(tier == utils::PmfTier::OPEN ? theme::TEXT_PRIMARY()
                                                    : theme::BG_PRIMARY());
    canvas.setTextSize(1);
    const char* label = utils::pmfTierLabel(tier);
    const int16_t textPx = static_cast<int16_t>(strlen(label)) *
                           static_cast<int16_t>(theme::FONT_CELL_WIDTH);
    canvas.setCursor(x + (kChipW - textPx) / 2, y + 2);
    canvas.print(label);
}

} // namespace
#endif

void ScannerScreen::drawNetworkEntry(Canvas& canvas, const NetworkInfo& net,
                                      int16_t y, bool selected) {
#ifdef ESP32
    int16_t screenWidth = canvas.width();
    (void)selected;  // selection band is drawn by ScrollableList; rows are content-coloured

    drawSignalBars(canvas, 4, y + 4, net.rssi, theme::ACCENT());

    // Tier chip at the right of line 1. The lock asterisk and the cyan P
    // badge both retire into the chip (ADR-0271 §3): OPEN = grey, VULN = red,
    // TRAN = yellow, HARD = green. SSID truncation threshold rises from 18
    // to 28 chars because the chip is the only right-side element on line 1.
    const int16_t chipRightX = screenWidth - 2;
    const int16_t chipY = y + 2;
    drawTierChip(canvas, chipRightX, chipY, net.pmfTier);

    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.setTextSize(1);
    canvas.setCursor(24, y + 4);

    if (net.isHidden || net.ssid.empty()) {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.print("<Hidden>");
    } else {
        constexpr size_t kSsidMaxChars = 28;
        if (net.ssid.length() > kSsidMaxChars) {
            canvas.print(net.ssid.substr(0, kSsidMaxChars - 3).c_str());
            canvas.print("...");
        } else {
            canvas.print(net.ssid.c_str());
        }
    }

    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(24, y + 14);

    char info[48];
    // Append MFPC/MFPR to the info line for RSN rows (issue #82): the chip
    // encodes the tier, the digits give the raw bits a recon operator wants
    // to cross-check against Wireshark. OPEN rows carry no RSN IE, so the
    // digits would be meaningless there and we skip them.
    if (net.pmfTier != utils::PmfTier::OPEN) {
        snprintf(info, sizeof(info), "CH:%02d %s %ddBm PMF %d/%d",
                 net.channel, net.getSecurityString(), net.rssi,
                 net.pmfCapable ? 1 : 0, net.pmfRequired ? 1 : 0);
    } else {
        snprintf(info, sizeof(info), "CH:%02d %s %ddBm",
                 net.channel, net.getSecurityString(), net.rssi);
    }
    canvas.print(info);

    // Capture-state badges on the right of line 2 (ADR-0271 §3 moved them
    // down from line 1 because the tier chip now owns the right of line 1).
    if (!net.isHidden && !net.ssid.empty()) {
        constexpr int16_t kBadgeStep = 8;
        constexpr int16_t kBadgeRight = 2;
        const int16_t badgeY = y + 14;

        struct Badge { bool on; uint16_t color; char glyph; };
        const auto& settings = SettingsManager::getInstance();
        const auto& registry = CaptureRegistry::getInstance();
        const Badge badges[] = {
            {settings.isWhitelisted(net.bssid, net.ssid.c_str()),
             theme::TEXT_PRIMARY(), 'W'},
            {settings.hasCredentialForSSID(net.ssid.c_str()),
             theme::SUCCESS(), 'C'},
            {registry.hasHandshake(net.ssid.c_str()),
             theme::WARNING(), 'H'},
            {registry.hasCredentials(net.ssid.c_str()),
             theme::WARNING(), 'S'},
        };

        // Right-align: count how many are on, then lay out left-to-right.
        int onCount = 0;
        for (const auto& b : badges) if (b.on) onCount++;
        if (onCount > 0) {
            int16_t x = screenWidth - kBadgeRight - onCount * kBadgeStep;
            for (const auto& b : badges) {
                if (!b.on) continue;
                canvas.setCursor(x, badgeY);
                canvas.setTextColor(b.color);
                canvas.print(b.glyph);
                x += kBadgeStep;
            }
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
