/**
 * @file lan_probe.h
 * @brief TCP connect and HTTP banner probes for LAN recon Phase 1b (slice-0178).
 *
 * The orchestrator calls these over an already-joined STA. The banner parser is split out
 * as a pure helper so it is unit-testable on native; the sockets layer lives behind
 * #ifdef ESP32 and is a no-op on native so nothing drags lwIP into the host build.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace adversary {

/// Timeout for a single probe. Short because we may probe 9 ports per host across /24.
constexpr uint32_t LAN_PROBE_TCP_TIMEOUT_MS = 300;
constexpr uint32_t LAN_PROBE_HTTP_TIMEOUT_MS = 600;
/// Overall wall-time cap on `netHttpGetBody`'s connect-plus-drain. A hostile peer
/// that trickles one byte per select() satisfies the per-iteration timeout
/// indefinitely; this cap bounds the whole call so stop()'s cancel budget is
/// never outrun by a slow-drip response (slice-0201, release-blocker A3).
constexpr uint32_t LAN_HTTP_TOTAL_CAP_MS = 1000;
/// Per-iteration recv budget during HTTP drain. Short so cancel latency is
/// bounded; the outer cap above limits how many iterations can run.
constexpr uint32_t LAN_HTTP_RECV_SLICE_MS = 100;

/**
 * Per-iteration recv budget for the HTTP drain loop. Pure, host-testable.
 * Returns 0 when the loop must exit (cancel asserted or overall cap
 * exhausted); otherwise returns `min(LAN_HTTP_RECV_SLICE_MS, cap_ms - elapsed_ms)`.
 */
inline uint32_t nextHttpRecvBudgetMs(uint32_t elapsed_ms, uint32_t cap_ms,
                                     bool cancelled) {
    if (cancelled) return 0;
    if (elapsed_ms >= cap_ms) return 0;
    const uint32_t remaining = cap_ms - elapsed_ms;
    return remaining < LAN_HTTP_RECV_SLICE_MS ? remaining : LAN_HTTP_RECV_SLICE_MS;
}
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
 * Build an NBNS NBSTAT node-status query (RFC 1001/1002) for the wildcard name "*"
 * into `out`. Exactly 50 bytes: 12-byte DNS-shaped header + 34-byte first-level
 * encoded name ("CKAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" + 0x20 length prefix + 0x00
 * terminator) + 4-byte QTYPE/QCLASS (0x0021 NBSTAT / 0x0001 IN). `txn_id`
 * occupies bytes 0..1 so the caller can match a reply back. Returns 50 on
 * success, 0 if `out_len` < 50. (slice-0187)
 */
size_t buildNbnsNodeStatusQuery(uint8_t* out, size_t out_len, uint16_t txn_id);

/**
 * Parse an NBSTAT node-status response and copy the host's NetBIOS computer
 * name into `out`. The computer name is the first name record in RDATA whose
 * suffix (1-byte TYPE field inside the NAME+TYPE+FLAGS triple) is 0x00 AND
 * whose group bit (FLAGS bit 15 on the wire, i.e. the top bit of the first
 * FLAGS byte) is clear. Trailing spaces are trimmed; control bytes are
 * rejected. Returns true when such a name was found and copied; false on
 * truncation, a non-NBSTAT answer RR, or no qualifying entry. `out` is
 * always nul-terminated on return. (slice-0187)
 */
bool parseNbnsComputerName(const uint8_t* dgram, size_t n,
                           char* out, size_t out_len);

/**
 * Walk SSDP M-SEARCH response headers and copy the `LOCATION:` value into
 * `out_url` (nul-terminated, trimmed of surrounding whitespace and the
 * trailing CRLF). Case-insensitive header match. Returns true when a
 * LOCATION was found and written; false when it was absent or the buffer
 * was too small. `out_url` is always nul-terminated on return.
 */
bool parseSsdpLocation(const char* resp, size_t resp_len,
                       char* out_url, size_t out_url_len);

/**
 * Extract the inner text of the first `<friendlyName>...</friendlyName>`
 * element from a UPnP device-description XML document into `out_name`,
 * trimmed of leading/trailing whitespace. Case-insensitive match on the
 * element name. Returns true when the element was found and copied; false
 * when it was absent or the document was malformed. On success `out_name`
 * is nul-terminated; on failure `out_name` is left untouched so a prior
 * harvested name (mDNS, typically) survives an SSDP XML miss
 * (slice-0203 / release-blocker A5).
 */
bool parseUpnpFriendlyName(const char* xml, size_t xml_len,
                           char* out_name, size_t out_name_len);

/**
 * Decode an mDNS response datagram and copy the first service-instance label
 * found into `out`. Scans the Answer, Authority, and Additional sections for
 * PTR records (TYPE 12); for each PTR, parses the RDATA as a DNS name and
 * takes the first label that does NOT start with '_' (underscore-prefixed
 * labels are service-type names like `_airplay._tcp.local`, not instance
 * names). Handles RFC 1035 label compression (pointer following, with a
 * cap of 8 hops) and rejects pointer loops, out-of-range offsets, and
 * length bytes > 63 that are not compression pointers. Non-printable 7-bit
 * ASCII bytes are dropped from the output. Returns true on success; false
 * when no suitable instance label was present or the datagram was
 * malformed. `out` is always nul-terminated on return.
 */
