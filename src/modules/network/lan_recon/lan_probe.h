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

/// Timeout for a single probe. Short because we may probe 9 ports per host across /24.
constexpr uint32_t LAN_PROBE_TCP_TIMEOUT_MS = 300;
constexpr uint32_t LAN_PROBE_HTTP_TIMEOUT_MS = 600;
/// UDP probe recv window. Service-shaped request goes out, bounded wait for a real reply.
/// Longer than TCP because mDNS/SSDP responders may rate-limit to ~200 ms.
constexpr uint32_t LAN_PROBE_UDP_TIMEOUT_MS = 500;

/**
 * Build a unicast mDNS PTR query for `_services._dns-sd._udp.local` into `out`.
 * Returns the number of bytes written (always 46), or 0 if `out_len` < 46.
 * `txn_id` is placed in the DNS header transaction id; caller supplies entropy
 * so a captured reply can be matched to the request.
 */
size_t buildMdnsServicesQuery(uint8_t* out, size_t out_len, uint16_t txn_id);

/**
 * Build a unicast SSDP M-SEARCH request into `out` as nul-terminated ASCII.
 * `ip_be` is the target in network order; its dotted form goes into the HOST
 * header. Returns the number of bytes written (not counting the trailing nul),
 * or 0 if `out_len` is too small.
 */
size_t buildSsdpMsearch(char* out, size_t out_len, uint32_t ip_be);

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
 * UDP probe: send `payload` to (ip_be, port), wait up to `timeout_ms` for a reply.
 * Returns true only on a recv of >= 1 byte that is not an ICMP unreachable
 * (lwIP surfaces ICMP unreachable as a `recv()` error on the connected socket).
 * Returns false on timeout, ICMP unreachable, or send failure.
 */
bool netUdpProbe(uint32_t ip_be, uint16_t port,
                 const uint8_t* payload, size_t payload_len,
                 uint32_t timeout_ms);

/**
 * Issue `GET <path> HTTP/1.0` to (ip_be, port), read up to ~256 bytes of response, and
 * fill `banner` via `parseHttpBanner`. Returns true when the request completed and a
 * banner was extracted; false otherwise. `banner` is always nul-terminated.
 */
bool netHttpGet(uint32_t ip_be, uint16_t port, const char* path,
                char* banner, size_t banner_len, uint32_t timeout_ms);
#endif

} // namespace adversary
