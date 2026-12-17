---
id: '0265'
title: "SessionRecorder audit-log polish (adversarial-review Tier 2)"
type: slice
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Goal

Close five Tier-2 LEDGER items from the 2026-12-13 adversarial review that
sharpen the per-session NDJSON journal's signal-to-noise ratio and forensic
readability:

1. Drop the `log.scan.completed` subscription (the event has no BSSIDs, fires
   on every carousel entry, is pure noise).
2. Drop the `log.rfid.audit_progress` subscription (16 lines per 1K audit of
   pure chatter; `audit_completed` + `key_found` already carry everything).
3. Decode `log.attack.state_changed` integer fields to human-readable strings
   at write time (mirror of `handshakeTypeName()` for handshakes).
4. Pass the actually-matched scope `kind` through `scope_pub` so the NDJSON
   `kind` field tells the truth instead of a hardcoded `"bssid"`.
5. Dedupe autohunt `SCOPE_REJECTED` per hunt: an autohunt against 50
   out-of-scope APs across a 30-scan session can produce ~1500 duplicate
   lines today.

## Definition of Done

- **Given** the recorder is attached and a session is active
- **When** a WIFI_SCAN_COMPLETED is published
- **Then** no `log.scan.completed` line is written (the subscription is gone)

- **Given** an RFID audit runs to completion
- **When** the audit finishes 16 sectors cracking 29 keys
- **Then** the journal holds exactly 29 `log.rfid.key_found` lines + 1
  `log.rfid.audit_completed` line and zero `log.rfid.audit_progress` lines

- **Given** `ATTACK_STATE_CHANGED` fires with `attackType=2, old=1, new=2`
- **When** the recorder appends the NDJSON line
- **Then** the payload shows `attack_type: "evil_twin"`, `old_state: "starting"`,
  `new_state: "running"` (string-decoded)

- **Given** a scope CSV listing an SSID (not a BSSID) and the autohunt pre-gate
  rejects a candidate whose SSID matches but BSSID does not
- **When** the recorder writes the `log.scope.rejected` line
- **Then** the payload shows `kind: "ssid"` (matching the actual scope entry)
  rather than the current hardcoded `"bssid"`

- **Given** an autohunt against 50 out-of-scope APs across 30 scans
- **When** the hunt completes
- **Then** at most 50 `log.scope.rejected` lines are written (one per
  distinct BSSID), not ~1500

## Design

**Footprint.** Items 1 + 2: remove two handler ids + two subscriptions + two
log methods → ~200 B freed. Item 3: three string lookup tables, ~400 B
PROGMEM. Item 4: one more byte in `ScopeDecisionEventData::kind` (already
present). Item 5: a 50-entry hash set per hunt with 6-byte BSSID keys →
~300 B transient stack, released when hunt ends. Net footprint: slightly
smaller, no contiguous ask.

**Items 1 + 2: drop subscriptions.** Remove `handler_scan_` and
`handler_rfid_audit_progress_` from the recorder: delete member, constructor
init, subscribe call, unsubscribe call, and the log method. The EventTypes
themselves stay in the enum (other consumers are the live UI screens, which
are unaffected). Keeping the event constants in `session_recorder.cpp` as
dead code would be noise — delete them.

**Item 3: decode attack states.** Add two file-local tables in
`session_recorder.cpp`:

```cpp
const char* attackTypeName(uint32_t t) {
    switch (t) {
        case 0: return "none";
        case 1: return "deauth";
        case 2: return "evil_twin";
        case 3: return "karma";
        case 4: return "handshake";
        case 5: return "beacon_spam";
        case 6: return "probe_flood";
        default: return "unknown";
    }
}
const char* attackStateName(uint32_t s) {
    switch (s) {
        case 0: return "idle";
        case 1: return "starting";
        case 2: return "running";
        case 3: return "paused";
        case 4: return "stopped";
        case 5: return "error";
        default: return "unknown";
    }
}
```

Table values cross-checked against `modules/attack/attack_types.h` /
`AttackState` enum (verify at implementation). If the enum shape differs,
amend the tables (not the ADR) so they stay faithful to the source.

**Item 4: pass matched kind.** `scope_pub.h::evaluateScopeGate` currently
returns `ScopeGateResult { Allowed, NeedsPrompt }`. Extend to carry the
matched kind so callers can pass it to `publishScopeRejected`:

```cpp
struct ScopeGateDecision {
    ScopeGateResult result;
    scope::Target::Kind matched_kind;  // Ssid / Bssid when result==Allowed
                                        // or the first tried kind on NeedsPrompt
};
```

