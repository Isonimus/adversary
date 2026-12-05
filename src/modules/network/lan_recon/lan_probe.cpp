/**
 * @file lan_probe.cpp
 * @brief LAN recon probes: pure banner parser + device-only socket helpers (slice-0178).
 */

#include "lan_probe.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#ifdef ESP32
#include <Arduino.h>  // millis()
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <fcntl.h>
#endif

namespace adversary {

namespace {

bool ciStartsWith(const char* hay, size_t hay_len, const char* needle) {
    size_t n = strlen(needle);
    if (hay_len < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = static_cast<char>(tolower(static_cast<unsigned char>(hay[i])));
        char b = static_cast<char>(tolower(static_cast<unsigned char>(needle[i])));
        if (a != b) return false;
    }
    return true;
}

void copyTrimmed(const char* src, size_t src_len, char* out, size_t out_len) {
    // Skip leading whitespace.
    size_t start = 0;
    while (start < src_len && (src[start] == ' ' || src[start] == '\t')) ++start;
    // Stop at CR or LF.
    size_t end = start;
    while (end < src_len && src[end] != '\r' && src[end] != '\n') ++end;
    // Trim trailing whitespace.
    while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\t')) --end;
    size_t n = end - start;
    if (n > out_len - 1) n = out_len - 1;
    memcpy(out, src + start, n);
    out[n] = '\0';
}

} // namespace

namespace {

// slice-0204: parse one XML entity starting at src[pos] (which is '&').
// On success, writes the decoded ASCII byte to *out_byte, sets *consumed
// to the number of src bytes the entity occupied (including the ';'),
// and returns true. On any failure (unknown name, missing ';', numeric
// reference outside printable ASCII) returns false and does not touch
// out_byte/consumed.
bool decodeOneXmlEntity(const char* src, size_t src_len, size_t pos,
                        char* out_byte, size_t* consumed) {
    if (pos >= src_len || src[pos] != '&') return false;
    // Named entities.
    struct Named { const char* text; size_t len; char value; };
    static constexpr Named kNamed[] = {
        { "&amp;",  5, '&' },
        { "&lt;",   4, '<' },
        { "&gt;",   4, '>' },
        { "&quot;", 6, '"' },
        { "&apos;", 6, '\'' },
    };
    for (const Named& n : kNamed) {
        if (pos + n.len <= src_len &&
            memcmp(src + pos, n.text, n.len) == 0) {
            *out_byte = n.value;
            *consumed = n.len;
            return true;
        }
    }
    // Numeric reference `&#...;` or `&#x...;`.
    if (pos + 3 >= src_len || src[pos + 1] != '#') return false;
    size_t i = pos + 2;
    bool hex = false;
    if (i < src_len && (src[i] == 'x' || src[i] == 'X')) {
        hex = true;
        ++i;
    }
    unsigned value = 0;
    size_t digits = 0;
    while (i < src_len && src[i] != ';') {
        char c = src[i];
        unsigned d = 0;
        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
        else if (hex && c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
        else return false;
        value = (hex ? (value * 16) : (value * 10)) + d;
        if (value > 0xffu) return false;  // fits in a byte at most
        ++i;
        ++digits;
    }
    if (digits == 0 || i >= src_len || src[i] != ';') return false;
    if (value < 0x20 || value > 0x7e) return false;  // printable ASCII only
    *out_byte = static_cast<char>(value);
    *consumed = (i + 1) - pos;  // include the terminating ';'
    return true;
}

} // namespace

size_t sanitizeDisplayText(const char* src, size_t src_len,
                           char* out, size_t out_len,
                           bool decode_xml_entities) {
    if (!out || out_len == 0) return 0;
    out[0] = '\0';
    if (!src || src_len == 0) return 0;

    // Skip leading whitespace (ASCII only).
    size_t s = 0;
    while (s < src_len) {
        char c = src[s];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++s;
        else break;
    }

    size_t written = 0;
    for (size_t i = s; i < src_len && written + 1 < out_len; ) {
        char c = src[i];
        if (decode_xml_entities && c == '&') {
            char decoded = 0;
            size_t consumed = 0;
            if (decodeOneXmlEntity(src, src_len, i, &decoded, &consumed)) {
                out[written++] = decoded;
                i += consumed;
                continue;
            }
            // Fall through: keep '&' literal (it is printable).
        }
        // Drop bytes outside [0x20, 0x7e]. Signed char may be negative on
        // high bytes; compare via unsigned to catch 0x80..0xff.
        const uint8_t u = static_cast<uint8_t>(c);
        if (u < 0x20 || u > 0x7e) {
            ++i;
            continue;
        }
        out[written++] = c;
        ++i;
    }
    // Trim trailing ASCII whitespace from the copied range.
    while (written > 0) {
        char c = out[written - 1];
        if (c == ' ' || c == '\t') --written;
        else break;
    }
    out[written] = '\0';
    return written;
}

bool parseHttpBanner(const char* resp, size_t resp_len, char* out, size_t out_len) {
    if (!out || out_len == 0) return false;
    out[0] = '\0';
    if (!resp || resp_len == 0) return false;

    // Walk headers looking for `Server:`. Headers end at the first blank line (CRLF CRLF
    // or LF LF). Lines are CRLF-terminated in a well-formed response but some embedded
    // servers only emit LF; handle both.
    size_t i = 0;
    while (i < resp_len) {
        // End of headers.
        if (i + 1 < resp_len && resp[i] == '\r' && resp[i + 1] == '\n' &&
            ((i + 3 < resp_len && resp[i + 2] == '\r' && resp[i + 3] == '\n') ||
             (i + 2 < resp_len && resp[i + 2] == '\n'))) {
            break;
        }
        if (resp[i] == '\n' && i + 1 < resp_len && resp[i + 1] == '\n') break;

        // Find end of this header line.
        size_t line_start = i;
        while (i < resp_len && resp[i] != '\n') ++i;
        size_t line_len = i - line_start;
        if (ciStartsWith(resp + line_start, line_len, "Server:")) {
            sanitizeDisplayText(resp + line_start + 7, line_len - 7,
                                out, out_len, /*decode_xml_entities=*/false);
            if (out[0] != '\0') return true;
        }
        if (i < resp_len) ++i;  // skip the '\n'
    }

    // No Server: header. Try <title>...</title>.
    for (size_t j = 0; j + 7 < resp_len; ++j) {
        if (ciStartsWith(resp + j, resp_len - j, "<title>")) {
            size_t title_start = j + 7;
            size_t title_end = title_start;
            while (title_end + 7 < resp_len &&
                   !ciStartsWith(resp + title_end, resp_len - title_end, "</title>")) {
                ++title_end;
            }
            if (title_end + 7 >= resp_len) return false;
            sanitizeDisplayText(resp + title_start, title_end - title_start,
                                out, out_len, /*decode_xml_entities=*/true);
            return out[0] != '\0';
        }
    }
    return false;
}

#ifdef ESP32

namespace {

int openNonBlockingSocket() {
    int fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

bool waitWritable(int fd, uint32_t timeout_ms) {
    fd_set wr;
    FD_ZERO(&wr);
    FD_SET(fd, &wr);
    timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r = ::select(fd + 1, nullptr, &wr, nullptr, &tv);
    if (r <= 0) return false;
    int soerr = 0;
    socklen_t len = sizeof(soerr);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
    return soerr == 0;
}

} // namespace

bool netTcpOpen(uint32_t ip_be, uint16_t port, uint32_t timeout_ms) {
    int fd = openNonBlockingSocket();
    if (fd < 0) return false;

    sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(port);
    dst.sin_addr.s_addr = ip_be;

    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        ok = waitWritable(fd, timeout_ms);
    }
    ::close(fd);
    return ok;
}

bool netHttpGet(uint32_t ip_be, uint16_t port, const char* path,
                char* banner, size_t banner_len, uint32_t timeout_ms) {
    if (!banner || banner_len == 0) return false;
    banner[0] = '\0';
    if (!path || !path[0]) path = "/";

    int fd = openNonBlockingSocket();
    if (fd < 0) return false;

    sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(port);
    dst.sin_addr.s_addr = ip_be;

    bool reached = false;
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    if (rc == 0) {
        reached = true;
    } else if (errno == EINPROGRESS) {
        reached = waitWritable(fd, timeout_ms);
    }
    if (!reached) {
        ::close(fd);
        return false;
    }

    // Send a minimal HTTP/1.0 request. Use the dotted-quad for Host: so no DNS is needed.
    uint8_t* b = reinterpret_cast<uint8_t*>(&ip_be);
    char req[160];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.0\r\nHost: %u.%u.%u.%u\r\nUser-Agent: adversary\r\n\r\n",
        path, b[0], b[1], b[2], b[3]);
    if (req_len <= 0 || static_cast<size_t>(req_len) >= sizeof(req)) {
        ::close(fd);
        return false;
    }
    ::send(fd, req, static_cast<size_t>(req_len), 0);

