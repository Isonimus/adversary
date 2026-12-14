/**
 * @file handshake_screen.h
 * @brief Handshake capture UI screen
 * 
 * Implements IScreen interface for ScreenManager integration.
 */

#pragma once

#include "modules/capture/handshake_capture.h"
#include "modules/pcap/pcap_writer.h"
#include "core/event_bus.h"
#include "ui/theme.h"
#include "ui/components/status_bar.h"
#include "ui/components/footer_hints.h"
#include "ui/components/list_scroll_model.h"
#include "ui/components/scrollable_list.h"
#include "ui/components/confirm_dialog.h"
#include "ui/components/rolling_status.h"
#include "utils/handshake_utils.h"
#include "utils/mac_utils.h"
#include "utils/pmf_resolver.h"
#include "utils/autohunt_scoring.h"
#include "screen_interface.h"
#include <array>
#include <cstdint>
#include <vector>

namespace adversary {

/**
 * @brief Lightweight per-capture record for the Auto Hunt session list view.
 *
 * The full CapturedHandshake (~1.4 KB — four fixed EAPOL message buffers) is far
 * too heavy to keep N copies of just to render a list; the real handshake is
 * already written to SD at capture time. The list only needs identity + which
 * message frames were seen, so we store this ~45-byte summary instead. Field
 * names match CapturedHandshake so the render/delete code is unchanged.
 */
struct SessionHandshakeEntry {
    char    ssid[33] = {0};
    uint8_t apBssid[6] = {0};
    uint8_t channel = 0;
    bool    hasMsg1 = false;
    bool    hasMsg2 = false;
    bool    hasMsg3 = false;
    bool    hasMsg4 = false;
    bool    isPmkid = false;   ///< Clientless PMKID capture (no 4-way); drives the [PMKID] badge
    bool    hadPmkid = false;  ///< A 4-way capture whose M1 also carried a PMKID KDE ([P] tag)
    int8_t  signalStrength = 0;
};

/**
 * @brief Screen states for handshake capture
 */
enum class HandshakeScreenState : uint8_t {
    CONFIG,
    CAPTURING,
    SUCCESS,
    TIMEOUT,
    ERROR,
    HANDSHAKE_LIST
};

/**
 * @brief Auto Hunt state machine states
 */
enum class AutoHuntState : uint8_t {
    SCANNING,
    LOCKING,
    ATTACKING,
    NEXT_TARGET,
    IDLE_SCAN
};

/**
 * @brief Launch mode, fixed at construction (ADR-0094).
 *
 * Auto Hunt and Manual are peer screens reached from the Wireless -> Handshake
 * submenu, not a runtime toggle. One HandshakeScreen class backs both; the mode
 * selects which config layout and capture flow it presents and never changes
 * after construction.
 */
enum class HandshakeMode : uint8_t {
    AutoHunt,
    Manual,
    Clientless  ///< Clientless PMKID solicitation (ADR-0137/0138): inject auth+assoc, no deauth
};

/**
 * @brief Per-hunt capture strategy for Auto Hunt (ADR-0139).
 *
 * Deauth = the original client-forced path; PMKID = inject solicitation only (no deauth);
 * Both = solicit and deauth in the same per-target window (PMKID-first, deauth as fallback).
 *
 * Aliased onto the resolver's `CaptureIntent` so the UI and the pure resolver
 * (`utils::resolveEffectiveStrategy`) share one enum (ADR-0153, slice-0154). The UI side
 * keeps the historical name so existing call sites and logs read unchanged.
 */
using AutoHuntStrategy = utils::CaptureIntent;

/**
 * @brief Handshake capture screen
 * 
 * Implements IScreen for ScreenManager compatibility.
 */
class HandshakeScreen : public IScreen {
public:
    explicit HandshakeScreen(HandshakeMode mode);
    ~HandshakeScreen() override;
    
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
    
