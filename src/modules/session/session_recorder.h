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

#include <ArduinoJson.h>

#include "core/event_bus.h"
#include "core/event_data.h"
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

    /// Subscribe to the four module events this recorder maps to `log.*`
    /// NDJSON lines (slice-0255). Handlers short-circuit when no session is
    /// active; attaching is permanent for the recorder's lifetime on device.
    /// Returns false if any subscription fails (fail loud: a half-attached
    /// recorder would silently drop events).
    bool attachToBus(EventBus& bus);

    /// Undo `attachToBus`. Tests call this between cases; device code does not
    /// need to (the recorder lives for the process lifetime).
    void detachFromBus(EventBus& bus);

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

    // slice-0267: tri-state attach tracking. `NotAttempted` is the default and
    // the state tests exercise directly (recorder-as-pure-lifecycle, no bus);
    // `Attached` latches after a full-success subscribe fold; `Poisoned` is set
    // only when attachToBus is called and some subscribe failed. Poisoned
    // refuses to emplace a writer, so a half-attached recorder cannot produce a
    // selective blind spot (lifecycle logged, module events dropped). Tests
    // that drive lifecycle directly stay in NotAttempted and keep working.
    enum class AttachState : uint8_t { NotAttempted, Attached, Poisoned };
    AttachState attach_state_ = AttachState::NotAttempted;

    // Handler ids returned by EventBus::subscribe, kept so detachToBus can
    // unsubscribe them individually. INVALID_HANDLER_ID marks a slot that
    // was never subscribed (recorder not attached yet, or a specific
    // subscription failed).
    // slice-0265: dropped handler_scan_ (log.scan.completed was pure carousel
    // noise, no BSSIDs) and handler_rfid_audit_progress_ (16 lines per audit of
    // chatter; audit_completed + key_found carry everything a report needs).
    EventBus::HandlerId handler_handshake_;
    EventBus::HandlerId handler_credential_;
    EventBus::HandlerId handler_attack_state_;
    EventBus::HandlerId handler_scope_rejected_;
    EventBus::HandlerId handler_scope_override_;
    EventBus::HandlerId handler_rfid_key_found_;
    EventBus::HandlerId handler_rfid_audit_completed_;
    // slice-0266: Tier-3 operator-visible lifecycle coverage. EAPOL_CAPTURED is
    // deliberately left unsubscribed: it fires per-frame on M1 arrival and
    // HANDSHAKE_CAPTURED already covers the terminal event.
    EventBus::HandlerId handler_sd_error_;
    EventBus::HandlerId handler_ap_started_;
    EventBus::HandlerId handler_ap_stopped_;
    EventBus::HandlerId handler_client_connected_;
    EventBus::HandlerId handler_badge_hit_;
    EventBus::HandlerId handler_pmkid_;
    EventBus::HandlerId handler_attack_target_;
    EventBus::HandlerId handler_sniffer_started_;
    EventBus::HandlerId handler_sniffer_stopped_;
    EventBus::HandlerId handler_ble_attack_started_;
    EventBus::HandlerId handler_ble_attack_stopped_;
    EventBus::HandlerId handler_ir_tx_completed_;

    // slice-0264: pooled payload JsonDocument. AJ7 is heap-backed; a per-log
    // local JsonDocument churns alloc/free on every event and fragments the
    // ~43 KB post-WiFi contiguous slab. Making it a member lets the variant
    // pool warm to the largest payload shape (credential ~200 B) once and
    // stay resident. Cleared at the top of each logXxx_; by-reference embed
    // into the writer's envelope is valid for the duration of appendEvent.
    ArduinoJson::JsonDocument payload_doc_;

    void emitStart_(const CurrentSession& s);
    void emitResumed_(const CurrentSession& s);
    void emitEnd_();

    void logHandshakeCaptured_(const EventData& e);
    void logCredentialCaptured_(const EventData& e);
    void logAttackStateChanged_(const EventData& e);
    void logScopeDecision_(const char* type, const EventData& e);
    void logRfidKeyFound_(const EventData& e);
    void logRfidAuditCompleted_(const EventData& e);

    // slice-0266 handlers.
    void logSdError_(const EventData& e);
    void logApLifecycle_(const char* event, const EventData& e);
    void logClientConnected_(const EventData& e);
    void logBadgeHit_(const EventData& e);
    void logPmkidCaptured_(const EventData& e);
    void logAttackTargetSelected_(const EventData& e);
    void logSnifferStarted_(const EventData& e);
    void logSnifferStopped_(const EventData& e);
    void logBleAttackLifecycle_(const char* event, const EventData& e);
    void logIrTransmissionCompleted_(const EventData& e);
};

}  // namespace session
}  // namespace adversary
