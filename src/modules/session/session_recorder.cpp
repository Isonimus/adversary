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

// slice-0265: EVENT_SCAN_COMPLETED and EVENT_RFID_AUDIT_PROGRESS dropped.
constexpr const char* EVENT_HANDSHAKE_CAPTURED = "log.handshake.captured";
constexpr const char* EVENT_CREDENTIAL_CAPTURED = "log.credential.captured";
constexpr const char* EVENT_ATTACK_STATE_CHANGED = "log.attack.state_changed";
constexpr const char* EVENT_SCOPE_REJECTED = "log.scope.rejected";
constexpr const char* EVENT_SCOPE_OVERRIDE = "log.scope.override";
constexpr const char* EVENT_RFID_KEY_FOUND = "log.rfid.key_found";
constexpr const char* EVENT_RFID_AUDIT_COMPLETED = "log.rfid.audit_completed";
// slice-0266: Tier-3 operator-visible lifecycle events.
constexpr const char* EVENT_SD_ERROR = "log.sd.error";
constexpr const char* EVENT_AP_STARTED = "log.ap.started";
constexpr const char* EVENT_AP_STOPPED = "log.ap.stopped";
constexpr const char* EVENT_CLIENT_CONNECTED = "log.client.connected";
constexpr const char* EVENT_BADGE_HIT = "log.badge.hit";
constexpr const char* EVENT_PMKID_CAPTURED = "log.pmkid.captured";
constexpr const char* EVENT_ATTACK_TARGET_SELECTED = "log.attack.target_selected";
constexpr const char* EVENT_SNIFFER_STARTED = "log.sniffer.started";
constexpr const char* EVENT_SNIFFER_STOPPED = "log.sniffer.stopped";
constexpr const char* EVENT_BLE_ATTACK_STARTED = "log.ble_attack.started";
constexpr const char* EVENT_BLE_ATTACK_STOPPED = "log.ble_attack.stopped";
constexpr const char* EVENT_IR_TX_COMPLETED = "log.ir.transmission_completed";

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

// slice-0265: decode attack_type ids. Values mirror AttackTypeId in
// core/attack_type_id.h; keep in sync if that enum grows.
const char* attackTypeName(uint32_t t) {
    switch (t) {
        case 0: return "deauth";
        case 1: return "beacon_spam";
        case 2: return "probe_flood";
        case 3: return "handshake";
        case 6: return "deauth_packet";
        default: return "unknown";
    }
}

