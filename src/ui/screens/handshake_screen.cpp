/**
 * @file handshake_screen.cpp
 * @brief Handshake capture screen implementation
 */

#include "handshake_screen.h"
#include "config/config.h"
#include "hal/storage/sd_manager.h"
#include "modules/storage/capture_registry.h"
#include "modules/storage/settings_manager.h"
#include "modules/network/wpasec_service.h"
#include "modules/wifi/station_scanner.h"
#include "modules/gps/gps_manager.h"
#include "hal/expansion/expansion_cap.h"
#include "ui/components/action_button.h"
#include "ui/components/config_row.h"
#include "ui/components/config_input.h"
#include "ui/components/status_bar.h"
#include "ui/components/toast_manager.h"
#include "ui/screen_manager.h"
#include "utils/handshake_utils.h"
#include "utils/handshake_quality.h"
#include "utils/handshake_save.h"
#include "utils/btm_frame.h"
#include "utils/btm_tx.h"
#include "utils/qos_null_frame.h"
#include "utils/qos_null_tx.h"
#include "modules/storage/handshake_metadata.h"
#include "modules/wifi/wifi_scanner.h"
#include "modules/session/scope_table.h"
#include "modules/session/scope_pub.h"
#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"
#include <algorithm>

#ifdef ESP32
#include <Arduino.h>
#include <WiFi.h>
#include <SD.h>
#include "utils/log.h"
#endif

