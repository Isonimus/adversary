#pragma once

/**
 * @file whats_new.h
 * @brief Bundled "what's new" notes for the running release (ADR-0121, slice-0122).
 *
 * Hand-curated, operator-pitched summary of what changed in the version now running. This
 * is NOT generated from CHANGELOG.md: the on-device copy is deliberately terser and more
 * operator-facing, and generating it would couple the build to changelog markup for no gain.
 *
 * RELEASE CHECKLIST: when VERSION is bumped, rewrite these lines for the new release in the
 * same commit (see CLAUDE.md). The title line is composed as "v<config::VERSION> - <line 0>",
 * so line 0 is the release CODENAME only (e.g. "FIELD USABILITY"): do not put the version
 * number anywhere in the body. Keep it to roughly a screenful (~34 chars/line).
 */

namespace adversary {

// Blank strings render as vertical spacing; "---" draws a divider (WhatsNewScreen mirrors
// the AboutScreen line conventions).
inline constexpr const char* const WHATS_NEW_LINES[] = {
    "KNOWING THE WIRE",
    "",
    "LAN recon, hardened. The scan",
    "now tells the truth about the",
    "wire it is on: who answered,",
    "who did not, and when the",
    "link dropped under it.",
    "",
    "The scope is clamped to /24,",
    "so a /16 gateway no longer",
    "fans out 65k probes and sits",
    "there forever.",
    "",
    "The host table is capped at",
    "64 for a reason. When it",
    "fills, the footer says so:",
    "DONE 64h +Ndrop. No more",
    "silent 'scan complete' lies.",
    "",
    "AP reboots mid-sweep stop the",
    "engine within 1.5 s. Footer",
    "flips to LINK LOST; already-",
    "found hosts stay browsable.",
    "",
    "Probe toasts match reality.",
    "'scanning TCP...' means the",
    "probe is enqueued. If not,",
    "you see 'probe busy',",
    "'session ended', 'host gone'.",
    "",
    "Peer bytes are sanitized.",
    "SSDP SSRF is pinned to the",
    "sender. NBNS, mDNS and UPnP",
    "names survive a bad reply.",
    "",
    "Whitelist refuses to overwrite",
    "a corrupt file. Bad MAC fails",
    "loud, oversize JSON fails",
    "loud: no silent truncation.",
};

inline constexpr int WHATS_NEW_LINE_COUNT =
    static_cast<int>(sizeof(WHATS_NEW_LINES) / sizeof(WHATS_NEW_LINES[0]));

} // namespace adversary
