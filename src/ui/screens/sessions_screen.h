/**
 * @file sessions_screen.h
 * @brief Sessions list screen + new-session wizard (slice-0247).
 *
 * Root carousel's SESSIONS tile lands here. The screen is the operator's
 * single entry point for the SessionRecorder (ADR-0246): list existing
 * sessions, resume or end the active one, delete a saved one, and run the
 * linear new-session wizard (name -> scope picker -> pseudonymize -> clock
 * warning when the device has no reliable time source this boot).
 *
 * Heap footprint (CLAUDE.md §3.5):
 *   - Fixed array of up to MAX_LISTED_SESSIONS=32 SessionSummary rows
 *     (~3 KB) resident while the screen is visible, cleared on hide().
 *   - One TextInputPopup for the name step and one ConfirmDialog for
 *     delete/discard, both shared sibling components.
 *   - The scope picker's own CSV cache is owned by ScopeCsvPickerScreen.
 */

#pragma once

#include <cstdint>
#include <cstring>

#include "../theme.h"
#include "../components/status_bar.h"
#include "../components/footer_hints.h"
#include "../components/list_scroll_model.h"
#include "../components/scrollable_list.h"
#include "../components/action_menu.h"
#include "../components/action_button.h"
#include "../components/busy_overlay.h"
#include "../components/confirm_dialog.h"
#include "../components/text_input_popup.h"
#include "../components/toast_manager.h"
#include "modules/session/session_store.h"
#include "modules/session/session_manager.h"
#include "screen_interface.h"
#include "scope_csv_picker_screen.h"

namespace adversary {

class SessionsScreen : public IScreen {
public:
    SessionsScreen();
    ~SessionsScreen() override;

    void show() override;
    void hide() override;
    bool isVisible() const override { return visible_; }
    void update() override;
    void render(Canvas& canvas) override;
    void requestRedraw() override { needsRedraw_ = true; }
    bool handleInput(char key) override;
    bool shouldExitToMenu() const override { return shouldExit_; }
    void resetExitFlag() override { shouldExit_ = false; }
    const char* getName() const override { return "Sessions"; }
    ScreenId getId() const override { return ScreenId::SESSIONS; }
    void init() override;

    static constexpr size_t MAX_LISTED_SESSIONS = 32;

private:
    // Wizard state machine. LIST is the resting screen; the wizard states
    // walk linearly from NameInput to Done, with ESC during any step raising
    // DiscardConfirm (UI-copy verb: "Discard" for an unsaved in-progress item).
    enum class Phase : uint8_t {
        List,
        NameInput,
        ScopePicker,
        RedactChoice,
        ClockWarn,
        DeleteConfirm,
        Deleting,        // slice-0272: BusyOverlay up while removeSession runs
        DiscardConfirm,
        ActionsMenu,
        OrphanRecovery,
    };

    void reloadSessions();
    void openActionsMenu();
    void startWizard();
    void finishWizard();
    void showClockWarn();
    void showDiscardConfirm();
    void showDeleteConfirm();
    void showOrphanRecovery();
    void endOrphan();
    void onPickerDone(const char* chosen_path);
    void onNameSubmitted(const char* name);
    void setFooterForPhase();
    void drawList(Canvas& canvas);
    void drawRedactChoice(Canvas& canvas);
    void drawHeader(Canvas& canvas);
    size_t listRowCount() const;

    bool visible_;
    bool shouldExit_;
    bool needsRedraw_;
    Phase phase_;

    // The store is owned by SessionManager (slice-0250) so the scope and REC
    // callbacks and boot rehydration exist before this screen is ever shown.
    session::SessionStore& store() { return session::SessionManager::instance().store(); }

    // Fixed-cap list caches; cleared on hide() per CLAUDE.md §3.5 rule 4.
    session::SessionSummary summaries_[MAX_LISTED_SESSIONS];
    size_t summaryCount_;
    bool hasActive_;  // whether summaries_[0] is the active session

    // Wizard scratch state.
    char wizardName_[session::SESSION_NAME_LEN];
    char wizardScope_[session::SESSION_SCOPE_PATH_LEN];
    bool wizardRedact_;
    // RedactChoice is a two-row ScrollableList (toggle + action button); the
    // model carries the cursor between the toggle row (0) and the Continue
    // ActionButton row (1). Enter on the toggle flips wizardRedact_; Enter on
    // the action row advances the wizard. This replaces the bespoke
    // checkbox-cycle UI with the shared list-plus-action-button pattern.
    ListScrollModel redactScroll_;

    // Which row the ActionsMenu/DeleteConfirm targets.
    session::SessionId targetId_;
    bool targetIsActive_;
    session::SessionId recoveryId_;  // orphan targeted by the OrphanRecovery prompt

    ListScrollModel scrollModel_;
    ui::FooterHints footerHints_;
    ui::ActionMenu actionsMenu_;
    ui::ConfirmDialog confirmDialog_;
    ui::BusyOverlay busyOverlay_;
    TextInputPopup nameInput_;
    // Owned sub-screen: the wizard drives it inline during Phase::ScopePicker
    // so the hand-off stays within SessionsScreen (no ScreenManager plumbing).
    ScopeCsvPickerScreen scopePicker_;

    static constexpr int16_t HEADER_HEIGHT = 20;
};

}  // namespace adversary