    // Read up to one chunk; one syscall is enough for Server: headers of real servers.
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(fd, &rd);
    timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int sel = ::select(fd + 1, &rd, nullptr, nullptr, &tv);
    if (sel <= 0) {
        ::close(fd);
        return false;
    }

    char buf[384];
    int n = ::recv(fd, buf, sizeof(buf), 0);
    ::close(fd);
    if (n <= 0) return false;
    return parseHttpBanner(buf, static_cast<size_t>(n), banner, banner_len);
}

size_t netHttpGetBody(uint32_t ip_be, uint16_t port, const char* path,
                      char* out, size_t out_len, uint32_t connect_timeout_ms,
                      const std::atomic<bool>* cancel_flag) {
    if (!out || out_len == 0) return 0;
    out[0] = '\0';
    if (!path || !path[0]) path = "/";

    int fd = openNonBlockingSocket();
    if (fd < 0) return 0;

    sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(port);
    dst.sin_addr.s_addr = ip_be;

    bool reached = false;
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    if (rc == 0) {
        reached = true;
    } else if (errno == EINPROGRESS) {
        reached = waitWritable(fd, connect_timeout_ms);
    }
    if (!reached) {
        ::close(fd);
        return 0;
    }

    uint8_t* b = reinterpret_cast<uint8_t*>(&ip_be);
    char req[256];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.0\r\nHost: %u.%u.%u.%u\r\nUser-Agent: adversary\r\n"
        "Connection: close\r\n\r\n",
        path, b[0], b[1], b[2], b[3]);
    if (req_len <= 0 || static_cast<size_t>(req_len) >= sizeof(req)) {
        ::close(fd);
        return 0;
    }
    ::send(fd, req, static_cast<size_t>(req_len), 0);

