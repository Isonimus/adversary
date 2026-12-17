---
id: '0246'
title: "SessionRecorder operator UX, scope source, and enforcement policy"
type: architecture
status: accepted
date: 2026-12-12
supersedes: []
superseded_by: []
---

## Context

ADR-0033 locked the SessionRecorder architecture: NDJSON event log + `meta.json`
on SD, the device writes raw, the dashboard interprets. v0.14.0 is the build-out
release for that log surface (events emitted, Engagement wrapper, evidence hashing).
What ADR-0033 deliberately left open is the **operator-facing shape**: how a session
is created, how scope is loaded, what the operator sees while recording, what the
device does when something happens out of scope, and how the whole thing behaves
across reboots and SD-space pressure.

Two ledger items held the UX questions in open form: `autohunt-scope-allowlist`
(Reddit `u/rachelmorgan-68`, 2026-12-06, asking for an explicit AP allowlist for
authorized testing) and `pmf-scanner-badge` (issue #82, 2026-12-12, asking the RSN
parser's MFPC/MFPR bits be surfaced in the scanner UI). Discussing them end-to-end
with the SessionRecorder UX showed they are facets of the same surface: the allowlist
is the engagement scope the Recorder already needs; the PMF badge is target-posture
context the operator wants both in the scanner *and* in the deliverable report.

This ADR decides the operator-UX + scope-policy layer for v0.14.0 SessionRecorder,
and folds the two community-requested items into the same epic as consumers of the
same primitive. Design-first per CLAUDE.md §4; the build is slice-sized work that
will reference this ADR.

## Decision

1. **Carousel entry.** SessionRecorder gets its own top-level carousel tile titled
   "Sessions". The list screen shows the active session (if any) first, then saved
   sessions newest-first with a one-line scope summary (`N SSIDs · duration · event
   count`), then "New session". Per-row actions: resume (if the session's `state`
   is active), open read-only, delete (cascades the NDJSON + `meta.json`; captures
   on SD are kept, only their session-tag reference is dropped).

2. **REC indicator in the top status bar.** While a session is recording, a red dot
   (1 Hz slow blink, not static) sits in the top status bar on every screen. A
   second badge (amber triangle) appears when the current screen's target is not
   covered by the active session's scope.

3. **Scope source.** At session start the operator picks a CSV file from
   `/config/*.csv` on SD. One file-picker, one format, same CSV also serves the
   autohunt allowlist item. CSV schema: one target per row, columns
   `kind,value,note`, where `kind ∈ {ssid, bssid, bssid_prefix, channel_range}`.
   A missing or empty `/config/` directory shows the operator a one-line "no scope
   files on SD" message and offers to start the session with an empty scope
   (which behaves per decision 4).

4. **Scope enforcement: warned-then-logged.** An out-of-scope offensive action
   (deauth, evil twin, captive portal, karma, autohunt attack) shows a non-blocking
   warning modal that the operator must dismiss. The action then proceeds, and
   both the warning and the override acknowledgement are themselves events
   (`SCOPE_WARNING`, `SCOPE_OVERRIDE`) in the NDJSON log. An empty scope is treated
   as "everything is out of scope" for warning purposes, so an operator who skipped
   the scope wizard is still told what they are about to do.

5. **Session-less mode: allow, discard.** When no session is active every capture
   and attack flow behaves exactly as it does today; no events are appended
   anywhere (no shadow log, no implicit session file). The absence of a session is
   itself the honest signal that the device is not in audit-trail mode.

6. **Clock trust.** At session start, if no reliable time source has been seen this
   boot (no GPS fix, no prior sync), a modal tells the operator "clock is RTC-only,
   timestamp drift unknown" and requires acknowledgement. Every event in the
   NDJSON carries a `clock_source` field (`gps`, `ntp_prior`, `rtc_only`), so the
   dashboard can flag unreliable segments in the report. Hardening the clock
   (GPS-sync requirement, sync-on-dashboard-connect) is deferred.

7. **PMF signal integration.** The RSN parser's MFPC/MFPR bits (already in
   `NetworkInfo` per ADR-0153) surface as a badge on each scanner row and a full
   row in the network-detail view. Taxonomy as requested in issue #82: `HARD`
   (RSN + MFPR=1 or SAE AKM), `TRAN` (PSK+SAE AKMs with MFPC=1, MFPR=0), `VULN`
   (RSN + MFPC=0, MFPR=0, PSK), `OPEN` (no RSN IE). A per-row PMF snapshot rides
   alongside each `WIFI_NETWORK_FOUND` event so the deliverable report can carry
   target-posture context without a second pass.

8. **Storage rotation: one NDJSON file per calendar day.** `meta.json` indexes the
   per-day files in the order they were written. A session that spans midnight
   rolls the file; event ordering stays monotonic because timestamps are the sort
   key, not the filename. Per-session size cap: soft at 5 MB per day, hard at
   10 MB per day; on hard cap the Recorder emits one `LOG_CAPPED` event and stops
   appending until the day rolls (capture flows keep working).

9. **Reboot recovery.** On boot, if a `meta.json` under
   `/sessions/*/meta.json` has `state: active`, the Recorder auto-resumes that
   session and emits a `RESUMED_AFTER_REBOOT` event. If two auto-resumes happen
   inside 10 minutes the Recorder stops and prompts the operator (resume once
   more, end the session, or discard), on the reasoning that two crashes in a
   row is a real fault that the operator needs to see.

