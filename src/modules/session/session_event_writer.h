/**
 * @file session_event_writer.h
 * @brief Append-only NDJSON event log for a session (ADR-0033, ADR-0246, slice-0251).
 *
 * One line per `appendEvent(type, payload)` call, written to
 * `/adversary/sessions/<id>/events.ndjson`. Every line carries `ts`, `type`,
 * `clock_source` (resolved per call via `clock::sourceThisBoot()` so a GPS fix
 * acquired mid-session upgrades subsequent lines) and the caller's `payload`
 * JSON object.
 *
 * Backend split (`SessionEventIO`) mirrors `SessionIO`/`ScopeIO`: the
 * SD-backed implementation lives in `sd_session_event_io.{h,cpp}` under
 * `#ifdef ESP32`; native tests pass an in-memory stub. This slice ships the
 * writer primitive only: event-bus wiring and per-day rotation
 * (`events-YYYY-MM-DD.ndjson` + `meta.json.days[]`) are follow-on slices
 * (ADR-0246 decision 8).
 */

#pragma once

#include <cstddef>
#include <ctime>

#include <ArduinoJson.h>

#include "modules/session/session_store.h"

namespace adversary {
namespace session {

/// Backend the writer flushes bytes through. Keeps native tests off SD.
class SessionEventIO {
public:
    virtual ~SessionEventIO() = default;

    /// Append `len` bytes to `/adversary/sessions/<id>/events.ndjson`. Returns
    /// false if the session directory does not exist (the writer must not
    /// create one: a missing dir means the operator's log would be silently
    /// redirected), or if the underlying write fails.
    virtual bool append(const SessionId& id, const char* bytes, size_t len) = 0;
};

class SessionEventWriter {
public:
    SessionEventWriter(SessionEventIO& io, const SessionId& id);

    /// Append one event. `type` is the caller's short string (e.g. "scan.start").
    /// `payload` is any JSON value; pass an empty variant to omit, which emits
    /// `"payload":{}`. Returns false on serialization overflow or backend
    /// failure (fail loud: no half-serialized lines, no silent dir creation).
    bool appendEvent(const char* type, ArduinoJson::JsonVariantConst payload);

    /// Convenience overload: event with no payload.
    bool appendEvent(const char* type) {
        return appendEvent(type, ArduinoJson::JsonVariantConst());
    }

    /// Test seam: override the wall clock the writer stamps `ts` with.
    using NowFn = std::time_t (*)();
    void setNowForTest(NowFn fn) { nowFn_ = fn; }

private:
    SessionEventIO& io_;
    SessionId id_;
    NowFn nowFn_;
};

}  // namespace session
}  // namespace adversary
