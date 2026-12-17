/**
 * @file session_events_pager.cpp
 * @brief Implementation of the pure pager helpers (slice-0271).
 */

#include "modules/session/session_events_pager.h"

#include <cstring>

namespace adversary {
namespace session {

DaySpan planDaySpan(size_t requested_offset,
                    size_t /*requested_limit*/,
                    size_t file_total) {
    DaySpan out{};
    if (requested_offset >= file_total) {
        out.aligned_start = file_total;
        out.next_offset_on_eof = file_total;
        out.eof = true;
        return out;
    }
    out.aligned_start = requested_offset;
    out.next_offset_on_eof = file_total;
    out.eof = false;
    return out;
}

size_t snapForwardToLineStart(const char* buf, size_t len, size_t file_pos) {
    if (file_pos == 0) return 0;
    if (len == 0) return 0;
    const void* nl = std::memchr(buf, '\n', len);
    if (nl == nullptr) return len;
    const char* p = static_cast<const char*>(nl);
    return static_cast<size_t>(p - buf) + 1;
}

size_t lineAlignedEmitEnd(const char* buf, size_t len, size_t budget) {
    if (budget > len) budget = len;
    if (budget == 0) return 0;
    // Walk forward from the start and remember the last \n at or before budget-1.
    size_t last_nl_plus_one = 0;
    for (size_t i = 0; i < budget; ++i) {
        if (buf[i] == '\n') last_nl_plus_one = i + 1;
    }
    return last_nl_plus_one;
}

}  // namespace session
}  // namespace adversary