    // Drain until EOF, `out` is full, overall cap is reached, or cancel. UPnP
    // device XML is small (<= 2 KB in practice); the overall cap bounds the
    // call so a slow-drip peer cannot keep the loop alive past the engine's
    // stop() budget (slice-0201 / release-blocker A3).
    const uint32_t drain_start = millis();
    size_t written = 0;
    while (written + 1 < out_len) {
        const uint32_t elapsed = millis() - drain_start;
        const bool cancelled = cancel_flag && cancel_flag->load();
        const uint32_t slice = nextHttpRecvBudgetMs(elapsed,
                                                    LAN_HTTP_TOTAL_CAP_MS,
                                                    cancelled);
        if (slice == 0) break;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        timeval tv;
        tv.tv_sec  = slice / 1000;
        tv.tv_usec = (slice % 1000) * 1000;
        int sel = ::select(fd + 1, &rd, nullptr, nullptr, &tv);
        if (sel < 0) break;
        if (sel == 0) continue;  // slice expired: re-check cap + cancel at top
        int n = ::recv(fd, out + written, out_len - 1 - written, 0);
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    ::close(fd);
    if (written == 0) return 0;
    out[written] = '\0';

    // Skip past the HTTP header block (end marked by CRLF CRLF or LF LF).
    size_t body_start = 0;
    for (size_t i = 0; i + 1 < written; ++i) {
        if (out[i] == '\n' && out[i + 1] == '\n') { body_start = i + 2; break; }
        if (i + 3 < written &&
            out[i] == '\r' && out[i + 1] == '\n' &&
            out[i + 2] == '\r' && out[i + 3] == '\n') {
            body_start = i + 4; break;
        }
    }
    if (body_start == 0) return 0;      // no header terminator: malformed

    size_t body_len = written - body_start;
    memmove(out, out + body_start, body_len);
    out[body_len] = '\0';
    return body_len;
}

size_t netUdpProbeCapture(uint32_t ip_be, uint16_t port,
                          const uint8_t* payload, size_t payload_len,
                          uint8_t* reply_buf, size_t reply_len,
                          uint32_t timeout_ms) {
    if (!reply_buf || reply_len == 0) return 0;
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;

    sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(port);
    dst.sin_addr.s_addr = ip_be;

    // connect() on a DGRAM socket binds the peer so the kernel can surface ICMP
    // unreachable as a recv() error, letting us distinguish closed from silent.
    if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
        ::close(fd);
        return 0;
    }

    timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (::send(fd, payload, payload_len, 0) < 0) {
        ::close(fd);
        return 0;
    }

    int n = ::recv(fd, reply_buf, reply_len, 0);
    ::close(fd);
    return (n > 0) ? static_cast<size_t>(n) : 0;
}

bool netUdpProbe(uint32_t ip_be, uint16_t port,
                 const uint8_t* payload, size_t payload_len,
                 uint32_t timeout_ms) {
    // Thin wrapper over netUdpProbeCapture: discard the body, just return
    // whether any real reply came back.
    uint8_t buf[512];
    return netUdpProbeCapture(ip_be, port, payload, payload_len,
                              buf, sizeof(buf), timeout_ms) > 0;
}

#endif // ESP32

// --- Pure payload builders (unit-testable on native) --------------------------

size_t buildMdnsServicesQuery(uint8_t* out, size_t out_len, uint16_t txn_id) {
    // DNS header (12 B) + QNAME (30 B) + QTYPE/QCLASS (4 B) = 46 B.
    //   `\x09_services\x07_dns-sd\x04_udp\x05local\x00`  = 30 B
    static const uint8_t qname[] = {
        9, '_','s','e','r','v','i','c','e','s',
        7, '_','d','n','s','-','s','d',
        4, '_','u','d','p',
        5, 'l','o','c','a','l',
        0
    };
    constexpr size_t kTotal = 12 + sizeof(qname) + 4;
    static_assert(kTotal == 46, "mDNS query size pinned at 46 B");
    if (out_len < kTotal) return 0;

    // Header: id, flags=0 (QR=0 OP=0 RD=0), QDCOUNT=1, rest=0.
    out[0]  = static_cast<uint8_t>(txn_id >> 8);
    out[1]  = static_cast<uint8_t>(txn_id & 0xff);
    out[2]  = 0x00;  // flags hi
    out[3]  = 0x00;  // flags lo
    out[4]  = 0x00; out[5]  = 0x01;   // QDCOUNT = 1
    out[6]  = 0x00; out[7]  = 0x00;   // ANCOUNT
    out[8]  = 0x00; out[9]  = 0x00;   // NSCOUNT
    out[10] = 0x00; out[11] = 0x00;   // ARCOUNT

    std::memcpy(out + 12, qname, sizeof(qname));

    uint8_t* tail = out + 12 + sizeof(qname);
    tail[0] = 0x00; tail[1] = 0x0c;   // QTYPE  = PTR  (12)
    tail[2] = 0x00; tail[3] = 0x01;   // QCLASS = IN   (1)
    return kTotal;
}

size_t buildNbnsNodeStatusQuery(uint8_t* out, size_t out_len, uint16_t txn_id) {
    // RFC 1002 4.2.17 NBSTAT query. Header(12) + encoded-name(34) + QTYPE+QCLASS(4) = 50.
    // First-level encoded name for wildcard "*" padded with 15 nulls:
    //   '*' (0x2A) → high nibble 2 → 'C', low nibble A → 'K'
    //   0x00 (×15) → high nibble 0 → 'A', low nibble 0 → 'A'  (30 'A's)
    // → "CK" + 30 * 'A'. Prefixed with length 0x20 (32), terminated with 0x00.
    constexpr size_t kTotal = 50;
    if (out_len < kTotal) return 0;

    out[0]  = static_cast<uint8_t>(txn_id >> 8);
    out[1]  = static_cast<uint8_t>(txn_id & 0xff);
    out[2]  = 0x00; out[3]  = 0x00;   // Flags: standard query, not broadcast.
    out[4]  = 0x00; out[5]  = 0x01;   // QDCOUNT = 1
    out[6]  = 0x00; out[7]  = 0x00;   // ANCOUNT
    out[8]  = 0x00; out[9]  = 0x00;   // NSCOUNT
    out[10] = 0x00; out[11] = 0x00;   // ARCOUNT

    out[12] = 0x20;                   // encoded-name length
    out[13] = 'C'; out[14] = 'K';     // '*' encoded
    for (size_t i = 15; i < 15 + 30; ++i) out[i] = 'A';  // 15 null bytes encoded
    out[45] = 0x00;                   // name terminator

    out[46] = 0x00; out[47] = 0x21;   // QTYPE  = NBSTAT (0x0021)
    out[48] = 0x00; out[49] = 0x01;   // QCLASS = IN     (0x0001)
    return kTotal;
}