namespace adversary {

HandshakeScreen::HandshakeScreen(HandshakeMode mode)
    : capture_(HandshakeCapture::getInstance())
    , screenState_(HandshakeScreenState::CONFIG)
    , visible_(false)
    , shouldExit_(false)
    , needsRedraw_(true)
    , lastUpdate_(0)
    , initialized_(false)
    , hasTarget_(false)
    , targetChannel_(1)
    , autoDeauth_(true)
    , deauthCount_(5)
    , timeoutSecs_(60)
    , capturing_(false)
    , handshakeSaved_(false)
    , mode_(mode)
{
    memset(targetBssid_, 0, 6);
    memset(targetSsid_, 0, sizeof(targetSsid_));
    memset(savedFilename_, 0, sizeof(savedFilename_));
}

HandshakeScreen::~HandshakeScreen() {
    // Rolling status line (ADR-0164): drop the sink first so a late emit from the
    // capture task cannot invoke a lambda bound to a destroyed `this`.
    capture_.clearStatusSink();

    // Unsubscribe from EventBus
    if (handshakeHandlerId_ != 0) {
        EventBus::getInstance().unsubscribe(handshakeHandlerId_);
    }
    if (stateHandlerId_ != 0) {
        EventBus::getInstance().unsubscribe(stateHandlerId_);
    }
    if (pmkidHandlerId_ != 0) {
        EventBus::getInstance().unsubscribe(pmkidHandlerId_);
    }

    if (capturing_) {
        stopCapture();
    }
}

void HandshakeScreen::init() {
    if (initialized_) return;
    
    capture_.init();
    
    // Subscribe to EventBus for handshake capture events
    handshakeHandlerId_ = EventBus::getInstance().subscribe(
        EventType::HANDSHAKE_CAPTURED,
        [this](const EventData& evt) {
            // Build the lightweight session-list entry straight from the event
            // payload — no need to materialise a full ~1.4KB CapturedHandshake
            // just to keep SSID/BSSID/flags for the list.
            SessionHandshakeEntry hs{};
            memcpy(hs.apBssid, evt.payload.handshake.bssid, 6);
            strncpy(hs.ssid, evt.payload.handshake.ssid, 32);
            hs.ssid[32] = '\0';
            hs.channel = evt.payload.handshake.channel;
            hs.hasMsg1 = hs.hasMsg2 = hs.hasMsg3 = hs.hasMsg4 = true;
            // A 4-way whose M1 also carried a PMKID KDE: tag it in History so the row reflects
            // both artifacts (the PMKID counter counts it too). capture_.hasPMKID() is accurate
            // here: it is set at M1 and this event fires once the 4-way completes.
            hs.hadPmkid = capture_.hasPMKID();
            onHandshakeCaptured(hs);
        }
    );
    
    // Subscribe to ATTACK_STATE_CHANGED for handshake state via EventBus
    if (stateHandlerId_ == 0) {
        stateHandlerId_ = EventBus::getInstance().subscribe(
            EventType::ATTACK_STATE_CHANGED,
            [this](const EventData& evt) {
                // Only handle handshake capture events (attackType 3)
                if (evt.payload.attack.attackType == static_cast<uint8_t>(AttackTypeId::HANDSHAKE)) {
                    HandshakeState state = static_cast<HandshakeState>(evt.payload.attack.newState);
                    onStateChanged(state);
                }
            }
        );
    }
    
    // Solicited PMKID (ADR-0138/0139): a PMKID never reaches the 4-way save path, so the modes
    // that solicit it (focused Clientless, and Auto Hunt when its strategy uses solicitation)
    // persist and count it off PMKID_CAPTURED. recordPmkid publishes that from the Wi-Fi driver
    // callback, where SD I/O is unsafe, so the handler only flags; the main-loop update() does
    // the save. Manual and Deauth-strategy Auto Hunt keep saving any PMKID through the 4-way
    // writer, so they are gated out here (and the gate guards against a stale instance).
    if (pmkidHandlerId_ == 0) {
        pmkidHandlerId_ = EventBus::getInstance().subscribe(
            EventType::PMKID_CAPTURED,
            [this](const EventData& evt) {
                (void)evt;
                if (!capturing_) return;
                if (!(isClientless() || (isAutoHunt() && autoUsesSolicit()))) return;
                pmkidReady_ = true;
                needsRedraw_ = true;
            }
        );
    }

    initialized_ = true;
    needsRedraw_ = true;
}

void HandshakeScreen::show() {
    visible_ = true;
    needsRedraw_ = true;

    // Always reset to CONFIG on show to clear stale capture screens
    screenState_ = HandshakeScreenState::CONFIG;
    handshakeSaved_ = false;
    confirmDialog_.hide();
    configList_.setItemCount(0);  // reset config selection + scroll to the top (slice-0110)

    // Rolling status line (ADR-0164, slice-0165). The sink is autohunt-only: only
    // drawAutoHuntCapturing() renders the status half, and Manual/Clientless have
    // no "Xs remaining" countdown to anchor it to. Clear and (re)set so a prior
    // mode's bound sink can never fire into a stale buffer.
    rollingStatus_.reset();
    capture_.clearStatusSink();
    if (isAutoHunt()) {
        capture_.setStatusSink([this](const char* msg, uint8_t priority) {
            onStatusEmit(msg, priority);
        });
    }
    
    // If GPS not detected, start non-blocking background detection
    // This avoids the 3-second blocking delay that causes UI lag
    auto& gps = GPSManager::getInstance();
    if (!gps.isDetected()) {
        gps.startBackgroundDetection(
            hal::resolvedExpansionCap() == hal::ExpansionCap::None);
    }
    
    footerHints_.setHints({}); // Will be set dynamically in render
    footerHints_.setFocus(false);
}

void HandshakeScreen::hide() {
    visible_ = false;

    // Rolling status line (ADR-0164): drop the sink before stopping capture, so a
    // late emit from the capture task cannot land in a stale this-captured lambda
    // after the screen is destroyed (DoD scenario 4).
    capture_.clearStatusSink();
    rollingStatus_.reset();

    if (capturing_) {
        stopCapture();
    }

    // Release BOTH session vectors and return their capacity to the heap.
    // Each CapturedHandshake is ~2.5KB inline (msg1-4 + beacon buffers), and
    // these grow/realloc across an Auto Hunt session, a real DRAM/fragmentation
    // cost if left resident. Previously only the buffer was cleared (and
    // .clear() keeps capacity), so the display list kept the prior session's
    // entries (stale history, count already reset) and both vectors held their
    // high-water allocation across sessions. Swap-with-empty forces the backing
    // storage to actually free.
    std::vector<SessionHandshakeEntry>().swap(sessionHandshakeBuffer_);
    std::vector<SessionHandshakeEntry>().swap(sessionHandshakes_);
    handshakeList_.setItemCount(0);  // Reset selection + scroll to the top

    // Reset state when leaving screen
    screenState_ = HandshakeScreenState::CONFIG;
}

void HandshakeScreen::setTarget(const uint8_t* bssid, const char* ssid, uint8_t channel) {
    if (bssid) {
        memcpy(targetBssid_, bssid, 6);
    }
    if (ssid) {
        strncpy(targetSsid_, ssid, sizeof(targetSsid_) - 1);
        targetSsid_[sizeof(targetSsid_) - 1] = '\0';
    }
    targetChannel_ = channel;
    hasTarget_ = true;
    needsRedraw_ = true;
    
#ifdef ESP32
    LOG_I("HS", "Target set: %s CH:%d", targetSsid_, targetChannel_);
#endif
}

void HandshakeScreen::update() {
    if (!visible_) return;
    
    if (capturing_) {
        if (isAutoHunt()) {
            updateAutoHunt();
        } else {
            capture_.update();
#ifdef ESP32
            // Manual-mode QoS-Null stimulation (slice-0160, ADR-0159). Same pure predicate
            // as Auto Hunt; the only difference is the anchor is manualCaptureStartMs_
            // (set at startCapture()) and the delay scales to a quarter of the operator's
            // Timeout. Fire the burst once per capture; the latch is cleared when the next
            // startCapture() runs.
            if (!isClientless() && hasTarget_ && manualCaptureStartMs_ != 0) {
                const uint32_t mElapsed = millis() - manualCaptureStartMs_;
                const uint32_t mDelay = (timeoutSecs_ * 1000U) / 4U;
                uint8_t clientMac[6];
                const bool clientMacKnown =
                    capture_.getFirstDiscoveredClient(clientMac);
                if (manualQosNullStim_ && !qosNullFiredThisTarget_ &&
                    mElapsed >= mDelay) {
                    qosNullFiredThisTarget_ = true;
                    if (utils::shouldFireQosNullBurst(
                            manualQosNullStim_, false, true, clientMacKnown)) {
                        const bool ok = utils::qos_null_tx::send_burst(
                            clientMac, targetBssid_,
                            utils::qos_null_tx::kDefaultBurstCount,
                            utils::qos_null_tx::kDefaultInterFrameUs);
                        LOG_I("HS",
                              "%s: QoSNull:injected (client=%02X:%02X:%02X:%02X:%02X:%02X ch=%u) tx=%s",
                              targetSsid_,
                              clientMac[0], clientMac[1], clientMac[2],
                              clientMac[3], clientMac[4], clientMac[5],
                              targetChannel_,
                              ok ? "ok" : "fail");
                        // Rolling-status emit (ADR-0164 #2/#3). Manual runs outside the
                        // autohunt render path, so the sink is a no-op; kept for parity.
                        onStatusEmit("QoS-Null to 1 client", ui::STATUS_PRIO_LOW);
                    } else {
                        LOG_I("HS", "%s: QoSNull:skip_no_client", targetSsid_);
                    }
                }
            }

            // Clientless BTM steer (slice-0156): one-shot spoofed BTM Request at a fixed
            // delay after capture start. Reuses the slice-0155 pure predicate with
            // pmfRequired/armsSolicitation pinned true (see slice-0156 ## Design) so the
            // Auto Hunt and Clientless call sites share one piece of policy logic.
            if (isClientless() && hasTarget_) {
                const uint32_t elapsed = millis() - clientlessCaptureStartMs_;
                const utils::BtmInjectInputs btmInputs{
                    /*pmfRequired=*/       true,
                    /*steerEnabled=*/      clientlessBtmSteer_,
                    /*alreadyInjected=*/   btmInjectedClientless_,
                    /*halfWindowElapsed=*/ elapsed >= CLIENTLESS_BTM_DELAY_MS,
                    /*armsSolicitation=*/  true,
                };
                if (utils::shouldInjectBtm(btmInputs)) {
                    uint8_t candidate[6];
                    memcpy(candidate, targetBssid_, 6);
                    candidate[0] |= 0x02;
                    candidate[0] &= ~0x01;

                    static constexpr uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
                    utils::BtmRequestParams p{};
                    p.targetBssid        = targetBssid_;
                    p.destMac            = kBroadcast;
                    p.candidateBssid     = candidate;
                    p.dialogToken        = 0x01;
                    p.requestMode        = static_cast<uint8_t>(utils::BtmRequestModeBit::PreferredCandidateListIncluded)
                                         | static_cast<uint8_t>(utils::BtmRequestModeBit::DisassociationImminent);
                    p.disassocTimerTu    = 100;
                    p.validityIntervalBi = 20;
                    p.candidateOpClass   = 81;
                    p.candidateChannel   = targetChannel_;
                    p.candidatePhyType   = 7;

                    btmInjectedClientless_ = true;
                    const bool ok = utils::sendBtmRequest(p);
                    LOG_I("HS", "%s: BTM:injected (candidate=%02X:%02X:%02X:%02X:%02X:%02X ch=%u) tx=%s",
                          targetSsid_,
                          candidate[0], candidate[1], candidate[2], candidate[3], candidate[4], candidate[5],
                          targetChannel_,
                          ok ? "ok" : "fail");
                    // Rolling-status emit (ADR-0164 #7). Clientless mode does not render
                    // the status line; kept for parity.
                    onStatusEmit("BTM steer sent", ui::STATUS_PRIO_MED);
                }
            }
#endif
        }
        needsRedraw_ = true;  // Always redraw during capture for live stats
    }

    // Solicited PMKID (ADR-0138/0139): flagged by the PMKID_CAPTURED subscriber (driver-task
    // context); do the SD write here on the main loop. Save once, count it.
    //   - Auto Hunt gate (autoState_ == ATTACKING): only consume a PMKID while actively
    //     attacking the target it belongs to. capturing_ is true for the whole hunt, and
    //     capture_.stop() at NEXT_TARGET does not clear hasPMKID_, so without this an AP's
    //     re-sent M1 (EAPOL retry) re-set pmkidReady_ and the stale PMKID was saved+counted a
    //     second time during NEXT_TARGET/SCANNING (HS:1 PMKID:2 for one capture). Clientless and
    //     Manual set capturing_=false on success, so they need no such gate.
    //   - capture_.hasPMKID(): only act while the capture singleton actually holds a PMKID.
    //   - !isMinimumValid(): if a 4-way pair also landed this window (the "Both" strategy race),
    //     let the richer 4-way writer own the save. It writes the WPA*01 PMKID line too, so the PMKID
    //     is not lost; this stops the PMKID path from claiming handshakeSaved_ first and making
    //     the deferred 4-way save a no-op, which dropped the handshake while still counting it.
    if (pmkidReady_ && capturing_ && !handshakeSaved_ &&
        capture_.hasPMKID() && !capture_.getHandshake().isMinimumValid() &&
        (!isAutoHunt() || autoState_ == AutoHuntState::ATTACKING)) {
        pmkidReady_ = false;
#ifdef ESP32
        auto result = handshake_save::savePMKIDToFile(capture_.getPMKID());
        if (result.success) {
            strncpy(savedFilename_, result.filename, sizeof(savedFilename_) - 1);
            savedFilename_[sizeof(savedFilename_) - 1] = '\0';
            pmkidsCaptured_++;
            handshakeSaved_ = true;
            if (isAutoHunt()) {
                // Record it in the session History list with a [PMKID] badge so the capture is
                // visible there, not just in the counter (parity with the 4-way path).
                const auto& pm = capture_.getPMKID();
                SessionHandshakeEntry entry{};
                strncpy(entry.ssid, pm.ssid, sizeof(entry.ssid) - 1);
                memcpy(entry.apBssid, pm.bssid, 6);
                entry.channel = pm.channel;
                entry.hasMsg1 = true;   // a PMKID is carried in M1
                entry.isPmkid = true;
                addSessionEntry(entry);
                // A PMKID is a crackable win for this AP; advance instead of burning the window.
                setAutoHuntState(AutoHuntState::NEXT_TARGET);
            } else {
                capturing_ = false;
                screenState_ = HandshakeScreenState::SUCCESS;
            }
        } else {
            LOG_E("HS", "PMKID save failed");
            // Auto Hunt keeps hunting (the window timeout advances); focused modes show the error.
            if (!isAutoHunt()) {
                capturing_ = false;
                screenState_ = HandshakeScreenState::ERROR;
            }
        }
#endif
        needsRedraw_ = true;
    }
}

bool HandshakeScreen::handleInput(char key) {
    needsRedraw_ = true;

    // The confirm overlay, when up, owns all input (ADR-0085).
    if (confirmDialog_.isVisible()) {
        return confirmDialog_.handleInput(key);
    }
    // slice-0261 (ADR-0258): the scope-override prompt is modal with the same posture.
    if (scopeOverrideDialog_.isVisible()) {
        return scopeOverrideDialog_.handleInput(key);
    }

    // Footer hints: focus navigation + action dispatch
    {
        char footerAction = 0;
        if (footerHints_.handleInputWithDispatch(key, footerAction)) {
            if (footerAction) return handleInput(footerAction);  // Dispatch action
            return true;  // Consumed (navigation/toggle)
        }
    }
    
    switch (screenState_) {
        case HandshakeScreenState::CONFIG: {
            // Canonical config-form input via the shared classifier (ADR-0092 / 0107), the same
            // path evil_twin and deauth use. Auto Hunt is Strategy (0, Value) + START (last,
            // Terminal) (ADR-0139); Manual is Target (0, Navigation) + value rows (1-3) + START.
            const int count = configItemCount();
            const int sel = configList_.selectedIndex();
            const ui::ConfigRowKind kind =
                isAutoHunt()          ? (sel == count - 1 ? ui::ConfigRowKind::Terminal      // START
                                                          : ui::ConfigRowKind::Value) :      // Strategy
                (sel == 0)            ? ui::ConfigRowKind::Navigation  :  // Target -> scanner
                (sel == count - 1)    ? ui::ConfigRowKind::Terminal   :   // START CAPTURE
                                        ui::ConfigRowKind::Value;         // Auto Deauth / Count / Timeout
            switch (ui::classifyConfigKey(key, kind)) {
                case ui::ConfigKeyAction::NavUp:
                    configList_.setItemCount(count);
                    configList_.moveUp();  // wraps to last; model keeps the selection on screen
                    return true;
                case ui::ConfigKeyAction::NavDown:
                    configList_.setItemCount(count);
                    configList_.moveDown();  // wraps to first; model keeps the selection on screen
                    return true;
                case ui::ConfigKeyAction::EditPrev:  // inert unless a Manual value row is selected
                    handleConfigEdit(-1);
                    return true;
                case ui::ConfigKeyAction::EditNext:  // also ENTER on a value row (never inert, ADR-0092)
                    handleConfigEdit(+1);
                    return true;
                case ui::ConfigKeyAction::Activate:  // ENTER on START
                    if (isAutoHunt() || hasTarget_) requestStartCapture();
                    return true;
                case ui::ConfigKeyAction::Navigate:  // ENTER on Target: open the WiFi scanner
                    ScreenManager::getInstance().navigateTo(ScreenId::SCANNER);
                    return true;
                case ui::ConfigKeyAction::Popup:
                case ui::ConfigKeyAction::None:
                    break;  // back / unhandled keys fall through below
            }
            if (key == '`') {  // Back - return to the Handshake submenu
                shouldExit_ = true;
                hide();
                return true;
            }
            break;
        }
            
        case HandshakeScreenState::CAPTURING:
            switch (key) {
                case '\n':
                case '\r':
                    stopCapture();
                    screenState_ = HandshakeScreenState::CONFIG;
                    return true;
                    
                case '`':  // Cancel
                    stopCapture();
                    screenState_ = HandshakeScreenState::CONFIG;
                    return true;
                    
                case 'w':
                case 'W':
                    // Add current target to whitelist and skip to next (Auto Hunt only)
                    if (isAutoHunt() && hasTarget_) {
                        WhitelistEntry entry;
                        memcpy(entry.bssid, targetBssid_, 6);
                        entry.hasBssid = true;
                        strncpy(entry.ssid, targetSsid_, 32);
                        entry.ssid[32] = '\0';
                        entry.hasSsid = true;
                        
                        SettingsManager::getInstance().addToWhitelist(entry);
                        SettingsManager::getInstance().saveWhitelist();
#ifdef ESP32
                        LOG_D("AUTOHUNT", "Whitelisted: %s", targetSsid_);
#endif
                        currentTargetIndex_ = -1;  // Force re-scan
                        setAutoHuntState(AutoHuntState::NEXT_TARGET);
                        needsRedraw_ = true;
                    }
                    return true;
                    
                case 'h':
                case 'H':
                    // View handshake list (Auto Hunt only)
                    if (isAutoHunt()) {
                        loadSessionHandshakes();
                        handshakeList_.setSelectedIndex(0);  // Start at the top of the freshly loaded list
                        returnState_ = HandshakeScreenState::CAPTURING;
                        screenState_ = HandshakeScreenState::HANDSHAKE_LIST;
                    }
                    return true;
            }
            break;
            
        case HandshakeScreenState::SUCCESS:
            switch (key) {
                case '\n':
                case '\r':
                    // Save handshake
                    if (!handshakeSaved_) {
                        saveHandshake();
                    }
                    return true;
                    
                case 's':
                case 'S':
                    // New capture
                    handshakeSaved_ = false;
                    screenState_ = HandshakeScreenState::CONFIG;
                    return true;

                case '`':
                    // Signal the manager to pop back, same as the CONFIG ESC handler. Without
                    // shouldExit_ the first ESC only hid the screen, so it took two presses.
                    shouldExit_ = true;
                    hide();
                    return true;
            }
            break;

        case HandshakeScreenState::TIMEOUT:
        case HandshakeScreenState::ERROR:
            switch (key) {
                case '\n':
                case '\r':
                    // Retry
                    screenState_ = HandshakeScreenState::CONFIG;
                    return true;

                case '`':
                    shouldExit_ = true;  // pop back on the first ESC (see SUCCESS above)
                    hide();
                    return true;
            }
            break;
            
        case HandshakeScreenState::HANDSHAKE_LIST:
            switch (key) {
                case ';':  // Navigate up
                    handshakeList_.setItemCount((int)sessionHandshakes_.size());
                    handshakeList_.moveUp();  // wraps to last; model keeps the selection on screen
                    return true;

                case '.':  // Navigate down
                    handshakeList_.setItemCount((int)sessionHandshakes_.size());
                    handshakeList_.moveDown();  // wraps to first; model keeps the selection on screen
                    return true;
                    
                case 'd':
                case 'D':  // Delete handshake
                    if (!sessionHandshakes_.empty()) {
                        startDeletionConfirm();
                    }
                    return true;
                    
                case '`':  // Back to CAPTURING
                    screenState_ = returnState_;
                    return true;
            }
            break;
            
    }

    return false;
}

void HandshakeScreen::handleConfigEdit(int delta) {
    // Auto Hunt: row 0 is the Strategy selector (ADR-0139); cycle Deauth -> PMKID -> Both.
    // Row 1 is the Degrade on PMF toggle (ADR-0153); flips either direction.
    if (isAutoHunt()) {
        if (configList_.selectedIndex() == 0) {
            constexpr int kStrategyCount = 3;  // Deauth, PMKID, Both
            int next = static_cast<int>(autoStrategy_) + (delta > 0 ? 1 : -1);
            next = (next % kStrategyCount + kStrategyCount) % kStrategyCount;  // ring both ways
            autoStrategy_ = static_cast<AutoHuntStrategy>(next);
        } else if (configList_.selectedIndex() == 1) {
            autoDegradeOnPmf_ = !autoDegradeOnPmf_;
        } else if (configList_.selectedIndex() == 2) {
            // Row 2: BTM steer (slice-0155). Default off; honest-labelled "(unverified)"
            // in drawConfig because a spoofed BTM Request is a robust management action
            // that PMF should protect in theory, and no device evidence says otherwise yet.
            autoBtmSteer_ = !autoBtmSteer_;
        } else if (configList_.selectedIndex() == 3) {
            // Row 3: QoS-Null stimulation (slice-0160). Default off.
            autoQosNullStim_ = !autoQosNullStim_;
        }
        return;
    }

    // Clientless: row 0 is Target (navigation, not editable), row 1 is the BTM steer
    // toggle (slice-0156), row 2 is START. Only the toggle responds to EditNext/EditPrev.
    if (isClientless()) {
        if (configList_.selectedIndex() == 1) {
            clientlessBtmSteer_ = !clientlessBtmSteer_;
        }
        return;
    }

    // Only Manual value rows (1-4) are editable; Target (0) and START (5) have nothing to step.
    // delta>0 advances (ENTER / '/' / '>'), delta<0 steps back (',' / '<').
    switch (configList_.selectedIndex()) {
        case 1:  // Auto Deauth: a toggle flips either direction
            autoDeauth_ = !autoDeauth_;
            break;
        case 2:  // QoS-Null stimulation: a toggle (slice-0160)
            manualQosNullStim_ = !manualQosNullStim_;
            break;
        case 3:  // Deauth Count: ring 1..20
            if (delta > 0) deauthCount_ = (deauthCount_ % 20) + 1;
            else           deauthCount_ = (deauthCount_ <= 1) ? 20 : (deauthCount_ - 1);
            break;
        case 4:  // Timeout: ring 30 -> 60 -> 120 -> 180 -> 30
            if (delta > 0)
                timeoutSecs_ = (timeoutSecs_ == 30)  ? 60  :
                               (timeoutSecs_ == 60)  ? 120 :
                               (timeoutSecs_ == 120) ? 180 : 30;
            else
                timeoutSecs_ = (timeoutSecs_ == 30)  ? 180 :
                               (timeoutSecs_ == 60)  ? 30  :
                               (timeoutSecs_ == 120) ? 60  : 120;
            break;
    }
}

void HandshakeScreen::requestStartCapture() {
    // Auto Hunt path keeps the per-candidate pre-gate inside selectNextTarget
    // (slice-0256); no single-target BSSID to gate on at start.
    if (isAutoHunt()) {
        startCapture();
        return;
    }
    if (!hasTarget_) return;

    const auto gate = session::evaluateScopeGate(targetSsid_, targetBssid_, targetChannel_);
    if (gate == session::ScopeGateResult::Allowed) {
        startCapture();
        return;
    }

    session::configureScopeOverrideDialog(scopeOverrideDialog_, targetSsid_,
                                          targetBssid_, targetChannel_);
    // slice-0263: snapshot target fields by value (same pattern as evil_twin,
    // and defensive hardening for deauth too).
    uint8_t capturedBssid[6];
    std::memcpy(capturedBssid, targetBssid_, 6);
    char capturedSsid[33];
    std::snprintf(capturedSsid, sizeof(capturedSsid), "%s", targetSsid_);
    const uint8_t capturedChannel = targetChannel_;
    scopeOverrideDialog_.setOnConfirm(
        [this, capturedBssid, capturedSsid, capturedChannel]() {
            session::publishScopeOverride(capturedSsid, capturedBssid,
                                          capturedChannel,
                                          session::kReasonManualHandshakeStart);
            startCapture();
            needsRedraw_ = true;
        });
    scopeOverrideDialog_.setOnCancel([this]() { needsRedraw_ = true; });
    scopeOverrideDialog_.show();
    needsRedraw_ = true;
}

void HandshakeScreen::startCapture() {
    // Auto Hunt mode - start scanning
    if (isAutoHunt()) {
#ifdef ESP32
        LOG_I("HS", "Starting Auto Hunt mode");
#endif
        // Reset stats
        handshakesCaptured_ = 0;
        pmkidsCaptured_ = 0;
        networksScanned_ = 0;
        skippedCaptured_ = 0;
        skippedWhitelist_ = 0;
        skippedOpen_ = 0;
        skippedBackoff_ = 0;
        skippedPmf_ = 0;
        skippedOutOfScope_ = 0;
        // slice-0265: fresh hunt → empty dedup set (prior-hunt BSSIDs are not
        // "already reported" for this one).
        rejectedCount_ = 0;
        currentTargetIndex_ = -1;
        // Reset per-target memory for a fresh hunt: a new session should not inherit
        // backoffs or observed-client hints from the prior one (ADR-0161).
        targetMemory_.fill(utils::TargetMemory{});
        targetMemoryCount_ = 0;
        hasTarget_ = false;

        // Reset the session handshake list too — a new hunt is a new session.
        // Without this, stopping then restarting Auto Hunt (same screen instance,
        // so hide()/dtor never ran) left the prior run's captures in the list
        // even though the count above resets to 0. swap-with-empty also frees the
        // ~1.4KB-per-entry + beacon-heap capacity for the fresh run.
        std::vector<SessionHandshakeEntry>().swap(sessionHandshakeBuffer_);
        std::vector<SessionHandshakeEntry>().swap(sessionHandshakes_);
        handshakeList_.setItemCount(0);  // Reset selection + scroll to the top

        // Start in SCANNING state
        autoState_ = AutoHuntState::SCANNING;
        autoStateStart_ = millis();
        
        capturing_ = true;
        handshakeSaved_ = false;
        screenState_ = HandshakeScreenState::CAPTURING;
        
        // Start WiFi scanning
        WiFi.scanNetworks(true);  // Async scan
        return;
    }
    
    // Manual and Clientless both need a scanner-chosen target.
    if (!hasTarget_) {
#ifdef ESP32
        LOG_W("HS", "No target set");
#endif
        return;
    }

    HandshakeCaptureConfig config;
    memcpy(config.targetBssid, targetBssid_, 6);
    strncpy(config.targetSsid, targetSsid_, 32);
    config.channel = targetChannel_;
    config.captureAllClients = true;

    if (isClientless()) {
        // Clientless PMKID (ADR-0138): solicit M1 with an injected auth+assoc blind pair, no
        // deauth. The solicitation state machine is bounded internally (SOLICIT_MAX_ATTEMPTS),
        // so no capture-level timeout: timeoutMs 0 avoids a second, competing timeout.
        config.solicitPmkid = true;
        config.autoDeauth = false;
        config.timeoutMs = 0;
        pmkidReady_ = false;
        // Reset the slice-0156 one-shot BTM latch so a re-run of the same target gets a
        // fresh injection chance, and anchor the delay timer to now.
        btmInjectedClientless_ = false;
#ifdef ESP32
        clientlessCaptureStartMs_ = millis();
#endif
    } else {
        config.autoDeauth = autoDeauth_;
        config.deauthCount = deauthCount_;
        config.timeoutMs = timeoutSecs_ * 1000;
        // Reset the Manual QoS-Null latch and anchor the sub-window timer so
        // the burst fires once at ~quarter of the operator's Timeout, mirroring
        // Auto Hunt (slice-0160).
        qosNullFiredThisTarget_ = false;
#ifdef ESP32
        manualCaptureStartMs_ = millis();
#else
        manualCaptureStartMs_ = 1;  // non-zero sentinel for the update() guard
#endif
    }

    if (capture_.start(config)) {
        capturing_ = true;
        handshakeSaved_ = false;
        screenState_ = HandshakeScreenState::CAPTURING;
        
#ifdef ESP32
        LOG_I("HS", "Capture started");
#endif
    } else {
        screenState_ = HandshakeScreenState::ERROR;
    }
}

void HandshakeScreen::onStatusEmit(const char* msg, uint8_t priority) {
    // ADR-0164 overlap policy: delegated to the pure RollingStatus::emit. The
    // sink runs on the capture task on device; only the string buffer + expiry
    // millis are touched. Render() reads them on the UI task at its own cadence.
#ifdef ESP32
    const uint32_t now = millis();
#else
    const uint32_t now = 0;  // native only reaches this path via test shims
#endif
    rollingStatus_.emit(msg, priority, now);
}

void HandshakeScreen::stopCapture() {
    capture_.stop();
    
    // If in Auto Hunt mode, ensure scan is cleaned up
    if (isAutoHunt()) {
        WiFi.scanDelete();
    }
    
    // CRITICAL: Force WiFi OFF to free driver memory (~30KB)
    // This safeguards against any state where WiFi was left ON (e.g. after scan)
    WiFi.mode(WIFI_OFF);
    delay(50);
    
    capturing_ = false;
    // Clear the Manual QoS-Null anchor so a re-start of the same screen instance
    // does not inherit a stale elapsed value (slice-0160).
    manualCaptureStartMs_ = 0;

#ifdef ESP32
    LOG_I("HS", "Capture stopped (WiFi OFF)");
#endif
}

void HandshakeScreen::saveHandshake() {
    // Use unified save module for consistent behavior
    auto result = handshake_save::saveHandshakeToPcap(capture_, pcapWriter_, true);
    
    if (result.success) {
        strncpy(savedFilename_, result.filename, sizeof(savedFilename_) - 1);
        handshakeSaved_ = true;
        
        // PMKID is written into the canonical "{ssid}.22000" by saveHandshakeToPcap()
        // (alongside the WPA*02 4-way line), so no separate legacy "_XXYYZZ.22000" write.
        if (capture_.hasPMKID()) {
            pmkidsCaptured_++;
        }
        
#ifdef ESP32
        // Update WPA-SEC status if incomplete
        const auto& hs = capture_.getHandshake();
        if (!hs.isWpaSecValid()) {
            const char* slash = strrchr(savedFilename_, '/');
            const char* basename = slash ? slash + 1 : savedFilename_;
            WpaSecService::getInstance().setStatus(basename, WpaSecStatus::INCOMPLETE);
        }
#endif
    }
}

void HandshakeScreen::addSessionEntry(const SessionHandshakeEntry& entry) {
    // Deduped by BSSID so each target shows once in the Auto Hunt History list.
    for (const auto& existing : sessionHandshakeBuffer_) {
        if (memcmp(existing.apBssid, entry.apBssid, 6) == 0) return;
    }
    sessionHandshakeBuffer_.push_back(entry);
#ifdef ESP32
    LOG_D("HS", "Added to session buffer (%zu total)", sessionHandshakeBuffer_.size());
#endif
}

void HandshakeScreen::onHandshakeCaptured(const SessionHandshakeEntry& hs) {
    (void)hs;

#ifdef ESP32
    LOG_I("HS", "Handshake captured for %s", hs.ssid);
#endif
    
    // Add to session buffer for the History list view (autohunt mode)
    if (isAutoHunt()) {
        addSessionEntry(hs);
    }

    // Transition to success screen (manual mode) or continue hunting (auto mode)
    if (isAutoHunt()) {
        handshakesCaptured_++;
        // Auto hunt continues to next target
        setAutoHuntState(AutoHuntState::NEXT_TARGET);
    } else {
        // Manual mode - show success screen
        capturing_ = false;
        screenState_ = HandshakeScreenState::SUCCESS;
    }
    
    needsRedraw_ = true;
}

void HandshakeScreen::onStateChanged(HandshakeState state) {
    needsRedraw_ = true;
    
    // In Auto Hunt mode, don't change screen state on timeout/error
    // The state machine handles transitions internally
    if (isAutoHunt()) {
        return;
    }
    
    switch (state) {
        case HandshakeState::CRACKABLE:
        case HandshakeState::COMPLETE:
            // Handled by onHandshakeCaptured
            break;
            
        case HandshakeState::TIMEOUT:
            capturing_ = false;
            screenState_ = HandshakeScreenState::TIMEOUT;
            break;
            
        case HandshakeState::ERROR:
            capturing_ = false;
            screenState_ = HandshakeScreenState::ERROR;
            break;
            
        default:
            break;
    }
}

void HandshakeScreen::setAutoHuntState(AutoHuntState newState) {
#ifdef ESP32
    const char* stateNames[] = {"SCANNING", "LOCKING", "ATTACKING", "NEXT_TARGET", "IDLE_SCAN"};
    LOG_I("AUTOHUNT", "State: %s", stateNames[static_cast<int>(newState)]);
    
    // Start station scanning when entering LOCKING state
    // This runs during the progress bar, making the transition seamless
    if (newState == AutoHuntState::LOCKING) {
        StationScanner::getInstance().startForAP(targetBssid_, targetChannel_, AUTO_LOCK_TIME);
    }
#endif
    autoState_ = newState;
    autoStateStart_ = millis();
}

bool HandshakeScreen::selectNextTarget() {
#ifdef ESP32
    // Get scan results
    int numNetworks = WiFi.scanComplete();
    if (numNetworks <= 0) {
        return false;
    }

    networksScanned_ = numNetworks;
    // Reset per-reason skip counters per scan iteration (skippedPmf_ is bumped
    // in the LOCKING->Skipped path, not here; it still resets per-scan so the
    // status line reflects the current scan, not lifetime totals).
    skippedCaptured_ = 0;
    skippedWhitelist_ = 0;
    skippedOpen_ = 0;
    skippedBackoff_ = 0;
    skippedPmf_ = 0;
    skippedOutOfScope_ = 0;

    const uint32_t now = millis();
    auto& scopeTable = scope::ScopeTable::instance();
    const bool scopeGateActive = scopeTable.size() > 0;
    const bool intentIsDeauthOnly = (autoStrategy_ == utils::CaptureIntent::Deauth);

    // Find best valid target under the ADR-0161 scoring policy. Backoff is a hard gate
    // (skipped candidates never compete on score); the per-weight math lives in the pure
    // utils::scoreTarget so the native tests pin the constants.
    int bestIndex = -1;
    int16_t bestScore = INT16_MIN;

    // Read scan results from the cached wifi_ap_record_t array directly instead of
    // WiFi.SSID(i)/BSSID(i)/RSSI(i)/encryptionType(i)/channel(i). Each of those does a
    // fresh lookup and WiFi.SSID(i) in particular constructs an Arduino String by value,
    // one malloc+free per AP per scan. On a one-hour hunt in a dense area that is thousands
    // of varying-size heap churns against the pinned ~43 KB post-WiFi-init pool: exactly the
    // fragmentation profile CLAUDE.md invariant #5 forbids. The record pointer is a view into
    // Arduino's internal scan buffer, non-owning, valid until the next scan.
    for (int i = 0; i < numNetworks; i++) {
        auto* rec = static_cast<wifi_ap_record_t*>(WiFiScanClass::getScanInfoByIndex(i));
        if (!rec) {
            continue;
        }
        const char* ssidCstr = reinterpret_cast<const char*>(rec->ssid);
        uint8_t* bssid = rec->bssid;

        // slice-0256 scope pre-gate. Only when the operator loaded a scope CSV
        // (non-empty table); empty scope preserves the pre-slice behaviour
        // (every candidate allowed, no events). BSSID match first, SSID
        // match as a fallback so an AP listed only by its name still matches.
        if (scopeGateActive) {
            const bool inScope =
                scopeTable.in_scope(scope::Target::bssid(bssid[0], bssid[1], bssid[2],
                                                         bssid[3], bssid[4], bssid[5])) ||
                scopeTable.in_scope(scope::Target::ssid(ssidCstr));
            if (!inScope) {
                skippedOutOfScope_++;
                // slice-0265: dedup SCOPE_REJECTED per hunt so a long autohunt
                // against 50 out-of-scope APs across many scans emits at most
                // one line per distinct BSSID.
                bool alreadySeen = false;
                for (size_t ri = 0; ri < rejectedCount_; ++ri) {
                    if (std::memcmp(rejectedBssids_[ri], bssid, 6) == 0) {
                        alreadySeen = true;
                        break;
                    }
                }
                if (!alreadySeen) {
                    if (rejectedCount_ < REJECTED_BSSID_CAP) {
                        std::memcpy(rejectedBssids_[rejectedCount_], bssid, 6);
                        rejectedCount_++;
                    }
                    // When the cap is hit, further rejections fall through to
                    // publish (no dedup for them); the alternative of
                    // silencing would hide genuinely-new BSSIDs.
                    session::publishScopeRejected(ssidCstr, bssid, rec->primary,
                                                  "autohunt_out_of_scope");
                }
                continue;
            }
        }

        if (CaptureRegistry::getInstance().hasHandshake(ssidCstr)) {
            skippedCaptured_++;
            continue;
        }
        if (SettingsManager::getInstance().isWhitelisted(bssid, ssidCstr)) {
            skippedWhitelist_++;
            continue;
        }
        const wifi_auth_mode_t authMode = rec->authmode;
        if (authMode == WIFI_AUTH_OPEN) {
            skippedOpen_++;
            continue;
        }
        if (isTargetInBackoff(bssid, now)) {
            skippedBackoff_++;
            continue;
        }

        const utils::TargetMemory* slot = findSlot(bssid);
        utils::TargetScoreInputs inputs{
            /*rssi=*/rec->rssi,
            /*isWpa2Psk=*/authMode == WIFI_AUTH_WPA2_PSK,
            /*pmfRequired=*/pmfRequiredForTarget(bssid),
            /*intentIsDeauthOnly=*/intentIsDeauthOnly,
            /*observedClientsHint=*/slot ? slot->observedClients : static_cast<uint8_t>(0),
            /*priorFailures=*/slot ? slot->attempts : static_cast<uint8_t>(0),
        };
        const int16_t score = utils::scoreTarget(inputs);

        LOG_D("AUTOHUNT", "candidate %s RSSI:%d clients:%u fails:%u score:%d",
              ssidCstr, (int)rec->rssi,
              (unsigned)inputs.observedClientsHint,
              (unsigned)inputs.priorFailures,
              (int)score);

        if (score > bestScore) {
            bestScore = score;
            bestIndex = i;
        }
    }

    if (bestIndex < 0) {
        return false;  // No valid target found
    }

    // Set target
    auto* bestRec = static_cast<wifi_ap_record_t*>(WiFiScanClass::getScanInfoByIndex(bestIndex));
    currentTargetIndex_ = bestIndex;
    memcpy(targetBssid_, bestRec->bssid, 6);
    strncpy(targetSsid_, reinterpret_cast<const char*>(bestRec->ssid), 32);
    targetSsid_[32] = '\0';
    targetChannel_ = bestRec->primary;
    hasTarget_ = true;

    // Preemptively count this round as a miss and schedule the next-eligible threshold.
    // A later capture (handled in NEXT_TARGET) clears attempts and the cooldown. Doing
    // it here keeps the target out of re-selection until the window closes, the same
    // behaviour the pre-ADR-0161 attempted-ring-buffer tombstone provided.
    recordAttemptMissForTarget(targetBssid_, now);

    LOG_I("AUTOHUNT", "Selected target: %s (ch%d, RSSI:%d, score:%d)",
          targetSsid_, targetChannel_, (int)bestRec->rssi, (int)bestScore);

    return true;
#else
    return false;
#endif
}

void HandshakeScreen::updateAutoHunt() {
#ifdef ESP32
    uint32_t now = millis();
    uint32_t elapsed = now - autoStateStart_;
    
    switch (autoState_) {
        case AutoHuntState::SCANNING:
            // Wait for scan to complete or timeout
            if (WiFi.scanComplete() >= 0 || elapsed >= AUTO_SCAN_TIME) {
                if (selectNextTarget()) {
                    setAutoHuntState(AutoHuntState::LOCKING);
                } else {
                    // No valid targets, go to idle scan
                    setAutoHuntState(AutoHuntState::IDLE_SCAN);
                }
            }
            break;
            
        case AutoHuntState::LOCKING:
            // Lock to channel and start capture
            // Station scanner is running during this time (started in setAutoHuntState)
            StationScanner::getInstance().update();
            
            if (elapsed >= AUTO_LOCK_TIME) {
                // Stop station scanner - results will be used by capture_.start()
                StationScanner::getInstance().stop();

                // Resolve the effective strategy from the operator's declared intent and the
                // target's PMF-required bit (slice-0154). The resolver is pure; the lookup is
                // best-effort (false when the BSSID is not in the scanner cache). Latched once
                // per target so a per-target render and the hunt log see one stable value.
                const bool pmfReq = pmfRequiredForTarget(targetBssid_);
                latchedTargetPmfRequired_ = pmfReq;
                latchedEffective_ = utils::resolveEffectiveStrategy(
                    autoStrategy_, pmfReq, autoDegradeOnPmf_);

                // PMF-required + Deauth intent with the degrade toggle off: skip the target
                // without transmitting on it (DoD #5). No `capture_.start()`, straight to
                // NEXT_TARGET. The skip counter rises so the stats line stays honest.
                if (latchedEffective_.strategy == utils::EffectiveStrategy::Skipped) {
                    LOG_I("AUTOHUNT", "%s: Skipped (PMF): deauth would be ineffective, degrade off",
                          targetSsid_);
                    skippedPmf_++;
                    setAutoHuntState(AutoHuntState::NEXT_TARGET);
                    break;
                }

                // Log the resolution. Any PMF-required target prints the intent plus a
                // `(PMF required)` suffix so a tethered run attributes the effective strategy
                // honestly, whether PMF drove a degrade (reason=PMF_DEGRADED) or just matched
                // the operator's PMKID intent (reason=NONE). Non-PMF targets print the terse
                // common-case form.
                const char* intentLabel =
                    autoStrategy_ == AutoHuntStrategy::Deauth ? "Deauth" :
                    autoStrategy_ == AutoHuntStrategy::PMKID  ? "PMKID"  : "Both";
                if (pmfReq) {
                    LOG_I("AUTOHUNT", "%s: intent=%s -> effective=%s (PMF required)",
                          targetSsid_, intentLabel, effectiveStrategyLabel());
                } else {
                    LOG_I("AUTOHUNT", "%s: effective=%s", targetSsid_, effectiveStrategyLabel());
                }

                // Start handshake capture on this target.
                HandshakeCaptureConfig config;
                memcpy(config.targetBssid, targetBssid_, 6);
                strncpy(config.targetSsid, targetSsid_, 32);
                config.channel = targetChannel_;
                // Effective strategy (ADR-0153): Deauth/Both inject deauth; PMKID/Both solicit M1.
                // One place owns the arming map (utils::armsForStrategy) so the Skipped row
                // stays unit-testable as a regression guard and the two bool-exprs here cannot
                // drift apart.
                const auto arms = utils::armsForStrategy(latchedEffective_.strategy);
                config.autoDeauth = arms.autoDeauth;
                config.deauthCount = 5;
                config.solicitPmkid = arms.solicitPmkid;
                config.timeoutMs = AUTO_ATTACK_TIME;
                config.captureAllClients = true;

                if (capture_.start(config)) {
                    // Clear any PMKID-ready flag from the previous target: Auto Hunt starts
                    // each target here, not via startCapture(), so this is the per-target reset.
                    pmkidReady_ = false;
                    setAutoHuntState(AutoHuntState::ATTACKING);
                } else {
                    // Failed to start, try next target
                    setAutoHuntState(AutoHuntState::NEXT_TARGET);
                }
            }
            break;
            
        case AutoHuntState::ATTACKING: {
            // Update capture - success is handled by onHandshakeCaptured callback
            capture_.update();

            // One-shot QoS-Null stimulation burst (slice-0160, ADR-0159). Fires once per
            // target, after the deauth sub-window elapses and before the half-window BTM
            // mark, iff the operator enabled the knob and the sniffer has observed any
            // associated STA on the target BSSID (we need a client MAC to spoof). Every
            // predicate cell is native-tested in test_qos_null_frame.
            {
                uint8_t clientMac[6];
                const bool clientMacKnown =
                    capture_.getFirstDiscoveredClient(clientMac);
                const bool fire = utils::shouldFireQosNullBurst(
                    /*qosNullEnabled=*/              autoQosNullStim_,
                    /*qosNullAlreadyFiredThisTarget=*/ qosNullFiredThisTarget_,
                    /*deauthSubWindowElapsed=*/      elapsed >= AUTO_QOSNULL_DELAY_MS,
                    /*clientMacKnown=*/              clientMacKnown);
                if (autoQosNullStim_ && !qosNullFiredThisTarget_ &&
                    elapsed >= AUTO_QOSNULL_DELAY_MS) {
                    // Latch regardless of client-known so the sub-window can only fire
                    // (or honestly log skip) once per target — BTM's half-window predicate
                    // must not be perturbed by repeat attempts, per DoD scenario 6.
                    qosNullFiredThisTarget_ = true;
                    if (fire) {
                        const bool ok = utils::qos_null_tx::send_burst(
                            clientMac, targetBssid_,
                            utils::qos_null_tx::kDefaultBurstCount,
                            utils::qos_null_tx::kDefaultInterFrameUs);
                        LOG_I("AUTOHUNT",
                              "%s: QoSNull:injected (client=%02X:%02X:%02X:%02X:%02X:%02X ch=%u) tx=%s",
                              targetSsid_,
                              clientMac[0], clientMac[1], clientMac[2],
                              clientMac[3], clientMac[4], clientMac[5],
                              targetChannel_,
                              ok ? "ok" : "fail");
                        // Rolling-status emit (ADR-0164 #2/#3). One burst per target,
                        // one visible client known at fire time.
                        onStatusEmit("QoS-Null to 1 client", ui::STATUS_PRIO_LOW);
                    } else {
                        // Enabled + elapsed + not-fired, but no client MAC was known: honest skip.
                        LOG_I("AUTOHUNT", "%s: QoSNull:skip_no_client", targetSsid_);
                    }
                }
            }

            // One-shot BTM steer (slice-0155). The pure predicate gates to the exact DoD
            // cell: steer toggle on, target is PMF-required, effective strategy arms
            // solicitation (BTM is meaningless without a PMKID path to hand off to), the
            // first half of the attack window has elapsed, and we have not already fired
            // for this target. The candidate BSSID is the target BSSID with the
            // locally-administered bit flipped, so the field looks plausible without
            // conflicting with any real upstream MAC.
            const utils::BtmInjectInputs btmInputs{
                /*pmfRequired=*/       latchedTargetPmfRequired_,
                /*steerEnabled=*/      autoBtmSteer_,
                /*alreadyInjected=*/   btmInjectedThisTarget_,
                /*halfWindowElapsed=*/ elapsed >= AUTO_ATTACK_TIME / 2,
                /*armsSolicitation=*/  utils::armsForStrategy(latchedEffective_.strategy).solicitPmkid,
            };
            if (utils::shouldInjectBtm(btmInputs)) {
                uint8_t candidate[6];
                memcpy(candidate, targetBssid_, 6);
                candidate[0] |= 0x02;  // flip the LAA bit so the candidate reads as a locally-administered MAC
                candidate[0] &= ~0x01; // clear multicast bit (BSSID must be unicast)

                static constexpr uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
                utils::BtmRequestParams p{};
                p.targetBssid        = targetBssid_;
                p.destMac            = kBroadcast;
                p.candidateBssid     = candidate;
                p.dialogToken        = 0x01;
                p.requestMode        = static_cast<uint8_t>(utils::BtmRequestModeBit::PreferredCandidateListIncluded)
                                     | static_cast<uint8_t>(utils::BtmRequestModeBit::DisassociationImminent);
                p.disassocTimerTu    = 100;   // ~102 ms (TUs are 1024 us). A plausible nudge, not an age.
                p.validityIntervalBi = 20;
                p.candidateOpClass   = 81;    // 2.4 GHz global operating class
                p.candidateChannel   = targetChannel_;
                p.candidatePhyType   = 7;     // OFDM/ERP

                btmInjectedThisTarget_ = true;  // latch BEFORE TX so a TX failure does not loop
                const bool ok = utils::sendBtmRequest(p);
                LOG_I("AUTOHUNT", "%s: BTM:injected (candidate=%02X:%02X:%02X:%02X:%02X:%02X ch=%u) tx=%s",
                      targetSsid_,
                      candidate[0], candidate[1], candidate[2], candidate[3], candidate[4], candidate[5],
                      targetChannel_,
                      ok ? "ok" : "fail");
                // Rolling-status emit (ADR-0164 #7): "BTM steer sent", prio 3.
                onStatusEmit("BTM steer sent", ui::STATUS_PRIO_MED);
            }

            // Idle fallback (ADR-0164, priority 1): once an attack window has seen
            // M1 or M2 but M3 has not arrived yet and no other event is dwelling,
            // nudge the operator with "Waiting for EAPOL M3...". Re-emitted at most
            // every 5 s so it does not drown out higher-priority bursts.
            {
                const auto& hs = capture_.getHandshake();
                const bool sawM1orM2 = hs.hasMsg1 || hs.hasMsg2;
                const bool sawM3 = hs.hasMsg3;
                const uint32_t now = millis();
                if (sawM1orM2 && !sawM3 && !rollingStatus_.visible(now) &&
                    (lastIdleFallbackMs_ == 0 || now - lastIdleFallbackMs_ >= 5000)) {
                    lastIdleFallbackMs_ = now;
                    onStatusEmit("Waiting for EAPOL M3...", ui::STATUS_PRIO_IDLE);
                }
            }

            // Only handle timeout here - success triggers callback
            if (elapsed >= AUTO_ATTACK_TIME) {
                // Timeout on this target, move straight to next. The former WAITING
                // sub-state was a 2 s dead window: success routes through
                // onHandshakeCaptured -> NEXT_TARGET (never WAITING), and this timeout
                // branch has capture_.isComplete() == false by construction, so the
                // WAITING handler's saveHandshake() guard was dead code.
                capture_.stop();
                setAutoHuntState(AutoHuntState::NEXT_TARGET);
            }
            break;
        }


        case AutoHuntState::NEXT_TARGET:
            // Save handshake if one was captured (deferred from callback)
            if (!handshakeSaved_ && capture_.isComplete()) {
                saveHandshake();
            }

            // Latch the observed-client count into this target's memory slot BEFORE
            // capture_.stop() tears either source down (ADR-0161). Take the max of two
            // sources (slice-0163): StationScanner's 5s LOCKING probe, and the capture
            // engine's promiscuous listener which also sees clients surfaced during the
            // ~30s attack window (e.g. woken by a QoS-Null stimulation, slice-0160).
            // A zero from both stays zero: the scorer treats zero as "unknown", not "none".
            if (hasTarget_) {
                const size_t stationScannerCount =
                    StationScanner::getInstance().getStationCountForAP(targetBssid_);
                const size_t captureListenerCount = capture_.getDiscoveredClientCount();
                latchObservedClientsForTarget(
                    targetBssid_,
                    std::max(stationScannerCount, captureListenerCount));
                // A capture this round clears the backoff so a deliberate re-attempt
                // (e.g. the operator deleted the handshake) re-enters at full score.
                // The hasHandshake() filter in selectNextTarget still protects against
                // automatic re-selection while the capture is on disk.
                // Gate on capture_.isComplete() rather than handshakeSaved_: an SD
                // write failure after a successful COMPLETE must not leave the
                // preemptive miss on an AP we actually caught (backoff on next scan).
                if (capture_.isComplete()) {
                    recordCaptureForTarget(targetBssid_, millis());
                }
            }

            capture_.stop();

            // Reset saved flag for next target
            handshakeSaved_ = false;
            // Clear the latched effective-strategy so a stale PMF reason cannot render on
            // the next target's "Mode:" line before LOCKING re-resolves (slice-0154).
            latchedEffective_ = {utils::EffectiveStrategy::Deauth, utils::PmfResolveReason::NONE};
            latchedTargetPmfRequired_ = false;
            // Clear the per-target BTM one-shot latch so the next PMF-required target gets
            // its own injection chance (slice-0155).
            btmInjectedThisTarget_ = false;
            // Clear the per-target QoS-Null one-shot latch (slice-0160).
            qosNullFiredThisTarget_ = false;
            // Clear the per-target idle-fallback anchor so the next target gets a
            // fresh chance at the prio-1 "Waiting for EAPOL M3..." hint (slice-0165).
            lastIdleFallbackMs_ = 0;

            // Clear scan results and rescan
            WiFi.scanDelete();
            WiFi.scanNetworks(true);  // Async scan
            setAutoHuntState(AutoHuntState::SCANNING);
            break;
            
        case AutoHuntState::IDLE_SCAN:
            // No valid targets - wait then rescan
            if (elapsed >= AUTO_IDLE_TIME) {
                WiFi.scanDelete();
                WiFi.scanNetworks(true);
                setAutoHuntState(AutoHuntState::SCANNING);
            }
            break;
    }
#endif
}

utils::TargetMemory* HandshakeScreen::findSlot(const uint8_t* bssid) {
    for (uint8_t i = 0; i < targetMemoryCount_; i++) {
        if (utils::bssidEquals(targetMemory_[i].bssid, bssid)) {
            return &targetMemory_[i];
        }
    }
    return nullptr;
}

const utils::TargetMemory* HandshakeScreen::findSlot(const uint8_t* bssid) const {
    for (uint8_t i = 0; i < targetMemoryCount_; i++) {
        if (utils::bssidEquals(targetMemory_[i].bssid, bssid)) {
            return &targetMemory_[i];
        }
    }
    return nullptr;
}

utils::TargetMemory& HandshakeScreen::allocateSlot(const uint8_t* bssid, uint32_t now) {
    // Fill a free slot first.
    if (targetMemoryCount_ < MAX_TARGET_MEMORY_SLOTS) {
        utils::TargetMemory& slot = targetMemory_[targetMemoryCount_++];
        memcpy(slot.bssid, bssid, 6);
        return slot;
    }

    // Prefer evicting a slot whose backoff has already expired (oldest first). If every
    // slot still holds an active backoff, fall back to the oldest overall so the table
    // cannot wedge after 128 live backoffs.
    uint8_t expiredIdx = 0xFF;
    uint32_t expiredOldest = 0;
    uint8_t anyIdx = 0;
    uint32_t anyOldest = targetMemory_[0].lastAttemptMs;

    for (uint8_t i = 0; i < targetMemoryCount_; i++) {
        const auto& s = targetMemory_[i];
        if (!utils::isInBackoff(s, now)) {
            const uint32_t age = now - s.lastAttemptMs;
            if (expiredIdx == 0xFF || age > expiredOldest) {
                expiredIdx = i;
                expiredOldest = age;
            }
        }
        const uint32_t ageAny = now - s.lastAttemptMs;
        if (ageAny > anyOldest) {
            anyOldest = ageAny;
            anyIdx = i;
        }
    }

    uint8_t victim = expiredIdx != 0xFF ? expiredIdx : anyIdx;
    utils::TargetMemory& slot = targetMemory_[victim];
    slot = utils::TargetMemory{};
    memcpy(slot.bssid, bssid, 6);
    return slot;
}

void HandshakeScreen::recordAttemptMissForTarget(const uint8_t* bssid, uint32_t now) {
    utils::TargetMemory* slot = findSlot(bssid);
    if (slot == nullptr) {
        slot = &allocateSlot(bssid, now);
    }
    utils::recordAttemptMiss(*slot, now);
#ifdef ESP32
    LOG_D("AUTOHUNT", "miss attempts=%u nextEligibleMs=%lu (%u/%u slots)",
          (unsigned)slot->attempts, (unsigned long)slot->nextEligibleMs,
          (unsigned)targetMemoryCount_, (unsigned)MAX_TARGET_MEMORY_SLOTS);
#endif
}

void HandshakeScreen::recordCaptureForTarget(const uint8_t* bssid, uint32_t now) {
    utils::TargetMemory* slot = findSlot(bssid);
    if (slot == nullptr) return;
    utils::recordCaptureSuccess(*slot, now);
}

void HandshakeScreen::latchObservedClientsForTarget(const uint8_t* bssid, size_t count) {
    utils::TargetMemory* slot = findSlot(bssid);
    if (slot == nullptr) return;
    utils::recordObservedClients(*slot, count);
}

bool HandshakeScreen::isTargetInBackoff(const uint8_t* bssid, uint32_t now) const {
    const utils::TargetMemory* slot = findSlot(bssid);
    if (slot == nullptr) return false;
    return utils::isInBackoff(*slot, now);
}

bool HandshakeScreen::pmfRequiredForTarget(const uint8_t bssid[6]) const {
    const auto& nets = WiFiScanner::getInstance().getNetworks();
    for (const auto& net : nets) {
        if (memcmp(net.bssid, bssid, 6) == 0) {
            return net.pmfRequired;
        }
    }
    return false;
}

const char* HandshakeScreen::effectiveStrategyLabel() const {
    // PMKID on a PMF-required target renders `PMKID (PMF)` regardless of whether PMF
    // degraded a Deauth/Both intent (reason=PMF_DEGRADED) or the intent was PMKID
    // (reason=NONE): the suffix tells the operator the target is PMF-required, which
    // is a property of WHAT the target is, not WHY the resolver chose this strategy.
    switch (latchedEffective_.strategy) {
        case utils::EffectiveStrategy::Deauth:  return "Deauth";
        case utils::EffectiveStrategy::PMKID:   return latchedTargetPmfRequired_ ? "PMKID (PMF)" : "PMKID";
        case utils::EffectiveStrategy::Both:    return "Both";
        case utils::EffectiveStrategy::Skipped: return "Skipped (PMF)";
    }
    return "";
}

// ============================================================================
// Handshake List Helpers
// ============================================================================

void HandshakeScreen::loadSessionHandshakes() {
    // Simply copy from session buffer (populated during autohunt via onHandshakeCaptured)
    sessionHandshakes_ = sessionHandshakeBuffer_;

    // The model clamps the selection onto the (possibly shrunk) list.
    handshakeList_.setItemCount((int)sessionHandshakes_.size());

#ifdef ESP32
    LOG_D("HS", "Loaded %zu handshakes from session buffer",
          sessionHandshakes_.size());
#endif
}

void HandshakeScreen::startDeletionConfirm() {
    int selected = handshakeList_.selectedIndex();
    if (selected < 0 || selected >= (int)sessionHandshakes_.size()) return;

    deletionCandidateIndex_ = selected;
    const auto& hs = sessionHandshakes_[selected];
    char ssidLine[36];
    snprintf(ssidLine, sizeof(ssidLine), "SSID: %.16s", hs.ssid);
    char typeLine[24];
    snprintf(typeLine, sizeof(typeLine), "Type: %s", utils::getHandshakeTypeString(hs));

    confirmDialog_.setQuestion("Delete handshake?");
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Destructive);
    confirmDialog_.clearDetails();
    confirmDialog_.addDetail(ssidLine);
    confirmDialog_.addDetail(typeLine);
    confirmDialog_.setOnConfirm([this]() {
        executeDeletion();
        needsRedraw_ = true;
    });
    confirmDialog_.setOnCancel([this]() {
        deletionCandidateIndex_ = -1;
        needsRedraw_ = true;
    });
    confirmDialog_.show();
    needsRedraw_ = true;
}

