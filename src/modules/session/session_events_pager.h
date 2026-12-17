/**
 * @file session_events_pager.h
 * @brief Pure pager arithmetic for the /api/sessions/<id>/events route
 *        (ADR-0270 decision 3, slice-0271).
 *
 * The streaming handler reads one day's NDJSON file from a byte offset and
 * emits whole lines until it crosses a limit; the offset-to-plan arithmetic
 * here is the part of that work that does not touch SD, so it is testable
 * without the Arduino filesystem.
 *
 * `planDaySpan` answers: given the client's requested offset and the file's
 * total size, is this an EOF (204) or do we have bytes to send, and where
 * does the response's next-offset land before any newline snap? The
 * newline snap itself runs in the handler over the bytes it reads from SD;
 * keeping it there keeps this helper arithmetic-only.
 */

#pragma once

#include <cstddef>

namespace adversary {
namespace session {

struct DaySpan {
    // Byte position the response body should begin reading from before any
    // forward scan to a newline boundary. Equal to `requested_offset` clamped
    // to `file_total`.
    size_t aligned_start;

    // Value for the `X-Session-Day-Next-Offset` header when `eof` is true.
    // Equal to `file_total`. Undefined when `eof` is false (the handler fills
    // it after the newline scan).
    size_t next_offset_on_eof;

    // True when the response should be 204 No Content: the requested offset
    // is at or past file_total.
    bool eof;
};

/// Pure. Reports whether a request is EOF and where reading starts.
/// `requested_limit` is carried only so the caller can size its read buffer;
/// it does not influence the plan.
DaySpan planDaySpan(size_t requested_offset,
                    size_t requested_limit,
                    size_t file_total);

/// Pure. Given a buffer of `len` bytes read from a file starting at
/// `file_pos`, return the index within `buf` where the first NDJSON line
/// begins, assuming `file_pos` may land mid-line. If `file_pos == 0` the
/// start is 0 (the file begins at a line). Otherwise the function returns
/// the index after the first `\n` in `buf`, or `len` if no `\n` is present
/// (the caller then advances its read window and asks again).
size_t snapForwardToLineStart(const char* buf, size_t len, size_t file_pos);

/// Pure. Given a buffer and a budget, return the index one past the last
/// `\n` at or before `budget`, i.e. the largest line-aligned emit size that
/// fits in `budget`. Returns 0 if no `\n` is present within `[0, budget)`.
/// `budget` is clamped to `len`.
size_t lineAlignedEmitEnd(const char* buf, size_t len, size_t budget);

}  // namespace session
}  // namespace adversary