namespace {

/// Skip one DNS-shaped name starting at `pos`. Returns bytes consumed on success,
/// or -1 on malformed input (length byte > 63 that is not a compression pointer,
/// pointer without the second byte, or name that never terminates inside `n`).
/// Does NOT follow pointers: caller only needs to advance the cursor past the
/// name; the name itself is not read.
int dnsNameSkip(const uint8_t* dgram, size_t n, size_t pos) {
    const size_t start = pos;
    while (pos < n) {
        const uint8_t b = dgram[pos];
        if (b == 0x00) return static_cast<int>(pos + 1 - start);
        if ((b & 0xc0) == 0xc0) {                // 14-bit pointer
            if (pos + 2 > n) return -1;
            return static_cast<int>(pos + 2 - start);
        }
        if ((b & 0xc0) != 0x00) return -1;       // reserved length bits set
        pos += 1 + b;
    }
    return -1;
}

} // namespace

bool parseNbnsComputerName(const uint8_t* dgram, size_t n,
                           char* out, size_t out_len) {
    if (!out || out_len == 0) return false;
    out[0] = '\0';
    if (!dgram || n < 12) return false;

    // QDCOUNT must be 1 and ANCOUNT >= 1. Any other shape is not our reply.
    const uint16_t qdcount = (uint16_t(dgram[4]) << 8) | dgram[5];
    const uint16_t ancount = (uint16_t(dgram[6]) << 8) | dgram[7];
    if (qdcount != 1 || ancount == 0) return false;

    size_t pos = 12;
    const int qname_len = dnsNameSkip(dgram, n, pos);
    if (qname_len < 0) return false;
    pos += static_cast<size_t>(qname_len);
    if (pos + 4 > n) return false;
    pos += 4;  // QTYPE + QCLASS

    const int aname_len = dnsNameSkip(dgram, n, pos);
    if (aname_len < 0) return false;
    pos += static_cast<size_t>(aname_len);

    // Answer RR fixed header: TYPE(2) CLASS(2) TTL(4) RDLENGTH(2).
    if (pos + 10 > n) return false;
    const uint16_t atype = (uint16_t(dgram[pos]) << 8) | dgram[pos + 1];
    if (atype != 0x0021) return false;  // only NBSTAT; reject NB (0x0020) etc.
    const uint16_t rdlength = (uint16_t(dgram[pos + 8]) << 8) | dgram[pos + 9];
    pos += 10;
    if (pos + rdlength > n || rdlength < 1) return false;

    const uint8_t num_names = dgram[pos];
    const size_t  entries_room = rdlength - 1;
    if (static_cast<size_t>(num_names) * 18 > entries_room) return false;
    pos += 1;

    for (uint8_t i = 0; i < num_names; ++i) {
        const uint8_t* name  = dgram + pos;
        const uint8_t suffix = dgram[pos + 15];
        const uint8_t flags_hi = dgram[pos + 16];
        const bool    group  = (flags_hi & 0x80) != 0;
        pos += 18;

        if (suffix != 0x00 || group) continue;

        // Trim trailing spaces; reject control bytes / 8-bit values.
        size_t end = 15;
        while (end > 0 && name[end - 1] == ' ') --end;
        if (end == 0) continue;
        if (end >= out_len) end = out_len - 1;
        for (size_t k = 0; k < end; ++k) {
            const uint8_t c = name[k];
            if (c < 0x20 || c >= 0x7f) { out[0] = '\0'; return false; }
            out[k] = static_cast<char>(c);
        }
        out[end] = '\0';
        return true;
    }
    return false;
}