void HandshakeScreen::executeDeletion() {
#ifdef ESP32
    if (deletionCandidateIndex_ < 0 || deletionCandidateIndex_ >= (int)sessionHandshakes_.size()) {
        deletionCandidateIndex_ = -1;
        return;
    }
    
    const auto& hs = sessionHandshakes_[deletionCandidateIndex_];

    // Filenames are deterministic from the sanitized SSID ({SSID}.pcap), so derive
    // the path directly instead of scanning the directory and reading a per-file
    // JSON to match. The JSON sidecars are gone — the manifest is the source of
    // truth, and removeHandshake() tombstones the backing record + drops the row.
    char pcapPath[128];
    filename_utils::getHandshakePath(hs.ssid, pcapPath, sizeof(pcapPath));

    bool success = SD.remove(pcapPath);
    if (success) {
        CaptureRegistry::getInstance().removeHandshake(hs.ssid);
    }

    if (success) {
        // Show success toast
        ToastManager::getInstance().show("Handshake deleted", ToastType::SUCCESS, ToastPriority::PRIORITY_LOW);
        
        // Remove from session buffer
        sessionHandshakeBuffer_.erase(
            sessionHandshakeBuffer_.begin() + deletionCandidateIndex_);
        
        // Refresh list
        loadSessionHandshakes();
    } else {
        // Show error toast
        ToastManager::getInstance().show("Delete failed", ToastType::ERROR, ToastPriority::PRIORITY_MEDIUM);
    }
#endif
    
    deletionCandidateIndex_ = -1;
    needsRedraw_ = true;
}

