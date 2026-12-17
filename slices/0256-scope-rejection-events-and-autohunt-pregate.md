---
id: '0256'
title: "Scope rejection events and handshake autohunt pre-gate"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

ADR-0246 decision 4 names a scope pre-gate on autohunt and two events
(`SCOPE_REJECTED` / `SCOPE_OVERRIDE`) as the recorded audit trail for each
scope decision. The autohunt that operators actually use is the handshake
screen's `AutoHunt` mode (state machine SCANNING -> LOCKING -> ATTACKING ->
NEXT_TARGET, candidate pick in `HandshakeScreen::selectNextTarget`), not a
separate module. This slice wires the gate in that selector and ships the
events end to end:

1. New `EventType::SCOPE_REJECTED` and `SCOPE_OVERRIDE`, new
   `ScopeDecisionEventData` payload, both strings registered in
   `eventTypeToString`.
2. `selectNextTarget` filters each candidate through `ScopeTable::in_scope`
   when the table is non-empty. Out-of-scope candidates are skipped,
   counted in a new `skippedOutOfScope_` bucket, and a `SCOPE_REJECTED` event
   is published with the AP's SSID/BSSID/channel and a short reason tag.
3. `SessionRecorder` subscribes to both event types, mapping them to
   `log.scope.rejected` / `log.scope.override` NDJSON lines on the active
   session.

`SCOPE_OVERRIDE` has no publisher in this slice: autohunt is unattended, so
an operator "override anyway" decision needs a manual-flow UI that is not
in scope here. Defining the event + the recorder mapping now means the
override slice (and any manual attack-screen pre-gate: deauth, evil-twin,
karma) can land the publisher without a second change to the event
plumbing.

Gate trigger: only when `ScopeTable::instance().size() > 0`. An empty table
means no scope was loaded this session, and autohunt keeps its current
behaviour (every target allowed, no events). An operator who loaded a
scope CSV by definition wants it enforced.

## Definition of Done

- **Given** an active session with a non-empty scope loaded, and a scan
  result with one AP whose SSID and BSSID are not in the table
- **When** `selectNextTarget` evaluates candidates
- **Then** that AP is filtered out, `skippedOutOfScope_` is incremented,
  and exactly one `SCOPE_REJECTED` event is published with the AP's SSID,
  BSSID, channel, and reason tag

- **Given** the same scan but with that AP's BSSID added to the scope table
- **When** `selectNextTarget` evaluates candidates
- **Then** the AP is NOT filtered by the scope gate (it may still be filtered
  by the existing capture/whitelist/open/backoff gates), and no
  `SCOPE_REJECTED` event is published for it

- **Given** no scope loaded (`ScopeTable::size() == 0`)
- **When** `selectNextTarget` evaluates any scan
- **Then** the scope gate is bypassed entirely: no `SCOPE_REJECTED` events,
  no change to `skippedOutOfScope_`, behaviour identical to pre-slice

- **Given** an active session recorder subscribed to the bus
- **When** a `SCOPE_REJECTED` event is published
- **Then** exactly one `log.scope.rejected` NDJSON line is appended with
  payload fields `kind` (`"ssid"` | `"bssid"` | `"channel"`), `ssid`,
  `bssid` (lowercase hex), `channel`, and `reason`

- **Given** an active session recorder subscribed to the bus
- **When** a `SCOPE_OVERRIDE` event is published (by any future caller)
- **Then** exactly one `log.scope.override` NDJSON line is appended with
  the same payload fields

- **Given** no active session (no writer)
- **When** either scope event is published
- **Then** no NDJSON line is appended

## Design

Footprint (CLAUDE.md §3.5): `selectNextTarget` runs in the handshake
autohunt loop; each in-scope check is one pass over the table's current
entries (cap 64 entries per ADR-0246 decision 4) against a 6-byte BSSID
or a bounded SSID string. No heap allocation. A single stack
`EventData` (~sizeof(EventData), < 512 B) + one `ArduinoJson::JsonDocument`
on the recorder side (~256 B) during publish. Two new
`EventBus::HandlerId` slots on the recorder. No contiguous ask.

**Payload struct.** New `ScopeDecisionEventData` in `event_data.h`:

```cpp
struct ScopeDecisionEventData {
    uint8_t kind;          // 0=Ssid, 1=Bssid, 2=Channel (matches scope::Target::Kind)
    char    ssid[33];      // populated when kind == Ssid, else empty
    uint8_t bssid[6];      // populated when kind == Bssid, else zero
    uint8_t channel;       // populated when kind == Channel, else target's channel
    char    reason[32];    // short tag, e.g. "autohunt_out_of_scope"
};
```

Added to the `EventData::payload` union as `scope`.

**Autohunt gate.** In `HandshakeScreen::selectNextTarget`, added as the
first filter after the per-candidate `rec` pointer is read and before the
existing captured/whitelist/open/backoff/scoring checks. Scope gate
semantics:

```cpp
auto& scope = scope::ScopeTable::instance();
if (scope.size() > 0) {
    const bool inScope =
        scope.in_scope(scope::Target::bssid(bssid[0], bssid[1], bssid[2],
                                            bssid[3], bssid[4], bssid[5])) ||
        scope.in_scope(scope::Target::ssid(ssidCstr));
    if (!inScope) {
        skippedOutOfScope_++;
        publishScopeRejected(ssidCstr, bssid, rec->primary, "autohunt_out_of_scope");
        continue;
    }
}
```

