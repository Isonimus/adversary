/**
 * @file lan_whitelist.cpp
 * @brief SSID-keyed LAN whitelist: sanitizer, path builder, JSON codec (slice-0177).
 */

#include "lan_whitelist.h"

#include <ArduinoJson.h>

#include <cctype>
#include <cstdio>
#include <cstring>

namespace adversary {

namespace {

constexpr const char* WHITELIST_DIR = "/adversary/lan/whitelist/";

bool isSafeFilenameChar(char c) {
    if (c == '.' || c == '-' || c == '_') return true;
    if (c >= '0' && c <= '9') return true;
    if (c >= 'A' && c <= 'Z') return true;
    if (c >= 'a' && c <= 'z') return true;
    return false;
}

void macToString(const uint8_t mac[6], char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool macFromString(const char* s, uint8_t out[6]) {
    if (!s) return false;
    unsigned int b[6] = {0};
    int n = sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
    if (n != 6) return false;
    for (int i = 0; i < 6; ++i) {
        if (b[i] > 0xFF) return false;
        out[i] = static_cast<uint8_t>(b[i]);
    }
    return true;
}

void ipToString(uint32_t ip, char out[16]) {
    snprintf(out, 16, "%u.%u.%u.%u",
             static_cast<unsigned>((ip >> 24) & 0xFF),
             static_cast<unsigned>((ip >> 16) & 0xFF),
             static_cast<unsigned>((ip >> 8) & 0xFF),
             static_cast<unsigned>(ip & 0xFF));
}

uint32_t ipFromString(const char* s) {
    if (!s) return 0;
    unsigned int a, b, c, d;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
    return (a << 24) | (b << 16) | (c << 8) | d;
}

} // namespace

bool sanitizeSsidForFilename(const char* ssid, char* out, size_t out_len) {
    if (!ssid || !out || out_len < 2) return false;
    if (ssid[0] == '\0') return false;

    size_t cap = out_len - 1;
    size_t j = 0;
    size_t i = 0;
    while (ssid[i] != '\0' && j < cap) {
        char c = ssid[i];
        // Reject bare ".." traversal before replacement by collapsing dots.
        if (c == '.' && ssid[i + 1] == '.' ) {
            out[j++] = '_';
            if (j < cap) out[j++] = '_';
            i += 2;
            continue;
        }
        out[j++] = isSafeFilenameChar(c) ? c : '_';
        ++i;
    }
    out[j] = '\0';
    return j > 0;
}

bool buildWhitelistPath(const char* ssid, char* out, size_t out_len) {
    char stem[LAN_WHITELIST_SSID_MAX * 2 + 1];
    if (!sanitizeSsidForFilename(ssid, stem, sizeof(stem))) return false;
    int n = snprintf(out, out_len, "%s%s.json", WHITELIST_DIR, stem);
    return n > 0 && static_cast<size_t>(n) < out_len;
}

int findWhitelistEntry(const LanWhitelist& wl, const uint8_t mac[6]) {
    for (size_t i = 0; i < wl.count; ++i) {
        if (memcmp(wl.entries[i].mac, mac, 6) == 0) return static_cast<int>(i);
    }
    return -1;
}

size_t serializeWhitelist(const LanWhitelist& wl, char* out, size_t out_len) {
    if (!out || out_len == 0) return 0;

    JsonDocument doc;
    doc["ssid"] = wl.ssid;
    JsonArray entries = doc["entries"].to<JsonArray>();

    char macStr[18];
    char ipStr[16];
    for (size_t i = 0; i < wl.count; ++i) {
        JsonObject e = entries.add<JsonObject>();
        macToString(wl.entries[i].mac, macStr);
        e["mac"] = macStr;
        ipToString(wl.entries[i].ip_at_entry, ipStr);
        e["ip_at_entry"] = ipStr;
        e["note"] = wl.entries[i].note;
        e["added_at"] = wl.entries[i].added_at_epoch;
    }

    // slice-0208 / C5: serializeJson truncates on overflow and returns the
    // truncated byte count (<= out_len - 1). Measure first so a too-small
    // buffer fails loud instead of writing a shorter prefix that parses as
    // a smaller whitelist on the next load.
    const size_t needed = measureJson(doc);
    if (needed + 1 > out_len) return 0;
    return serializeJson(doc, out, out_len);
}

bool parseWhitelist(const char* json, LanWhitelist* out) {
    if (!json || !out) return false;
    memset(out, 0, sizeof(*out));

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, json);
    if (err) return false;

    const char* ssid = doc["ssid"] | "";
    strncpy(out->ssid, ssid, LAN_WHITELIST_SSID_MAX);
    out->ssid[LAN_WHITELIST_SSID_MAX] = '\0';

    JsonArray entries = doc["entries"].as<JsonArray>();
    size_t i = 0;
    for (JsonObject e : entries) {
        if (i >= LAN_WHITELIST_ENTRIES_MAX) break;
        const char* macStr = e["mac"] | "";
        if (!macFromString(macStr, out->entries[i].mac)) {
            // slice-0208 / C5: fail loud on a malformed MAC rather than
            // silently dropping the entry. A silent drop shrinks the list
            // and the next save flattens the shrunk shape back onto SD.
            memset(out, 0, sizeof(*out));
            return false;
        }
        const char* ipStr = e["ip_at_entry"] | "";
        out->entries[i].ip_at_entry = ipFromString(ipStr);
        const char* note = e["note"] | "";
        strncpy(out->entries[i].note, note, LAN_WHITELIST_NOTE_MAX - 1);
        out->entries[i].note[LAN_WHITELIST_NOTE_MAX - 1] = '\0';
        out->entries[i].added_at_epoch = e["added_at"] | 0u;
        ++i;
    }
    out->count = i;
    return true;
}

} // namespace adversary
