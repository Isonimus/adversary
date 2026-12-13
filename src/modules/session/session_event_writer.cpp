/**
 * @file session_event_writer.cpp
 * @brief Implementation of the per-session NDJSON event writer.
 */

#include "modules/session/session_event_writer.h"

#include <cstdio>
#include <cstring>

#include "utils/clock_source.h"

namespace adversary {
namespace session {

namespace {

// Envelope budget: `ts` (10) + `type` (<=64 with quotes/punct) + `clock_source`
// (<=12) + `payload` ref + JSONL `\n`. Caps a single line at a size the SD
// driver flushes without a block split; overflow is a fail-loud signal that
// the caller handed in an oversized payload.
constexpr size_t LINE_CAP = 768;

std::time_t defaultNow() { return std::time(nullptr); }

// "YYYY-MM-DD" in UTC, matching the UTC-epoch `ts` the writer stamps.
void formatUtcDay(std::time_t ts, char* out, size_t cap) {
    struct tm tmbuf;
#ifdef _WIN32
    gmtime_s(&tmbuf, &ts);
#else
    gmtime_r(&ts, &tmbuf);
#endif
    std::snprintf(out, cap, "%04d-%02d-%02d",
                  tmbuf.tm_year + 1900, tmbuf.tm_mon + 1, tmbuf.tm_mday);
}

}  // namespace

SessionEventWriter::SessionEventWriter(SessionEventIO& io, const SessionId& id)
    : io_(io), id_(id), nowFn_(defaultNow) {
    last_written_day_[0] = '\0';
}

bool SessionEventWriter::appendEvent(const char* type,
                                     ArduinoJson::JsonVariantConst payload) {
    if (!type || type[0] == '\0') return false;

    const std::time_t ts = nowFn_();
    char day[SESSION_DAY_LEN];
    formatUtcDay(ts, day, sizeof(day));

    // Day index: fast path reuses the cached tag; on miss, consult the
    // backend. recordDay is idempotent from the caller's point of view only
    // via hasRecordedDay's check, so we skip it whenever possible to avoid
    // rewriting meta.json on every single append.
    if (std::strcmp(day, last_written_day_) != 0) {
        if (!io_.hasRecordedDay(id_, day)) {
            if (!io_.recordDay(id_, day)) return false;
        }
        std::snprintf(last_written_day_, sizeof(last_written_day_), "%s", day);
    }

    // AJ7 house pattern: heap-backed JsonDocument, released on scope exit.
    // Envelope stays well under 1 KB; the caller's payload is embedded by
    // reference, not copied into the doc's own arena (which would double RAM).
    ArduinoJson::JsonDocument doc;
    doc["ts"] = static_cast<uint32_t>(ts);
    doc["type"] = type;
    doc["clock_source"] = clock::toString(clock::sourceThisBoot());
    if (!payload.isNull()) {
        doc["payload"] = payload;
    } else {
        doc["payload"].to<ArduinoJson::JsonObject>();
    }

    char line[LINE_CAP];
    // Reserve one byte for the trailing newline (JSONL contract readers
    // depend on). serializeJson returns bytes written excluding the NUL.
    const size_t n = ArduinoJson::serializeJson(doc, line, sizeof(line) - 1);
    if (n == 0 || n >= sizeof(line) - 1) return false;
    line[n] = '\n';
    return io_.append(id_, day, line, n + 1);
}

}  // namespace session
}  // namespace adversary