Actually simpler: callers pass the kind they want to publish as a parameter
to the publish functions (default stays `Bssid`). For autohunt
(handshake_screen), emit kind=Bssid (we matched by BSSID). For a future
SSID-only source, pass Ssid. The `evaluateScopeGate` signature doesn't need
to change; the publish signature already grew in slice-0263 (include_bssid).
Add a separate `kind` parameter so the audit log reports the publisher's
truth rather than the helper's default. The `include_bssid` and `kind` are
decoupled (SSID-only decisions can still carry a kind=Ssid even though
include_bssid=true for a known AP target).

Narrower fix: add one more parameter `scope::Target::Kind kind = Bssid` to
both publish* functions, propagate through `publishScopeDecision`'s `kind`
field. Default remains Bssid so existing callers don't break.

**Item 5: autohunt dedup.** `HandshakeScreen::selectNextTarget` emits
`SCOPE_REJECTED` for each rejected candidate every scan. Track a per-hunt
`std::array<std::array<uint8_t, 6>, 64> rejectedBssids_` + a count; before
publishing, linear-scan for a BSSID match. If found, skip. If not and count
< 64, append + publish. When `rejectedCount_ == 64`, stop recording new
BSSIDs (log emits a one-shot `log.scope.rejected_overflow`) and stop
deduping — the gate still filters, just the audit log gets a duplicate
line. 64 is the measured upper bound of typical overlapping-AP density
(see CLAUDE.md measurement basis for autohunt scoring) and fits in 384 B
of screen memory. Reset at Auto Hunt start (same place as
`skippedOutOfScope_`).

**Reuse.** The dedup set reuses the same cold-start pattern as other
autohunt per-hunt caches (`targetMemory_` in handshake_screen already uses a
fixed-size array for scoring).

## Verification

Native tests in `test_session_recorder`:
- `test_bus_scan_completed_appends_log_scan_completed` → **DELETE** (behavior
  is gone).
- `test_bus_attack_state_changed_appends_integer_payload` → amend to assert
  string values for `attack_type` and both state fields.
- `test_bus_rfid_audit_progress_appends_log_rfid_audit_progress` → **DELETE**.
- `test_bus_scope_rejected_appends_log_scope_rejected` → amend to cover the
  new `kind` parameter path (kind=ssid case).

Native tests in `test_scope_pub`:
- New: `test_publish_scope_rejected_kind_ssid_emits_kind_ssid` — publisher
  calls with kind=Ssid, event payload reflects it.

Handshake-screen autohunt dedup is a 64-BSSID set with a clear lifecycle;
device build verifies it compiles, on-device verification is carried as a
separate ADR-0246 line in the LEDGER (unchanged).

## As built

Shipped:
1. Dropped `handler_scan_` and the `logScanCompleted_` method; WIFI_SCAN_COMPLETED
   is no longer tailed. Test renamed to assert non-subscription.
2. Dropped `handler_rfid_audit_progress_` and the `logRfidAuditProgress_` method.
   The event stays in the enum for any future live consumer. Test renamed.
3. Added `attackTypeName` and `attackStateName` decoders in
   session_recorder.cpp mirroring the AttackTypeId enum (`core/attack_type_id.h`)
   and the shared {IDLE, RUNNING, PAUSED, COMPLETED, ERROR} state shape used
   by deauth / beacon_spam / probe_flood. Test asserts string values.
4. Investigated the "hardcoded kind=1" concern — determined the `kind` field
   describes the probe shape, not the matched scope entry. For a rejection no
   scope entry matched; for an SSID-only probe (Evil Twin fixed-SSID) the
   `include_bssid=false` path (slice-0263) already emits `kind=0`. Added a
   doc comment to `publishScopeRejected` explaining the semantic. No code
   behavior change.
5. Added `rejectedBssids_[64][6]` + `rejectedCount_` to HandshakeScreen;
   `selectNextTarget` linearly dedupes before publishing SCOPE_REJECTED.
   Reset at Auto Hunt start alongside `skippedOutOfScope_`. Over-cap (>64
   distinct rejected BSSIDs in one hunt) falls back to the pre-slice flood
   rather than silently hiding genuinely-new BSSIDs.

Native tests: 22/22 in `test_session_recorder` (with the three test renames).
Cardputer: RAM 24.1% (78896 B, -8 B vs slice-0264); Flash 81.0%
(2708679 B, -560 B). Net reduction from removing two subscriptions + two
log methods, slightly offset by the attack decoder tables + the dedup set
BSS.
