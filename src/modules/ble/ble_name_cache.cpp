/**
 * @file ble_name_cache.cpp
 * @brief Implementation of the BLE address-to-name LRU cache (slice-0192).
 */

#include "ble_name_cache.h"

#include <cstring>

namespace adversary {

namespace {

bool addrEq(const uint8_t a[6], const uint8_t b[6]) {
    return std::memcmp(a, b, 6) == 0;
}

size_t findStalestIndex(const BleNameCache& c) {
    size_t idx = 0;
    uint32_t stalest = c.entries[0].last_seen_ms;
    for (size_t i = 1; i < c.count; ++i) {
        if (c.entries[i].last_seen_ms < stalest) {
            stalest = c.entries[i].last_seen_ms;
            idx = i;
        }
    }
    return idx;
}

void writeEntry(BleNameCacheEntry& e,
                const uint8_t addr[6],
                const char* name,
                uint32_t now_ms) {
    std::memcpy(e.addr, addr, 6);
    const size_t cap = sizeof(e.name) - 1;
    size_t n = 0;
    while (n < cap && name[n] != '\0') {
        e.name[n] = name[n];
        ++n;
    }
    e.name[n] = '\0';
    e.last_seen_ms = now_ms;
}

} // namespace

void bleNameCacheReset(BleNameCache& c) {
    c.count = 0;
}

void bleNameCacheInsert(BleNameCache& c,
                        const uint8_t addr[6],
                        const char* name,
                        uint32_t now_ms) {
    if (name == nullptr || name[0] == '\0') return;

    for (size_t i = 0; i < c.count; ++i) {
        if (addrEq(c.entries[i].addr, addr)) {
            writeEntry(c.entries[i], addr, name, now_ms);
            return;
        }
    }

    if (c.count < BleNameCache::kSize) {
        writeEntry(c.entries[c.count], addr, name, now_ms);
        ++c.count;
        return;
    }

    writeEntry(c.entries[findStalestIndex(c)], addr, name, now_ms);
}

bool bleNameCacheLookup(const BleNameCache& c,
                        const uint8_t addr[6],
                        char* out,
                        size_t out_len) {
    if (out == nullptr || out_len == 0) return false;

    for (size_t i = 0; i < c.count; ++i) {
        if (addrEq(c.entries[i].addr, addr)) {
            const size_t cap = out_len - 1;
            size_t n = 0;
            while (n < cap && c.entries[i].name[n] != '\0') {
                out[n] = c.entries[i].name[n];
                ++n;
            }
            out[n] = '\0';
            return true;
        }
    }
    return false;
}

} // namespace adversary