bool parseSsdpLocation(const char* resp, size_t resp_len,
                       char* out_url, size_t out_url_len) {
    if (!out_url || out_url_len == 0) return false;
    out_url[0] = '\0';
    if (!resp || resp_len == 0) return false;

    size_t i = 0;
    while (i < resp_len) {
        // Walk to end of line.
        size_t line_start = i;
        while (i < resp_len && resp[i] != '\n') ++i;
        size_t line_len = i - line_start;
        if (ciStartsWith(resp + line_start, line_len, "LOCATION:")) {
            copyTrimmed(resp + line_start + 9, line_len - 9, out_url, out_url_len);
            if (out_url[0] != '\0') return true;
        }
        if (i < resp_len) ++i;  // skip '\n'
    }
    return false;
}

bool parseHttpUrl(const char* url, uint32_t* out_ip_be, uint16_t* out_port,
                  char* out_path, size_t out_path_len) {
    if (!url || !out_ip_be || !out_port || !out_path || out_path_len == 0) {
        return false;
    }
    out_path[0] = '\0';
    *out_ip_be  = 0;
    *out_port   = 80;

    // Require the http:// scheme prefix.
    static const char kScheme[] = "http://";
    constexpr size_t kSchemeLen = sizeof(kScheme) - 1;
    if (!ciStartsWith(url, strlen(url), kScheme)) return false;
    const char* p = url + kSchemeLen;

    // Dotted-quad only (no DNS resolver at this layer).
    uint32_t octets[4] = {0};
    for (int i = 0; i < 4; ++i) {
        if (*p < '0' || *p > '9') return false;
        uint32_t v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + static_cast<uint32_t>(*p - '0');
            if (v > 255) return false;
            ++p;
        }
        octets[i] = v;
        if (i < 3) {
            if (*p != '.') return false;
            ++p;
        }
    }
    // Pack as network-order IPv4.
    uint8_t* b = reinterpret_cast<uint8_t*>(out_ip_be);
    b[0] = static_cast<uint8_t>(octets[0]);
    b[1] = static_cast<uint8_t>(octets[1]);
    b[2] = static_cast<uint8_t>(octets[2]);
    b[3] = static_cast<uint8_t>(octets[3]);

    if (*p == ':') {
        ++p;
        uint32_t port = 0;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') {
            port = port * 10 + static_cast<uint32_t>(*p - '0');
            if (port > 65535) return false;
            ++p;
        }
        *out_port = static_cast<uint16_t>(port);
    }

    if (*p == '\0') {
        // No path: default to "/".
        if (out_path_len < 2) return false;
        out_path[0] = '/';
        out_path[1] = '\0';
        return true;
    }
    if (*p != '/') return false;

    size_t path_len = 0;
    while (p[path_len] && path_len < out_path_len - 1) {
        // Stop at whitespace or CR/LF if any crept in from a header split.
        char c = p[path_len];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        out_path[path_len] = c;
        ++path_len;
    }
    out_path[path_len] = '\0';
    return path_len > 0;
}

SsdpFollowupDecision decideSsdpHttpFollowup(const char* url,
                                            uint32_t target_ip_be,
                                            uint32_t* out_ip_be,
                                            uint16_t* out_port,
                                            char* out_path,
                                            size_t out_path_len) {
    if (!parseHttpUrl(url, out_ip_be, out_port, out_path, out_path_len)) {
        return SsdpFollowupDecision::BAD_URL;
    }
    if (*out_ip_be != target_ip_be) {
        return SsdpFollowupDecision::CROSS_HOST;
    }
    const uint16_t p = *out_port;
    const bool port_ok = (p == 80 || p == 8080 || p == 1900 || p == 5000)
                      || (p >= 49152);
    if (!port_ok) {
        return SsdpFollowupDecision::BAD_PORT;
    }
    return SsdpFollowupDecision::OK;
}