    const char* getName() const override { return "Handshake"; }
    ScreenId getId() const override {
        return mode_ == HandshakeMode::AutoHunt    ? ScreenId::HANDSHAKE_AUTO :
               mode_ == HandshakeMode::Clientless  ? ScreenId::HANDSHAKE_CLIENTLESS :
                                                     ScreenId::HANDSHAKE_MANUAL;
    }
    
    // =========================================================================
    // Screen-specific methods
    // =========================================================================
    
    void init() override;
    void setTarget(const uint8_t* bssid, const char* ssid, uint8_t channel);
    bool hasTarget() const { return hasTarget_; }

    // Factory lazy-loading: receive target via ScreenManager::navigateWithParams()
    void setParams(const ScreenParams& params) override {
        setTarget(params.bssid, params.ssid, params.channel);
    }

private:
    // Launch mode is fixed at construction (ADR-0094), not toggled at runtime.
    bool isAutoHunt() const { return mode_ == HandshakeMode::AutoHunt; }
    bool isClientless() const { return mode_ == HandshakeMode::Clientless; }
    // Auto Hunt strategy uses solicitation (so the PMKID_CAPTURED path applies, ADR-0139).
    bool autoUsesSolicit() const {
        return autoStrategy_ == AutoHuntStrategy::PMKID || autoStrategy_ == AutoHuntStrategy::Both;
    }
    // Selectable CONFIG rows: Auto Hunt has Strategy + START; Clientless has Target + START;
    // Manual has Target + 3 options + START.
    int configItemCount() const {
        return isAutoHunt()   ? AUTOHUNT_CONFIG_ITEMS :
               isClientless() ? CLIENTLESS_CONFIG_ITEMS : CONFIG_ITEMS;
    }
    // Step a Manual value row (rows 1-3) forward (delta>0) or backward (delta<0),
    // the canonical config-form edit shared with the other forms (ADR-0092).
    void handleConfigEdit(int delta);

    // Drawing methods
    void drawHeader(Canvas& canvas, const char* title);
    void drawConfig(Canvas& canvas);
    // Format the Target row value: current SSID, or the shared "(select from scanner)"
    // placeholder, truncated to fit the row. Shared by the Manual and Clientless forms.
    void formatTargetValue(char* out, size_t outLen) const;
    void drawCapturing(Canvas& canvas);
    void drawAutoHuntCapturing(Canvas& canvas);
    void drawSuccess(Canvas& canvas);
    void drawTimeout(Canvas& canvas);
    void drawProgressRing(Canvas& canvas, int x, int y, int radius, float progress);
    void drawHandshakeList(Canvas& canvas);

    // Capture control
    void startCapture();
    // slice-0261: Manual-mode scope gate wrapper. Auto Hunt delegates straight through
    // (its per-candidate pre-gate already filters inside selectNextTarget).
    void requestStartCapture();
    void stopCapture();
    void saveHandshake();
    void onHandshakeCaptured(const SessionHandshakeEntry& hs);
    // Add an entry to the Auto Hunt session History buffer, deduped by BSSID. Shared by the
    // 4-way (onHandshakeCaptured) and clientless-PMKID save paths.
    void addSessionEntry(const SessionHandshakeEntry& entry);
    void onStateChanged(HandshakeState state);
    
    // Auto Hunt state machine
    void updateAutoHunt();
    bool selectNextTarget();
    void setAutoHuntState(AutoHuntState newState);
    
    // Handshake list helpers
    void loadSessionHandshakes();
    void startDeletionConfirm();
    void executeDeletion();
    
