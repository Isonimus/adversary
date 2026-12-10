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
    "WIRE CLEANUP",
    "",
    "LAN recon polish on top of",
    "v0.13.0. Ten slices tighten",
    "the host table, the probe",
    "path, and the mDNS parser.",
    "",
    "mDNS TXT model and friendly",
    "name now replace the dim",
    "'_svc._tcp.local' banner on",
    "AirPlay, Chromecast, printers",
    "and Bonjour hosts.",
    "",
    "SRV records populate the",
    "port bitmap without probing.",
    "NBNS suffix tags the role:",
    "WKS / FILE / DC / BROWSER.",
    "",
    "Host list sorts ascending",
    "by IP, not by discovery",
    "order. Duplicate rows that",
    "used to appear across the",
    "IP-seed and DHCP-CHADDR",
    "code paths now dedupe.",
    "",
    "Attribution bugs closed:",
    "a rogue DHCP server cannot",
    "hijack the gateway row,",
    "bridged-wired frames with",
    "sender_ip == 0 no longer",
    "paint the gateway, and",
    "_services._dns-sd meta",
    "queries stop surfacing as",
    "host names.",
    "",
    "__MSBROWSE__ and per-device",
    "AirPlay hex instance ids no",
    "longer leak into friendly",
    "name on NetBIOS and mDNS.",
    "",
    "SSDP sniff tightened to",
    "HTTP/1. so random binary",
    "containing ASCII 'HTTP'",
    "stops matching.",
};

inline constexpr int WHATS_NEW_LINE_COUNT =
    static_cast<int>(sizeof(WHATS_NEW_LINES) / sizeof(WHATS_NEW_LINES[0]));

} // namespace adversary
