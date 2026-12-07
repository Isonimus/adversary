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
    "LEAN AND LOUD",
    "",
    "Same firmware, lighter and",
    "louder. A memory-reclaim pass",
    "and a fail-loud hardening pass",
    "on top of v0.13.0's LAN recon.",
    "",
    "~28 KB of boot RAM back.",
    "Largest free slab is above the",
    "v0.11.0 floor again (~114 KB).",
    "",
    "TinyUSB device stack slimmed:",
    "seven unused USB classes gone,",
    "-15.9 KB .bss on cardputer.",
    "BadUSB still works.",
    "",
    "Scanner result lists now free",
    "capacity, not just contents.",
    "Dense scans no longer pin KB",
    "of heap after the list clears.",
    "",
    "Upload path stops churning the",
    "heap at the TLS window. Char",
    "buffers replace String concat",
    "right where it hurt most.",
    "",
    "NimBLE teardown fails loud if",
    "the radio stays up after the",
    "last client leaves. Serial",
    "log lines no longer interleave",
    "under concurrent writers.",
    "",
    "Two dead classes removed,",
    "four singleton heaps free on",
    "exit, and wardriving rows pack",
    "88 -> 80 B/entry.",
};

inline constexpr int WHATS_NEW_LINE_COUNT =
    static_cast<int>(sizeof(WHATS_NEW_LINES) / sizeof(WHATS_NEW_LINES[0]));

} // namespace adversary
