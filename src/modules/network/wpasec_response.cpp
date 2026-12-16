#include "wpasec_response.h"

#include <cstring>

namespace adversary {

namespace {

bool containsMarker(const char* body, std::size_t len, const char* marker) {
    // body is produced by the service's fixed response buffer, which null-terminates
    // on write; len is the author-of-record length. Use memmem-style search bounded
    // by len rather than strstr to tolerate a non-null-terminated input.
    const std::size_t markerLen = std::strlen(marker);
    if (markerLen == 0 || markerLen > len) return false;
    const std::size_t stop = len - markerLen;
    for (std::size_t i = 0; i <= stop; ++i) {
        if (std::memcmp(body + i, marker, markerLen) == 0) return true;
    }
    return false;
}

// Parse the integer that follows "EAPOL pairs (total)......: N" in an
// hcxpcapngtool 6.x "summary capture file" block. Returns -1 when the
// marker is absent or the value is not parseable within the buffer
// (e.g. truncated at the colon). hcxpcapngtool pads the label with a
// variable run of dots, so we anchor on the fixed prefix and skip
// dots + whitespace + ':' to the number.
int parseEapolPairsTotal(const char* body, std::size_t len) {
    static const char kPrefix[] = "EAPOL pairs (total)";
    const std::size_t prefixLen = sizeof(kPrefix) - 1;
    if (prefixLen > len) return -1;
    const std::size_t stop = len - prefixLen;
    for (std::size_t i = 0; i <= stop; ++i) {
        if (std::memcmp(body + i, kPrefix, prefixLen) != 0) continue;
        std::size_t j = i + prefixLen;
        while (j < len && (body[j] == '.' || body[j] == ' ' || body[j] == '\t' || body[j] == ':')) ++j;
        if (j >= len || body[j] < '0' || body[j] > '9') return -1;
        int value = 0;
        while (j < len && body[j] >= '0' && body[j] <= '9') {
            value = value * 10 + (body[j] - '0');
            ++j;
        }
        return value;
    }
    return -1;
}

} // namespace

WpaSecVerdict wpaSecClassifyResponse(const char* body, std::size_t len) {
    if (body == nullptr || len == 0) {
        return WpaSecVerdict::UnrecognisedServerError;
    }

    if (containsMarker(body, len, "already in database")) {
        return WpaSecVerdict::Duplicate;
    }

    if (containsMarker(body, len, "No valid handshakes") ||
        containsMarker(body, len, "0 EAPOL pairs written")) {
        return WpaSecVerdict::InvalidNoHandshakes;
    }

    if (containsMarker(body, len, "Uploaded") ||
        containsMarker(body, len, "EAPOL pairs written")) {
        return WpaSecVerdict::UploadedNew;
    }

    if (containsMarker(body, len, "PMKID written to 22000 hash file")) {
        return WpaSecVerdict::UploadedPmkidOnly;
    }

    // hcxpcapngtool 6.x emits a "summary capture file" block the WPA-SEC server
    // echoes verbatim. The authoritative pair count is the "EAPOL pairs (total)"
    // line; zero pairs means the server rejected the capture as useless, any
    // positive count means it was accepted and processed. Observed on device
    // against wpa-sec.stanev.org:443 2026-12-16 with hcxpcapngtool 6.3.5.
    const int eapolPairsTotal = parseEapolPairsTotal(body, len);
    if (eapolPairsTotal == 0) {
        return WpaSecVerdict::InvalidNoHandshakes;
    }
    if (eapolPairsTotal > 0) {
        return WpaSecVerdict::UploadedNew;
    }

    return WpaSecVerdict::UnrecognisedServerError;
}

} // namespace adversary