10. **Pseudonymization.** Each session's `meta.json` carries a `redact_on_export`
    boolean. On-device storage is always raw. When `true`, the dashboard's export
    bundle (NDJSON + `meta.json` + zipped captures) replaces SSIDs and BSSIDs
    with a stable per-session HMAC-SHA256 hash (truncated to 8 bytes hex),
    seeded by a per-session random key stored in `meta.json`. The flag is set at
    session creation and immutable for the life of the session so re-exports
    stay consistent.

## Consequences

- **Deliverable report has first-class scope.** Every event in the NDJSON carries
  `in_scope: true|false` (per decision 4's warning path), so the dashboard can
  separate "what we were asked to do" from "what else we touched" without the
  operator curating the log by hand.
- **One scope primitive, two consumers.** The CSV + `meta.json.scope` block feeds
  both the Recorder's in-scope tagging *and* the autohunt allowlist filter
  (next slice under this epic). A third consumer (`lan-active-mode` ARP sweep
  gating) composes naturally when it lands; the rule-of-three check from
  CLAUDE.md §3 is satisfied at two, with the third already named.
- **CSV picks up operator-authored scope lists.** Operators can prepare engagement
  scopes on a laptop and drop them on the SD; the device has no scope-editor
  screen in this epic. A device-side editor is deferred until a real workflow
  needs one.
- **Warned-then-logged defuses the "operators disable it" risk.** Hard-blocking
  turns scope enforcement into a feature that gets turned off; silent-logging
  misses the pedagogical moment. Warning is the moment the operator notices and
  the log captures the override regardless of their choice.
- **Clock modal is honest about the current limit.** Timestamps are the audit
  trail, and GPS-sync is not yet hardened; telling the operator up-front beats
  shipping a report whose provenance claim is quietly wrong. The `clock_source`
  field lets the dashboard mark affected segments without blocking today.
- **Daily rotation keeps NDJSON files tractable** for the dashboard's reader and
  for SD-space budgeting. The 10 MB hard cap bounds a single runaway day; the
  event that reports the cap is itself in the log so the operator can see why
  later events are missing.
- **Reboot recovery stays conservative.** One recoverable reboot in a long
  engagement is normal (battery swap, probe glitch); two inside 10 minutes
  is a signal worth stopping on so the operator does not accrue events into
  a session they no longer trust.
- **Pseudonymization is designed in, not bolted on.** Because the key lives in
  `meta.json` from creation, re-exports and shared bundles stay consistent, and
  there is no on-device recomputation at export time. On-device data is
  untouched so the operator can still work with raw identifiers in the field.
- **Memory posture.** Each decision above fits inside the CLAUDE.md §3.5 heap
  rules: the CSV loader allocates a short-lived bounded buffer (parsed into a
  fixed-cap in-RAM scope table of ~32 entries, each ~96 B, ~3 KB resident
  while active), the REC indicator is a single-glyph status-bar draw (no heap),
  the PMF badge adds 2-3 chars per scanner row (no new allocation), and the
  NDJSON writer streams to SD line-by-line (no buffered-log growth). No
  decision here asks for a post-WiFi-init contiguous slab > 8 KB.

## Alternatives considered

- **Scope wizard on-device** (compose the allowlist by multi-selecting scanner
  rows). Rejected for v0.14.0: the UX is heavier than one file-picker, and
  operators already compose engagement scope on a laptop. Reconsider if a
  "no SD" or "no laptop" workflow surfaces.
- **Hard-block out-of-scope actions.** Rejected per decision 4 rationale: the
  classification is operator-supplied, not legal-grade, and hard-blocking
  encourages disabling the feature.
- **Implicit always-on shadow session when none is active** (decision 5
  alternative). Rejected: produces a log the operator did not ask for and has
  no scope metadata, which is worse than no log. The explicit presence of a
  session is the honest signal.
- **Per-session-file (one NDJSON per session, no rotation).** Rejected per
  decision 8: multi-day engagements produce a file that is painful for the
  dashboard to stream and for SD to repack if it fragments.
- **Device-side scope editor** (decision 3 alternative). Deferred, not rejected;
  CSV-first is the minimum useful surface.
- **Hash identifiers on-device at write time** (decision 10 alternative).
  Rejected: the operator loses the raw identifiers they need in the field for
  triage and the key still has to live somewhere, so the attack surface is the
  same but the operator-UX is worse.

## Consumers (slices to open under this epic)

- Sessions carousel + list + scope wizard screens.
- CSV scope loader + in-RAM scope table + `in_scope` decision helper.
- REC indicator + out-of-scope warning badge in the status bar.
- Clock-source modal at session start + `clock_source` field in the NDJSON writer.
- Per-day rotation + `LOG_CAPPED` event path.
- Reboot auto-resume + two-in-ten-minutes operator prompt.
- Pseudonymization key in `meta.json` + dashboard export redaction.
- Autohunt scope-filter pre-gate consuming the scope table (decision 4 plumbing
  on the autohunt rotator), with `SCOPE_REJECTED` + `SCOPE_OVERRIDE` events.
- PMF badge in scanner row + detail view + per-row PMF snapshot alongside
  `WIFI_NETWORK_FOUND`.

The first two land in v0.14.0 alongside the SessionRecorder core; the autohunt
filter and the PMF badge are v0.15.0 followers (they consume primitives this
ADR introduces but are not on the SessionRecorder shipping critical path).