Filter order rationale: scope is the authorization layer. If the table
denies the candidate, no other reason to consider it matters, and the
rejection event is the honest record of that decision. Ordering it before
whitelist/open/backoff/scoring means `skippedOutOfScope_` always reflects
the scope truth, not whatever would have filtered it out anyway.

BSSID-match-OR-SSID-match: `ScopeTable::in_scope` only checks one `Target::Kind`
per call; an AP named in the CSV by its SSID string would not match a BSSID
lookup. One short-circuit `||` is cheaper than threading an aggregate check
into the table.

`publishScopeRejected` is a small file-local helper in
`handshake_screen.cpp`; it builds the `EventData` and calls
`EventBus::getInstance().publish`. Kept out of a shared utility until a
second publisher lands (rule-of-three not met).

**SCOPE_OVERRIDE as a declared-but-unpublished event.** The event is added
to the enum, the string table, and the recorder's handler map. No code
publishes it in this slice. Rationale: the operator-facing override flow
(manual attack screens with "scope denies this target, override?" prompts)
is a separate ADR touching deauth, evil_twin, karma, and the handshake
manual path. Shipping the event plumbing now keeps those future slices
narrowly focused on their UI concern, and keeps the pseudonymization
export tool's schema stable from day one. This is the same pattern
slice-0254 used for reserving `session.*` and slice-0253 for `log.*`.

**Recorder mapping.** Two new subscriptions in `attachToBus`, two new
handler-id slots, two new `log...` private writers. Handler bodies serialize
the payload with the inline MAC formatter from slice-0255 (now hit by three
call sites: handshake, credential, scope -- rule-of-three met; still a
single `snprintf("%02x:..",...)` statement each, not worth a utility
extraction yet).

**Reuse considered.** `ScopeTable::instance()` is already loaded by
`SessionManager`'s activated callback (slice-0248); nothing new to wire.
`EventBus::publish` from a UI loop is the same pattern `scanner_screen` and
others use. The handshake screen's skipped-reason counters are a long-
established pattern in this file (`skippedPmf_`, `skippedCaptured_`,
etc.); adding one more fits the same rhythm.

Rejected alternative: dispatch table of EventType -> handler inside
`SessionRecorder`. With six events now (four from slice-0255 plus the two
here) the table still costs more lines than the explicit subscribes save,
and the explicit form keeps grep-ability per event.

## Verification

Native unit tests extended in
`test/test_session_recorder/test_session_recorder.cpp`:

- `test_bus_scope_rejected_appends_log_scope_rejected`
- `test_bus_scope_override_appends_log_scope_override`
- `test_bus_scope_event_payload_fields_bssid_hex_and_reason`

Pure-selector tests cannot live in the session_recorder test binary
(`HandshakeScreen::selectNextTarget` pulls `WiFi` and the ESP IDF scan
cache). Behavioural coverage of the gate is the device smoke: with a
scope CSV loaded that lists one AP, one autohunt iteration shows
`skippedOutOfScope_` rising by `networksScanned - 1` and the session
NDJSON gains one `log.scope.rejected` line per non-matching AP. Device
verification is noted but not executed in this slice; it rides the
operator's next real hunt.

Device build gate: `pio run -e cardputer -j 2` must succeed and report
RAM/Flash delta vs slice-0255.

## As built

Shipped as designed.

- `EventType::SCOPE_REJECTED` (460) and `SCOPE_OVERRIDE` (461) added under a
  new "Session / Scope" block in `event_types.h`; both registered in
  `eventTypeToString`. `ScopeDecisionEventData` added to `event_data.h`
  and to the `EventData::payload` union as `scope`.
- `HandshakeScreen::selectNextTarget` filters each candidate through a
  BSSID-or-SSID scope check when `ScopeTable::instance().size() > 0`.
  Out-of-scope candidates increment `skippedOutOfScope_` and publish
  `SCOPE_REJECTED` with reason `"autohunt_out_of_scope"`. Empty scope
  preserves pre-slice behaviour.
- `publishScopeRejected` is a file-local anonymous-namespace helper in
  `handshake_screen.cpp`.
- `SessionRecorder::attachToBus` subscribes two new handlers; `logScopeDecision_`
  is shared between rejected and override, keyed on the type string parameter.
  Both map to `log.scope.rejected` / `log.scope.override`. `SCOPE_OVERRIDE` has
  no publisher yet (reserved for the manual-override slice).

Verification: `pio test -e native -f test_session_recorder` → 18/18 PASS in
2.93 s (added 3 scope tests on top of the 15 from slice-0255). `pio run -e
cardputer -j 2` → SUCCESS; RAM 24.0% (78752 B, +8 B over slice-0255),
Flash 80.9% (2703387 B, +1328 B over slice-0255).

Behavioural device verification of the autohunt gate rides the operator's
next real hunt with a loaded scope CSV: `skippedOutOfScope_` rises in
`updateAutoHunt()` logs and the active session's NDJSON gains
`log.scope.rejected` lines per non-matching AP.

## Amendment — 2026-12-14

Backfill of the CLAUDE.md §3.5 footprint posture for the `EventData` union
(ledger audit item). `ScopeDecisionEventData` measures 73 B, well under
the pre-slice max of 167 B held by `CredentialEventData`; `sizeof(union
payload)` is unchanged at 168 B after the slice. The 8 B RAM delta
recorded above is the two new `HandlerId` members on `SessionRecorder`
for `SCOPE_REJECTED` / `SCOPE_OVERRIDE`, not a union growth.
