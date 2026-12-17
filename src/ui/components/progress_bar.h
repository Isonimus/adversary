#pragma once

/**
 * @file progress_bar.h
 * @brief Reusable progress bar UI component
 */

#include <stdint.h>

namespace adversary {
namespace ui {

/**
 * @brief Progress bar rendering data
 */
struct ProgressBarStyle {
    uint16_t backgroundColor;
    uint16_t fillColor;
    uint16_t borderColor;
    uint8_t borderWidth;
    uint8_t cornerRadius;
};

/**
 * @brief Progress bar component
 *
 * Carries two modes. Determinate: setProgress(0..1) drives getFillWidth().
 * Indeterminate: setIndeterminate(true) + tick() advances a sliding segment
 * so the bar animates without knowing the completion fraction (slice-0272:
 * long synchronous ops that have no bounded total). The caller draws the
 * fill rect at [getIndeterminateSegmentX(), getIndeterminateSegmentWidth())
 * instead of [0, getFillWidth()).
 */
class ProgressBar {
public:
    /// Number of tick() steps for the indeterminate segment to traverse the
    /// bar once. Cadence is caller-driven: BusyOverlay::tick() runs once per
    /// unit of work the host loop completes (e.g. one per SD unlink in the
    /// session-delete walk), not on a fixed timer. 20 steps reads as "in
    /// motion" without feeling jittery across the expected work rates
    /// (slice-0272 §Design; comment corrected in slice-0274 after the
    /// cadence turned out to be event-driven, not 40 ms/tick).
    static constexpr uint8_t INDETERMINATE_STEPS = 20;
    /// Fraction of the inner (border-subtracted) width the moving segment
    /// occupies. 25 % reads as "chunk in motion" without looking like a
    /// filled bar at either endpoint.
    static constexpr float INDETERMINATE_SEGMENT_FRACTION = 0.25f;

    ProgressBar();

    /// Determinate mode. Clamped to [0, 1].
    void setProgress(float percent);
    float getProgress() const { return m_progress; }

    /// Switch mode. Flipping to indeterminate resets the segment position.
    void setIndeterminate(bool indeterminate);
    bool isIndeterminate() const { return m_indeterminate; }

    /// Advance the indeterminate segment one step; wraps at the right edge
    /// back to the left. No-op in determinate mode.
    void tick();

    /// Current step index (0..INDETERMINATE_STEPS-1); public for test.
    uint8_t getIndeterminateStep() const { return m_indeterminateStep; }

    void setBounds(int16_t x, int16_t y, uint16_t width, uint16_t height);

    void setStyle(const ProgressBarStyle& style);
    const ProgressBarStyle& getStyle() const { return m_style; }

    int16_t getX() const { return m_x; }
    int16_t getY() const { return m_y; }
    uint16_t getWidth() const { return m_width; }
    uint16_t getHeight() const { return m_height; }

    /// Determinate fill width in pixels (inner, border-subtracted).
    uint16_t getFillWidth() const;

    /// Indeterminate segment x-offset from the inner (post-border) left edge,
    /// in pixels. Zero in determinate mode.
    uint16_t getIndeterminateSegmentX() const;
    /// Indeterminate segment width in pixels. Zero in determinate mode.
    uint16_t getIndeterminateSegmentWidth() const;

private:
    uint16_t innerWidth_() const;

    float m_progress;
    int16_t m_x;
    int16_t m_y;
    uint16_t m_width;
    uint16_t m_height;
    ProgressBarStyle m_style;
    bool m_indeterminate;
    uint8_t m_indeterminateStep;
};

} // namespace ui
} // namespace adversary
