/**
 * @file session_recorder.cpp
 * @brief Session-lifecycle NDJSON recorder implementation.
 */

#include "modules/session/session_recorder.h"

#include <ArduinoJson.h>

#ifdef ESP32
#include "utils/log.h"
#endif

#include "utils/clock_source.h"

namespace adversary {
namespace session {

namespace {

constexpr const char* EVENT_SESSION_START = "session.start";
constexpr const char* EVENT_SESSION_RESUMED = "session.resumed";
constexpr const char* EVENT_SESSION_END = "session.end";

// Fail-loud posture for lifecycle appends: log once on failure and move on.
// The session has already transitioned at the SessionStore layer; returning
// the error upstream would corrupt its state for a bookkeeping failure.
void logAppendFailure(const char* event) {
#ifdef ESP32
    LOG_W("RECORDER", "lifecycle append failed: %s", event);
#else
    (void)event;
#endif
}

}  // namespace

SessionRecorder::SessionRecorder(SessionEventIO& io)
    : io_(io)
    , writer_()
    , nowFn_(nullptr) {}

void SessionRecorder::onSessionActivated(const CurrentSession& s) {
    writer_.emplace(io_, s.id);
    if (nowFn_) writer_->setNowForTest(nowFn_);
    if (s.resume_count == 0) {
        emitStart_(s);
    } else {
        emitResumed_(s);
    }
}

void SessionRecorder::onSessionEnded() {
    if (!writer_.has_value()) return;
    emitEnd_();
    writer_.reset();
}

void SessionRecorder::emitStart_(const CurrentSession& s) {
    ArduinoJson::JsonDocument doc;
    doc["name"] = s.name;
    doc["scope_csv"] = s.scope_csv;
    doc["clock_source"] = clock::toString(s.clock_source_at_start);
    doc["redact_on_export"] = s.redact_on_export;
    if (!writer_->appendEvent(EVENT_SESSION_START, doc.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SESSION_START);
    }
}

void SessionRecorder::emitResumed_(const CurrentSession& s) {
    ArduinoJson::JsonDocument doc;
    doc["resume_count"] = s.resume_count;
    doc["last_resumed_at"] = static_cast<int64_t>(s.last_resumed_at);
    if (!writer_->appendEvent(EVENT_SESSION_RESUMED, doc.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SESSION_RESUMED);
    }
}

void SessionRecorder::emitEnd_() {
    if (!writer_->appendEvent(EVENT_SESSION_END)) {
        logAppendFailure(EVENT_SESSION_END);
    }
}

#ifdef ESP32

namespace {
SdSessionEventIO& deviceIO() {
    static SdSessionEventIO io;
    return io;
}
}  // namespace

SessionRecorder& SessionRecorder::instance() {
    static SessionRecorder recorder(deviceIO());
    return recorder;
}

#endif  // ESP32

}  // namespace session
}  // namespace adversary
