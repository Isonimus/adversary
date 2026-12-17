/**
 * @file sessions_screen.cpp
 * @brief SessionsScreen + new-session wizard implementation.
 *
 * UI-STYLE.md conformance (slice-0247 follow-up):
 *   - FooterHints with per-phase setHints + handleInputWithDispatch; no ad-hoc footer strings.
 *   - theme::LIST_ITEM_HEIGHT for all list rows (sessions list + redact wizard).
 *   - ESC (0x1B) normalised to backtick at the top of handleInput so every back-handler catches it.
 *   - Clock-warning step is a ConfirmDialog (Severity::Warning): same shell as delete/discard.
 *   - Pseudonymize step is a two-row ScrollableList + ActionButton (shared list+action pattern)
 *     rather than a bespoke checkbox interaction.
 *   - ScopeCsvPicker is owned inline and driven as a sub-screen so the wizard reaches it without
 *     cross-screen state plumbing through ScreenManager.
 */

#include "sessions_screen.h"

#include "hal/storage/sd_manager.h"
#include "utils/log.h"
#ifdef ESP32
#include <Arduino.h>
// Forward decl (see main.cpp): forces one full UI frame now. Used during
// long synchronous deletes so the BusyOverlay animates instead of looking
// frozen (slice-0272). Same pattern the rfid_screen uses during RFID
// restore and the server_menu_screen uses while the HTTP server boots.
extern void adversary_ui_render_forced();
#endif

#include <cstdio>
#include <cstring>
#include <ctime>