// ============================================================================
// Rendering
// ============================================================================


void HandshakeScreen::render(Canvas& canvas) {
    if (!visible_) return;
    
#ifdef ESP32
    uint32_t now = millis();
    if (!needsRedraw_ && (now - lastUpdate_) < REDRAW_INTERVAL_MS) {
        return;
    }
    
    lastUpdate_ = now;
    needsRedraw_ = false;
    
    canvas.fillScreen(theme::BG_PRIMARY());
    
    switch (screenState_) {
        case HandshakeScreenState::CONFIG:
            drawHeader(canvas, isAutoHunt()   ? "Auto Hunt" :
                               isClientless() ? "Clientless PMKID" : "Manual Capture");
            drawConfig(canvas);
            break;
            
        case HandshakeScreenState::CAPTURING:
            if (isAutoHunt()) {
                drawHeader(canvas, "Auto Hunt");
                drawAutoHuntCapturing(canvas);
            } else {
                drawHeader(canvas, "Capturing...");
                drawCapturing(canvas);
            }
            break;
            
        case HandshakeScreenState::SUCCESS:
            drawHeader(canvas, "Success!");
            drawSuccess(canvas);
            break;
            
        case HandshakeScreenState::TIMEOUT:
            drawHeader(canvas, "Timeout");
            drawTimeout(canvas);
            break;
            
        case HandshakeScreenState::ERROR:
            drawHeader(canvas, "Error");
            canvas.setTextColor(theme::ERROR());
            canvas.setCursor(10, 50);
            canvas.print("Capture failed");
            break;
            
        case HandshakeScreenState::HANDSHAKE_LIST:
            drawHeader(canvas, "Captured Handshakes");
            drawHandshakeList(canvas);
            break;
    }

    // Set dynamic hints based on state
    switch (screenState_) {
        case HandshakeScreenState::CONFIG:
            // No mode toggle (ADR-0094): Auto Hunt's only row starts; Manual's ENTER acts
            // on the selected row (route to scanner / advance a value / start).
            footerHints_.setHints({
                {'\r', isAutoHunt() ? "Start" : "Select", true}
            });
            break;
        case HandshakeScreenState::CAPTURING:
            footerHints_.setHints({
                {'\r', "Stop", true},
                {'w', "Whitelist", isAutoHunt() && hasTarget_},
                {'h', "History", isAutoHunt()}
            });
            break;
        case HandshakeScreenState::SUCCESS:
            footerHints_.setHints({
                {'\r', handshakeSaved_ ? "Saved" : "Save", !handshakeSaved_},
                {'s', "New", true}
            });
            break;
        case HandshakeScreenState::TIMEOUT:
        case HandshakeScreenState::ERROR:
            footerHints_.setHints({
                {'\r', "Retry", true}
            });
            break;
        case HandshakeScreenState::HANDSHAKE_LIST:
            footerHints_.setHints({
                {'d', "Delete", !sessionHandshakes_.empty()}
            });
            break;
    }
    
    // Add captures count to right content in Auto Hunt
    if (isAutoHunt() && screenState_ == HandshakeScreenState::CAPTURING) {
        static char countBuf[16];
        snprintf(countBuf, sizeof(countBuf), "%lu/%lu", (unsigned long)handshakesCaptured_, (unsigned long)pmkidsCaptured_);
        footerHints_.setRightContent(countBuf);
    } else {
        footerHints_.setRightContent("");
    }
    
    footerHints_.render(canvas);
    confirmDialog_.render(canvas);  // confirm overlay floats above everything (ADR-0085)
    // slice-0261 (ADR-0258): scope-override prompt overlays everything as well; the
    // two confirm dialogs are never both visible, so drawing both is cheap when neither is up.
    scopeOverrideDialog_.render(canvas);
#else
    (void)canvas;
#endif
}


