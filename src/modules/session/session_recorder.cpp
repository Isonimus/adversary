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

constexpr const char* EVENT_SCAN_COMPLETED = "log.scan.completed";
constexpr const char* EVENT_HANDSHAKE_CAPTURED = "log.handshake.captured";
constexpr const char* EVENT_CREDENTIAL_CAPTURED = "log.credential.captured";
constexpr const char* EVENT_ATTACK_STATE_CHANGED = "log.attack.state_changed";
constexpr const char* EVENT_SCOPE_REJECTED = "log.scope.rejected";
constexpr const char* EVENT_SCOPE_OVERRIDE = "log.scope.override";
constexpr const char* EVENT_RFID_AUDIT_PROGRESS = "log.rfid.audit_progress";
constexpr const char* EVENT_RFID_KEY_FOUND = "log.rfid.key_found";
constexpr const char* EVENT_RFID_AUDIT_COMPLETED = "log.rfid.audit_completed";

const char* scopeKindName(uint8_t kind) {
    switch (kind) {
        case 0: return "ssid";
        case 1: return "bssid";
        case 2: return "channel";
        default: return "unknown";
    }
}

void formatMac(const uint8_t mac[6], char out[18]) {
    std::snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

const char* handshakeTypeName(uint8_t type) {
    switch (type) {
        case 0: return "4WAY";
        case 1: return "PMKID";
        case 2: return "EAPOL";
        default: return "UNKNOWN";
    }
}

void formatKey6(const uint8_t key[6], char out[18]) {
    std::snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
                  key[0], key[1], key[2], key[3], key[4], key[5]);
}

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
    , nowFn_(nullptr)
    , handler_scan_(EventBus::INVALID_HANDLER_ID)
    , handler_handshake_(EventBus::INVALID_HANDLER_ID)
    , handler_credential_(EventBus::INVALID_HANDLER_ID)
    , handler_attack_state_(EventBus::INVALID_HANDLER_ID)
    , handler_scope_rejected_(EventBus::INVALID_HANDLER_ID)
    , handler_scope_override_(EventBus::INVALID_HANDLER_ID)
    , handler_rfid_audit_progress_(EventBus::INVALID_HANDLER_ID)
    , handler_rfid_key_found_(EventBus::INVALID_HANDLER_ID)
    , handler_rfid_audit_completed_(EventBus::INVALID_HANDLER_ID)
    , payload_doc_() {}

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
    payload_doc_.clear();
    payload_doc_["name"] = s.name;
    payload_doc_["scope_csv"] = s.scope_csv;
    payload_doc_["clock_source"] = clock::toString(s.clock_source_at_start);
    payload_doc_["redact_on_export"] = s.redact_on_export;
    if (!writer_->appendEvent(EVENT_SESSION_START,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SESSION_START);
    }
}

void SessionRecorder::emitResumed_(const CurrentSession& s) {
    payload_doc_.clear();
    payload_doc_["resume_count"] = s.resume_count;
    payload_doc_["last_resumed_at"] = static_cast<int64_t>(s.last_resumed_at);
    if (!writer_->appendEvent(EVENT_SESSION_RESUMED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SESSION_RESUMED);
    }
}

void SessionRecorder::emitEnd_() {
    if (!writer_->appendEvent(EVENT_SESSION_END)) {
        logAppendFailure(EVENT_SESSION_END);
    }
}

bool SessionRecorder::attachToBus(EventBus& bus) {
    handler_scan_ = bus.subscribe(EventType::WIFI_SCAN_COMPLETED,
        [this](const EventData& e) { logScanCompleted_(e); });
    handler_handshake_ = bus.subscribe(EventType::HANDSHAKE_CAPTURED,
        [this](const EventData& e) { logHandshakeCaptured_(e); });
    handler_credential_ = bus.subscribe(EventType::CREDENTIAL_CAPTURED,
        [this](const EventData& e) { logCredentialCaptured_(e); });
    handler_attack_state_ = bus.subscribe(EventType::ATTACK_STATE_CHANGED,
        [this](const EventData& e) { logAttackStateChanged_(e); });
    handler_scope_rejected_ = bus.subscribe(EventType::SCOPE_REJECTED,
        [this](const EventData& e) { logScopeDecision_(EVENT_SCOPE_REJECTED, e); });
    handler_scope_override_ = bus.subscribe(EventType::SCOPE_OVERRIDE,
        [this](const EventData& e) { logScopeDecision_(EVENT_SCOPE_OVERRIDE, e); });
    handler_rfid_audit_progress_ = bus.subscribe(EventType::RFID_AUDIT_PROGRESS,
        [this](const EventData& e) { logRfidAuditProgress_(e); });
    handler_rfid_key_found_ = bus.subscribe(EventType::RFID_KEY_FOUND,
        [this](const EventData& e) { logRfidKeyFound_(e); });
    handler_rfid_audit_completed_ = bus.subscribe(EventType::RFID_AUDIT_COMPLETED,
        [this](const EventData& e) { logRfidAuditCompleted_(e); });
    const bool ok = handler_scan_ != EventBus::INVALID_HANDLER_ID
                 && handler_handshake_ != EventBus::INVALID_HANDLER_ID
                 && handler_credential_ != EventBus::INVALID_HANDLER_ID
                 && handler_attack_state_ != EventBus::INVALID_HANDLER_ID
                 && handler_scope_rejected_ != EventBus::INVALID_HANDLER_ID
                 && handler_scope_override_ != EventBus::INVALID_HANDLER_ID
                 && handler_rfid_audit_progress_ != EventBus::INVALID_HANDLER_ID
                 && handler_rfid_key_found_ != EventBus::INVALID_HANDLER_ID
                 && handler_rfid_audit_completed_ != EventBus::INVALID_HANDLER_ID;
    if (!ok) detachFromBus(bus);
    return ok;
}

