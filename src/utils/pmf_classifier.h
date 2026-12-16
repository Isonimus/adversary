#pragma once

#include <stdint.h>

#include "utils/rsn_ie_parser.h"

/**
 * @file pmf_classifier.h
 * @brief Four-tier PMF/deauth-resistance classification over the passive RSN
 *        IE evidence the scanner already collects (ADR-0271, slice-0275).
 *
 * The classifier is a pure function over `{securityHasRsn, mfpc, mfpr, akmMask}`.
 * All four inputs are already filled on `NetworkInfo` by the promiscuous beacon
 * walk, so this header adds zero I/O and zero TX. Native-testable.
 */

namespace adversary {
namespace utils {

enum class PmfTier : uint8_t {
    OPEN = 0,  ///< No RSN IE (OPEN, WEP, WPA1).
    VULN,      ///< RSN present, MFPR=0, and not a PSK+SAE transition.
    TRAN,      ///< RSN present, MFPC=1, MFPR=0, AKMs contain both PSK and SAE.
    HARD,      ///< RSN present, MFPR=1.
    UNKNOWN,   ///< Reserved for defensive defaults; not produced by classifyPmfTier.
};

/**
 * @brief Short label for the tier chip (stable across themes).
 */
constexpr const char* pmfTierLabel(PmfTier tier) {
    switch (tier) {
        case PmfTier::HARD:    return "HARD";
        case PmfTier::TRAN:    return "TRAN";
        case PmfTier::VULN:    return "VULN";
        case PmfTier::OPEN:    return "OPEN";
        case PmfTier::UNKNOWN: return "?";
    }
    return "?";
}

/**
 * @brief Classify a row's deauth-resistance posture.
 *
 * @param rsnProtected true when the row's security advertises an RSN IE
 *                     (anything other than OPEN / WEP / legacy WPA1).
 * @param mfpc         MFPC bit from RSN Capabilities (meaningful only when
 *                     @p rsnProtected is true).
 * @param mfpr         MFPR bit from RSN Capabilities (meaningful only when
 *                     @p rsnProtected is true).
 * @param akmMask      AKM suite mask from the RSN IE (see rsn_ie_parser.h).
 * @return The row's PmfTier. Priority order: OPEN overrides every bit, HARD
 *         overrides TRAN, TRAN overrides VULN. Any RSN row that isn't MFPR=1
 *         and isn't the PSK+SAE transition pair falls through to VULN: deauth
 *         still works against clients that don't negotiate PMF, which is the
 *         operator-facing VULN criterion (ADR-0271). This covers WPA2-PSK
 *         with optional PMF (MFPC=1, PSK only), WPA2-Enterprise with optional
 *         PMF (MFPC=1, 802.1X only), and plain WPA2-PSK (MFPC=0).
 */
constexpr PmfTier classifyPmfTier(bool rsnProtected, bool mfpc, bool mfpr,
                                  RsnAkmMask akmMask) {
    if (!rsnProtected) return PmfTier::OPEN;
    // 802.11 requires MFPR=1 to imply MFPC=1. A beacon with MFPR=1 and MFPC=0
    // is spec-invalid: no compliant station negotiates PMF, so deauth still
    // works and the honest operator-facing tier is VULN, not HARD. Guarding
    // HARD on (mfpc && mfpr) refuses to let a bogus beacon lie about enforcement.
    if (mfpc && mfpr) return PmfTier::HARD;
    const bool hasPsk = (akmMask & AKM_PSK) != 0;
    const bool hasSae = (akmMask & AKM_SAE) != 0;
    if (mfpc && hasPsk && hasSae) return PmfTier::TRAN;
    return PmfTier::VULN;
}

} // namespace utils
} // namespace adversary