namespace adversary {

namespace {
// The dim placeholder for a saved-session row whose summary numbers are not
// yet known. Captured as a constant so UI-copy tweaks are a one-line change.
constexpr const char* NEW_SESSION_LABEL = "+ New session";
// Verb table (CLAUDE.md UI-copy section): Delete stored, End active, Discard
// in-progress, Resume active, Open saved (read-only).
constexpr char ACT_RESUME  = 'R';
constexpr char ACT_END     = 'E';
constexpr char ACT_DELETE  = 'D';
constexpr char ACT_OPEN    = 'O';
constexpr char ACT_DISCARD = 'X';

// Pseudonymize wizard step: two selectable rows in a shared ScrollableList.
// Row 0 is the on/off toggle (Enter flips it), row 1 is the Continue action
// button that advances the wizard. Mirrors settings_screen's "ON/OFF" idiom.
constexpr int REDACT_ROW_TOGGLE   = 0;
constexpr int REDACT_ROW_CONTINUE = 1;
constexpr int REDACT_ROW_COUNT    = 2;
}  // namespace

SessionsScreen::SessionsScreen()
    : visible_(false)
    , shouldExit_(false)
    , needsRedraw_(true)
    , phase_(Phase::List)
    , summaryCount_(0)
    , hasActive_(false)
    , wizardRedact_(false)
    , targetIsActive_(false) {
    wizardName_[0] = '\0';
    wizardScope_[0] = '\0';
    std::memset(targetId_.value, 0, sizeof(targetId_.value));
    std::memset(recoveryId_.value, 0, sizeof(recoveryId_.value));
    std::memset(summaries_, 0, sizeof(summaries_));
    redactScroll_.setItemCount(REDACT_ROW_COUNT);
}

SessionsScreen::~SessionsScreen() {}

void SessionsScreen::init() {
    // Scope + REC callbacks live in SessionManager's constructor (slice-0250),
    // armed from boot; nothing to wire here.
}

void SessionsScreen::show() {
    visible_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;
    phase_ = Phase::List;
    reloadSessions();
    setFooterForPhase();
    // One-shot per boot: a multi-orphan or two-in-ten boot routes the operator
    // here to decide; a silent single resume needs no prompt.
    session::SessionManager& manager = session::SessionManager::instance();
    const session::RehydrationOutcome outcome = manager.rehydrationOutcome();
    if (outcome == session::RehydrationOutcome::MultipleOrphans ||
        outcome == session::RehydrationOutcome::TwoInTenBlocked) {
        recoveryId_ = manager.recoveryCandidate();
        manager.clearRehydrationOutcome();
        showOrphanRecovery();
    }
}

void SessionsScreen::hide() {
    visible_ = false;
    // Release resident buffers on exit (Meyers-singleton pattern, CLAUDE.md
    // §3.5 rule 4). summaries_ is a fixed array so zeroing is enough; the
    // ActionMenu and ConfirmDialog store their text in internal fixed
    // buffers that are overwritten on next show.
    std::memset(summaries_, 0, sizeof(summaries_));
    summaryCount_ = 0;
    actionsMenu_.hide();
    confirmDialog_.hide();
    busyOverlay_.hide();
    nameInput_.hide();
    scopePicker_.hide();
}

void SessionsScreen::reloadSessions() {
    summaryCount_ = store().listSessions(summaries_, MAX_LISTED_SESSIONS);
    hasActive_ = (store().currentSession() != nullptr);
    scrollModel_.setItemCount(static_cast<int>(listRowCount()));
    needsRedraw_ = true;
}

size_t SessionsScreen::listRowCount() const {
    // One terminal "New session" row is always present.
    return summaryCount_ + 1;
}

void SessionsScreen::update() {}

void SessionsScreen::setFooterForPhase() {
    // Per-phase hints per UI-STYLE.md. Sub-screens (picker) and modals
    // (ActionMenu, ConfirmDialog, TextInputPopup) draw their own affordances
    // and own all input while visible, so the base-screen footer is only
    // meaningful for List and RedactChoice.
    switch (phase_) {
        case Phase::List:
            footerHints_.setHints({
                {';', "Nav"},
                {'\n', "Select"},
                {'`', "Back"},
            });
            break;
        case Phase::RedactChoice:
            footerHints_.setHints({
                {';', "Nav"},
                {'\n', "Select"},
                {'`', "Discard"},
            });
            break;
        case Phase::Deleting:
            // Sync SD walk, no cancel path (slice-0272). Explicit empty hints
            // so a stray render during the delete does not advertise Back
            // while the handler is blocking in deleteSession().
            footerHints_.setHints({});
            break;
        default:
            // Modal/sub-screen phases: hints from the base screen are not
            // reachable, but keep a sensible set loaded so a stray render
            // still looks right.
            footerHints_.setHints({
                {'`', "Back"},
            });
            break;
    }
}

void SessionsScreen::openActionsMenu() {
    actionsMenu_.clearItems();
    if (targetIsActive_) {
        actionsMenu_.setTitle("Active session");
        actionsMenu_.addItem(ACT_RESUME, "Resume", true);
        actionsMenu_.addItem(ACT_END,    "End",    true);
        actionsMenu_.addItem(ACT_DELETE, "Delete", true);
    } else {
        actionsMenu_.setTitle("Session");
        actionsMenu_.addItem(ACT_OPEN,   "Open (read-only)", true);
        actionsMenu_.addItem(ACT_DELETE, "Delete",           true);
    }
    actionsMenu_.setOnAction([this](char shortcut) {
        switch (shortcut) {
            case ACT_END:
                store().endSession();
                reloadSessions();
                actionsMenu_.hide();
                phase_ = Phase::List;
                setFooterForPhase();
                break;
            case ACT_RESUME:
                // No-op: the "active" row is already resumed by definition in
                // this slice. A real resume path for ended sessions is wired
                // via the saved-row action set.
                actionsMenu_.hide();
                phase_ = Phase::List;
                setFooterForPhase();
                break;
            case ACT_DELETE:
                actionsMenu_.hide();
                showDeleteConfirm();
                break;
            case ACT_OPEN:
                // Read-only detail view is deferred to a follow-up slice; show
                // a toast so operators know the action is wired but not built
                // yet (slice's instructions: don't crash, surface a notice).
                ToastManager::getInstance().show(
                    "Read-only view coming in follow-up slice",
                    ToastType::INFO);
                actionsMenu_.hide();
                phase_ = Phase::List;
                setFooterForPhase();
                break;
        }
        needsRedraw_ = true;
    });
    actionsMenu_.setOnDismiss([this]() {
        phase_ = Phase::List;
        setFooterForPhase();
        needsRedraw_ = true;
    });
    actionsMenu_.show();
    phase_ = Phase::ActionsMenu;
}

void SessionsScreen::showDeleteConfirm() {
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Destructive);
    confirmDialog_.setQuestion("Delete session?");
    confirmDialog_.clearDetails();
    confirmDialog_.addDetail(targetId_.value);
    confirmDialog_.setOnConfirm([this]() {
        // slice-0272: swap the confirm dialog for the BusyOverlay before the
        // SD walk begins, then drive the overlay from the per-file progress
        // callback so it animates while the delete runs. Without this the
        // dialog sits with "Confirm" lit for the full delete and looks frozen.
        confirmDialog_.hide();
        phase_ = Phase::Deleting;
        // Defensive: arm the Deleting-phase footer so if the busy overlay ever
        // yields the footer back, the hints read the right phase (slice-0274).
        setFooterForPhase();
        busyOverlay_.setTitle("Deleting session");
        busyOverlay_.setStatus("...");
        busyOverlay_.show();
        needsRedraw_ = true;
#ifdef ESP32
        adversary_ui_render_forced();  // first visible overlay frame
#endif
        auto onStep = [this](size_t filesRemoved) {
            char line[48];
            // Pluralisation branch: "1 file removed" vs "N files removed"
            // (slice-0273 fix for adversarial bug #6).
            if (filesRemoved == 1) {
                std::snprintf(line, sizeof(line), "1 file removed");
            } else {
                std::snprintf(line, sizeof(line), "%u files removed",
                              static_cast<unsigned>(filesRemoved));
            }
            busyOverlay_.setStatus(line);
            busyOverlay_.tick();
            needsRedraw_ = true;
#ifdef ESP32
            adversary_ui_render_forced();
#endif
        };
        // Fail-loud on partial SD unlink: surface a toast and keep the row
        // in the refreshed list so the operator can retry (slice-0273 fix
        // for adversarial bug #5).
        const bool deleted = store().deleteSession(targetId_, onStep);
        busyOverlay_.hide();
        if (!deleted) {
            ToastManager::getInstance().show("Delete failed", ToastType::ERROR);
        }
        reloadSessions();
        phase_ = Phase::List;
        setFooterForPhase();
        needsRedraw_ = true;
    });
    confirmDialog_.setOnCancel([this]() {
        confirmDialog_.hide();
        phase_ = Phase::List;
        setFooterForPhase();
    });
    confirmDialog_.show();
    phase_ = Phase::DeleteConfirm;
}