void HandshakeScreen::drawHeader(Canvas& canvas, const char* title) {
    // Use StatusBar with success color (green) for handshake capture
    ui::StatusBar::render(canvas, title, nullptr, theme::BG_SECONDARY(), theme::TEXT_PRIMARY());
}





void HandshakeScreen::formatTargetValue(char* out, size_t outLen) const {
    // Capped at 26 (an SSID can be 32; the "Target:" label leaves room for ~29 on a 240px row
    // at FONT_CELL_WIDTH=6), matching deauth and evil_twin (slice-0109/0110).
    constexpr size_t TARGET_VALUE_MAX = 26;
    const char* t = (hasTarget_ && targetSsid_[0] != '\0') ? targetSsid_
                                                           : "(select from scanner)";
    if (strlen(t) > TARGET_VALUE_MAX) {
        strncpy(out, t, TARGET_VALUE_MAX - 3);
        strcpy(out + (TARGET_VALUE_MAX - 3), "...");
    } else {
        strncpy(out, t, outLen - 1);
        out[outLen - 1] = '\0';
    }
}

void HandshakeScreen::drawConfig(Canvas& canvas) {
    if (isAutoHunt()) {
        // Auto Hunt finds its own targets, so there is no Target row. A short honest note (it
        // runs on built-in timing and only honours the whitelist, not Settings; ADR-0111), then
        // a Strategy selector (ADR-0139) + START on the shared ScrollableList.
        int16_t y = HEADER_HEIGHT + 4;
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setTextSize(1);
        canvas.setCursor(4, y);
        canvas.print("Auto scan + capture.");
        y += 12;
        canvas.setCursor(4, y);
        canvas.print("Skips whitelisted.");
        y += 16;

        const int16_t listTop = y;
        const int16_t availHeight = canvas.height() - listTop - FOOTER_HEIGHT - 4;
        configList_.setItemCount(AUTOHUNT_CONFIG_ITEMS);
        ScrollableList::render(canvas, configList_, 0, listTop, canvas.width(), availHeight,
            theme::LIST_ROW_HEIGHT, [this](Canvas& c, int idx, int16_t rowY, bool selected) {
                if (idx == AUTOHUNT_CONFIG_ITEMS - 1) {  // START row: shared green ActionButton
                    ui::ActionButton::render(c, rowY, "START AUTO HUNT", selected);
                    return;
                }
                if (idx == 0) {
                    const char* strat = autoStrategy_ == AutoHuntStrategy::Deauth ? "Deauth" :
                                        autoStrategy_ == AutoHuntStrategy::PMKID  ? "PMKID"  : "Both";
                    ui::ConfigRow::render(c, rowY, "Strategy:", strat);
                    return;
                }
                if (idx == 1) {
                    // Row 1: Degrade on PMF toggle (ADR-0153). Default on; when off and the
                    // intent is Deauth, PMF-required targets are skipped instead of degraded.
                    ui::ConfigRow::render(c, rowY, "Degrade on PMF:", autoDegradeOnPmf_ ? "On" : "Off");
                    return;
                }
                if (idx == 2) {
                    // Row 2: BTM steer toggle (slice-0155). Default off. ADR-0157 dropped the
                    // "(unverified)" suffix: the toggle itself is verified (frame transmits,
                    // knob behaves), the open question of whether a spoofed BTM Request
                    // actually survives PMF on any real stack lives in the LEDGER instead.
                    ui::ConfigRow::render(c, rowY, "BTM steer:", autoBtmSteer_ ? "On" : "Off");
                    return;
                }
                // Row 3: QoS-Null stimulation toggle (slice-0160, ADR-0159). Default off.
                // Capture-time stimulation only; never a standalone attack (no menu entry
                // outside this flow).
                ui::ConfigRow::render(c, rowY, "QoS-Null:", autoQosNullStim_ ? "On" : "Off");
            },
            !footerHints_.hasFocus());
        return;
    }

    if (isClientless()) {
        // Clientless PMKID (ADR-0138): Target (row 0, navigation) + BTM steer (row 1,
        // slice-0156) + START (row 2). Same shared ScrollableList as Manual so the form
        // reads identically.
        const int16_t cListTop = HEADER_HEIGHT + 6;
        const int16_t cAvailHeight = canvas.height() - cListTop - FOOTER_HEIGHT - 4;
        configList_.setItemCount(CLIENTLESS_CONFIG_ITEMS);
        ScrollableList::render(canvas, configList_, 0, cListTop, canvas.width(), cAvailHeight,
            theme::LIST_ROW_HEIGHT, [this](Canvas& c, int idx, int16_t rowY, bool selected) {
                if (idx == CLIENTLESS_CONFIG_ITEMS - 1) {  // START row: shared green ActionButton
                    ui::ActionButton::render(c, rowY, "START PMKID", selected);
                    return;
                }
                if (idx == 0) {
                    char valueStr[28] = "";
                    formatTargetValue(valueStr, sizeof(valueStr));
                    ui::ConfigRow::render(c, rowY, "Target:", valueStr);
                    return;
                }
                // Row 1: BTM steer toggle (slice-0156). ADR-0157 dropped the "(unverified)"
                // suffix; the open question of PMF acceptance lives in the LEDGER.
                ui::ConfigRow::render(c, rowY, "BTM steer:", clientlessBtmSteer_ ? "On" : "Off");
            },
            !footerHints_.hasFocus());
        return;
    }

    // Manual mode: Target (row 0, navigation) + three value rows + START, all on the shared
    // ScrollableList (ADR-0092 / 0096), matching evil_twin and deauth. Target is list row 0, not
    // a separate header, so the list starts right below the status bar; its CH/BSSID identity now
    // lives on the CAPTURING screen (slice-0110).
    const int16_t listTop = HEADER_HEIGHT + 6;
    const int16_t availableHeight = canvas.height() - listTop - FOOTER_HEIGHT - 4;

    // Row 2 is the slice-0160 QoS-Null stimulation toggle; Count and Timeout shift to 3 and 4.
    const char* labels[] = {
        "Target:", "Auto Deauth:", "QoS-Null:", "Deauth Count:", "Timeout:"
    };

    // The shared component owns scroll, the proportional thumb, the selection band and keeping the
    // cursor on screen; the callback paints one row (the terminal start row is the shared
    // ActionButton, slice-0089).
    configList_.setItemCount(CONFIG_ITEMS);
    ScrollableList::render(canvas, configList_, 0, listTop, canvas.width(), availableHeight,
        theme::LIST_ROW_HEIGHT, [this, &labels](Canvas& c, int idx, int16_t rowY, bool selected) {
            if (idx == CONFIG_ITEMS - 1) {  // terminal start row: shared green ActionButton
                ui::ActionButton::render(c, rowY, "START CAPTURE", selected);
                return;
            }
            char valueStr[28] = "";
            switch (idx) {
                case 0: formatTargetValue(valueStr, sizeof(valueStr)); break;
                case 1: snprintf(valueStr, sizeof(valueStr), "%s", autoDeauth_ ? "ON" : "OFF"); break;
                case 2: snprintf(valueStr, sizeof(valueStr), "%s", manualQosNullStim_ ? "On" : "Off"); break;
                case 3: {
                    // Slice-0244 item 4 follow-up: when the operator-picked count would
                    // make `count * interval` exceed `BURST_PAUSE_MS / 2`, the scheduler
                    // clamps the burst budget to half the cycle so the quiet half remains
                    // for the 4-way. Signal the clamp on the row itself so the setting
                    // is not silently ignored (interval here is the Config default; this
                    // screen does not expose an interval knob).
                    const uint32_t configuredBudget =
                        static_cast<uint32_t>(deauthCount_) *
                        static_cast<uint32_t>(HandshakeCaptureConfig::DEAUTH_INTERVAL_DEFAULT_MS);
                    const bool clamped = configuredBudget > HandshakeCapture::BURST_PAUSE_MS / 2;
                    if (clamped) {
                        snprintf(valueStr, sizeof(valueStr), "%d (clamped)", deauthCount_);
                    } else {
                        snprintf(valueStr, sizeof(valueStr), "%d", deauthCount_);
                    }
                    break;
                }
                case 4: snprintf(valueStr, sizeof(valueStr), "%lus", (unsigned long)timeoutSecs_); break;
            }
            ui::ConfigRow::render(c, rowY, labels[idx], valueStr);
        },
        !footerHints_.hasFocus());
}