void SessionRecorder::detachFromBus(EventBus& bus) {
    if (handler_scan_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_scan_);
        handler_scan_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_handshake_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_handshake_);
        handler_handshake_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_credential_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_credential_);
        handler_credential_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_attack_state_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_attack_state_);
        handler_attack_state_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_scope_rejected_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_scope_rejected_);
        handler_scope_rejected_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_scope_override_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_scope_override_);
        handler_scope_override_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_rfid_audit_progress_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_rfid_audit_progress_);
        handler_rfid_audit_progress_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_rfid_key_found_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_rfid_key_found_);
        handler_rfid_key_found_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_rfid_audit_completed_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_rfid_audit_completed_);
        handler_rfid_audit_completed_ = EventBus::INVALID_HANDLER_ID;
    }
}

void SessionRecorder::logScanCompleted_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["count"] = e.payload.scan.count;
    payload_doc_["duration_ms"] = e.payload.scan.duration;
    if (!writer_->appendEvent(EVENT_SCAN_COMPLETED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SCAN_COMPLETED);
    }
}

void SessionRecorder::logHandshakeCaptured_(const EventData& e) {
    if (!writer_.has_value()) return;
    char bssid[18];
    formatMac(e.payload.handshake.bssid, bssid);
    payload_doc_.clear();
    payload_doc_["ssid"] = e.payload.handshake.ssid;
    payload_doc_["bssid"] = bssid;
    payload_doc_["channel"] = e.payload.handshake.channel;
    payload_doc_["type"] = handshakeTypeName(e.payload.handshake.type);
    payload_doc_["filename"] = e.payload.handshake.filename;
    if (!writer_->appendEvent(EVENT_HANDSHAKE_CAPTURED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_HANDSHAKE_CAPTURED);
    }
}

void SessionRecorder::logCredentialCaptured_(const EventData& e) {
    if (!writer_.has_value()) return;
    char client_mac[18];
    formatMac(e.payload.credential.clientMac, client_mac);
    payload_doc_.clear();
    payload_doc_["ssid"] = e.payload.credential.ssid;
    payload_doc_["username"] = e.payload.credential.username;
    payload_doc_["password"] = e.payload.credential.password;
    payload_doc_["client_mac"] = client_mac;
    if (!writer_->appendEvent(EVENT_CREDENTIAL_CAPTURED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_CREDENTIAL_CAPTURED);
    }
}

void SessionRecorder::logAttackStateChanged_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["attack_type"] = e.payload.attack.attackType;
    payload_doc_["old_state"] = e.payload.attack.oldState;
    payload_doc_["new_state"] = e.payload.attack.newState;
    payload_doc_["packet_count"] = e.payload.attack.packetCount;
    if (!writer_->appendEvent(EVENT_ATTACK_STATE_CHANGED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_ATTACK_STATE_CHANGED);
    }
}

void SessionRecorder::logScopeDecision_(const char* type, const EventData& e) {
    if (!writer_.has_value()) return;
    char bssid[18];
    formatMac(e.payload.scope.bssid, bssid);
    payload_doc_.clear();
    payload_doc_["kind"] = scopeKindName(e.payload.scope.kind);
    payload_doc_["ssid"] = e.payload.scope.ssid;
    payload_doc_["bssid"] = bssid;
    payload_doc_["channel"] = e.payload.scope.channel;
    payload_doc_["reason"] = e.payload.scope.reason;
    if (!writer_->appendEvent(type, payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(type);
    }
}

void SessionRecorder::logRfidAuditProgress_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["sector"] = e.payload.rfidAuditProgress.sector;
    payload_doc_["keys_found"] = e.payload.rfidAuditProgress.keys_found;
    payload_doc_["elapsed_ms"] = e.payload.rfidAuditProgress.elapsed_ms;
    if (!writer_->appendEvent(EVENT_RFID_AUDIT_PROGRESS,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_RFID_AUDIT_PROGRESS);
    }
}

void SessionRecorder::logRfidKeyFound_(const EventData& e) {
    if (!writer_.has_value()) return;
    char keyHex[18];
    formatKey6(e.payload.rfidKeyFound.key, keyHex);
    payload_doc_.clear();
    payload_doc_["sector"] = e.payload.rfidKeyFound.sector;
    payload_doc_["is_key_b"] = static_cast<bool>(e.payload.rfidKeyFound.is_key_b);
    payload_doc_["key"] = keyHex;
    payload_doc_["key_index"] = e.payload.rfidKeyFound.key_index;
    if (!writer_->appendEvent(EVENT_RFID_KEY_FOUND,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_RFID_KEY_FOUND);
    }
}

void SessionRecorder::logRfidAuditCompleted_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["total_keys_found"] = e.payload.rfidAuditCompleted.total_keys_found;
    payload_doc_["sectors_fully_cracked"] = e.payload.rfidAuditCompleted.sectors_fully_cracked;
    payload_doc_["sectors_partially_cracked"] = e.payload.rfidAuditCompleted.sectors_partially_cracked;
    payload_doc_["sectors_uncracked"] = e.payload.rfidAuditCompleted.sectors_uncracked;
    payload_doc_["duration_ms"] = e.payload.rfidAuditCompleted.duration_ms;
    if (!writer_->appendEvent(EVENT_RFID_AUDIT_COMPLETED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_RFID_AUDIT_COMPLETED);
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
