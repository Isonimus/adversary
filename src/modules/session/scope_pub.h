/**
 * @file scope_pub.h
 * @brief Shared scope gate predicate + SCOPE_REJECTED / SCOPE_OVERRIDE publishers.
 *
 * ADR-0258: autohunt (slice-0256) and the four manual attack screens
 * (slice-0259-0262) all need the same yes/no scope check and the same audit
 * publish shape. One header-only helper keeps them in lockstep so a change to
 * the audit field order touches exactly one file. The payload shape is
 * `ScopeDecisionEventData` (core/event_data.h); publishers write via
 * EventBus::publish so the main-loop dispatch stays single-threaded.
 */

#pragma once

#include <cstdint>
#include <cstring>

#include "core/event_bus.h"
#include "core/event_data.h"
#include "core/event_types.h"
#include "modules/session/scope_table.h"

namespace adversary {
namespace session {

/// Result of the gate check at a manual attack's start path.
enum class ScopeGateResult : uint8_t {
    Allowed,       ///< Scope table is empty, or the target matched on BSSID or SSID.
    NeedsPrompt,   ///< Scope is active and the target matched nothing — prompt the operator.
};

/// Pure predicate: empty table always allows (no active session scope);
/// otherwise a BSSID or SSID match allows and anything else needs a prompt.
/// Mirrors the autohunt pre-gate in handshake_screen.cpp selectNextTarget().
///
/// `check_bssid = false` skips the BSSID path entirely (slice-0263): Fixed-SSID
/// evil twin has no real BSSID to check, and passing a synthetic value would
/// silently bypass the gate when an operator's scope CSV happens to contain
/// that sentinel. SSID-only callers pass a dummy bssid parameter; its value is
/// ignored.
inline ScopeGateResult evaluateScopeGate(const char* ssid, const uint8_t bssid[6],
                                         uint8_t /*channel*/,
                                         bool check_bssid = true) {
    auto& table = scope::ScopeTable::instance();
    if (table.size() == 0) return ScopeGateResult::Allowed;

    if (check_bssid) {
        const bool bssidMatch = table.in_scope(
            scope::Target::bssid(bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]));
        if (bssidMatch) return ScopeGateResult::Allowed;
    }

    if (ssid && ssid[0] != '\0' && table.in_scope(scope::Target::ssid(ssid))) {
        return ScopeGateResult::Allowed;
    }
    return ScopeGateResult::NeedsPrompt;
}

namespace detail {

/// One impl serves both SCOPE_REJECTED and SCOPE_OVERRIDE: they carry identical
/// payloads and differ only in the EventType the downstream classifier uses.
/// `include_bssid = false` (slice-0263) emits `kind = 0 (Ssid)` with a zeroed
/// bssid field, used by Fixed-SSID evil twin where there is no real target MAC.
inline void publishScopeDecision(EventType type, const char* ssid,
                                 const uint8_t bssid[6], uint8_t channel,
                                 const char* reason, bool include_bssid) {
    EventData e(type);
    e.payload.scope.kind = include_bssid ? 1 /*Bssid*/ : 0 /*Ssid*/;
    std::strncpy(e.payload.scope.ssid, ssid ? ssid : "", sizeof(e.payload.scope.ssid) - 1);
    e.payload.scope.ssid[sizeof(e.payload.scope.ssid) - 1] = '\0';
    if (include_bssid) {
        std::memcpy(e.payload.scope.bssid, bssid, 6);
    } else {
        std::memset(e.payload.scope.bssid, 0, 6);
    }
    e.payload.scope.channel = channel;
    std::strncpy(e.payload.scope.reason, reason ? reason : "",
                 sizeof(e.payload.scope.reason) - 1);
    e.payload.scope.reason[sizeof(e.payload.scope.reason) - 1] = '\0';
    EventBus::getInstance().publish(e);
}

}  // namespace detail

/// Publish SCOPE_REJECTED for a silently-filtered autohunt candidate.
/// `include_bssid=false` emits `kind=ssid` with a zeroed bssid (slice-0263).
/// When `include_bssid=true`, the `kind` field defaults to `bssid` — which
/// is correct when the gate matched by BSSID. Callers who matched by SSID or
/// know their decision is SSID-shaped should pass include_bssid=false even
/// when they have a real BSSID in hand, so the audit log tells the truth
/// about WHICH scope entry drove the decision (slice-0265).
inline void publishScopeRejected(const char* ssid, const uint8_t bssid[6],
                                 uint8_t channel, const char* reason,
                                 bool include_bssid = true) {
    detail::publishScopeDecision(EventType::SCOPE_REJECTED, ssid, bssid, channel,
                                 reason, include_bssid);
}

/// Publish SCOPE_OVERRIDE after the operator accepted an out-of-scope override.
inline void publishScopeOverride(const char* ssid, const uint8_t bssid[6],
                                 uint8_t channel, const char* reason,
                                 bool include_bssid = true) {
    detail::publishScopeDecision(EventType::SCOPE_OVERRIDE, ssid, bssid, channel,
                                 reason, include_bssid);
}

}  // namespace session
}  // namespace adversary
