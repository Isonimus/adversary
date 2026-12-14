/**
 * @file session_event_writer.h
 * @brief Append-only NDJSON event log for a session (ADR-0033, ADR-0246,
 *        slices 0251-0252).
 *
 * One line per `appendEvent(type, payload)` call, written to
 * `/adversary/sessions/<id>/events-YYYY-MM-DD.ndjson` (slice-0252 per-day
 * rotation). Every line carries `ts`, `type`, `clock_source` (resolved per
 * call via `clock::sourceThisBoot()` so a GPS fix acquired mid-session
 * upgrades subsequent lines) and the caller's `payload` JSON object. A
 * session that spans midnight transparently rolls to the next day's file;
 * `meta.json.days[]` grows in write order on each new day.
 *
 * Backend split (`SessionEventIO`) mirrors `SessionIO`/`ScopeIO`: the
 * SD-backed implementation lives in `sd_session_event_io.{h,cpp}` under
 * `#ifdef ESP32`; native tests pass an in-memory stub. Per-day soft (5 MB)
 * and hard (10 MB) byte caps land as `log.soft_cap` / `log.capped` NDJSON
 * events (slice-0253); event-bus wiring is a later slice.
 */

#pragma once

#include <cstddef>
#include <ctime>

#include <ArduinoJson.h>

#include "modules/session/session_store.h"

namespace adversary {
namespace session {

// Width of "YYYY-MM-DD" + NUL. Public so backends can size their own buffers.
constexpr size_t SESSION_DAY_LEN = 11;

/// Backend the writer flushes bytes through, and queries/updates the session's
/// per-day index through. Keeps native tests off SD and off SessionStore.
class SessionEventIO {
public:
    virtual ~SessionEventIO() = default;

    /// Append `len` bytes to `/adversary/sessions/<id>/events-<day>.ndjson`.
    /// `day` is a NUL-terminated "YYYY-MM-DD". Returns false if the session
    /// directory does not exist (the writer must not create one: a missing
    /// dir means the operator's log would be silently redirected), or if the
    /// underlying write fails.
    virtual bool append(const SessionId& id, const char* day,
                        const char* bytes, size_t len) = 0;

    /// True if `day` is already listed in `meta.json.days[]` for this
    /// session. Lets the writer skip a redundant meta rewrite when today's
    /// entry was persisted on a prior boot.
    virtual bool hasRecordedDay(const SessionId& id, const char* day) = 0;

    /// Append `day` to `meta.json.days[]` for this session (in write order,
    /// not sorted). Returns false if the meta write fails; the writer then
    /// returns false to its caller without writing any bytes, so a day does
    /// not get half-recorded.
    virtual bool recordDay(const SessionId& id, const char* day) = 0;

    /// Current size of `events-<day>.ndjson` for this session in bytes, or
    /// 0 if the file does not exist. Called by the writer on each day
    /// transition to recover the per-day byte counter across reboots.
    virtual size_t dayBytes(const SessionId& id, const char* day) = 0;
};

class SessionEventWriter {
public:
    SessionEventWriter(SessionEventIO& io, const SessionId& id);

    /// Append one event. `type` is the caller's short string (e.g. "scan.start").
    /// `payload` is any JSON value; pass an empty variant to omit, which emits
    /// `"payload":{}`. Returns false on serialization overflow, missing
    /// session dir, or day-index persistence failure (fail loud: no
    /// half-serialized lines, no silent dir creation, no half-recorded days).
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
    // Cache of the day tag the writer last wrote under, so the fast path
    // (same-day append) skips both `hasRecordedDay` and `recordDay`. Empty
    // string at construction forces a backend check on the first append.
    char last_written_day_[SESSION_DAY_LEN];
    // Per-day byte counter and cap latches (slice-0253). Primed from the
    // backend's `dayBytes` on each day transition so a reboot mid-day does
    // not grant a second budget.
    size_t bytes_today_;
    bool soft_cap_logged_today_;
    bool hard_cap_logged_today_;
    // slice-0267 item 3: latched-dead state. Set when `recordDay` fails mid-
    // session; `appendEvent` short-circuits to false thereafter so the writer
    // does not retry against a stale `bytes_today_`. Terminal for the session:
    // operator restarts the session to recover.
    bool writer_dead_;

    // slice-0264: pooled envelope JsonDocument. AJ7's variant pool is
    // heap-backed; a per-append JsonDocument churns alloc/free every event and
    // fragments the ~43 KB post-WiFi contiguous slab. Making it a member lets
    // the pool warm to the largest-event size (~300 B) once and stay resident.
    // Cleared at the top of each append; never destroyed until the writer is.
    ArduinoJson::JsonDocument envelope_doc_;

    // Write one envelope for `type` with an empty payload, straight through
    // to the backend, bypassing the cap check. Used to emit `log.soft_cap`
    // and `log.capped` without recursing into the cap logic.
    bool emitCapEvent(const char* type, const char* day, std::time_t ts);
};

}  // namespace session
}  // namespace adversary