bool parseUpnpFriendlyName(const char* xml, size_t xml_len,
                           char* out_name, size_t out_name_len) {
    // Contract (slice-0203, release-blocker A5): out_name is untouched on
    // failure. A caller that harvested a prior name (mDNS instance,
    // typically) into the same buffer keeps it when the XML body has no
    // `<friendlyName>`, so an SSDP responder that serves empty or malformed
    // XML cannot strip the display name.
    if (!out_name || out_name_len == 0) return false;
    if (!xml || xml_len == 0) return false;

    // Case-insensitive search for `<friendlyName` (element start, no closing >
    // yet since attributes may be present, though none are expected in standard
    // UPnP). Then advance past the first `>`, read until `</friendlyName>`.
    static const char kOpen[] = "<friendlyname";  // match is case-insensitive
    constexpr size_t kOpenLen = sizeof(kOpen) - 1;
    for (size_t i = 0; i + kOpenLen < xml_len; ++i) {
        if (!ciStartsWith(xml + i, xml_len - i, "<friendlyname")) continue;
        // Find closing `>` of the open tag.
        size_t gt = i + kOpenLen;
        while (gt < xml_len && xml[gt] != '>') ++gt;
        if (gt >= xml_len) return false;
        size_t text_start = gt + 1;
        // Find `</friendlyname` (case-insensitive).
        size_t text_end = text_start;
        while (text_end + 1 < xml_len) {
            if (xml[text_end] == '<' &&
                ciStartsWith(xml + text_end, xml_len - text_end, "</friendlyname")) {
                break;
            }
            ++text_end;
        }
        if (text_end + 1 >= xml_len) return false;
        // Sanitize into a scratch buffer so slice-0203's "out_name untouched
        // on failure" contract holds: write out_name only on a non-empty
        // sanitize result. sanitizeDisplayText handles whitespace trimming,
        // control-byte and 8-bit filtering, and XML entity decoding
        // (slice-0204 / release-blocker A7).
        char scratch[64];
        const size_t n = sanitizeDisplayText(xml + text_start,
                                             text_end - text_start,
                                             scratch, sizeof(scratch),
                                             /*decode_xml_entities=*/true);
        if (n == 0) return false;
        size_t copy = n;
        if (copy > out_name_len - 1) copy = out_name_len - 1;
        memcpy(out_name, scratch, copy);
        out_name[copy] = '\0';
        return true;
    }
    return false;
}

namespace {

// Walk a DNS-wire-format NAME starting at `offset` in `dgram[0..n)`. Sets
// `*next_offset` to the byte in the stream after the NAME (compression
// pointer counts as 2 bytes, literal labels as 1+len each). When `label_out`
// is non-null, copies the FIRST literal label of the name into it, nul-
// terminated, clamped to `label_out_len`. Returns false on pointer loops,
// out-of-range offsets, or invalid length bytes. Max 8 compression hops.
// RFC 1035 §4.1.4.
bool walkDnsName(const uint8_t* dgram, size_t n, size_t offset,
                 size_t* next_offset,
                 char* label_out, size_t label_out_len) {
    size_t cursor = offset;
    size_t stream_end = 0;
    bool   jumped = false;
    bool   captured = false;
    int    hops = 0;
    if (label_out && label_out_len > 0) label_out[0] = '\0';
    for (;;) {
        if (cursor >= n) return false;
        uint8_t len_byte = dgram[cursor];
        if (len_byte == 0) {
            cursor += 1;
            if (!jumped) stream_end = cursor;
            break;
        }
        if ((len_byte & 0xC0) == 0xC0) {
            if (cursor + 1 >= n) return false;
            size_t new_offset = (static_cast<size_t>(len_byte & 0x3F) << 8) |
                                 dgram[cursor + 1];
            if (!jumped) stream_end = cursor + 2;
            if (new_offset >= n) return false;
            if (new_offset == cursor) return false;  // self-pointing loop
            cursor = new_offset;
            jumped = true;
            if (++hops > 8) return false;
            continue;
        }
        if ((len_byte & 0xC0) != 0) return false;  // reserved prefix bits set
        if (len_byte > 63) return false;           // RFC 1035 §2.3.4 label limit
        if (cursor + 1 + len_byte > n) return false;
        if (label_out && !captured && label_out_len > 0) {
            size_t copy = len_byte;
            if (copy > label_out_len - 1) copy = label_out_len - 1;
            memcpy(label_out, &dgram[cursor + 1], copy);
            label_out[copy] = '\0';
            captured = true;
        }
        cursor += 1 + static_cast<size_t>(len_byte);
    }
    if (next_offset) *next_offset = stream_end;
    return true;
}

} // namespace

