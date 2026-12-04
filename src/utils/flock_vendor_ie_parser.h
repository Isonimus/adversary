#pragma once

#include <stdint.h>
#include <stddef.h>

/**
 * @file flock_vendor_ie_parser.h
 * @brief Pure predicate: does a beacon's tagged-parameter section carry the
 *        Flock vendor-IE sequence (slice-0195)?
 *
 * Signature (from colonelpanichacks/flock-you wildcard-probe fingerprint):
 *   - Vendor IE tag 221 whose payload starts with `50 6f 9a 16 03 01 03`.
 *   - Vendor IE tag 221 whose payload starts with `00 50 f2 08`.
 * Both must appear in the same frame to count. Order is not enforced: beacon
 * IE order is vendor-dependent.
 *
 * Shape mirrors `rsn_ie_parser.h` (pure, bounds-safe, native-testable).
 */

namespace adversary {
namespace utils {

constexpr uint8_t FLOCK_VENDOR_IE_ELEMENT_ID = 0xDD;  // tag 221

/**
 * @brief Walk a tagged-parameter buffer and report whether both Flock vendor
 *        IEs are present.
 *
 * @param tagged    Pointer to the first byte of the tagged section (first IE
 *                  element id in the frame).
 * @param taggedLen Total length of the tagged section in bytes.
 * @return true iff both IE A (OUI+subtype prefix `50 6f 9a 16 03 01 03`) AND
 *         IE B (OUI+subtype prefix `00 50 f2 08`) are present. Partial match
 *         returns false. Null/zero input returns false. A length byte that
 *         walks past @p taggedLen aborts the scan at the overflow and returns
 *         false unless both flags were already set before the overflow.
 */
inline bool scanBeaconForFlockVendorIes(const uint8_t* tagged, size_t taggedLen) {
    if (tagged == nullptr || taggedLen < 2) return false;

    constexpr uint8_t kPrefixA[7] = {0x50, 0x6f, 0x9a, 0x16, 0x03, 0x01, 0x03};
    constexpr uint8_t kPrefixB[4] = {0x00, 0x50, 0xf2, 0x08};

    bool sawA = false;
    bool sawB = false;

    size_t off = 0;
    while (off + 2 <= taggedLen) {
        const uint8_t tag = tagged[off];
        const uint8_t tagLen = tagged[off + 1];
        if (off + 2 + static_cast<size_t>(tagLen) > taggedLen) {
            return false;  // malformed: declared length walks past buffer
        }

        if (tag == FLOCK_VENDOR_IE_ELEMENT_ID) {
            const uint8_t* payload = tagged + off + 2;
            if (!sawA && tagLen >= sizeof(kPrefixA)) {
                bool match = true;
                for (size_t i = 0; i < sizeof(kPrefixA); ++i) {
                    if (payload[i] != kPrefixA[i]) { match = false; break; }
                }
                if (match) sawA = true;
            }
            if (!sawB && tagLen >= sizeof(kPrefixB)) {
                bool match = true;
                for (size_t i = 0; i < sizeof(kPrefixB); ++i) {
                    if (payload[i] != kPrefixB[i]) { match = false; break; }
                }
                if (match) sawB = true;
            }
            if (sawA && sawB) return true;
        }

        off += static_cast<size_t>(2) + tagLen;
    }

    return sawA && sawB;
}

} // namespace utils
} // namespace adversary
