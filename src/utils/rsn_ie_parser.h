#pragma once

#include <stdint.h>
#include <stddef.h>

/**
 * @file rsn_ie_parser.h
 * @brief Pure RSN IE walker that returns the two PMF bits (MFPC and MFPR) and
 *        an AKM suite mask.
 *
 * Needed because the pinned IDF 5.5 scan API (`wifi_ap_record_t` in
 * esp_wifi_types_generic.h) carries no PMF fields and discards the beacon RSN
 * IE buffer after building the record, so the two advertised bits have to be
 * read off a captured beacon or probe-response frame. See slice-0154 (PMF
 * bits), slice-0275 (AKM mask for tier classification), and the LEDGER
 * "own a shared patched ESP-IDF" item for the broader blind spot.
 *
 * Bit layout (802.11 RSN Capabilities field, 2 octets little-endian; byte 0 is
 * least significant): bit 7 = MFPC (PMF capable), bit 6 = MFPR (PMF required).
 */

namespace adversary {
namespace utils {

constexpr uint8_t RSN_IE_ELEMENT_ID = 0x30;
constexpr uint8_t RSN_CAP_MFPR_BIT = 0x40;  // byte 0 bit 6
constexpr uint8_t RSN_CAP_MFPC_BIT = 0x80;  // byte 0 bit 7

/**
 * @brief AKM suite mask bits, OR-combined across all AKM suites in the RSN IE.
 *
 * The 802.11 AKM selectors share a common 3-byte OUI (00-0F-AC) and a 1-byte
 * type; we fold Fast-Transition variants back into the base selector because
 * they are the same auth method from a PMF-tier standpoint.
 *
 * - `AKM_PSK`    : 00-0F-AC:2 (PSK) and 00-0F-AC:4 (FT-PSK).
 * - `AKM_SAE`    : 00-0F-AC:8 (SAE) and 00-0F-AC:9 (FT-SAE).
 * - `AKM_8021X`  : 00-0F-AC:1 (802.1X) and 00-0F-AC:3 (FT-802.1X).
 *
 * Unknown AKM types are ignored (the tier classifier treats them as "none of
 * our three", which falls out to UNKNOWN for RSN-protected rows).
 */
enum : uint8_t {
    AKM_PSK    = 1u << 0,
    AKM_SAE    = 1u << 1,
    AKM_8021X  = 1u << 2,
};

using RsnAkmMask = uint8_t;

/**
 * @brief Parsed RSN capabilities + AKM mask.
 */
struct RsnCapabilities {
    bool mfpc = false;
    bool mfpr = false;
    RsnAkmMask akmMask = 0;
};

/**
 * @brief Extract MFPC/MFPR bits and the AKM suite mask from an RSN IE.
 *
 * @param ieBuf Pointer to the first byte of the IE (the element id).
 * @param ieLen Total length of the IE buffer, including the 2-byte header.
 * @param out   Set on success. On a false return every field is left untouched.
 * @return true when a full RSN Capabilities field was read; false on wrong
 *         element id, truncation at any boundary, or null output pointer.
 *
 * Pure and bounds-safe: never reads past @p ieLen or past the declared IE
 * length byte (whichever is smaller). Caller passes the IE including its
 * element-id and length header, so a mismatched id fails fast. The walk cost
 * is unchanged from the legacy PMF-only parser: we were already stepping past
 * the AKM list to reach the capabilities field.
 */
inline bool parseRsnCapabilities(const uint8_t* ieBuf, size_t ieLen,
                                 RsnCapabilities* out) {
    if (ieBuf == nullptr || out == nullptr) return false;
    if (ieLen < 2) return false;
    if (ieBuf[0] != RSN_IE_ELEMENT_ID) return false;

    const uint8_t declaredLen = ieBuf[1];
    if (ieLen < static_cast<size_t>(2) + declaredLen) return false;

    const uint8_t* value = ieBuf + 2;
    size_t off = 0;

    // Version (2 bytes).
    if (off + 2 > declaredLen) return false;
    off += 2;

    // Group cipher suite (4 bytes).
    if (off + 4 > declaredLen) return false;
    off += 4;

    // Pairwise cipher suite list: count (2 bytes LE) + count*4 bytes.
    if (off + 2 > declaredLen) return false;
    const uint16_t pairwiseCount =
        static_cast<uint16_t>(value[off]) |
        (static_cast<uint16_t>(value[off + 1]) << 8);
    off += 2;
    const size_t pairwiseBytes = static_cast<size_t>(pairwiseCount) * 4;
    if (off + pairwiseBytes > declaredLen) return false;
    off += pairwiseBytes;

    // AKM suite list: count (2 bytes LE) + count*4 bytes. Collect mask while
    // we walk; the extra work per suite is a 4-byte compare and one OR.
    if (off + 2 > declaredLen) return false;
    const uint16_t akmCount =
        static_cast<uint16_t>(value[off]) |
        (static_cast<uint16_t>(value[off + 1]) << 8);
    off += 2;
    const size_t akmBytes = static_cast<size_t>(akmCount) * 4;
    if (off + akmBytes > declaredLen) return false;

    RsnAkmMask mask = 0;
    for (uint16_t i = 0; i < akmCount; ++i) {
        const uint8_t* suite = value + off + static_cast<size_t>(i) * 4;
        // OUI 00-0F-AC gate; vendor-specific AKMs fall through to UNKNOWN.
        if (suite[0] != 0x00 || suite[1] != 0x0F || suite[2] != 0xAC) continue;
        switch (suite[3]) {
            case 0x01: case 0x03: mask |= AKM_8021X; break;
            case 0x02: case 0x04: mask |= AKM_PSK;   break;
            case 0x08: case 0x09: mask |= AKM_SAE;   break;
            default: break;
        }
    }
    off += akmBytes;

    // RSN Capabilities field (2 bytes). The MFPC/MFPR bits live in byte 0.
    if (off + 2 > declaredLen) return false;
    const uint8_t capLow = value[off];

    out->mfpc = (capLow & RSN_CAP_MFPC_BIT) != 0;
    out->mfpr = (capLow & RSN_CAP_MFPR_BIT) != 0;
    out->akmMask = mask;
    return true;
}

/**
 * @brief Legacy PMF-only entry point, kept for existing callers.
 *
 * Returns the same success/failure semantics as @ref parseRsnCapabilities and
 * leaves @p outMfpc / @p outMfpr untouched on a false return.
 */
inline bool parseRsnPmfBits(const uint8_t* ieBuf, size_t ieLen,
                            bool* outMfpc, bool* outMfpr) {
    if (outMfpc == nullptr || outMfpr == nullptr) return false;
    RsnCapabilities caps;
    if (!parseRsnCapabilities(ieBuf, ieLen, &caps)) return false;
    *outMfpc = caps.mfpc;
    *outMfpr = caps.mfpr;
    return true;
}

} // namespace utils
} // namespace adversary