void HandshakeScreen::drawCapturing(Canvas& canvas) {
    int16_t screenHeight = canvas.height();
    int16_t centerX = canvas.width() / 2;

    const auto& stats = capture_.getStats();
    const auto& hs = capture_.getHandshake();

    // Target identity header (slice-0110): the SSID + CH/BSSID that used to sit on the Manual
    // config screen. Target became a navigation row there, so this screen is where the operator
    // now confirms which AP is under attack. Nothing is lost by dropping it from config.
    int16_t y = HEADER_HEIGHT + 4;
    canvas.setTextSize(1);
    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.setCursor(4, y);
    canvas.print((hasTarget_ && targetSsid_[0] != '\0') ? targetSsid_ : "(no target)");
    y += 11;
    char bssidStr[18];
    utils::formatMacBytes(targetBssid_, bssidStr, sizeof(bssidStr));
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(4, y);
    canvas.printf("CH:%d  %s", targetChannel_, bssidStr);
    const int16_t headerBottom = y + 10;

    // Progress ring. Radius shrinks 20 -> 16 to make room for the target header above and the three
    // stat lines anchored above the footer, so everything stays on the 135px screen (slice-0110).
    constexpr int16_t RING_RADIUS = 16;
    const int16_t statsHeight = 3 * 12;
    const int16_t footerTop = screenHeight - FOOTER_HEIGHT;
    const int16_t ringCenterY = headerBottom + RING_RADIUS + 4;

    float progress = 0.0f;
    if (hs.hasMsg1) progress += 0.25f;
    if (hs.hasMsg2) progress += 0.25f;
    if (hs.hasMsg3) progress += 0.25f;
    if (hs.hasMsg4) progress += 0.25f;

    drawProgressRing(canvas, centerX, ringCenterY, RING_RADIUS, progress);

    // State text centred inside the ring
    canvas.setTextColor(theme::TEXT_PRIMARY());
    const char* stateStr = HandshakeCapture::getStateString(capture_.getState());
    int16_t stateLen = strlen(stateStr) * theme::FONT_CELL_WIDTH;
    canvas.setCursor(centerX - stateLen / 2, ringCenterY - 4);
    canvas.print(stateStr);

    // Stats anchored just above the footer
    int16_t sy = footerTop - statsHeight;
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(4, sy);
    canvas.printf("EAPOL: %lu  Deauth: %lu", stats.eapolFrames, stats.deauthsSent);
    sy += 12;
    canvas.setCursor(4, sy);
    canvas.printf("M1:%lu M2:%lu M3:%lu M4:%lu",
                  stats.msg1Count, stats.msg2Count, stats.msg3Count, stats.msg4Count);
    sy += 12;
    uint32_t elapsed = stats.getDurationMs() / 1000;
    canvas.setCursor(4, sy);
    canvas.printf("Time: %lus / %lus", elapsed, timeoutSecs_);
}


