/**
 * @file lan_whitelist_sd.h
 * @brief SD glue over the pure whitelist codec (slice-0178).
 *
 * Lives in its own translation unit so the pure codec (lan_whitelist.{h,cpp}) and its
 * native tests do not pick up SDManager. All string work delegates to parseWhitelist /
 * serializeWhitelist.
 */

#pragma once

#include "lan_whitelist.h"

#include <cstdint>

namespace adversary {

/**
 * Outcome of a whitelist load. Only `Absent` is safe to interpret as
 * "no whitelist yet; it is OK to start a fresh one and save". The other
 * three failures all mean a real file exists on SD that could not be
 * interpreted here; overwriting it on the next toggle would destroy
 * recoverable operator data (slice-0208 / C5).
 */
enum class LoadWhitelistResult : uint8_t {
    Loaded,      // file read and parsed; `out` populated
    Absent,      // no file on SD for this SSID
    TooLarge,    // file size >= kMaxWhitelistBytes; refuse to read
    ReadError,   // SD read returned !success
    ParseError,  // JSON did not parse, or a MAC was malformed
};

/// Load the whitelist for the given SSID from SD into `out`. `out` is zeroed on every
/// non-`Loaded` outcome. Callers must distinguish `Absent` (safe to overwrite with a
/// fresh file) from the three error outcomes (refuse to overwrite).
LoadWhitelistResult loadWhitelistForSsid(const char* ssid, LanWhitelist& out);

/// Serialize and write `wl` to SD under its SSID's canonical path. Creates the parent
/// directories if needed.
bool saveWhitelist(const LanWhitelist& wl);

} // namespace adversary
