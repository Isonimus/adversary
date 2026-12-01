/**
 * @file lan_probe.cpp
 * @brief LAN recon probes: pure banner parser + device-only socket helpers (slice-0178).
 */

#include "lan_probe.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#ifdef ESP32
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
            copyTrimmed(resp + line_start + 7, line_len - 7, out, out_len);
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
            copyTrimmed(resp + title_start, title_end - title_start, out, out_len);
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

bool netUdpProbe(uint32_t ip_be, uint16_t port,
                 const uint8_t* payload, size_t payload_len,
                 uint32_t timeout_ms) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;

    sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(port);
    dst.sin_addr.s_addr = ip_be;

    // connect() on a DGRAM socket binds the peer so the kernel can surface ICMP
    // unreachable as a recv() error, letting us distinguish closed from silent.
    if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
        ::close(fd);
        return false;
    }

    timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (::send(fd, payload, payload_len, 0) < 0) {
        ::close(fd);
        return false;
    }

    uint8_t buf[512];
    int n = ::recv(fd, buf, sizeof(buf), 0);
    ::close(fd);
    // n > 0: real reply.  n == 0: never happens on DGRAM.  n < 0: timeout or ICMP.
    return n > 0;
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