void HandshakeScreen::drawAutoHuntCapturing(Canvas& canvas) {
    int16_t screenWidth = canvas.width();
    int16_t y = HEADER_HEIGHT + 4;
    
    // State name
    const char* stateNames[] = {"SCANNING", "LOCKING", "ATTACKING", "NEXT_TARGET", "IDLE_SCAN"};
    const char* stateName = stateNames[static_cast<int>(autoState_)];
    
    canvas.setTextColor(theme::ACCENT());
    canvas.setTextSize(1);
    canvas.setCursor(4, y);
    canvas.print("State: ");
    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.print(stateName);

    // Effective-strategy suffix on the State line (slice-0154 DoD scenarios 2-4). Folded
    // into this row rather than taking its own line so the Target/EAPOL/stats rows below
    // stay above the footer on the 135 px-tall display. Shown only while a per-target
    // window is active (LOCKING/ATTACKING); INFO-coloured (theme-stable cyan,
    // matching the scanner's P badge) when the target is PMF-required so the operator
    // reads "this is the PMF path" at a glance.
    const bool perTargetWindowActive =
        autoState_ == AutoHuntState::ATTACKING ||
        autoState_ == AutoHuntState::LOCKING;
    if (perTargetWindowActive) {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.print(" | ");
        canvas.setTextColor(latchedTargetPmfRequired_ ? theme::INFO() : theme::TEXT_PRIMARY());
        canvas.print(effectiveStrategyLabel());
    }
    y += 12;

    // Current target (if any)
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(4, y);
    canvas.print("Target: ");
    if (hasTarget_) {
        canvas.setTextColor(theme::TEXT_PRIMARY());
        canvas.print(targetSsid_);
        canvas.printf(" (ch%d)", targetChannel_);
    } else {
        canvas.setTextColor(theme::WARNING());
        canvas.print("(scanning...)");
    }
    y += 12;
    
    // Progress bar for current state
    uint32_t stateTimeout = AUTO_SCAN_TIME;
    switch (autoState_) {
        case AutoHuntState::SCANNING: stateTimeout = AUTO_SCAN_TIME; break;
        case AutoHuntState::LOCKING: stateTimeout = AUTO_LOCK_TIME; break;
        case AutoHuntState::ATTACKING: stateTimeout = AUTO_ATTACK_TIME; break;
        case AutoHuntState::IDLE_SCAN: stateTimeout = AUTO_IDLE_TIME; break;
        default: stateTimeout = 1000; break;
    }
    
#ifdef ESP32
    uint32_t elapsed = millis() - autoStateStart_;
    float progress = (float)elapsed / (float)stateTimeout;
    if (progress > 1.0f) progress = 1.0f;
    
    // Progress bar
    y += 4;
    int16_t barWidth = screenWidth - 16;
    int16_t barHeight = 8;
    canvas.drawRect(8, y, barWidth, barHeight, theme::TEXT_SECONDARY());
    canvas.fillRect(8, y, (int)(barWidth * progress), barHeight, theme::ACCENT());
    
    // Time remaining
    y += barHeight + 4;
    uint32_t remaining = (stateTimeout > elapsed) ? (stateTimeout - elapsed) / 1000 : 0;
    canvas.setCursor(4, y);
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.printf("%lus remaining", remaining);
    // Rolling status line (ADR-0164, slice-0165): render inline after the
    // countdown, separated by a UTF-8 middle dot. Clipping at the canvas edge is
    // correct degradation — the countdown is load-bearing, the status half
    // shortens first. Expired strings render nothing; the buffer is overwritten
    // on the next sink emit rather than zeroed here.
    if (rollingStatus_.visible(millis())) {
        canvas.print(" \xC2\xB7 ");
        canvas.print(rollingStatus_.text());
    }
#else
    (void)stateTimeout;
#endif
    
    y += 14;
    
    // EAPOL message indicators (M1, M2, M3, M4, PMKID)
    if (autoState_ == AutoHuntState::ATTACKING) {
        const auto& hs = capture_.getHandshake();
        
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(4, y);
        canvas.print("EAPOL: ");
        
        // M1 indicator
        canvas.setTextColor(hs.hasMsg1 ? theme::SUCCESS() : theme::TEXT_DISABLED());
        canvas.print("M1 ");
        
        // M2 indicator
        canvas.setTextColor(hs.hasMsg2 ? theme::SUCCESS() : theme::TEXT_DISABLED());
        canvas.print("M2 ");
        
        // M3 indicator
        canvas.setTextColor(hs.hasMsg3 ? theme::SUCCESS() : theme::TEXT_DISABLED());
        canvas.print("M3 ");
        
        // M4 indicator
        canvas.setTextColor(hs.hasMsg4 ? theme::SUCCESS() : theme::TEXT_DISABLED());
        canvas.print("M4 ");
        
        // PMKID indicator
        if (capture_.hasPMKID()) {
            canvas.setTextColor(theme::ACCENT());
            canvas.print("[PMKID]");
        }
        
        y += 12;
    }
    
    y += 4;
    
    // Session stats
    canvas.setCursor(4, y);
    canvas.setTextColor(theme::SUCCESS());
    canvas.printf("HS: %lu", handshakesCaptured_);
    canvas.setCursor(screenWidth / 2, y);
    canvas.setTextColor(theme::ACCENT());
    canvas.printf("PMKID: %lu", pmkidsCaptured_);
    y += 12;
    
    // Live status line shows the total only: the per-reason counters stay as
    // members so the timeout-hint path and logs can consult them, but a dense
    // breakdown on the little screen on the go is noise, not signal.
    const uint32_t skippedTotal = skippedCaptured_ + skippedWhitelist_ +
                                  skippedOpen_ + skippedBackoff_ + skippedPmf_ +
                                  skippedOutOfScope_;

    // When a scope is loaded and the hunt is idle because every candidate was
    // rejected by scope, the generic "Networks: N | Skipped: N" line reads as a
    // silent idle. Flip the headline to a warning-coloured hint so the operator
    // can see why nothing is advancing; keep the live counters on the second row
    // so it is visibly still scanning, not frozen.
    const bool scopeLoaded = scope::ScopeTable::instance().size() > 0;
    const bool idleByScope = (autoState_ == AutoHuntState::IDLE_SCAN) &&
                             scopeLoaded && skippedOutOfScope_ > 0 &&
                             (skippedOutOfScope_ == skippedTotal);
    if (idleByScope) {
        canvas.setTextColor(theme::WARNING());
        canvas.setCursor(4, y);
        canvas.print("No in-scope targets");
        y += 12;
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(4, y);
        canvas.printf("Networks: %lu  Scope-skip: %lu",
                      networksScanned_, skippedOutOfScope_);
    } else {
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(4, y);
        canvas.printf("Networks: %lu | Skipped: %lu", networksScanned_, skippedTotal);
    }
}


