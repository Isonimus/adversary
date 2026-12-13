/**
 * @file session_event_writer.cpp
 * @brief Implementation of the per-session NDJSON event writer.
 */

#include "modules/session/session_event_writer.h"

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

}  // namespace

SessionEventWriter::SessionEventWriter(SessionEventIO& io, const SessionId& id)
    : io_(io), id_(id), nowFn_(defaultNow) {}

bool SessionEventWriter::appendEvent(const char* type,
                                     ArduinoJson::JsonVariantConst payload) {
    if (!type || type[0] == '\0') return false;

    // AJ7 house pattern: heap-backed JsonDocument, released on scope exit.
    // Envelope stays well under 1 KB; the caller's payload is embedded by
    // reference, not copied into the doc's own arena (which would double RAM).
    ArduinoJson::JsonDocument doc;
    doc["ts"] = static_cast<uint32_t>(nowFn_());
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
    return io_.append(id_, line, n + 1);
}

}  // namespace session
}  // namespace adversary
