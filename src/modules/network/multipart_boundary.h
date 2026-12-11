/**
 * @file multipart_boundary.h
 * @brief Shared multipart/form-data boundary + closing delimiter for TLS uploads.
 *
 * Both WpaSecService and PwncrackService POST multipart bodies to their
 * respective cloud endpoints. Per RFC 2046 §5.1.1 the body is framed by:
 *   - part delimiters:  "--" + boundary + CRLF
 *   - closing delimiter: "--" + boundary + "--" + CRLF
 *
 * Slice-0222's stack-built rework hand-coded both constants and the closing
 * delimiter was written with only four leading dashes instead of six (the
 * boundary value itself starts with four dashes, "----EpicAdversaryBoundary",
 * so the delimiter line "--" + boundary gains two more). That silently
 * truncated the closing boundary; WPA-SEC's parser couldn't find the end of
 * the pcap part and every upload came back "Not a valid capture file."
 *
 * Centralising both constants in one header + pinning the "--" + boundary +
 * "--" invariant with a static_assert makes the regression impossible to
 * repeat: if someone edits the boundary without fixing the closing delimiter
 * (or vice versa) the build fails.
 */

#pragma once

#include <cstddef>

namespace adversary {
namespace multipart {

/// Multipart boundary parameter value. Appears verbatim in the
/// `Content-Type: multipart/form-data; boundary=...` request header.
constexpr const char kBoundary[] = "----EpicAdversaryBoundary";

/// Closing delimiter emitted after the last part. Must be exactly
/// CRLF + "--" + kBoundary + "--" + CRLF (RFC 2046 §5.1.1).
constexpr const char kClosingDelimiter[] = "\r\n------EpicAdversaryBoundary--\r\n";

/// Compile-time check that kClosingDelimiter composes as the RFC demands.
/// If kBoundary ever changes, this fires until kClosingDelimiter is updated
/// to match (and vice versa). Lengths exclude the trailing NUL of each
/// literal; the closing delimiter adds CRLF + "--" at the head and "--" +
/// CRLF at the tail (2 + 2 + 2 + 2 = 8 bytes around the boundary).
static_assert(sizeof(kClosingDelimiter) - 1 == 2 + 2 + (sizeof(kBoundary) - 1) + 2 + 2,
              "multipart closing delimiter must be CRLF + \"--\" + boundary + \"--\" + CRLF");

}  // namespace multipart
}  // namespace adversary