void HandshakeScreen::drawSuccess(Canvas& canvas) {
    (void)canvas.width();  // Suppress unused warning
    int16_t y = HEADER_HEIGHT + 8;

    // Clientless PMKID (ADR-0138): a PMKID is complete and crackable on its own, so the 4-way
    // "Incomplete / client MAC / M1-M4 grid" view below would mislabel it. Show the PMKID
    // identity instead: it is keyed on our injected STA MAC, which is the hashcat STA here.
    if (isClientless()) {
        const auto& pm = capture_.getPMKID();
        canvas.setTextSize(1);
        canvas.setTextColor(theme::SUCCESS());
        canvas.setCursor(4, y);
        canvas.print("PMKID Captured!");
        y += 14;
        canvas.setTextColor(theme::TEXT_PRIMARY());
        canvas.setCursor(4, y);
        canvas.print(pm.ssid[0] ? pm.ssid : targetSsid_);
        y += 12;
        char apStr[18];
        utils::formatMacBytes(pm.bssid, apStr, sizeof(apStr));
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(4, y);
        canvas.printf("AP: %s", apStr);
        y += 12;
        char staStr[18];
        utils::formatMacBytes(pm.staMac, staStr, sizeof(staStr));
        canvas.setCursor(4, y);
        canvas.printf("STA: %s", staStr);
        y += 12;
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setCursor(4, y);
        canvas.print("Ready for hashcat (22000)");
        if (handshakeSaved_) {
            y += 14;
            canvas.setTextColor(theme::SUCCESS());
            canvas.setCursor(4, y);
            canvas.print("Saved!");
        }
        return;
    }

    const auto& hs = capture_.getHandshake();
    const auto& stats = capture_.getStats();
    auto state = capture_.getState();
    
    // Success message with WPA-SEC readiness indicator
    bool wpaSecReady = hs.isWpaSecValid();
    canvas.setTextColor(wpaSecReady ? theme::SUCCESS() : theme::WARNING());
    canvas.setTextSize(1);
    canvas.setCursor(4, y);
    if (wpaSecReady) {
        canvas.print("WPA-SEC Ready!");
    } else {
        canvas.print("Incomplete (Missing Frames)");
    }
    
    y += 14;
    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.setCursor(4, y);
    canvas.print(hs.ssid);
    
    y += 12;
    char clientMacStr[18];
    utils::formatMacBytes(hs.clientMac, clientMacStr, sizeof(clientMacStr));
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(4, y);
    canvas.printf("Client: %s", clientMacStr);
    
    y += 12;
    int x = 4;
    canvas.setCursor(x, y);
    
    // Draw frame indicators (Beacon M1 M2 M3 M4)
    auto drawIndicator = [&](const char* label, bool present) {
        canvas.setTextColor(present ? theme::SUCCESS() : theme::TEXT_DISABLED());
        canvas.print(label);
        canvas.setTextColor(theme::TEXT_PRIMARY());
        canvas.print(" ");
    };
    
    drawIndicator("B", hs.hasBeacon());
    drawIndicator("M1", hs.hasMsg1);
    drawIndicator("M2", hs.hasMsg2);
    drawIndicator("M3", hs.hasMsg3);
    drawIndicator("M4", hs.hasMsg4);
    
    y += 12;
    canvas.setCursor(4, y);
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.printf("Time: %lums", stats.getDurationMs());
    
    // Show hint for crackable state
    if (state == HandshakeState::CRACKABLE) {
        y += 12;
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setCursor(4, y);
        canvas.print("Ready for hashcat/aircrack");
    }
    
    if (handshakeSaved_) {
        y += 14;
        canvas.setTextColor(theme::SUCCESS());
        canvas.setCursor(4, y);
        canvas.print("Saved!");
    }
}


void HandshakeScreen::drawTimeout(Canvas& canvas) {
    int16_t y = HEADER_HEIGHT + 20;

    canvas.setTextColor(theme::WARNING());
    canvas.setTextSize(1);
    canvas.setCursor(10, y);
    canvas.print("No handshake captured");

    y += 14;
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(10, y);
    canvas.print("Try:");

    // Discriminating hints from capture state: three signals each point to a
    // specific next move. Fall back to the generic triplet when none fires.
    const auto& stats = capture_.getStats();
    const auto& hs = capture_.getHandshake();
    const uint8_t clients = capture_.getDiscoveredClientCount();

    const bool noClientSeen = (clients == 0);
    const bool pmfLikely = hs.hasMsg1 && !hs.hasMsg2;
    const bool deauthTxBug = autoDeauth_ && stats.deauthsSent == 0;

    const char* line1 = nullptr;
    const char* line2 = nullptr;
    const char* line3 = nullptr;

    if (deauthTxBug) {
        // Auto-deauth was on but zero frames went out: real error, not a tuning hint.
        line1 = "- Deauth TX failed (0 sent)";
        line2 = "- Check radio / channel";
        line3 = "- Retry the capture";
    } else if (noClientSeen) {
        line1 = "- No client seen on AP";
        line2 = "- Try PMKID (clientless)";
        line3 = "- Or wait for a client";
    } else if (pmfLikely) {
        // M1 seen but no M2 back from the client: PMF-required rejection is the
        // common cause (deauth bounces off a protected client).
        line1 = "- M1 seen, no M2 back";
        line2 = "- Target likely PMF-required";
        line3 = "- Try PMKID (clientless)";
    } else {
        line1 = "- Increase timeout";
        line2 = "- Get closer to AP";
        line3 = "- Wait for client activity";
    }

    y += 12;
    canvas.setCursor(15, y);
    canvas.print(line1);

    y += 10;
    canvas.setCursor(15, y);
    canvas.print(line2);

    y += 10;
    canvas.setCursor(15, y);
    canvas.print(line3);
}


void HandshakeScreen::drawProgressRing(Canvas& canvas, int x, int y, int radius, float progress) {
    // Draw background ring
    canvas.drawCircle(x, y, radius, theme::BG_SECONDARY());
    canvas.drawCircle(x, y, radius - 1, theme::BG_SECONDARY());
    
    // Draw progress arc (simplified - just show filled segments)
    uint16_t color = (progress >= 1.0f) ? theme::SUCCESS() : theme::ACCENT();
    
    if (progress >= 0.25f) {
        // Top-right quadrant
        canvas.fillArc(x, y, radius - 2, radius, 270, 360, color);
    }
    if (progress >= 0.5f) {
        // Bottom-right quadrant
        canvas.fillArc(x, y, radius - 2, radius, 0, 90, color);
    }
    if (progress >= 0.75f) {
        // Bottom-left quadrant
        canvas.fillArc(x, y, radius - 2, radius, 90, 180, color);
    }
    if (progress >= 1.0f) {
        // Top-left quadrant
        canvas.fillArc(x, y, radius - 2, radius, 180, 270, color);
    }
}


void HandshakeScreen::drawHandshakeList(Canvas& canvas) {
    const int16_t listY = HEADER_HEIGHT + 4;
    const int16_t listHeight = canvas.height() - HEADER_HEIGHT - FOOTER_HEIGHT - 8;
    const int16_t itemHeight = theme::LIST_ROW_HEIGHT;

    if (sessionHandshakes_.empty()) {
        // Empty state
        canvas.setTextColor(theme::TEXT_DISABLED());
        canvas.setTextSize(1);
        const char* msg = "No handshakes captured";
        int16_t msgWidth = canvas.textWidth(msg);
        canvas.setCursor((canvas.width() - msgWidth) / 2, listY + listHeight / 2);
        canvas.print(msg);
        return;
    }

    canvas.setTextSize(1);

    // The shared component derives the visible-row count from the list rect, keeps the selection
    // on screen, draws the unified thumb, and paints the selection band (BG_SELECTED); this
    // callback paints one handshake row's content only, in the band-only colour policy that is
    // standard across every list (slice-0063, which retired this screen's old bright ACCENT bar).
    handshakeList_.setItemCount((int)sessionHandshakes_.size());
    ScrollableList::render(canvas, handshakeList_, 0, listY, canvas.width(), listHeight, itemHeight,
        [this](Canvas& c, int idx, int16_t y, bool /*isSelected*/) {
            const auto& hs = sessionHandshakes_[idx];

            // Type badge: brackets in primary text, the type itself in the accent colour.
            // isPmkid makes the shared classifier report "PMKID" for a clientless capture;
            // a 4-way whose M1 also carried a PMKID gets a trailing accent "+P" so the row
            // shows both artifacts (the PMKID counter counts it too).
            const char* typeStr = utils::getHandshakeTypeString(hs, hs.isPmkid);
            const bool tagPmkid = hs.hadPmkid && !hs.isPmkid;
            c.setCursor(4, y + theme::LIST_ROW_TEXT_DY);
            c.setTextColor(theme::TEXT_PRIMARY());
            c.print("[");
            c.setTextColor(theme::ACCENT());
            c.print(typeStr);
            c.setTextColor(theme::TEXT_PRIMARY());
            c.print("]");
            if (tagPmkid) {
                c.setTextColor(theme::ACCENT());
                c.print("+PMKID");
            }

            // SSID, placed one cell past the badge so the tag and SSID never touch (the fixed
            // x=40 overlapped a 7-char badge like [PMKID]). Width is derived from the badge text.
            const int badgeChars = 2 + (int)strlen(typeStr) + (tagPmkid ? 6 : 0);  // [ + type + ] (+PMKID)
            const int16_t ssidX = 4 + (int16_t)((badgeChars + 1) * theme::FONT_CELL_WIDTH);
            c.setCursor(ssidX, y + theme::LIST_ROW_TEXT_DY);
            c.setTextColor(theme::TEXT_PRIMARY());
            char ssid[17];
            strncpy(ssid, (const char*)hs.ssid, 16);
            ssid[16] = '\0';
            c.print(ssid);

            // Quality indicator: crackability-based tier from the shared helper
            // (slice-0173). The save path writes the same value into the manifest,
            // so stored == displayed by construction.
            c.setCursor(c.width() - 30, y + theme::LIST_ROW_TEXT_DY);
            const int quality = utils::computeHandshakeQuality(utils::HandshakeQualityFlags{
                hs.hasMsg1, hs.hasMsg2, hs.hasMsg3, hs.hasMsg4, hs.isPmkid || hs.hadPmkid});
            c.print(quality);
            c.print("%");
        });
}


} // namespace adversary
