/**
 * @file progress_bar.cpp
 * @brief Progress bar component implementation
 */

#include "progress_bar.h"
#include "ui/theme.h"

namespace adversary {
namespace ui {

ProgressBar::ProgressBar()
    : m_progress(0.0f)
    , m_x(0)
    , m_y(0)
    , m_width(100)
    , m_height(10)
    , m_indeterminate(false)
    , m_indeterminateStep(0)
{
    // Default style
    m_style.backgroundColor = theme::BG_SECONDARY();
    m_style.fillColor = theme::ACCENT();
    m_style.borderColor = theme::TEXT_SECONDARY();
    m_style.borderWidth = 1;
    m_style.cornerRadius = 2;
}

void ProgressBar::setProgress(float percent) {
    if (percent < 0.0f) {
        m_progress = 0.0f;
    } else if (percent > 1.0f) {
        m_progress = 1.0f;
    } else {
        m_progress = percent;
    }
}

void ProgressBar::setIndeterminate(bool indeterminate) {
    if (indeterminate != m_indeterminate) {
        m_indeterminateStep = 0;
    }
    m_indeterminate = indeterminate;
}

void ProgressBar::tick() {
    if (!m_indeterminate) return;
    m_indeterminateStep = static_cast<uint8_t>((m_indeterminateStep + 1) % INDETERMINATE_STEPS);
}

void ProgressBar::setBounds(int16_t x, int16_t y, uint16_t width, uint16_t height) {
    m_x = x;
    m_y = y;
    m_width = width;
    m_height = height;
}

void ProgressBar::setStyle(const ProgressBarStyle& style) {
    m_style = style;
}

uint16_t ProgressBar::innerWidth_() const {
    const uint16_t border2 = static_cast<uint16_t>(2 * m_style.borderWidth);
    return (m_width > border2) ? static_cast<uint16_t>(m_width - border2) : 0;
}

uint16_t ProgressBar::getFillWidth() const {
    return static_cast<uint16_t>(innerWidth_() * m_progress);
}

uint16_t ProgressBar::getIndeterminateSegmentWidth() const {
    if (!m_indeterminate) return 0;
    return static_cast<uint16_t>(innerWidth_() * INDETERMINATE_SEGMENT_FRACTION);
}

uint16_t ProgressBar::getIndeterminateSegmentX() const {
    if (!m_indeterminate) return 0;
    const uint16_t inner = innerWidth_();
    const uint16_t seg = getIndeterminateSegmentWidth();
    if (inner <= seg) return 0;
    // Traversal: step 0 places the segment's left edge at 0, step STEPS-1
    // places it so the right edge reaches the inner right. Linear interp.
    const uint16_t travel = static_cast<uint16_t>(inner - seg);
    const uint32_t numer = static_cast<uint32_t>(m_indeterminateStep) * travel;
    return static_cast<uint16_t>(numer / (INDETERMINATE_STEPS - 1));
}

} // namespace ui
} // namespace adversary
