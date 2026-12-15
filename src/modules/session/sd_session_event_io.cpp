/**
 * @file sd_session_event_io.cpp
 */

#ifdef ESP32

#include "modules/session/sd_session_event_io.h"

#include <ArduinoJson.h>
#include <Arduino.h>
#include <FS.h>
#include <SD.h>

#include <cstdio>
#include <cstring>

namespace adversary {
namespace session {

namespace {

constexpr const char* SESSIONS_ROOT = "/adversary/sessions";
constexpr size_t META_BUF_CAP = 1536;

void sessionDir(const SessionId& id, char* out, size_t cap) {
    std::snprintf(out, cap, "%s/%s", SESSIONS_ROOT, id.value);
}

void metaPath(const SessionId& id, char* out, size_t cap) {
    std::snprintf(out, cap, "%s/%s/meta.json", SESSIONS_ROOT, id.value);
}

void eventsPath(const SessionId& id, const char* day, char* out, size_t cap) {
    std::snprintf(out, cap, "%s/%s/events-%s.ndjson", SESSIONS_ROOT, id.value, day);
}

// Shared helper for both query and update: parse meta.json into the caller's
// doc. Returns true on success. The doc keeps unknown fields verbatim so the
// round-trip in recordDay preserves everything CurrentSession does not model.
bool loadMetaDoc(const SessionId& id, ArduinoJson::JsonDocument& doc) {
    char path[128];
    metaPath(id, path, sizeof(path));
    File f = SD.open(path, FILE_READ);
    if (!f) return false;
    char buf[META_BUF_CAP];
    const size_t n = f.readBytes(buf, sizeof(buf) - 1);
    f.close();
    buf[n] = '\0';
    return !ArduinoJson::deserializeJson(doc, buf);
}

bool writeMetaDoc(const SessionId& id, ArduinoJson::JsonDocument& doc) {
    char path[128];
    metaPath(id, path, sizeof(path));
    // Buffer sized to hold `path` plus ".tmp" so gcc -Wformat-truncation= is
    // satisfied without widening the general-purpose path buffer.
    char tmp[sizeof(path) + 4];
    std::snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    char buf[META_BUF_CAP];
    const size_t n = ArduinoJson::serializeJson(doc, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return false;

    File f = SD.open(tmp, FILE_WRITE);
    if (!f) return false;
    const size_t w = f.write(reinterpret_cast<const uint8_t*>(buf), n);
    f.close();
    if (w != n) { SD.remove(tmp); return false; }
    if (SD.exists(path)) SD.remove(path);
    return SD.rename(tmp, path);
}

}  // namespace

bool SdSessionEventIO::append(const SessionId& id, const char* day,
                              const char* bytes, size_t len) {
    if (!day || day[0] == '\0' || !bytes || len == 0) return false;

    char dir[128];
    sessionDir(id, dir, sizeof(dir));
    // Writer contract: a missing session dir is a hard refuse, not an
    // auto-create. See slice-0251 DoD.
    if (!SD.exists(dir)) return false;

    char path[128];
    eventsPath(id, day, path, sizeof(path));
    File f = SD.open(path, FILE_APPEND);
    if (!f) return false;
    const size_t w = f.write(reinterpret_cast<const uint8_t*>(bytes), len);
    f.close();
    return w == len;
}

bool SdSessionEventIO::hasRecordedDay(const SessionId& id, const char* day) {
    if (!day || day[0] == '\0') return false;
    ArduinoJson::JsonDocument doc;
    if (!loadMetaDoc(id, doc)) return false;
    ArduinoJson::JsonArrayConst days = doc["days"].as<ArduinoJson::JsonArrayConst>();
    for (ArduinoJson::JsonVariantConst v : days) {
        const char* s = v.as<const char*>();
        if (s && std::strcmp(s, day) == 0) return true;
    }
    return false;
}

bool SdSessionEventIO::recordDay(const SessionId& id, const char* day) {
    if (!day || day[0] == '\0') return false;
    ArduinoJson::JsonDocument doc;
    if (!loadMetaDoc(id, doc)) return false;

    ArduinoJson::JsonArray days = doc["days"].is<ArduinoJson::JsonArray>()
                                      ? doc["days"].as<ArduinoJson::JsonArray>()
                                      : doc["days"].to<ArduinoJson::JsonArray>();
    // Guard against a second caller racing us: if the day is already there,
    // treat as success without rewriting.
    for (ArduinoJson::JsonVariantConst v : days) {
        const char* s = v.as<const char*>();
        if (s && std::strcmp(s, day) == 0) return true;
    }
    days.add(day);
    return writeMetaDoc(id, doc);
}

size_t SdSessionEventIO::dayBytes(const SessionId& id, const char* day) {
    if (!day || day[0] == '\0') return 0;
    char path[128];
    eventsPath(id, day, path, sizeof(path));
    if (!SD.exists(path)) return 0;
    File f = SD.open(path, FILE_READ);
    if (!f) return 0;
    const size_t s = f.size();
    f.close();
    return s;
}

}  // namespace session
}  // namespace adversary

#endif  // ESP32
