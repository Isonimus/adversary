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

    return WpaSecVerdict::UnrecognisedServerError;
}

} // namespace adversary