    // Per-target memory (ADR-0161): score-weighted candidates, with an exponential backoff
    // gate replacing the old "attempted = never retry" ring buffer. Slots are looked up by
    // BSSID; eviction prefers the oldest expired-backoff slot, falling back to the oldest
    // slot overall when every slot still holds an active backoff.
    utils::TargetMemory* findSlot(const uint8_t* bssid);
    const utils::TargetMemory* findSlot(const uint8_t* bssid) const;
    utils::TargetMemory& allocateSlot(const uint8_t* bssid, uint32_t now);
    void recordAttemptMissForTarget(const uint8_t* bssid, uint32_t now);
    void recordCaptureForTarget(const uint8_t* bssid, uint32_t now);
    void latchObservedClientsForTarget(const uint8_t* bssid, size_t count);
    bool isTargetInBackoff(const uint8_t* bssid, uint32_t now) const;

    // Look up the target BSSID in the last `WiFiScanner` result (where the slice-0154 beacon-sniff
    // pass fills PMF bits) and return `pmfRequired`. Returns false when the BSSID is not in that
    // cache (hidden AP, scanner never ran, or scan was cleared): the slice-0154 "honest best-effort"
    // fallback, so the resolver treats a missing bit as "attack as declared."
    bool pmfRequiredForTarget(const uint8_t bssid[6]) const;

    // UI label for the latched effective strategy (`Deauth`, `PMKID`, `Both`, `PMKID (PMF)`,
    // `Skipped (PMF)`), per the slice-0154 DoD table.
    const char* effectiveStrategyLabel() const;
    
    HandshakeCapture& capture_;
    PcapWriter pcapWriter_;
    
    HandshakeScreenState screenState_;
    bool visible_;
    bool shouldExit_;
    bool needsRedraw_;
    uint32_t lastUpdate_;
    bool initialized_;
    uint32_t handshakeHandlerId_ = 0;  // EventBus subscription
    uint32_t stateHandlerId_ = 0;      // ATTACK_STATE_CHANGED subscription
    uint32_t pmkidHandlerId_ = 0;      // PMKID_CAPTURED subscription (Clientless mode, ADR-0138)
    // Set by the PMKID_CAPTURED subscriber (driver-task context: flag only), consumed by the
    // main-loop update() which does the SD save. Not saved twice: cleared on a new capture.
    volatile bool pmkidReady_ = false;
    
    // Target info
    bool hasTarget_;
    uint8_t targetBssid_[6];
    char targetSsid_[33];
    uint8_t targetChannel_;
    
    // Config options. The shared model owns selection + scroll window + wrap; drawConfig feeds it
    // the live viewport each frame so the two can't drift (slice-0062/0110). Both modes use it:
    // Auto Hunt is a single Terminal row, Manual is Target + 3 value rows + START (ADR-0092/0094).
    ListScrollModel configList_;
    bool autoDeauth_;
    uint8_t deauthCount_;
    uint32_t timeoutSecs_;
    
    // Capture state
    bool capturing_;
    bool handshakeSaved_;
    char savedFilename_[128];
    
