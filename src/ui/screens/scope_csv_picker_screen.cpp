/**
 * @file scope_csv_picker_screen.cpp
 * @brief ScopeCsvPickerScreen implementation.
 */

#include "scope_csv_picker_screen.h"

#include "config/config.h"

#ifdef ESP32
#include <Arduino.h>
#include <FS.h>
#include <SD.h>
#endif

#include <cstdio>
#include <cstring>

namespace adversary {

namespace {
constexpr const char* EMPTY_SCOPE_LABEL = "Start with empty scope";
constexpr const char* NO_FILES_LABEL = "no scope files on SD";
}  // namespace

ScopeCsvPickerScreen::ScopeCsvPickerScreen()
    : visible_(false)
    , shouldExit_(false)
    , needsRedraw_(true)
    , count_(0) {
    std::memset(entries_, 0, sizeof(entries_));
}

ScopeCsvPickerScreen::~ScopeCsvPickerScreen() {}

void ScopeCsvPickerScreen::loadDirectory() {
    count_ = 0;
#ifdef ESP32
    if (!SD.exists(config::SD_CONFIG_PATH)) return;
    File dir = SD.open(config::SD_CONFIG_PATH);
    if (!dir) return;
    File entry = dir.openNextFile();
    while (entry && count_ < scope_csv::MAX_LISTED_CSVS) {
        if (!entry.isDirectory()) {
            const char* name = entry.name();
            // Keep *.csv only; comparison is case-insensitive on the
            // extension to match the SD driver's own behaviour.
            const size_t nlen = std::strlen(name);
            if (nlen > 4 &&
                (strcasecmp(name + nlen - 4, ".csv") == 0)) {
                std::snprintf(entries_[count_].name, scope_csv::SCOPE_NAME_LEN,
                              "%s", name);
                entries_[count_].mtime = static_cast<time_t>(entry.getLastWrite());
                ++count_;
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    if (entry) entry.close();
    dir.close();
    scope_csv::sortByMtimeDesc(entries_, count_);
#endif
}

void ScopeCsvPickerScreen::show() {
    visible_ = true;
    shouldExit_ = false;
    needsRedraw_ = true;
    loadDirectory();
    // One row per CSV plus the always-present "empty scope" sentinel.
    scrollModel_.setItemCount(static_cast<int>(count_) + 1);
    // ADR-0098 verbs: `;` is the bidirectional vertical-nav handle ("Nav"),
    // ENTER is the generic activation verb ("Select"), ESC is "Back".
    footerHints_.setHints({{';', "Nav"}, {'\n', "Select"}, {'`', "Back"}});
}

void ScopeCsvPickerScreen::hide() {
    visible_ = false;
    // Release the fixed table on exit per CLAUDE.md §3.5 rule 4.
    std::memset(entries_, 0, sizeof(entries_));
    count_ = 0;
}

bool ScopeCsvPickerScreen::handleInput(char key) {
    needsRedraw_ = true;
    // UI-STYLE.md: accept both backtick and 0x1B (ESC) as "back".
    if (key == 0x1B) key = '`';
    // Footer-focus pattern: hints consume ';'/'.'/Enter when focused.
    char footerAction = 0;
    if (footerHints_.handleInputWithDispatch(key, footerAction)) {
        if (footerAction != 0) key = footerAction;
        else return true;
    }
    switch (key) {
        case ';': scrollModel_.moveUp();   return true;
        case '.': scrollModel_.moveDown(); return true;
        case '`': shouldExit_ = true;      return true;
        case '\n':
        case '\r': {
            const int sel = scrollModel_.selectedIndex();
            if (sel < 0) return true;
            if (static_cast<size_t>(sel) >= count_) {
                // Sentinel row: empty scope.
                if (callback_) callback_("");
            } else {
                char path[scope_csv::SCOPE_NAME_LEN + 32];
                std::snprintf(path, sizeof(path), "%s/%s",
                              config::SD_CONFIG_PATH, entries_[sel].name);
                if (callback_) callback_(path);
            }
            shouldExit_ = true;
            return true;
        }
    }
    return false;
}

void ScopeCsvPickerScreen::drawHeader(Canvas& canvas) {
#ifdef ESP32
    ui::StatusBar::render(canvas, "SCOPE", nullptr,
                          theme::BG_SECONDARY(), theme::TEXT_PRIMARY());
#else
    (void)canvas;
#endif
}

void ScopeCsvPickerScreen::drawList(Canvas& canvas) {
#ifdef ESP32
    const int16_t listTop = HEADER_HEIGHT + 2;
    int16_t topOffset = 0;
    canvas.setTextSize(1);
    const size_t sentinelIdx = count_;
    if (count_ == 0) {
        // One-line "no scope files on SD" note above the sentinel row (ADR-0246).
        canvas.setTextColor(theme::TEXT_SECONDARY());
        canvas.setCursor(theme::PADDING_MD, listTop + 4);
        canvas.print(NO_FILES_LABEL);
        topOffset = 16;
    }
    const int16_t availableHeight = canvas.height() - listTop - topOffset - ui::FOOTER_HEIGHT;
    // ScrollableList paints the selected-row BG_SELECTED band itself; the row
    // callback draws content only (per slice-0063). UI-STYLE.md: TEXT_PRIMARY on
    // the selected row, TEXT_SECONDARY on unselected; ACCENT for the sentinel.
    ScrollableList::render(canvas, scrollModel_, 0, listTop + topOffset,
        canvas.width(), availableHeight, theme::LIST_ITEM_HEIGHT,
        [this, sentinelIdx](Canvas& c, int idx, int16_t rowY, bool selected) {
            c.setCursor(theme::PADDING_MD, rowY + 6);
            if (static_cast<size_t>(idx) == sentinelIdx) {
                c.setTextColor(selected ? theme::TEXT_PRIMARY() : theme::ACCENT());
                c.print(EMPTY_SCOPE_LABEL);
            } else {
                c.setTextColor(selected ? theme::TEXT_PRIMARY() : theme::TEXT_SECONDARY());
                c.print(entries_[idx].name);
            }
        });
#else
    (void)canvas;
#endif
}

void ScopeCsvPickerScreen::render(Canvas& canvas) {
    if (!visible_) return;
#ifdef ESP32
    if (!needsRedraw_) return;
    needsRedraw_ = false;
    canvas.fillScreen(theme::BG_PRIMARY());
    drawHeader(canvas);
    drawList(canvas);
    footerHints_.render(canvas);
#else
    (void)canvas;
#endif
}

}  // namespace adversary
