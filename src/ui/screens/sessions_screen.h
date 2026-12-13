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
#include "../components/confirm_dialog.h"
#include "../components/text_input_popup.h"
#include "../components/toast_manager.h"
#include "modules/session/session_store.h"
#include "modules/session/sd_session_io.h"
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
        DiscardConfirm,
        ActionsMenu,
    };

    void reloadSessions();
    void openActionsMenu();
    void startWizard();
    void finishWizard();
    void showClockWarn();
    void showDiscardConfirm();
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

    // On-SD backend + store. The IO wrapper is a trivial device-only shim
    // (its native sibling lives in the test suite); keeping both resident
    // on the screen singleton avoids a global and matches captures_screen's
    // own capture-registry access pattern.
#ifdef ESP32
    session::SdSessionIO io_;
#else
    // Native builds do not instantiate the screen; a stub member keeps the
    // header compilable off-device without pulling the SD backend in.
    struct NoopIO : public session::SessionIO {
        size_t listIds(session::SessionId*, size_t) override { return 0; }
        bool readMeta(const session::SessionId&, session::CurrentSession&) override { return false; }
        bool writeMeta(const session::CurrentSession&) override { return false; }
        bool removeSession(const session::SessionId&) override { return true; }
    } io_;
#endif
    session::SessionStore store_;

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

    ListScrollModel scrollModel_;
    ui::FooterHints footerHints_;
    ui::ActionMenu actionsMenu_;
    ui::ConfirmDialog confirmDialog_;
    TextInputPopup nameInput_;
    // Owned sub-screen: the wizard drives it inline during Phase::ScopePicker
    // so the hand-off stays within SessionsScreen (no ScreenManager plumbing).
    ScopeCsvPickerScreen scopePicker_;

    static constexpr int16_t HEADER_HEIGHT = 20;
};

}  // namespace adversary