bool parseMdnsInstanceName(const uint8_t* dgram, size_t n,
                           char* out, size_t out_len) {
    if (!out || out_len == 0) return false;
    out[0] = '\0';
    if (!dgram || n < 12) return false;
    uint16_t flags = (static_cast<uint16_t>(dgram[2]) << 8) | dgram[3];
    if ((flags & 0x8000) == 0) return false;  // QR bit must be set on a response
    uint16_t qdcount = (static_cast<uint16_t>(dgram[4])  << 8) | dgram[5];
    uint16_t ancount = (static_cast<uint16_t>(dgram[6])  << 8) | dgram[7];
    uint16_t nscount = (static_cast<uint16_t>(dgram[8])  << 8) | dgram[9];
    uint16_t arcount = (static_cast<uint16_t>(dgram[10]) << 8) | dgram[11];
    size_t total_rrs = static_cast<size_t>(ancount) +
                       static_cast<size_t>(nscount) +
                       static_cast<size_t>(arcount);
    if (total_rrs == 0) return false;

    size_t cursor = 12;
    for (uint16_t i = 0; i < qdcount; ++i) {
        size_t next = 0;
        if (!walkDnsName(dgram, n, cursor, &next, nullptr, 0)) return false;
        cursor = next;
        if (cursor + 4 > n) return false;
        cursor += 4;  // QTYPE + QCLASS
    }

    // Fall back to the service type if no instance name is found: the
    // `_services._dns-sd._udp.local` meta-query answers with service-type PTRs
    // only (RFC 6763 §9), so a real reply has every target starting with `_`
    // (e.g. `_googlecast`, `_spotify-connect`). Strip the leading `_` and use
    // it as the display name so the row reads "googlecast" rather than empty.
    // A concrete instance hostname needs a per-service-type follow-up query
    // (deferred to v0.14.0; see LEDGER).
    char fallback_type[sizeof("") + 63] = {0};

    for (size_t i = 0; i < total_rrs; ++i) {
        size_t next = 0;
        if (!walkDnsName(dgram, n, cursor, &next, nullptr, 0)) return false;
        cursor = next;
        if (cursor + 10 > n) return false;
        uint16_t type  = (static_cast<uint16_t>(dgram[cursor])     << 8) | dgram[cursor + 1];
        uint16_t rdlen = (static_cast<uint16_t>(dgram[cursor + 8]) << 8) | dgram[cursor + 9];
        size_t rdata_off = cursor + 10;
        if (rdata_off + rdlen > n) return false;
        if (type == 12 /* PTR */ && rdlen > 0) {
            char label[64];
            size_t dummy = 0;
            if (walkDnsName(dgram, n, rdata_off, &dummy, label, sizeof(label)) &&
                label[0] != '\0') {
                const bool is_service_type = (label[0] == '_');
                const char* src = is_service_type ? &label[1] : label;
                if (!is_service_type) {
                    size_t written = 0;
                    for (size_t j = 0; src[j] != '\0' && written < out_len - 1; ++j) {
                        uint8_t b = static_cast<uint8_t>(src[j]);
                        if (b >= 0x20 && b < 0x7f) {
                            out[written++] = static_cast<char>(b);
                        }
                    }
                    out[written] = '\0';
                    if (written > 0) return true;
                } else if (fallback_type[0] == '\0') {
                    size_t written = 0;
                    for (size_t j = 0; src[j] != '\0' && written < sizeof(fallback_type) - 1; ++j) {
                        uint8_t b = static_cast<uint8_t>(src[j]);
                        if (b >= 0x20 && b < 0x7f) {
                            fallback_type[written++] = static_cast<char>(b);
                        }
                    }
                    fallback_type[written] = '\0';
                }
            }
        }
        cursor = rdata_off + rdlen;
    }
    if (fallback_type[0] != '\0') {
        size_t written = 0;
        for (size_t j = 0; fallback_type[j] != '\0' && written < out_len - 1; ++j) {
            out[written++] = fallback_type[j];
        }
        out[written] = '\0';
        return written > 0;
    }
    return false;
}

size_t buildSsdpMsearch(char* out, size_t out_len, uint32_t ip_be) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&ip_be);
    int n = std::snprintf(out, out_len,
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST:%u.%u.%u.%u:1900\r\n"
        "MAN:\"ssdp:discover\"\r\n"
        "MX:1\r\n"
        "ST:ssdp:all\r\n"
        "\r\n",
        b[0], b[1], b[2], b[3]);
    if (n <= 0 || static_cast<size_t>(n) >= out_len) return 0;
    return static_cast<size_t>(n);
}

} // namespace adversary
