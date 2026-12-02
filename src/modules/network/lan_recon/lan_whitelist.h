/**
 * @file lan_whitelist.h
 * @brief SSID-keyed LAN whitelist: pure sanitizer + serializer (slice-0177).
 *
 * The whitelist is a Phase 1 precondition for Phase 2/3 LAN actions: any host a
 * Phase 2/3 feature would touch is first checked against the current SSID's
 * entries. Phase 1 only writes and reads the shape; no action consumes it yet.
 *
 * Storage: one JSON file per SSID at `/adversary/lan/whitelist/<sanitized>.json`.
 * Keyed by SSID so a roaming client on the same SSID is the same entry; MAC is
 * the authoritative identity inside the file, IP is advisory (DHCP reassigns).
 *
 * This header is pure (no SD, no Arduino); the SD-reading glue lives in the
 * engine. Sanitizer and serializer are unit-tested on native.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

constexpr size_t LAN_WHITELIST_SSID_MAX = 32;   // 802.11 cap
constexpr size_t LAN_WHITELIST_NOTE_MAX = 48;
constexpr size_t LAN_WHITELIST_FILENAME_MAX = 64;
constexpr size_t LAN_WHITELIST_ENTRIES_MAX = 32;

/**
 * One whitelist entry. MAC is the identity, IP is advisory (DHCP can reassign).
 * `added_at_epoch` is unix seconds; 0 means "not set".
 */
struct LanWhitelistEntry {
    uint8_t  mac[6];
    uint32_t ip_at_entry;         // host-order IPv4
    char     note[LAN_WHITELIST_NOTE_MAX];
    uint32_t added_at_epoch;      // seconds since epoch (0 = unset)
};

/**
 * In-memory view of one SSID's whitelist.
 */
struct LanWhitelist {
    char              ssid[LAN_WHITELIST_SSID_MAX + 1];
    LanWhitelistEntry entries[LAN_WHITELIST_ENTRIES_MAX];
    size_t            count;
};

/**
 * Sanitize an SSID into a filesystem-safe filename stem. Rejects `/`, `\`, `..`
 * sequences, and any ASCII control char; replaces every disallowed byte with
 * `_`. Empty SSID is rejected. Output is nul-terminated and never exceeds
 * `out_len - 1`.
 *
 * @return true on success, false if ssid is empty, out is null, or out_len < 2.
 */
bool sanitizeSsidForFilename(const char* ssid, char* out, size_t out_len);

/**
 * Build the full whitelist path for an SSID, e.g. "/adversary/lan/whitelist/home.json".
 * Returns false if sanitization fails or the path would overflow `out_len`.
 */
bool buildWhitelistPath(const char* ssid, char* out, size_t out_len);

/**
 * MAC lookup in a whitelist. Returns -1 if absent. Case insensitivity on MAC
 * strings is handled by the JSON parser (`%x` accepts both cases); at this
 * layer MAC is raw bytes and compared byte-for-byte.
 */
int findWhitelistEntry(const LanWhitelist& wl, const uint8_t mac[6]);

/**
 * Serialize a whitelist to a JSON string. Returns the number of bytes written
 * (not counting the terminating nul), or 0 on overflow / null args.
 */
size_t serializeWhitelist(const LanWhitelist& wl, char* out, size_t out_len);

/**
 * Parse a JSON whitelist into `out`. Returns true on success. On failure `out`
 * is left zeroed and the function returns false.
 */
bool parseWhitelist(const char* json, LanWhitelist* out);

} // namespace adversary