// slice-0265: decode attack-state ids. All attack modules share the same
// {IDLE, RUNNING, PAUSED, COMPLETED, ERROR} shape (0..4).
const char* attackStateName(int s) {
    switch (s) {
        case 0: return "idle";
        case 1: return "running";
        case 2: return "paused";
        case 3: return "completed";
        case 4: return "error";
        default: return "unknown";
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
    , handler_handshake_(EventBus::INVALID_HANDLER_ID)
    , handler_credential_(EventBus::INVALID_HANDLER_ID)
    , handler_attack_state_(EventBus::INVALID_HANDLER_ID)
    , handler_scope_rejected_(EventBus::INVALID_HANDLER_ID)
    , handler_scope_override_(EventBus::INVALID_HANDLER_ID)
    , handler_rfid_key_found_(EventBus::INVALID_HANDLER_ID)
    , handler_rfid_audit_completed_(EventBus::INVALID_HANDLER_ID)
    , handler_sd_error_(EventBus::INVALID_HANDLER_ID)
    , handler_ap_started_(EventBus::INVALID_HANDLER_ID)
    , handler_ap_stopped_(EventBus::INVALID_HANDLER_ID)
    , handler_client_connected_(EventBus::INVALID_HANDLER_ID)
    , handler_badge_hit_(EventBus::INVALID_HANDLER_ID)
    , handler_pmkid_(EventBus::INVALID_HANDLER_ID)
    , handler_attack_target_(EventBus::INVALID_HANDLER_ID)
    , handler_sniffer_started_(EventBus::INVALID_HANDLER_ID)
    , handler_sniffer_stopped_(EventBus::INVALID_HANDLER_ID)
    , handler_ble_attack_started_(EventBus::INVALID_HANDLER_ID)
    , handler_ble_attack_stopped_(EventBus::INVALID_HANDLER_ID)
    , handler_ir_tx_completed_(EventBus::INVALID_HANDLER_ID)
    , payload_doc_() {}

void SessionRecorder::onSessionActivated(const CurrentSession& s) {
    // slice-0267 item 1 + 9: refuse to emplace a writer when the bus attach
    // failed. A half-attached recorder would silently drop every module event
    // while still writing lifecycle lines, which is exactly the selective
    // blind spot CLAUDE.md §3's fail-loud invariant forbids.
    if (attach_state_ == AttachState::Poisoned) {
#ifdef ESP32
        LOG_E("RECORDER", "refusing to activate session %s: bus attach failed",
              s.id.value);
#endif
        return;
    }
    // slice-0267 item 2: end-before-overwrite guard. Unreachable today
    // (lifecycle is end-before-activate), but defensive against a future
    // resume-without-end path that would otherwise orphan the old writer.
    if (writer_.has_value()) {
        emitEnd_();
        writer_.reset();
    }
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
    // slice-0267 item 8: surface saturation. MAX_RESUME_COUNT is the pin point;
    // emit the sidecar only when hit so audit replay can grep for the capped
    // sessions without false positives at count 254 and below.
    if (s.resume_count == MAX_RESUME_COUNT) {
        payload_doc_["resume_count_saturated"] = true;
    }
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
    handler_rfid_key_found_ = bus.subscribe(EventType::RFID_KEY_FOUND,
        [this](const EventData& e) { logRfidKeyFound_(e); });
    handler_rfid_audit_completed_ = bus.subscribe(EventType::RFID_AUDIT_COMPLETED,
        [this](const EventData& e) { logRfidAuditCompleted_(e); });
    handler_sd_error_ = bus.subscribe(EventType::SD_ERROR,
        [this](const EventData& e) { logSdError_(e); });
    handler_ap_started_ = bus.subscribe(EventType::AP_STARTED,
        [this](const EventData& e) { logApLifecycle_(EVENT_AP_STARTED, e); });
    handler_ap_stopped_ = bus.subscribe(EventType::AP_STOPPED,
        [this](const EventData& e) { logApLifecycle_(EVENT_AP_STOPPED, e); });
    handler_client_connected_ = bus.subscribe(EventType::CLIENT_CONNECTED,
        [this](const EventData& e) { logClientConnected_(e); });
    handler_badge_hit_ = bus.subscribe(EventType::BADGE_HIT,
        [this](const EventData& e) { logBadgeHit_(e); });
    handler_pmkid_ = bus.subscribe(EventType::PMKID_CAPTURED,
        [this](const EventData& e) { logPmkidCaptured_(e); });
    handler_attack_target_ = bus.subscribe(EventType::ATTACK_TARGET_SELECTED,
        [this](const EventData& e) { logAttackTargetSelected_(e); });
    handler_sniffer_started_ = bus.subscribe(EventType::SNIFFER_STARTED,
        [this](const EventData& e) { logSnifferStarted_(e); });
    handler_sniffer_stopped_ = bus.subscribe(EventType::SNIFFER_STOPPED,
        [this](const EventData& e) { logSnifferStopped_(e); });
    handler_ble_attack_started_ = bus.subscribe(EventType::BLE_ATTACK_STARTED,
        [this](const EventData& e) { logBleAttackLifecycle_(EVENT_BLE_ATTACK_STARTED, e); });
    handler_ble_attack_stopped_ = bus.subscribe(EventType::BLE_ATTACK_STOPPED,
        [this](const EventData& e) { logBleAttackLifecycle_(EVENT_BLE_ATTACK_STOPPED, e); });
    handler_ir_tx_completed_ = bus.subscribe(EventType::IR_TRANSMISSION_COMPLETED,
        [this](const EventData& e) { logIrTransmissionCompleted_(e); });
    const bool ok = handler_handshake_ != EventBus::INVALID_HANDLER_ID
                 && handler_credential_ != EventBus::INVALID_HANDLER_ID
                 && handler_attack_state_ != EventBus::INVALID_HANDLER_ID
                 && handler_scope_rejected_ != EventBus::INVALID_HANDLER_ID
                 && handler_scope_override_ != EventBus::INVALID_HANDLER_ID
                 && handler_rfid_key_found_ != EventBus::INVALID_HANDLER_ID
                 && handler_rfid_audit_completed_ != EventBus::INVALID_HANDLER_ID
                 && handler_sd_error_ != EventBus::INVALID_HANDLER_ID
                 && handler_ap_started_ != EventBus::INVALID_HANDLER_ID
                 && handler_ap_stopped_ != EventBus::INVALID_HANDLER_ID
                 && handler_client_connected_ != EventBus::INVALID_HANDLER_ID
                 && handler_badge_hit_ != EventBus::INVALID_HANDLER_ID
                 && handler_pmkid_ != EventBus::INVALID_HANDLER_ID
                 && handler_attack_target_ != EventBus::INVALID_HANDLER_ID
                 && handler_sniffer_started_ != EventBus::INVALID_HANDLER_ID
                 && handler_sniffer_stopped_ != EventBus::INVALID_HANDLER_ID
                 && handler_ble_attack_started_ != EventBus::INVALID_HANDLER_ID
                 && handler_ble_attack_stopped_ != EventBus::INVALID_HANDLER_ID
                 && handler_ir_tx_completed_ != EventBus::INVALID_HANDLER_ID;
    if (!ok) {
        detachFromBus(bus);
        // slice-0267 item 1: partial-attach failure poisons the recorder.
        // Subsequent onSessionActivated calls refuse to emplace a writer so
        // the half-blind recorder cannot produce a selective blind spot. A
        // later re-attach that succeeds returns the recorder to Attached;
        // re-detach from Attached returns it to NotAttempted (back to the
        // never-wired default, which still activates normally).
        attach_state_ = AttachState::Poisoned;
        return false;
    }
    attach_state_ = AttachState::Attached;
    return true;
}

void SessionRecorder::detachFromBus(EventBus& bus) {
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
    if (handler_rfid_key_found_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_rfid_key_found_);
        handler_rfid_key_found_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_rfid_audit_completed_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_rfid_audit_completed_);
        handler_rfid_audit_completed_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_sd_error_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_sd_error_);
        handler_sd_error_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_ap_started_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_ap_started_);
        handler_ap_started_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_ap_stopped_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_ap_stopped_);
        handler_ap_stopped_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_client_connected_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_client_connected_);
        handler_client_connected_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_badge_hit_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_badge_hit_);
        handler_badge_hit_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_pmkid_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_pmkid_);
        handler_pmkid_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_attack_target_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_attack_target_);
        handler_attack_target_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_sniffer_started_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_sniffer_started_);
        handler_sniffer_started_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_sniffer_stopped_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_sniffer_stopped_);
        handler_sniffer_stopped_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_ble_attack_started_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_ble_attack_started_);
        handler_ble_attack_started_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_ble_attack_stopped_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_ble_attack_stopped_);
        handler_ble_attack_stopped_ = EventBus::INVALID_HANDLER_ID;
    }
    if (handler_ir_tx_completed_ != EventBus::INVALID_HANDLER_ID) {
        bus.unsubscribe(handler_ir_tx_completed_);
        handler_ir_tx_completed_ = EventBus::INVALID_HANDLER_ID;
    }
    // slice-0267 item 1: detach from Attached returns to NotAttempted (default).
    // Detach from Poisoned stays Poisoned until a re-attach succeeds; tests
    // can observe both transitions via the public attachToBus return value.
    if (attach_state_ == AttachState::Attached) {
        attach_state_ = AttachState::NotAttempted;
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
    // slice-0265: string-decoded at write time so post-engagement reports are
    // readable without carrying the enum source around.
    payload_doc_["attack_type"] = attackTypeName(e.payload.attack.attackType);
    payload_doc_["old_state"] = attackStateName(e.payload.attack.oldState);
    payload_doc_["new_state"] = attackStateName(e.payload.attack.newState);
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

void SessionRecorder::logRfidKeyFound_(const EventData& e) {
    if (!writer_.has_value()) return;
    char keyHex[18];
    formatKey6(e.payload.rfidKeyFound.key, keyHex);
    payload_doc_.clear();
    payload_doc_["sector"] = e.payload.rfidKeyFound.sector;
    // slice-0267 item 7: defence in depth against a future non-boolean sentinel
    // in is_key_b. static_cast<bool> would map any non-zero value to true;
    // explicit `!= 0` documents the contract.
    payload_doc_["is_key_b"] = (e.payload.rfidKeyFound.is_key_b != 0);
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

void SessionRecorder::logSdError_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["status"] = e.payload.sdStatus.status;
    payload_doc_["free_bytes"] = e.payload.sdStatus.freeBytes;
    if (!writer_->appendEvent(EVENT_SD_ERROR,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SD_ERROR);
    }
}

void SessionRecorder::logApLifecycle_(const char* event, const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["ssid"] = e.payload.network.ssid;
    if (!writer_->appendEvent(event, payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(event);
    }
}

void SessionRecorder::logClientConnected_(const EventData& e) {
    if (!writer_.has_value()) return;
    // karma_ap and evil_twin emit with ssid in payload.network.ssid; the
    // ClientEventData union member is reserved for future dhcp-join paths.
    payload_doc_.clear();
    payload_doc_["ssid"] = e.payload.network.ssid;
    if (!writer_->appendEvent(EVENT_CLIENT_CONNECTED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_CLIENT_CONNECTED);
    }
}

void SessionRecorder::logBadgeHit_(const EventData& e) {
    if (!writer_.has_value()) return;
    char targetMac[18];
    formatMac(e.payload.badgeHit.target_mac, targetMac);
    payload_doc_.clear();
    payload_doc_["kind"] = e.payload.badgeHit.kind;
    payload_doc_["tier"] = e.payload.badgeHit.tier;
    payload_doc_["target_kind"] = e.payload.badgeHit.target_kind;
    payload_doc_["target_mac"] = targetMac;
    payload_doc_["label"] = e.payload.badgeHit.label;
    payload_doc_["reason"] = e.payload.badgeHit.reason;
    if (!writer_->appendEvent(EVENT_BADGE_HIT,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_BADGE_HIT);
    }
}

void SessionRecorder::logPmkidCaptured_(const EventData& e) {
    if (!writer_.has_value()) return;
    char bssid[18];
    formatMac(e.payload.handshake.bssid, bssid);
    payload_doc_.clear();
    payload_doc_["ssid"] = e.payload.handshake.ssid;
    payload_doc_["bssid"] = bssid;
    payload_doc_["channel"] = e.payload.handshake.channel;
    if (!writer_->appendEvent(EVENT_PMKID_CAPTURED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_PMKID_CAPTURED);
    }
}

void SessionRecorder::logAttackTargetSelected_(const EventData& e) {
    if (!writer_.has_value()) return;
    char bssid[18];
    formatMac(e.payload.attackTarget.bssid, bssid);
    payload_doc_.clear();
    payload_doc_["target_screen"] = e.payload.attackTarget.targetScreen;
    payload_doc_["ssid"] = e.payload.attackTarget.ssid;
    payload_doc_["bssid"] = bssid;
    payload_doc_["channel"] = e.payload.attackTarget.channel;
    if (!writer_->appendEvent(EVENT_ATTACK_TARGET_SELECTED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_ATTACK_TARGET_SELECTED);
    }
}

void SessionRecorder::logSnifferStarted_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    // packet_sniffer stashes the target channel in payload.packet.type at start.
    payload_doc_["channel"] = e.payload.packet.type;
    if (!writer_->appendEvent(EVENT_SNIFFER_STARTED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SNIFFER_STARTED);
    }
}

void SessionRecorder::logSnifferStopped_(const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["packet_count"] = e.payload.packet.count;
    if (!writer_->appendEvent(EVENT_SNIFFER_STOPPED,
                              payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(EVENT_SNIFFER_STOPPED);
    }
}

void SessionRecorder::logBleAttackLifecycle_(const char* event, const EventData& e) {
    if (!writer_.has_value()) return;
    payload_doc_.clear();
    payload_doc_["provider"] = e.payload.attack.attackType;
    payload_doc_["packet_count"] = e.payload.attack.packetCount;
    if (!writer_->appendEvent(event, payload_doc_.as<ArduinoJson::JsonVariantConst>())) {
        logAppendFailure(event);
    }
}

void SessionRecorder::logIrTransmissionCompleted_(const EventData&) {
    if (!writer_.has_value()) return;
    if (!writer_->appendEvent(EVENT_IR_TX_COMPLETED)) {
        logAppendFailure(EVENT_IR_TX_COMPLETED);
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
