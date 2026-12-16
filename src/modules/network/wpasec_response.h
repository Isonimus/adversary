#pragma once

/**
 * @file wpasec_response.h
 * @brief Pure classifier for the WPA-SEC upload response (slice-0222).
 *
 * The markers below are the ones hcxpcapngtool / the WPA-SEC server actually
 * returns; they are frozen fixtures and must not be reworded without evidence.
 * Mirrors the ADR-0148 pwncrack_response.h pattern: pure, native-testable, no
 * HTTP transport.
 */

#include <cstddef>

namespace adversary {

enum class WpaSecVerdict {
    Duplicate,                // "already in database"
    InvalidNoHandshakes,      // "No valid handshakes" / "0 EAPOL pairs written" / hcxpcapngtool summary with "EAPOL pairs (total)....: 0"
    UploadedNew,              // "Uploaded" / "EAPOL pairs written" / hcxpcapngtool summary with "EAPOL pairs (total)....: N" (N>=1)
    UploadedPmkidOnly,        // "PMKID written to 22000 hash file" (and none of the above)
    UnrecognisedServerError,  // no known marker matched
};

/**
 * Classify a WPA-SEC upload response body.
 *
 * @param body Null-terminated response bytes. Length-checked internally; `len` is
 *             the caller's measured length and lets the function bail cleanly on
 *             truncated input without relying on a stray NUL inside the ring.
 * @param len  Number of valid bytes at `body`.
 *
 * Priority (matches the pre-slice inline code behaviour exactly):
 *   1. Duplicate takes precedence over anything else.
 *   2. InvalidNoHandshakes fails the capture (never uploaded again).
 *   3. UploadedNew covers the `Uploaded` / `EAPOL pairs written` markers.
 *   4. UploadedPmkidOnly covers the PMKID-only accept (so a PMKID-only capture
 *      is not re-uploaded forever).
 *   5. Anything else → UnrecognisedServerError, which keeps the capture as
 *      NOT_UPLOADED for retry on the next sync.
 */
WpaSecVerdict wpaSecClassifyResponse(const char* body, std::size_t len);

} // namespace adversary