    // Launch mode, fixed at construction (ADR-0094).
    const HandshakeMode mode_;
    AutoHuntStrategy autoStrategy_ = AutoHuntStrategy::Deauth;  // Auto Hunt capture intent (ADR-0139)
    bool autoDegradeOnPmf_ = true;  // Degrade Deauth intent to PMKID on PMF-required targets (ADR-0153).
    // Effective strategy latched once per target at the LOCKING -> ATTACKING transition (ADR-0153).
    // Reset to {Deauth, NONE} + pmfRequired=false at NEXT_TARGET so stale state can never leak
    // into the next window. `latchedTargetPmfRequired_` is kept separately from the reason code
    // because the DoD renders `PMKID (PMF)` whenever the target is PMF-required under a PMKID
    // or Both intent, not only when PMF drove a degrade: `reason` encodes WHY the resolver
    // changed the strategy, `pmfRequired` encodes WHAT the target is.
    utils::ResolvedStrategy latchedEffective_ = {utils::EffectiveStrategy::Deauth, utils::PmfResolveReason::NONE};
    bool latchedTargetPmfRequired_ = false;
    // BTM steer (slice-0155): one-shot spoofed 802.11v BSS Transition Management Request at
    // half-window on PMF-required targets where solicitation is armed. `autoBtmSteer_` is
    // the operator-set declared intent (default off; label carries "(unverified)" since the
    // frame is a robust management action that PMF should protect in theory, and no device
    // run has shown otherwise yet). `btmInjectedThisTarget_` is the per-target latch that
    // enforces "one shot per target"; cleared at NEXT_TARGET alongside the effective-strategy
    // latch so stale state cannot leak between targets.
    bool autoBtmSteer_ = false;
    bool btmInjectedThisTarget_ = false;
    // QoS-Null stimulation (slice-0160, ADR-0159): a sustained 20-frame
    // client->AP QoS Null-Data burst with alternating PWR_MGT, fired once
    // per target between the deauth sub-window and the half-window BTM mark.
    // `autoQosNullStim_` / `manualQosNullStim_` are the operator-set toggles
    // (default off); `qosNullFiredThisTarget_` is the per-target one-shot
    // latch, cleared alongside `btmInjectedThisTarget_` at NEXT_TARGET.
    bool autoQosNullStim_ = false;
    bool manualQosNullStim_ = false;
    bool qosNullFiredThisTarget_ = false;
    // Manual-mode capture anchor for the QoS-Null fire timer. Set at
    // startCapture() for the Manual path; Auto Hunt uses the existing
    // ATTACKING-state elapsed timer.
    uint32_t manualCaptureStartMs_ = 0;
    // Clientless BTM steer (slice-0156): same one-shot frame, different timing anchor.
    // Clientless has no attack window (the solicit loop is bounded by SOLICIT_MAX_ATTEMPTS
    // inside HandshakeCapture), so BTM fires at a fixed delay after capture start instead
    // of at half-window. Same (unverified) honesty gate. `clientlessCaptureStartMs_` is the
    // anchor; `btmInjectedClientless_` is the one-shot latch cleared at startCapture().
    bool clientlessBtmSteer_ = false;
    bool btmInjectedClientless_ = false;
    uint32_t clientlessCaptureStartMs_ = 0;
    static constexpr uint32_t CLIENTLESS_BTM_DELAY_MS = 10000;  // ~first-third of the ~30 s solicit budget
    AutoHuntState autoState_;
    uint32_t autoStateStart_ = 0;
    uint32_t handshakesCaptured_ = 0;
    uint32_t pmkidsCaptured_ = 0;
    uint32_t networksScanned_ = 0;
    // Skipped-candidate counters, split by reason so the operator can read why
    // the hunt is idle vs. almost-done vs. correctly whitelisted vs. being
    // backed-off. The scoring loop + PMF-degrade-off path bump the relevant
    // counter; the status line renders a compact "Skip: Ncap Nwl Nopen Nback"
    // split (zero terms elided).
    uint32_t skippedCaptured_ = 0;   // already-captured (hasHandshake)
    uint32_t skippedWhitelist_ = 0;  // whitelisted BSSID/SSID
    uint32_t skippedOpen_ = 0;       // open auth (nothing to crack)
    uint32_t skippedBackoff_ = 0;    // under per-target backoff
    uint32_t skippedPmf_ = 0;        // PMF-required + Deauth intent + degrade off
    uint32_t skippedOutOfScope_ = 0; // scope pre-gate rejected (slice-0256)

    // slice-0265: per-hunt dedup of SCOPE_REJECTED emissions so an autohunt
    // against 50 out-of-scope APs across 30 scans doesn't produce ~1500 duplicate
    // NDJSON lines. Fixed 64-entry BSSID set (384 B) reset at Auto Hunt start.
    // Overflow (rare: >64 distinct rejected BSSIDs in one hunt) falls back to
    // the pre-slice flood; publishing a one-shot overflow marker is left as a
    // follow-up (LEDGER) if the overflow ever actually bites.
    static constexpr size_t REJECTED_BSSID_CAP = 64;
    uint8_t rejectedBssids_[REJECTED_BSSID_CAP][6] = {};
    size_t rejectedCount_ = 0;
    int currentTargetIndex_ = -1;
    