void SessionsScreen::endOrphan() {
    const session::CurrentSession* current = store().currentSession();
    const bool isCurrent =
        current && std::strcmp(current->id.value, recoveryId_.value) == 0;
    if (isCurrent) {
        store().endSession();
        return;
    }
    session::CurrentSession orphan{};
    if (store().loadMeta(recoveryId_, orphan)) {
        orphan.state = session::SessionState::Ended;
        orphan.ended_at = std::time(nullptr);
        store().saveMeta(orphan);
    }
}

void SessionsScreen::showOrphanRecovery() {
    // ActionMenu is the shared three-choice modal already used by this screen;
    // ConfirmDialog is strictly yes/no. Discard routes through the standard
    // Delete confirmation so a stray keypress cannot destroy a session.
    actionsMenu_.clearItems();
    actionsMenu_.setTitle("Recover session");
    actionsMenu_.addItem(ACT_RESUME,  "Resume",  true);
    actionsMenu_.addItem(ACT_END,     "End",     true);
    actionsMenu_.addItem(ACT_DISCARD, "Discard", true);
    actionsMenu_.setOnAction([this](char shortcut) {
        actionsMenu_.hide();
        phase_ = Phase::List;
        switch (shortcut) {
            case ACT_RESUME: {
                const session::CurrentSession* current = store().currentSession();
                const bool isCurrent =
                    current && std::strcmp(current->id.value, recoveryId_.value) == 0;
                // Already installed in RAM when it was the multi-orphan pick.
                if (!isCurrent) store().resumeSession(recoveryId_);
                break;
            }
            case ACT_END:
                endOrphan();
                break;
            case ACT_DISCARD:
                targetId_ = recoveryId_;
                showDeleteConfirm();
                break;
        }
        reloadSessions();
        if (phase_ == Phase::List) setFooterForPhase();
        needsRedraw_ = true;
    });
    actionsMenu_.setOnDismiss([this]() {
        // ESC on the recovery prompt treats the orphan as Ended. Otherwise the
        // Active meta stays on disk and blocks createSession until the operator
        // manually ends or deletes it from the list (slice-0250 gap).
        endOrphan();
        phase_ = Phase::List;
        reloadSessions();
        setFooterForPhase();
        needsRedraw_ = true;
    });
    actionsMenu_.show();
    phase_ = Phase::OrphanRecovery;
}

