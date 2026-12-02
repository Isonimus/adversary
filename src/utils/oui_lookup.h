/**
 * @file oui_lookup.h
 * @brief Pure OUI → vendor-tag lookup for LAN recon Phase 1 closure (slice-0184).
 *
 * The real lookup backs onto an SD-resident table derived from Wireshark
 * `manuf` (planned with the surveillance-device-detector epic). This header
 * ships the Phase-1-closure placeholder: a small in-flash table of common
 * consumer / IoT vendors that proves the pipeline is wired. The surface
 * stays the same when the SD-backed table lands — only the backing data
 * changes.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

/**
 * Look up the vendor tag for the OUI (first three bytes of `mac`). Writes
 * a nul-terminated short vendor tag (at most `out_len - 1` characters) into
 * `out` on a hit and returns true; leaves `out` untouched and returns false
 * on miss or invalid input. The tag is operator-facing so it stays short
 * (≤ 11 chars so it fits `LanHost::vendor_tag`): `Apple`, `Google`,
 * `RaspberryPi`.
 */
bool lookupOui(const uint8_t mac[6], char* out, size_t out_len);

/// Table entry count (test-visible so the suite can prove the table is
/// sorted and non-empty without re-declaring it).
size_t ouiTableSize();

/// Non-null terminator tag for a table entry at `index` in [0..ouiTableSize()).
/// Returns nullptr out of range. Test-only convenience.
const char* ouiTableTagAt(size_t index);

/// OUI prefix (3 bytes) for table entry `index`. Returns nullptr out of range.
const uint8_t* ouiTablePrefixAt(size_t index);

} // namespace adversary
