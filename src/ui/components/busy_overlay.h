/**
 * @file busy_overlay.h
 * @brief Centered "working..." modal with an indeterminate progress bar.
 *
 * The companion to ConfirmDialog for long synchronous destructive actions
 * (slice-0272). A screen swaps the dialog for this overlay the moment the
 * operator confirms, so they see "something is happening" rather than a
 * frozen Y/N prompt. Header-only to match the other popup siblings
 * (confirm_dialog.h, text_input_popup.h): the layout is host-testable by
 * include alone and render() is a template instantiated only against the
 * device sprite.
 *
 * Heap footprint: title + status char-array buffers on the instance
 * (~96 B), plus the owned ProgressBar (~24 B). No dynamic allocation
 * (CLAUDE.md §3.5).
 */

#ifndef ADVERSARY_BUSY_OVERLAY_H
#define ADVERSARY_BUSY_OVERLAY_H

#include <cstdint>
#include <cstring>

#include "ui/components/progress_bar.h"
#include "ui/theme.h"

namespace adversary {
namespace ui {

class BusyOverlay {
public:
    BusyOverlay() : visible_(false) {
        title_[0] = '\0';
        status_[0] = '\0';
        bar_.setIndeterminate(true);
    }

    void setTitle(const char* title)   { copyText(title_,  title,  TITLE_MAX); }
    void setStatus(const char* status) { copyText(status_, status, STATUS_MAX); }

    void show() {
        visible_ = true;
        // Start the segment at the left edge on every show so the first
        // visible frame of a new busy-window begins cleanly.
        resetIndeterminate();
    }
    /// Restart the sliding segment at the left edge. show() calls this
    /// implicitly; callers that want a title refresh without restarting the
    /// animation use setTitle() instead (slice-0274).
    void resetIndeterminate() {
        bar_.setIndeterminate(false);
        bar_.setIndeterminate(true);
    }
    void hide() { visible_ = false; }
    bool isVisible() const { return visible_; }

    /// Advance the bar one frame. The caller invokes this between the
    /// units of work that keep the UI task busy (slice-0272 §Design:
    /// cooperative yield discipline). No-op while hidden.
    void tick() { if (visible_) bar_.tick(); }

    /// Accessors for test. The host-testable layout invariants read these
    /// rather than snooping the private state.
    const char* title() const  { return title_; }
    const char* status() const { return status_; }
    const ProgressBar& bar() const { return bar_; }

    template <typename Canvas>
    void render(Canvas& canvas);

private:
    static constexpr size_t TITLE_MAX  = 32;
    static constexpr size_t STATUS_MAX = 48;

    static void copyText(char* dst, const char* src, size_t cap) {
        if (!src) { dst[0] = '\0'; return; }
        std::strncpy(dst, src, cap - 1);
        dst[cap - 1] = '\0';
    }

    template <typename Canvas>
    static void drawCentered(Canvas& canvas, const char* text, int16_t boxX,
                             int16_t boxWidth, int16_t y) {
        const int16_t textWidth =
            static_cast<int16_t>(std::strlen(text)) * theme::FONT_CELL_WIDTH;
        canvas.setCursor(boxX + (boxWidth - textWidth) / 2, y);
        canvas.print(text);
    }

    char title_[TITLE_MAX];
    char status_[STATUS_MAX];
    ProgressBar bar_;
    bool visible_;

    // Layout constants (shared shell with ConfirmDialog).
    static constexpr int16_t SCREEN_MARGIN  = 20;
    static constexpr int16_t MENU_PADDING   = 10;
    static constexpr int16_t LINE_HEIGHT    = 14;
    static constexpr int16_t BAR_TOP_GAP    = 8;
    static constexpr int16_t BAR_HEIGHT     = 10;
    static constexpr int16_t BORDER_RADIUS  = 4;
};

// ==================== Template Implementation ====================

template <typename Canvas>
void BusyOverlay::render(Canvas& canvas) {
    if (!visible_) return;

    const int16_t screenWidth  = canvas.width();
    const int16_t screenHeight = canvas.height();
    const int16_t menuWidth    = screenWidth - SCREEN_MARGIN * 2;

    // Content: title line + status line + the indeterminate bar band.
    const int16_t menuHeight = static_cast<int16_t>(
        2 * LINE_HEIGHT + BAR_TOP_GAP + BAR_HEIGHT + MENU_PADDING * 2);

    const int16_t menuX = (screenWidth - menuWidth) / 2;
    const int16_t menuY = (screenHeight - menuHeight) / 2;

    // Modal shell: same look as ConfirmDialog so the transition from
    // Y/N-confirm to busy feels like one component, not two.
    canvas.fillRect(0, 0, screenWidth, screenHeight, theme::BG_PRIMARY());
    canvas.fillRoundRect(menuX, menuY, menuWidth, menuHeight, BORDER_RADIUS,
                         theme::BG_SECONDARY());
    canvas.drawRoundRect(menuX, menuY, menuWidth, menuHeight, BORDER_RADIUS,
                         theme::ACCENT());

    canvas.setTextSize(1);
    int16_t y = menuY + MENU_PADDING;

    canvas.setTextColor(theme::WARNING());
    drawCentered(canvas, title_, menuX, menuWidth, y);
    y += LINE_HEIGHT;

    canvas.setTextColor(theme::TEXT_PRIMARY());
    drawCentered(canvas, status_, menuX, menuWidth, y);
    y += LINE_HEIGHT + BAR_TOP_GAP;

    // Indeterminate bar. The ProgressBar carries the segment position; we
    // draw the frame + the moving segment here with the component's fill
    // colour, so the ProgressBar stays rendering-free (slice-0272 §Design).
    const int16_t barX = menuX + MENU_PADDING;
    const int16_t barWidth =
        static_cast<int16_t>(menuWidth - 2 * MENU_PADDING);
    bar_.setBounds(barX, y, static_cast<uint16_t>(barWidth),
                   static_cast<uint16_t>(BAR_HEIGHT));

    const ProgressBarStyle& style = bar_.getStyle();
    canvas.fillRect(barX, y, barWidth, BAR_HEIGHT, style.backgroundColor);
    canvas.drawRect(barX, y, barWidth, BAR_HEIGHT, style.borderColor);

    const int16_t segX = static_cast<int16_t>(bar_.getIndeterminateSegmentX());
    const int16_t segW = static_cast<int16_t>(bar_.getIndeterminateSegmentWidth());
    if (segW > 0) {
        canvas.fillRect(barX + style.borderWidth + segX,
                        y + style.borderWidth,
                        segW,
                        BAR_HEIGHT - 2 * style.borderWidth,
                        style.fillColor);
    }
}

}  // namespace ui
}  // namespace adversary

#endif  // ADVERSARY_BUSY_OVERLAY_H
