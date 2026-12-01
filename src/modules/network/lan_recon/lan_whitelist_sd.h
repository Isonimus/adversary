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

namespace adversary {

/// Load the whitelist for the given SSID from SD into `out`. Returns true on hit; zeros
/// `out` and returns false when the file does not exist or the parse fails.
bool loadWhitelistForSsid(const char* ssid, LanWhitelist& out);

/// Serialize and write `wl` to SD under its SSID's canonical path. Creates the parent
/// directories if needed.
bool saveWhitelist(const LanWhitelist& wl);

} // namespace adversary
