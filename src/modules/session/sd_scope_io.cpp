/**
 * @file sd_scope_io.cpp
 * @brief Arduino-SD backed ScopeIO implementation.
 *
 * Streams the CSV one line at a time into a stack buffer (SCOPE_LINE_MAX),
 * skipping blank and '#' comment lines. Nothing grows with file size.
 */

#ifdef ESP32

#include "modules/session/sd_scope_io.h"

#include "utils/log.h"

#include <Arduino.h>
#include <FS.h>
#include <SD.h>

#include <cctype>
#include <cstring>

namespace adversary {
namespace scope {

namespace {

// Trampoline so parsing (native-friendly) can log through the gated log layer.
void logTrampoline(const char* msg) {
    if (msg) LOG_I("SCOPE", "%s", msg);
}

bool isBlankOrComment(const char* s) {
    if (!s) return true;
    while (*s && std::isspace(static_cast<unsigned char>(*s))) ++s;
    return *s == '\0' || *s == '#';
}

void stripTrailingNewline(char* s) {
    if (!s) return;
    size_t n = std::strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

}  // namespace

SdScopeIO::SdScopeIO() {
    // Install the device-side trampoline once. Idempotent across copies; the
    // same pointer every time, so the test suite that overrides it is never
    // undone by a second device-side call.
    setScopeLogger(logTrampoline);
}

SdScopeIO& sdScopeIO() {
    static SdScopeIO inst;
    return inst;
}

bool SdScopeIO::readLines(const char* path,
                          void (*on_line)(const char* text, size_t line_no, void* ctx),
                          void* ctx) {
    if (!path || !on_line) return false;
    if (!SD.exists(path)) return false;
    File f = SD.open(path, FILE_READ);
    if (!f) return false;

    char line_buf[SCOPE_LINE_MAX];
    size_t line_no = 0;
    while (f.available()) {
        const size_t n = f.readBytesUntil('\n', line_buf, sizeof(line_buf) - 1);
        line_buf[n] = '\0';
        ++line_no;
        stripTrailingNewline(line_buf);
        if (isBlankOrComment(line_buf)) continue;
        on_line(line_buf, line_no, ctx);
    }
    f.close();
    return true;
}

}  // namespace scope
}  // namespace adversary

#endif  // ESP32
