/**
 * @file scope_csv_picker_screen.h
 * @brief Picker over /adversary/config .csv files (slice-0247).
 *
 * Standalone IScreen-conformant picker for engagement scope CSVs. Lists
 * /adversary/config .csv files newest-first by mtime, with a sentinel
 * "Start with empty scope" row when the directory is empty (ADR-0246
 * decision 3/4). Returns the chosen path (or "") via a std::function
 * callback set before the screen is shown.
 *
 * Heap footprint (CLAUDE.md §3.5): one 16 x 64 = 1 KB table of entries,
 * zeroed on hide(). Not currently invoked by the SessionsScreen wizard
 * (that step runs inline with an empty default scope in v1); the screen
 * exists as the picker of record for the follow-up dashboard scope editor
 * and the handshake Manual Target row.
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <functional>

#include "../theme.h"
#include "../components/status_bar.h"
#include "../components/footer_hints.h"
#include "../components/list_scroll_model.h"
#include "../components/scrollable_list.h"
#include "screen_interface.h"
#include "utils/scope_csv_listing.h"

namespace adversary {

class ScopeCsvPickerScreen : public IScreen {
public:
    using Callback = std::function<void(const char* chosen_path)>;

    ScopeCsvPickerScreen();
    ~ScopeCsvPickerScreen() override;

    void setCallback(Callback cb) { callback_ = std::move(cb); }

    void show() override;
    void hide() override;
    bool isVisible() const override { return visible_; }
    void update() override {}
    void render(Canvas& canvas) override;
    bool handleInput(char key) override;
    bool shouldExitToMenu() const override { return shouldExit_; }
    void resetExitFlag() override { shouldExit_ = false; }
    const char* getName() const override { return "ScopePicker"; }
    ScreenId getId() const override { return ScreenId::MENU; /* not registered in v1 */ }
    void init() override {}

private:
    void loadDirectory();
    void drawHeader(Canvas& canvas);
    void drawList(Canvas& canvas);

    bool visible_;
    bool shouldExit_;
    bool needsRedraw_;
    scope_csv::Entry entries_[scope_csv::MAX_LISTED_CSVS];
    size_t count_;
    ListScrollModel scrollModel_;
    ui::FooterHints footerHints_;
    Callback callback_;

    static constexpr int16_t HEADER_HEIGHT = 20;
};

}  // namespace adversary