bool parseMdnsInstanceName(const uint8_t* dgram, size_t n,
                           char* out, size_t out_len);

/**
 * Parse a bare `http://A.B.C.D[:port]/path` URL into its IPv4 (network
 * order), port (default 80 when absent), and path components. Non-dotted
 * hosts (DNS names) are rejected since the caller does not have a DNS
 * resolver at this layer. Returns true on success; `out_path` is at least
 * "/" when no path was given. `out_path` is always nul-terminated.
 */
bool parseHttpUrl(const char* url, uint32_t* out_ip_be, uint16_t* out_port,
                  char* out_path, size_t out_path_len);

/**
 * Decide whether to follow an SSDP `LOCATION:` URL into an HTTP GET, given
 * the IP we actually probed. Guards against SSRF (slice-0200, release
 * blocker A2): a hostile SSDP responder on a shared LAN could point the
 * LOCATION at any dotted-quad to make the device fire an authenticated
 * GET on its behalf. The guard is two-fold:
 *   1. The URL's host must equal `target_ip_be` (we only trust a reply
 *      from the same IP we chose to probe to point at itself).
 *   2. The port must be in the UPnP allow-list: 80, 8080, 1900, 5000, or
 *      the IANA dynamic range (>= 49152, RFC 6335).
 * Returns `SsdpFollowupDecision::OK` with `out_*` populated when the
 * caller should proceed with `netHttpGetBody`; otherwise one of
 * `CROSS_HOST`, `BAD_URL`, `BAD_PORT` and the caller logs + skips.
 * Pure function, host-testable, no lwIP.
 */
enum class SsdpFollowupDecision : uint8_t {
    OK,
    BAD_URL,
    CROSS_HOST,
    BAD_PORT,
};

SsdpFollowupDecision decideSsdpHttpFollowup(const char* url,
                                            uint32_t target_ip_be,
                                            uint32_t* out_ip_be,
                                            uint16_t* out_port,
                                            char* out_path,
                                            size_t out_path_len);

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

/**
 * Sanitize a peer-supplied display string. Drops bytes outside
 * `[0x20, 0x7e]`. When `decode_xml_entities` is true, decodes the five
 * XML predefined entities (`&amp;`, `&lt;`, `&gt;`, `&quot;`, `&apos;`)
 * and numeric character references (`&#NN;`, `&#xHH;`) that resolve
 * inside `[0x20, 0x7e]`; non-printable numeric references stay as the
 * literal `&#NN;` form so a hostile XML cannot inject control bytes via
 * an entity. Trims leading and trailing ASCII whitespace. Writes a
 * nul-terminated string into `out`. Returns the number of bytes written
 * (not counting nul); 0 when nothing survived sanitization.
 * slice-0204 / release-blocker A7.
 */
size_t sanitizeDisplayText(const char* src, size_t src_len,
                           char* out, size_t out_len,
                           bool decode_xml_entities);

/**
 * Decide whether `probeHostAt`'s commit block should overwrite `host.name`.
 * First-wins across probes: the first probe to yield a non-empty name sticks.
 * Combined with the intra-probe SSDP > mDNS > NBNS harvest ordering, this
 * keeps the highest-pedigree name across scopes (slice-0202, release-blocker
 * A4). `local_name` may be null.
 */
inline bool shouldCommitProbeName(const char* local_name,
                                  const char* prior_name) {
    if (!local_name || local_name[0] == '\0') return false;
    if (prior_name && prior_name[0] != '\0') return false;
    return true;
}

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
 * Like @ref netUdpProbe but copies the first received datagram into
 * `reply_buf`. Returns the number of reply bytes captured (0..reply_len)
 * on a real reply, or 0 on timeout / ICMP unreachable / send failure.
 * `reply_buf` is NOT nul-terminated: the caller does it when needed.
 */
size_t netUdpProbeCapture(uint32_t ip_be, uint16_t port,
                          const uint8_t* payload, size_t payload_len,
                          uint8_t* reply_buf, size_t reply_len,
                          uint32_t timeout_ms);

/**
 * Issue `GET <path> HTTP/1.0` to (ip_be, port), read up to ~256 bytes of response, and
 * fill `banner` via `parseHttpBanner`. Returns true when the request completed and a
 * banner was extracted; false otherwise. `banner` is always nul-terminated.
 */
bool netHttpGet(uint32_t ip_be, uint16_t port, const char* path,
                char* banner, size_t banner_len, uint32_t timeout_ms);

/**
 * Like @ref netHttpGet but returns the raw response body bytes (skipping
 * the status and header block) into `out`. Used for the SSDP friendly-name
 * follow-up, where the caller needs the UPnP XML, not a parsed banner.
 * Returns the number of bytes written (0..out_len), or 0 on connect
 * failure / timeout / malformed response.
 */
size_t netHttpGetBody(uint32_t ip_be, uint16_t port, const char* path,
                      char* out, size_t out_len, uint32_t connect_timeout_ms,
                      const std::atomic<bool>* cancel_flag = nullptr);
#endif

} // namespace adversary
