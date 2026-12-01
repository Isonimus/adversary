/**
 * @file lan_probe.cpp
 * @brief LAN recon probes: pure banner parser + device-only socket helpers (slice-0178).
 */

#include "lan_probe.h"

#include <cctype>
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

#endif // ESP32

} // namespace adversary
