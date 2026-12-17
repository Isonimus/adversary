/**
 * @file session_event_writer.cpp
 * @brief Implementation of the per-session NDJSON event writer.
 */

#include "modules/session/session_event_writer.h"

#include <cstdio>
#include <cstring>

#include "utils/clock_source.h"
#include "utils/log.h"

namespace adversary {
namespace session {

namespace {

// Envelope budget: `ts` (10) + `type` (<=64 with quotes/punct) + `clock_source`
// (<=12) + `payload` ref + JSONL `\n`. Caps a single line at a size the SD
// driver flushes without a block split; overflow is a fail-loud signal that
// the caller handed in an oversized payload.
constexpr size_t LINE_CAP = 768;

// ADR-0246 decision 8: soft 5 MB, hard 10 MB per calendar day per session.
constexpr size_t SOFT_CAP_BYTES = 5 * 1024 * 1024;
constexpr size_t HARD_CAP_BYTES = 10 * 1024 * 1024;

// Event type names reserved in the `log.*` namespace for Recorder bookkeeping.
constexpr const char* EVENT_SOFT_CAP = "log.soft_cap";
constexpr const char* EVENT_CAPPED = "log.capped";

std::time_t defaultNow() { return std::time(nullptr); }

// "YYYY-MM-DD" in UTC, matching the UTC-epoch `ts` the writer stamps.
void formatUtcDay(std::time_t ts, char* out, size_t cap) {
    struct tm tmbuf;
#ifdef _WIN32
    gmtime_s(&tmbuf, &ts);
#else
    gmtime_r(&ts, &tmbuf);
#endif
    // Clamp components so gcc can see each %0Nd prints exactly N digits;
    // tm_year+1900 is a plain int and gcc assumes its full int width
    // otherwise, failing -Wformat-truncation=.
    const unsigned year = static_cast<unsigned>(tmbuf.tm_year + 1900) % 10000u;
    const unsigned mon  = static_cast<unsigned>(tmbuf.tm_mon + 1) % 100u;
    const unsigned day  = static_cast<unsigned>(tmbuf.tm_mday) % 100u;
    std::snprintf(out, cap, "%04u-%02u-%02u", year, mon, day);
}

}  // namespace

SessionEventWriter::SessionEventWriter(SessionEventIO& io, const SessionId& id)
    : io_(io), id_(id), nowFn_(defaultNow),
      bytes_today_(0),
      soft_cap_logged_today_(false),
      hard_cap_logged_today_(false),
      writer_dead_(false),
      envelope_doc_() {
    last_written_day_[0] = '\0';
}

bool SessionEventWriter::emitCapEvent(const char* type, const char* day,
                                      std::time_t ts) {
    // slice-0264: reuse the pooled envelope doc instead of allocating one per
    // cap crossing. Called only when payload is empty, so the member doc's
    // shape is deterministic.
    envelope_doc_.clear();
    envelope_doc_["ts"] = static_cast<uint32_t>(ts);
    envelope_doc_["type"] = type;
    envelope_doc_["clock_source"] = clock::toString(clock::sourceThisBoot());
    envelope_doc_["payload"].to<ArduinoJson::JsonObject>();

    char line[LINE_CAP];
    const size_t n = ArduinoJson::serializeJson(envelope_doc_, line, sizeof(line) - 1);
    if (n == 0 || n >= sizeof(line) - 1) return false;
    line[n] = '\n';
    const size_t line_len = n + 1;
    if (!io_.append(id_, day, line, line_len)) return false;
    bytes_today_ += line_len;
    return true;
}

bool SessionEventWriter::appendEvent(const char* type,
                                     ArduinoJson::JsonVariantConst payload) {
    if (!type || type[0] == '\0') return false;
    // slice-0267 item 3: short-circuit on a latched-dead writer. The only path
    // that sets this is a `recordDay` backend failure below; once dead, every
    // subsequent append returns false immediately so `bytes_today_` cannot
    // advance on stale state.
    if (writer_dead_) return false;

    const std::time_t ts = nowFn_();
    char day[SESSION_DAY_LEN];
    formatUtcDay(ts, day, sizeof(day));

    // Day index + cap-state recovery. On a new day (including first append
    // of this writer's life, and including a mid-day reboot bringing us
    // back here against an existing file), prime the counter from the
    // backend's measured file size. This is the reboot-recovery seam: a
    // session that crossed the hard cap earlier the same day stays capped.
    if (std::strcmp(day, last_written_day_) != 0) {
        if (!io_.hasRecordedDay(id_, day)) {
            if (!io_.recordDay(id_, day)) {
                // slice-0267 item 3: latch dead. A failed day-index persist
                // means the backend cannot record where the day started; any
                // subsequent append would race between a stale `bytes_today_`
                // and a half-indexed file. Terminal for the session.
                writer_dead_ = true;
                LOG_W("RECORDER", "writer latched dead: recordDay(%s, %s) failed",
                      id_.value, day);
                return false;
            }
        }
        std::snprintf(last_written_day_, sizeof(last_written_day_), "%s", day);
        bytes_today_ = io_.dayBytes(id_, day);
        soft_cap_logged_today_ = bytes_today_ >= SOFT_CAP_BYTES;
        hard_cap_logged_today_ = bytes_today_ >= HARD_CAP_BYTES;
    }

    // Hard cap latched: ADR-0246 decision 8 says "stops appending until the
    // day rolls". Return true because this is a designed state, not a
    // caller error; false would flood the caller with per-event errors.
    if (hard_cap_logged_today_) return true;

    // slice-0264: pooled envelope doc (member, not local). The AJ7 variant
    // pool warms to the largest-event size on the first few appends and stays
    // resident; subsequent clears reset the arena but do not shrink the
    // backing allocation. Payload is embedded by reference (not copied); the
    // caller's doc must stay alive through the serializeJson call below —
    // the recorder's log methods satisfy this by not clearing payload_doc_
    // between the embed and this function's return.
    envelope_doc_.clear();
    envelope_doc_["ts"] = static_cast<uint32_t>(ts);
    envelope_doc_["type"] = type;
    envelope_doc_["clock_source"] = clock::toString(clock::sourceThisBoot());
    if (!payload.isNull()) {
        envelope_doc_["payload"] = payload;
    } else {
        envelope_doc_["payload"].to<ArduinoJson::JsonObject>();
    }

    char line[LINE_CAP];
    const size_t n = ArduinoJson::serializeJson(envelope_doc_, line, sizeof(line) - 1);
    if (n == 0 || n >= sizeof(line) - 1) return false;
    line[n] = '\n';
    const size_t line_len = n + 1;

    // Hard cap crossing: drop the caller's line, emit `log.capped` in its
    // place, latch for the rest of the day. The cap event itself becomes
    // the last line of the day so the operator sees why.
    if (bytes_today_ + line_len > HARD_CAP_BYTES) {
        if (!emitCapEvent(EVENT_CAPPED, day, ts)) return false;
        hard_cap_logged_today_ = true;
        return true;
    }

    if (!io_.append(id_, day, line, line_len)) return false;
    bytes_today_ += line_len;

    // Soft cap crossing: the caller's line already landed; now append one
    // advisory `log.soft_cap` so later replay knows when the day crossed
    // the 5 MB mark. The advisory's own bytes are tallied against the hard
    // budget so the writer cannot overshoot via its own events.
    if (!soft_cap_logged_today_ && bytes_today_ >= SOFT_CAP_BYTES) {
        soft_cap_logged_today_ = true;
        // slice-0267 item 4: surface the soft-cap advisory failure. The
        // caller's event already landed, so appendEvent still returns true;
        // but losing the soft-cap mark silently would hide the forensic hint
        // that a day crossed the 5 MB line. LOG_W so operator serial sees it.
        if (!emitCapEvent(EVENT_SOFT_CAP, day, ts)) {
            LOG_W("RECORDER", "soft_cap advisory append failed for %s day %s",
                  id_.value, day);
        }
    }

    return true;
}

}  // namespace session
}  // namespace adversary
