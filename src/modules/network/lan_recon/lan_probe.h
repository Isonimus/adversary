/**
 * @file lan_probe.h
 * @brief TCP connect and HTTP banner probes for LAN recon Phase 1b (slice-0178).
 *
 * The orchestrator calls these over an already-joined STA. The banner parser is split out
 * as a pure helper so it is unit-testable on native; the sockets layer lives behind
 * #ifdef ESP32 and is a no-op on native so nothing drags lwIP into the host build.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

/// Timeout for a single probe. Short because we may probe 7 ports per host across /24.
constexpr uint32_t LAN_PROBE_TCP_TIMEOUT_MS = 300;
constexpr uint32_t LAN_PROBE_HTTP_TIMEOUT_MS = 600;

/**
 * Extract a short, human-readable banner from an HTTP response buffer. Preference order:
 *   1. the `Server:` response header value (trimmed, trailing CR/LF stripped),
 *   2. the HTML `<title>` element inner text,
 *   3. none (leave banner empty).
 *
 * @param resp       response bytes as read from the socket (not nul-terminated)
 * @param resp_len   how many bytes are valid in `resp`
 * @param out        destination buffer; will always be nul-terminated on return
 * @param out_len    size of `out` (must be > 0)
 * @return true when a banner was found and written; false when `out` was left empty
 */
bool parseHttpBanner(const char* resp, size_t resp_len, char* out, size_t out_len);

#ifdef ESP32
/**
 * Non-blocking TCP connect to (ip_be, port) with a bounded select() timeout. Closes the
 * socket before returning. ip_be is network-order.
 */
bool netTcpOpen(uint32_t ip_be, uint16_t port, uint32_t timeout_ms);

/**
 * Issue `GET <path> HTTP/1.0` to (ip_be, port), read up to ~256 bytes of response, and
 * fill `banner` via `parseHttpBanner`. Returns true when the request completed and a
 * banner was extracted; false otherwise. `banner` is always nul-terminated.
 */
bool netHttpGet(uint32_t ip_be, uint16_t port, const char* path,
                char* banner, size_t banner_len, uint32_t timeout_ms);
#endif

} // namespace adversary