void SessionsScreen::startWizard() {
    // Pre-fill with the session_<timestamp> default; the operator may accept
    // or edit before submitting. 32-char cap matches SessionStore.
    std::time_t now = std::time(nullptr);
    struct tm tmbuf;
#ifdef _WIN32
    gmtime_s(&tmbuf, &now);
#else
    gmtime_r(&now, &tmbuf);
#endif
    // Clamp components so gcc can prove each %0Nd fits in its width;
    // tm_year+1900 as a plain int otherwise trips -Wformat-truncation=.
    const unsigned year = static_cast<unsigned>(tmbuf.tm_year + 1900) % 10000u;
    const unsigned mon  = static_cast<unsigned>(tmbuf.tm_mon + 1) % 100u;
    const unsigned day  = static_cast<unsigned>(tmbuf.tm_mday) % 100u;
    const unsigned hh   = static_cast<unsigned>(tmbuf.tm_hour) % 100u;
    const unsigned mm   = static_cast<unsigned>(tmbuf.tm_min) % 100u;
    const unsigned ss   = static_cast<unsigned>(tmbuf.tm_sec) % 100u;
    std::snprintf(wizardName_, session::SESSION_NAME_LEN,
                  "session_%04u%02u%02u_%02u%02u%02u",
                  year, mon, day, hh, mm, ss);
    wizardScope_[0] = '\0';
    wizardRedact_ = false;
    redactScroll_.setItemCount(REDACT_ROW_COUNT);
    redactScroll_.setSelectedIndex(REDACT_ROW_CONTINUE);  // default on safe "accept"
    nameInput_.show("Session name", wizardName_, false, 32);
    nameInput_.setOnSubmit([this](const char* text) { onNameSubmitted(text); });
    nameInput_.setOnCancel([this]() { showDiscardConfirm(); });
    phase_ = Phase::NameInput;
    setFooterForPhase();
    needsRedraw_ = true;
}

void SessionsScreen::showDiscardConfirm() {
    // "Discard" per the UI-copy verb table: an unsaved wizard aborts, not deletes.
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Warning);
    confirmDialog_.setQuestion("Discard new session?");
    confirmDialog_.clearDetails();
    confirmDialog_.setOnConfirm([this]() {
        confirmDialog_.hide();
        nameInput_.hide();
        scopePicker_.hide();
        phase_ = Phase::List;
        setFooterForPhase();
        needsRedraw_ = true;
    });
    confirmDialog_.setOnCancel([this]() {
        confirmDialog_.hide();
        // Re-enter the step the operator was on when they hit ESC. The name
        // step is the only one that pops the text popup back up; the others
        // simply resume without extra ceremony.
        if (nameInput_.isVisible() == false && phase_ == Phase::DiscardConfirm &&
            wizardScope_[0] == '\0') {
            nameInput_.show("Session name", wizardName_, false, 32);
            phase_ = Phase::NameInput;
        } else {
            phase_ = Phase::RedactChoice;
        }
        setFooterForPhase();
        needsRedraw_ = true;
    });
    confirmDialog_.show();
    phase_ = Phase::DiscardConfirm;
}

void SessionsScreen::onNameSubmitted(const char* name) {
    if (name && name[0]) {
        std::strncpy(wizardName_, name, session::SESSION_NAME_LEN - 1);
        wizardName_[session::SESSION_NAME_LEN - 1] = '\0';
    }
    // Scope-picker step: drive the owned sub-screen inline. Callback writes
    // wizardScope_ and advances the phase to RedactChoice (onPickerDone).
    scopePicker_.setCallback([this](const char* chosen_path) { onPickerDone(chosen_path); });
    scopePicker_.show();
    phase_ = Phase::ScopePicker;
    setFooterForPhase();
    needsRedraw_ = true;
}

