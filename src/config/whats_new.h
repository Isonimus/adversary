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
    "FIELD RELIABILITY",
    "",
    "Patch release focused on",
    "two field-reported issues:",
    "WPA-SEC rejecting recent",
    "uploads, and auto-hunt",
    "trampling in-flight 4-way",
    "handshakes.",
    "",
    "Upload fix: the multipart",
    "closing delimiter dropped",
    "two dashes in v0.13.1,",
    "silently breaking every",
    "WPA-SEC upload since then.",
    "Both services now share a",
    "single boundary header with",
    "an RFC 2046 static_assert.",
    "",
    "Capture quality (slice-0244",
    "+ ADR-0245): M2 is now",
    "write-once per client, so",
    "a late retransmit cannot",
    "overwrite a captured pair.",
    "Deauth pauses for 1.5s",
    "after an observed M1 or M3",
    "so the 4-way completes.",
    "All-zero PMKID placeholders",
    "are rejected at parse.",
    "",
    "Capture hardening: PMKID",
    "saves overwrite instead of",
    "appending, 'Skipped: N' is",
    "split by reason, timeout",
    "screen shows discriminating",
    "hints, HandshakeCapture",
    "releases heap on exit.",
    "",
    "pwncrack circuit breaker:",
    "after 3 service-down fails,",
    "uploads skip for 5 min",
    "instead of burning the sync",
    "cycle on every file.",
    "",
    "UI: ConfirmDialog accepts",
    "left/right arrows, device",
    "name replaces hardcoded",
    "'Adversary' in AP and",
    "dashboard strings, Alerts",
    "Volume slider added under",
    "Settings - Behavior (0-100,",
    "live preview). Thanks",
    "@Jaym-0 for PR #81.",
};

inline constexpr int WHATS_NEW_LINE_COUNT =
    static_cast<int>(sizeof(WHATS_NEW_LINES) / sizeof(WHATS_NEW_LINES[0]));

} // namespace adversary