    // Per-target memory table (ADR-0161). Replaces the pre-0161 attempted-BSSID ring
    // buffer: each slot carries attempts, observed-client hint, last-attempt timestamp
    // and next-eligible threshold, so the engine can retry a target after its
    // exponential-backoff window and the scorer can prefer BSSIDs where a client has
    // been observed. 128 slots x 16 B = 2 KB on the screen instance (vs 768 B before).
    static constexpr uint8_t MAX_TARGET_MEMORY_SLOTS = 128;
    std::array<utils::TargetMemory, MAX_TARGET_MEMORY_SLOTS> targetMemory_{};
    uint8_t targetMemoryCount_ = 0;  // number of occupied slots (saturates at MAX)

    // Handshake list view state. Lightweight per-entry struct (SessionHandshakeEntry,
    // ~45 B) instead of the full CapturedHandshake (~1.4 KB) — the list only needs
    // SSID/BSSID/type flags for display + delete; the actual handshake is already
    // on SD. This is what kept the History view from nearly OOMing mid-capture.
    // The shared model owns selection + scroll window + wrap; drawHandshakeList feeds it the
    // live viewport each frame so the two can't drift (slice-0062).
    ListScrollModel handshakeList_;
    std::vector<SessionHandshakeEntry> sessionHandshakes_;
    std::vector<SessionHandshakeEntry> sessionHandshakeBuffer_;
    int deletionCandidateIndex_ = -1;
    HandshakeScreenState returnState_ = HandshakeScreenState::CAPTURING;
    
    static constexpr int16_t HEADER_HEIGHT = 20;
    static constexpr int16_t FOOTER_HEIGHT = 16;
    static constexpr uint32_t REDRAW_INTERVAL_MS = 100;
    static constexpr int CONFIG_ITEMS = 6;             // Target + Auto Deauth + QoS-Null + Count + Timeout + START (slice-0160)
    static constexpr int CLIENTLESS_CONFIG_ITEMS = 3;  // Target + BTM steer + START (ADR-0138, slice-0156)
    static constexpr int AUTOHUNT_CONFIG_ITEMS = 5;    // Strategy + Degrade on PMF + BTM steer + QoS-Null + START (slice-0155/0160)

    // Auto Hunt timing constants (ms)
    static constexpr uint32_t AUTO_SCAN_TIME = 5000;
    static constexpr uint32_t AUTO_LOCK_TIME = 2000;
    static constexpr uint32_t AUTO_ATTACK_TIME = 30000;
    static constexpr uint32_t AUTO_IDLE_TIME = 10000;
    // QoS-Null sub-window fire point (slice-0160): a quarter of the attack
    // window so deauth has a clean shot first, and the burst completes well
    // before the half-window BTM mark. Manual uses a scaled equivalent.
    static constexpr uint32_t AUTO_QOSNULL_DELAY_MS = AUTO_ATTACK_TIME / 4;
    
    ui::FooterHints footerHints_;
    ui::ConfirmDialog confirmDialog_;  // shared delete-handshake confirm overlay (ADR-0085)
    ui::ConfirmDialog scopeOverrideDialog_;  // slice-0261: Manual-mode out-of-scope prompt (ADR-0258)

    // Autohunt rolling status line (ADR-0164, slice-0165). Buffer holds the most
    // recent engine or screen moment, rendered inline after "Xs remaining". The
    // sink runs on the capture task, so onStatusEmit only touches this struct
    // (no draw, no SD, no mutex). Render() reads it from the UI task at its own
    // cadence; a torn read at worst skips a frame.
    ui::RollingStatus rollingStatus_{};
    uint32_t lastIdleFallbackMs_ = 0;  // for the prio-1 "Waiting for EAPOL M3..." fallback
    void onStatusEmit(const char* msg, uint8_t priority);
};

} // namespace adversary
