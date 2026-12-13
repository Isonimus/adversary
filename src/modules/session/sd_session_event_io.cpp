/**
 * @file sd_session_event_io.cpp
 */

#ifdef ESP32

#include "modules/session/sd_session_event_io.h"

#include <Arduino.h>
#include <FS.h>
#include <SD.h>

#include <cstdio>

namespace adversary {
namespace session {

namespace {

constexpr const char* SESSIONS_ROOT = "/adversary/sessions";
constexpr const char* EVENTS_FILENAME = "events.ndjson";

}  // namespace

bool SdSessionEventIO::append(const SessionId& id, const char* bytes, size_t len) {
    if (!bytes || len == 0) return false;

    char dir[128];
    std::snprintf(dir, sizeof(dir), "%s/%s", SESSIONS_ROOT, id.value);
    // Writer contract: a missing session dir is a hard refuse, not an
    // auto-create. See the slice's third DoD scenario.
    if (!SD.exists(dir)) return false;

    char path[128];
    std::snprintf(path, sizeof(path), "%s/%s", dir, EVENTS_FILENAME);
    File f = SD.open(path, FILE_APPEND);
    if (!f) return false;
    const size_t w = f.write(reinterpret_cast<const uint8_t*>(bytes), len);
    f.close();
    return w == len;
}

}  // namespace session
}  // namespace adversary

#endif  // ESP32
