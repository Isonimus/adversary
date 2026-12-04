/**
 * @file ble_name_cache.h
 * @brief LRU cache (address -> name) that papers over NimBLE's inability to
 *        merge advertisement + scan-response under setMaxResults(0).
 *
 * Slice-0192. Pure POD + pure functions; native-testable.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

struct BleNameCacheEntry {
    uint8_t  addr[6];
    char     name[32];
    uint32_t last_seen_ms;
};

struct BleNameCache {
    static constexpr size_t kSize = 16;
    BleNameCacheEntry entries[kSize];
    uint8_t count = 0;
};

/// Reset the cache to empty.
void bleNameCacheReset(BleNameCache& c);

/// Insert or refresh (addr, name). Overwrites on same-address hit, LRU-evicts
/// the stalest entry on overflow. Truncates names longer than 31 chars; name
/// is always nul-terminated in the cache.
void bleNameCacheInsert(BleNameCache& c,
                        const uint8_t addr[6],
                        const char* name,
                        uint32_t now_ms);

/// Look up a name by address. Returns true on hit and writes a nul-terminated
/// copy into out (truncated to out_len-1 if necessary). Returns false and
/// leaves out untouched on miss, null out, or zero out_len.
bool bleNameCacheLookup(const BleNameCache& c,
                        const uint8_t addr[6],
                        char* out,
                        size_t out_len);

} // namespace adversary
