/**
 * @file rfid_absence_tracker.h
 * @brief Pure debounce state machine for RFID tag presence loss (slice-0197).
 *
 * The polling loop in RFIDManager::update() drives this with the result of a
 * HALT+WUPA+ReadCardSerial probe at ~1 Hz while no RFID module is busy. The
 * tracker owns only the counter and the latched LOST edge; the caller owns
 * cadence, timing, and event publication. Header-only so native tests include
 * it directly without touching the hal/ build filter.
 */

#pragma once

#include <cstdint>

namespace adversary {

struct AbsenceVerdict {
    bool lostFired;  // true on the presence->absence edge, exactly once per session
};

class RfidAbsenceTracker {
public:
    // Two consecutive misses at the caller's 1 Hz cadence ~= 2 s to LOST.
    static constexpr uint8_t kAbsenceThreshold = 2;

    void reset() {
        m_absentCount = 0;
        m_lost = false;
    }

    void onProbeSuccess(uint32_t /*now*/) {
        m_absentCount = 0;
    }

    AbsenceVerdict onProbeFailed() {
        AbsenceVerdict v{false};
        if (m_lost) return v;
        if (m_absentCount < 255) m_absentCount++;
        if (m_absentCount >= kAbsenceThreshold) {
            m_lost = true;
            v.lostFired = true;
        }
        return v;
    }

    bool isLost() const { return m_lost; }
    uint8_t absentCount() const { return m_absentCount; }

private:
    uint8_t m_absentCount = 0;
    bool    m_lost        = false;
};

} // namespace adversary