void SessionsScreen::showClockWarn() {
    // UI-STYLE.md: use the shared ConfirmDialog for a yes/no modal instead of
    // a bespoke screen. Severity Warning (reversible: operator may cancel out
    // and go set the clock first). On Confirm: create the session with
    // RTC_ONLY. On Cancel: abandon the wizard back to the list.
    confirmDialog_.setSeverity(ui::ConfirmDialog::Severity::Warning);
    confirmDialog_.setQuestion("No reliable time source");
    confirmDialog_.clearDetails();
    confirmDialog_.addDetail("No GPS fix, no prior NTP");
    confirmDialog_.addDetail("Timestamps use RTC only");
    confirmDialog_.setOnConfirm([this]() {
        session::SessionId id{};
        const bool ok = store().createSession(wizardName_, wizardScope_, wizardRedact_,
                                             clock::ClockSource::RTC_ONLY, &id);
        ToastManager::getInstance().show(
            ok ? "Session created" : "Failed to create session",
            ok ? ToastType::SUCCESS : ToastType::WARNING);
        confirmDialog_.hide();
        reloadSessions();
        phase_ = Phase::List;
        setFooterForPhase();
        needsRedraw_ = true;
    });
    confirmDialog_.setOnCancel([this]() {
        confirmDialog_.hide();
        phase_ = Phase::List;
        setFooterForPhase();
        needsRedraw_ = true;
    });
    confirmDialog_.show();
    phase_ = Phase::ClockWarn;
}

void SessionsScreen::finishWizard() {
    const clock::ClockSource src = clock::sourceThisBoot();
    if (src == clock::ClockSource::RTC_ONLY) {
        // Route through the shared ConfirmDialog warning modal.
        showClockWarn();
        return;
    }
    session::SessionId id{};
    const bool ok = store().createSession(wizardName_, wizardScope_,
                                         wizardRedact_, src, &id);
    ToastManager::getInstance().show(
        ok ? "Session created" : "Failed to create session",
        ok ? ToastType::SUCCESS : ToastType::WARNING);
    reloadSessions();
    phase_ = Phase::List;
    setFooterForPhase();
    needsRedraw_ = true;
}

bool SessionsScreen::handleInput(char key) {
    needsRedraw_ = true;
    // UI-STYLE.md: accept both backtick and 0x1B (ESC) as "back", normalised
    // once at the top so every per-phase handler catches ESC.
    if (key == 0x1B) key = '`';

    // Modal/sub-screen phases own input while up.
    switch (phase_) {
        case Phase::NameInput:
            return nameInput_.handleInput(key);
        case Phase::DeleteConfirm:
        case Phase::DiscardConfirm:
        case Phase::ClockWarn:
            return confirmDialog_.handleInput(key);
        case Phase::Deleting:
            // slice-0272: the BusyOverlay has no cancel path (SD unlinks are
            // not safely interruptible mid-walk) and the main task is in the
            // delete call anyway, so key events never reach this handler
            // during an actual delete. The case exists so the enum switch is
            // exhaustive and a stray post-delete key does not fall through
            // to list navigation.
            return true;
        case Phase::ActionsMenu:
        case Phase::OrphanRecovery:
            return actionsMenu_.handleInput(key);
        case Phase::ScopePicker: {
            const bool consumed = scopePicker_.handleInput(key);
            if (scopePicker_.shouldExitToMenu() && phase_ == Phase::ScopePicker) {
                // Picker closed via ESC without selecting: treat as discard
                // of the in-progress wizard.
                scopePicker_.resetExitFlag();
                scopePicker_.hide();
                showDiscardConfirm();
            }
            return consumed;
        }
        case Phase::RedactChoice: {
            // Footer-focus pattern: hints consume ';'/'.'/Enter when focused.
            char footerAction = 0;
            if (footerHints_.handleInputWithDispatch(key, footerAction)) {
                if (footerAction != 0) key = footerAction;
                else return true;
            }
            switch (key) {
                case ';': redactScroll_.moveUp();   return true;
                case '.': redactScroll_.moveDown(); return true;
                case '`': showDiscardConfirm();     return true;
                case '\n':
                case '\r': {
                    const int sel = redactScroll_.selectedIndex();
                    if (sel == REDACT_ROW_TOGGLE) {
                        // ENTER on the toggle row flips the pseudonymize flag,
                        // matching settings_screen's ON/OFF ActionMenu idiom.
                        wizardRedact_ = !wizardRedact_;
                    } else if (sel == REDACT_ROW_CONTINUE) {
                        finishWizard();
                    }
                    return true;
                }
            }
            return false;
        }
        case Phase::List:
            break;
    }

    // List navigation: footer-focus first, then direct keys.
    {
        char footerAction = 0;
        if (footerHints_.handleInputWithDispatch(key, footerAction)) {
            if (footerAction != 0) key = footerAction;
            else return true;
        }
    }
    switch (key) {
        case ';': scrollModel_.moveUp(); return true;
        case '.': scrollModel_.moveDown(); return true;
        case '`': shouldExit_ = true; return true;
        case '\n':
        case '\r': {
            const int sel = scrollModel_.selectedIndex();
            if (sel < 0 || static_cast<size_t>(sel) >= listRowCount()) return true;
            if (static_cast<size_t>(sel) == summaryCount_) {
                // Terminal "+ New session" row.
                startWizard();
                return true;
            }
            targetId_ = summaries_[sel].id;
            targetIsActive_ = hasActive_ && (sel == 0);
            openActionsMenu();
            return true;
        }
    }
    return false;
}

