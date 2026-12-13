/**
 * @file session_recorder.h
 * @brief Session-lifecycle NDJSON recorder (ADR-0246, slice-0254).
 *
 * Bridges `SessionStore`'s `OnSessionActivated` / `OnSessionEnded` callbacks to a
 * `SessionEventWriter`, emitting `session.start`, `session.resumed`, and
 * `session.end` lines on the session's per-day NDJSON file. Start-vs-resumed is
 * decided from `CurrentSession::resume_count`: `createSession` fires activated
 * with `resume_count == 0`; both `resumeSession` and `installActiveFromDisk`
 * fire it with `resume_count >= 1`. The `OnSessionResumed` callback stays
 * unused here to avoid double-firing on the boot rehydration path.
 *
 * Module-level events (SCAN_COMPLETED, HANDSHAKE_CAPTURED, CREDENTIAL_CAPTURED,
 * ATTACK_STATE_CHANGED) are a later slice: this one is lifecycle-only, pure
 * plumbing.
 *
 * Heap footprint (CLAUDE.md §3.5): one resident `std::optional<SessionEventWriter>`
 * (~100 B when active, ~1 B when idle) plus one owned `SdSessionEventIO` on
 * device (empty struct). No contiguous ask.
 */

#pragma once

#include <optional>

#include "modules/session/session_event_writer.h"
#include "modules/session/session_store.h"
#ifdef ESP32
#include "modules/session/sd_session_event_io.h"
#endif

namespace adversary {
namespace session {

class SessionRecorder {
public:
    /// Construct bound to the given backend (device SD or test stub). Not a
    /// singleton: the device build exposes a Meyers-local instance via
    /// `instance()` below; native tests construct one directly.
    explicit SessionRecorder(SessionEventIO& io);

    /// Fires on `OnSessionActivated`. Emits `session.start` when
    /// `s.resume_count == 0` (fresh create), else `session.resumed`.
    /// Constructs the per-session writer in both cases.
    void onSessionActivated(const CurrentSession& s);

    /// Fires on `OnSessionEnded`. Emits `session.end` then drops the writer.
    void onSessionEnded();

    /// True while a writer is bound (session is active and the recorder has a
    /// place to append).
    bool isActive() const { return writer_.has_value(); }

    /// Non-owning view of the active writer, or nullptr if none. Reserved for
    /// consumer wiring in a later slice; this slice does not call it.
    SessionEventWriter* writer() { return writer_.has_value() ? &writer_.value() : nullptr; }

    /// Test seam: override the wall clock. Applied to the writer the next
    /// time one is constructed (one per session). Fresh writers inherit it.
    using NowFn = std::time_t (*)();
    void setNowForTest(NowFn fn) { nowFn_ = fn; }

#ifdef ESP32
    /// Device-side Meyers singleton with an owned SD-backed IO.
    static SessionRecorder& instance();
#endif

private:
    SessionEventIO& io_;
    std::optional<SessionEventWriter> writer_;
    NowFn nowFn_;

    void emitStart_(const CurrentSession& s);
    void emitResumed_(const CurrentSession& s);
    void emitEnd_();
};

}  // namespace session
}  // namespace adversary
