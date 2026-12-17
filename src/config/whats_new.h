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
    "ENGAGEMENT RECORDER",
    "",
    "Headline release: Adversary",
    "is now a session-aware",
    "engagement recorder. Every",
    "operator action and module",
    "event lands in a per-day",
    "NDJSON journal under a",
    "named session.",
    "",
    "Scope CSV: load a wizard",
    "CSV of in-scope BSSIDs,",
    "SSIDs, channels, vendors.",
    "Out-of-scope action shows",
    "a Destructive override",
    "prompt; the override is",
    "logged either way.",
    "",
    "REC indicator on the status",
    "bar whenever recording is",
    "on. Reboot auto-resume with",
    "a two-in-ten prompt.",
    "",
    "Dashboard sessions view +",
    "NDJSON events endpoint for",
    "off-device review.",
    "",
    "Scanner: PMF tier chip per",
    "AP (OPEN/WPA2/PMF-opt/",
    "PMF-req/WPA3). Per-AP Info",
    "screen with the full RSN",
    "breakdown. Filter chip to",
    "narrow by PMF tier.",
    "",
    "BLE tracker: locked target",
    "is pinned against scanner",
    "eviction, signal timeout",
    "extended, and soft re-latch",
    "across MAC rotation on iOS",
    "RPA / modern Android with",
    "a 'Re-latched' badge.",
    "",
    "WPA-SEC: fixed uploads",
    "silently classified as",
    "errors on hcxpcapngtool 6.x",
    "server responses.",
    "",
    "Captures: wardriving list",
    "no longer lags; sidecar",
    "scan is cached per screen",
    "entry instead of hit per",
    "row per frame.",
};

inline constexpr int WHATS_NEW_LINE_COUNT =
    static_cast<int>(sizeof(WHATS_NEW_LINES) / sizeof(WHATS_NEW_LINES[0]));

} // namespace adversary