void SessionsScreen::drawHeader(Canvas& canvas) {
#ifdef ESP32
    ui::StatusBar::render(canvas, "SESSIONS", nullptr,
                          theme::BG_SECONDARY(), theme::TEXT_PRIMARY());
#else
    (void)canvas;
#endif
}

void SessionsScreen::drawList(Canvas& canvas) {
#ifdef ESP32
    // Fit a 5th LIST_ITEM_HEIGHT=20 row on a 135 px screen: drop the 2 px gap
    // below the status bar and shave 1 px off the footer allowance (the 5th
    // row's bottom edge lands on the footer's top-background pixel, which is
    // flat BG_SECONDARY and shows no artifact). Without this the math is
    // 135 - 20 - 2 - 16 = 97, which only fits 4 rows.
    const int16_t listTop = HEADER_HEIGHT;
    const int16_t availableHeight = canvas.height() - listTop - ui::FOOTER_HEIGHT + 1;
    canvas.setTextSize(1);
    scrollModel_.setItemCount(static_cast<int>(listRowCount()));
    const size_t terminalIdx = summaryCount_;
    // ScrollableList paints the selection band itself (BG_SELECTED when focused).
    ScrollableList::render(canvas, scrollModel_, 0, listTop, canvas.width(),
        availableHeight, theme::LIST_ITEM_HEIGHT,
        [this, terminalIdx](Canvas& c, int idx, int16_t rowY, bool selected) {
            c.setCursor(theme::PADDING_MD, rowY + 6);
            if (static_cast<size_t>(idx) == terminalIdx) {
                c.setTextColor(selected ? theme::TEXT_PRIMARY() : theme::ACCENT());
                c.print(NEW_SESSION_LABEL);
                return;
            }
            const session::SessionSummary& s = summaries_[idx];
            uint16_t textColor;
            if (s.state == session::SessionState::Active) {
                textColor = theme::WARNING();
            } else {
                textColor = selected ? theme::TEXT_PRIMARY() : theme::TEXT_SECONDARY();
            }
            c.setTextColor(textColor);
            char line[96];
            const long dur = static_cast<long>(
                (s.ended_at ? s.ended_at : s.created_at) - s.created_at);
            std::snprintf(line, sizeof(line), "%s  %lds  %s",
                          s.name[0] ? s.name : s.id.value,
                          dur,
                          s.state == session::SessionState::Active ? "[REC]" : "");
            c.print(line);
        });
#else
    (void)canvas;
#endif
}

void SessionsScreen::drawRedactChoice(Canvas& canvas) {
#ifdef ESP32
    canvas.fillScreen(theme::BG_PRIMARY());
    drawHeader(canvas);
    // Help text above the shared list: explains the knob the operator is
    // about to toggle. The two-line split keeps each line inside the 240 px
    // screen width at size 1 (ADR-0098 keyed footer glyphs sit below).
    int16_t y = HEADER_HEIGHT + 4;
    canvas.setTextColor(theme::TEXT_PRIMARY());
    canvas.setCursor(theme::PADDING_MD, y);
    canvas.print("Pseudonymize on export");
    y += 10;
    canvas.setTextColor(theme::TEXT_SECONDARY());
    canvas.setCursor(theme::PADDING_MD, y);
    canvas.print("Hashes SSIDs/BSSIDs in exports;");
    y += 10;
    canvas.setCursor(theme::PADDING_MD, y);
    canvas.print("on-device data stays raw.");
    y += 10;

    // Shared ScrollableList over two rows: toggle + Continue action button.
    // Row heights follow UI-STYLE.md (theme::LIST_ITEM_HEIGHT). The toggle
    // row shows "Pseudonymize on export: OFF/ON" in the settings_screen
    // idiom; the second row is the ActionButton Continue affordance.
    const int16_t listTop = y + 2;
    const int16_t availableHeight = canvas.height() - listTop - ui::FOOTER_HEIGHT;
    canvas.setTextSize(1);
    redactScroll_.setItemCount(REDACT_ROW_COUNT);
    const bool redact = wizardRedact_;
    ScrollableList::render(canvas, redactScroll_, 0, listTop, canvas.width(),
        availableHeight, theme::LIST_ITEM_HEIGHT,
        [redact](Canvas& c, int idx, int16_t rowY, bool selected) {
            if (idx == REDACT_ROW_TOGGLE) {
                c.setCursor(theme::PADDING_MD, rowY + 6);
                c.setTextColor(selected ? theme::TEXT_PRIMARY() : theme::TEXT_SECONDARY());
                c.print("Pseudonymize on export: ");
                c.setTextColor(selected ? theme::TEXT_PRIMARY()
                                        : (redact ? theme::ACCENT() : theme::TEXT_SECONDARY()));
                c.print(redact ? "ON" : "OFF");
            } else if (idx == REDACT_ROW_CONTINUE) {
                // ActionButton owns both the selected-row band and the
                // ">> LABEL <<" framing (ADR-0087). Render it here instead of
                // painting through ScrollableList's generic band path.
                // Clear the band ScrollableList already painted so the
                // ActionButton's accent-filled band is the only one visible.
                c.fillRect(0, rowY, c.width(), theme::LIST_ITEM_HEIGHT,
                           theme::BG_PRIMARY());
                ui::ActionButton::render(c, rowY, "CONTINUE", selected);
            }
        });
    footerHints_.render(canvas);
#else
    (void)canvas;
#endif
}

void SessionsScreen::render(Canvas& canvas) {
    if (!visible_) return;
#ifdef ESP32
    if (!needsRedraw_) return;
    needsRedraw_ = false;

    // Sub-screens render their own full frame.
    if (phase_ == Phase::ScopePicker) {
        scopePicker_.render(canvas);
        return;
    }
    if (phase_ == Phase::RedactChoice) {
        drawRedactChoice(canvas);
        return;
    }

    canvas.fillScreen(theme::BG_PRIMARY());
    drawHeader(canvas);
    drawList(canvas);
    footerHints_.render(canvas);

    if (nameInput_.isVisible())    nameInput_.render(canvas);
    if (confirmDialog_.isVisible()) confirmDialog_.render(canvas);
    if (actionsMenu_.isVisible())  actionsMenu_.render(canvas);
    if (busyOverlay_.isVisible())  busyOverlay_.render(canvas);
#else
    (void)canvas;
#endif
}

void SessionsScreen::onPickerDone(const char* chosen_path) {
    if (chosen_path) {
        std::strncpy(wizardScope_, chosen_path, session::SESSION_SCOPE_PATH_LEN - 1);
        wizardScope_[session::SESSION_SCOPE_PATH_LEN - 1] = '\0';
    }
    scopePicker_.hide();
    scopePicker_.resetExitFlag();
    phase_ = Phase::RedactChoice;
    redactScroll_.setItemCount(REDACT_ROW_COUNT);
    redactScroll_.setSelectedIndex(REDACT_ROW_CONTINUE);
    setFooterForPhase();
    needsRedraw_ = true;
}

}  // namespace adversary
