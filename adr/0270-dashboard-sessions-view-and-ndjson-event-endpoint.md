---
id: '0270'
title: "Dashboard sessions view and NDJSON event endpoint"
type: architecture
status: accepted
date: 2026-12-14
supersedes: []
superseded_by: []
---

## Context

The SessionRecorder landed across slices 0254-0268 and now writes
`/adversary/sessions/<id>/events-YYYY-MM-DD.ndjson` plus `meta.json` on every
in-scope engagement. At merge of slice-0268 the recorder has **zero consumers**:
nothing on-device browses an older session, and no external tool can read the
NDJSON unless the operator pulls the SD card and opens the files by hand. The
operator-visible deliverable ADR-0246 promised (a report their customer can
read) is one dashboard view away.

The web dashboard that would host that view already exists but was a different
beast when the recorder's shape was decided. Today:

- The shell ships **100% from flash** via PlatformIO `embed_files`
  (ADR-0168, slice-0169): `index.html`, `login.html`, `index.css`,
  `dashboard.js`, ~47 KB total in `.rodata`. The SD serving path was deleted
  (commit `39f6446`); there is no SD override, no deploy-sync step, no
  "files missing" fallback. Edits ride the firmware release.
- Routes land under `/api/*` served by the Arduino `WebServer` the
  `ServerManager` owns (`src/modules/server/server_manager.cpp:228-270`),
  gated by form-cookie auth (ADR-0170 / slice-0171), 4 concurrent sessions,
  30 min idle / 12 h absolute TTL. Plain HTTP on AP `192.168.4.1:80`.
- The existing data pattern is **poll JSON off the SD**: `/api/files/{captures,
  handshakes,packets,logs,wardriving}` list and detail routes. No SSE, no
  WebSocket, no streaming surface yet.
- The dashboard itself is vanilla JS + CSS, no build step, no state model.
  The Cinder rewrite epic is drafted in the ledger but not started; a
  parallel REST-API epic is proposed alongside it.
- Flash budget is live: cardputer is at **81.2% of 3 MB** post-slice-0268.
  Every new asset or endpoint competes with the rest of the feature backlog
  for ~600 KB of remaining image.

Two further ADR-0246 primitives constrain the dashboard contract:

- Per-day NDJSON files **rotate at midnight** with 5 MB soft / 10 MB hard
  cap per day; `meta.json.days[]` grows in write order so the file list is
  authoritative on disk. The dashboard must enumerate `days[]`, not guess
  file names.
- Each session's `meta.json` carries a `redact_on_export` boolean and an
  HMAC key for SSID/BSSID pseudonymization. **On-device storage is always
  raw**; pseudonymization is an export-boundary operation. The live view
  this ADR designs therefore reads raw and does not pseudonymize.

## Decision

Add a new `/api/sessions/*` route family and a vanilla-JS sessions view on
the existing dashboard. Scope is **read-only browsing of the recorder's
output**: list sessions, read `meta.json`, stream events from one day's
NDJSON. No live push, no export, no write operations.

1. **Route family.** Four routes, all `GET`, all auth-gated:

   | Path | Returns |
   |---|---|
   | `/api/sessions` | JSON array of session summaries. One entry per `/adversary/sessions/*/meta.json`, newest first by `created_at`. Fields: `id`, `name`, `created_at`, `ended_at`, `state`, `scope_csv`, `resume_count`, `redact_on_export`, `days[]`, `total_bytes`. Mirrors `SessionStore::listSessions` plus the per-day file size sum. |
   | `/api/sessions/<id>/meta` | The full `meta.json` for one session, served verbatim from SD. |
   | `/api/sessions/<id>/events?day=YYYY-MM-DD&offset=<bytes>&limit=<bytes>` | The decision 2 streaming surface below. |
   | `/api/sessions/<id>/days` | JSON array of `{day, bytes}` pairs from `meta.json.days[]` plus a stat of each file. Thin wrapper so the view can draw a day-picker without parsing `meta.json` itself. |

   Route paths follow the existing `/api/files/*` convention (noun-plural,
   positional id, sub-resource); no new paradigm. **Zero write routes** in
   this ADR: the dashboard never mutates session state.

2. **Streaming shape: chunked NDJSON passthrough.** The events endpoint
   reads `events-<day>.ndjson` from `offset` and writes raw bytes to the
   socket with `Transfer-Encoding: chunked` and `Content-Type:
   application/x-ndjson`. **No reparse, no rewrap, no JSON array.** The
   dashboard receives the exact bytes it would see in an export.

   Response headers: `X-Session-Day-Bytes` (total file size at request
   time) and `X-Session-Day-Next-Offset` (where the client should resume).
   A client that asks for `offset >= total` gets `204 No Content` and the
   same two headers. The handler never buffers the whole file: it streams
   ~4 KB chunks from SD through the socket (same cadence
   `/api/files/handshakes/<name>` uses for pcap bodies).

   Rejected: wrap in a JSON array. Wrapping costs heap + CPU on a device
   where the post-WiFi contiguous slab is ~43 KB (CLAUDE.md §3.5), and
   breaks the "same bytes on wire as in the file" property that makes
   the export ADR trivial.

3. **Pagination by file byte offset.** The `offset` parameter is a count
   of bytes, not events. Newline boundaries are enforced server-side
   (the handler seeks to `offset`, advances to the next `\n+1` if it
   landed mid-line, and emits `X-Session-Day-Next-Offset` at an
   NDJSON-line boundary so the client's resume is always clean).

   Rationale:

   - **Stateless on-device.** The recorder does not track reader cursors;
     the client owns its position. A disconnect is cheap to resume.
   - **Aligned with rotation.** Day files are append-only within a day
     and immutable thereafter; byte offsets are stable once the day
     rotates.
   - **Soft/hard cap tolerant.** A `LOG_CAPPED` event marks the hard-cap
     line in the file; the byte-offset model reads it like any other
     line without special-casing.

   `limit` (default 64 KB, hard max 256 KB per request) is advisory; the
   handler emits full lines, not a cut byte count. Clients poll by
   reissuing with the returned `Next-Offset` until `204`.

   Rejected: event-index cursor. Fragile across rotations and `LOG_CAPPED`
   gaps; forces the recorder to track state the dashboard can compute.

4. **Flash cost disclosed up front.** The sessions view is new HTML + JS
   added to `dashboard_dev/`. Measured bound: **~15 KB** `embed_files`
   delta (one new section in `index.html` + one route module in
   `dashboard.js`; CSS reuses the existing tokens). Verified at
   implementation time; if the measured delta exceeds 20 KB the ADR is
   amended, not the slice.

5. **Vanilla JS, no Cinder entanglement.** The sessions view ships as
   additive code on the current dashboard: one new tab/section in
   `index.html`, one fetch-and-render module in `dashboard.js`. The
   Cinder rewrite epic is out of scope here; when it lands, it will
   subsume the vanilla view like it subsumes the other pollers. This
   ADR does nothing that makes that rewrite harder.

6. **No SSE, no WebSocket, in this ADR.** The operator workflow this
   view serves ("browse yesterday's engagement, show the client")
   is historical, not live. Live tail is a `/api/events` epic concern
   (REST-API epic in the ledger) and compounds poorly with a dashboard
   that cannot yet consume push. Polling the events endpoint with
   `offset`-resume covers an active session's recent-activity view at
   the operator's own cadence.

7. **Export is a separate ADR.** `/api/sessions/<id>/export` (zip bundle
   of `meta.json` + all day NDJSON + referenced capture files, with
   `redact_on_export` HMAC-SHA256 pseudonymization applied at this
   boundary per ADR-0246 decision 10) is the natural next step but
   carries enough of its own weight (zip packaging, HMAC key handling,
   capture-bundle inclusion, flash cost of the HMAC pass) to deserve
   its own ADR. Scope here is read-only browsing.

## Consequences

- **One primitive, three views.** The chunked NDJSON passthrough is the
  on-wire representation for the live view, for the eventual export,
  and for any future off-device analysis script. One encoding, no
  translation.
- **Dashboard cost stays bounded.** ~15 KB `embed_files` delta on top of
  the current ~47 KB shell. At 81.2% flash use, this is comfortable;
  future dashboard chunks will share the same budget check.
- **Fail-loud posture preserved.** The events endpoint reads SD directly;
  an SD error surfaces as HTTP 500 with a diagnostic line, not a silent
  empty response (CLAUDE.md §3). The `/api/sessions` list skips meta.json
  files that fail to parse and logs each skip; it does not fabricate a
  summary row.
- **Pseudonymization-at-boundary invariant holds.** The live view reads
  raw on-device bytes. Any UI that must hide identifiers (e.g. a shared
  screenshot) is the export ADR's problem, not this one's.
- **Rotation and cap events are first-class.** `LOG_CAPPED` and the
  per-day structure show up as ordinary NDJSON lines; the view renders
  them without special scaffolding.
- **No auth model change.** Form-cookie session from ADR-0170 covers
  every new route; `handler_sessions_*` registers inside the existing
  auth-gated route block.
- **Heap footprint (CLAUDE.md §3.5): small.** Steady state: no new
  resident allocation; the handlers use short-lived stack buffers
  (char `path[96]`, chunk buffer `uint8_t[4096]` reused per request).
  Peak: one 4 KB chunk during an events read, well under the ~43 KB
  post-WiFi contiguous slab. No new String, no new vector, no new
  pool.

## Rejected alternatives

- **JSON-array wrapper for events.** Reparse on-device costs heap and
  CPU; reparse on the wire breaks the file-identical invariant that
  makes the export ADR cheap. Pass-through is always right when the
  storage format is already line-oriented JSON.
- **SSE live tail in this ADR.** Two independent concerns (storage
  browsing and live push) collapsed into one would double the surface
  area and gate the first consumer on a decision the ledger's
  REST-API epic should own. Defer.
- **Event-index pagination.** Treating NDJSON events as a stable
  indexed stream would require the recorder to maintain a per-session
  count field, bump it on every append, and reconcile after a
  `LOG_CAPPED` or a rotation. Byte offset reads the file as it is.
- **Cinder-first.** The Cinder rewrite epic replaces the entire
  dashboard runtime; gating the sessions view on it would gate
  ADR-0246's deliverable report on an unrelated rebuild. Cinder stays
  deferred; the vanilla additive view ships now and migrates with the
  rest when the time comes.
- **Separate `/api/journal/*` namespace.** Considered to decouple the
  on-wire shape from `SessionStore`. Rejected: the journal is a
  property of a session; a sibling namespace would duplicate id
  handling and auth wiring for no operator-visible gain.

## Follow-ups

- **slice-0270 (implementation).** Add the four routes + the vanilla-JS
  view. Native tests on the route resolver, the offset-to-line
  snapping, the list-summary serialization, and the 204 boundary.
  On-device: build and open the dashboard, confirm an existing
  session's events render.
- **ADR-TBD (session export bundle).** Zip of `meta.json` +
  `events-*.ndjson` + referenced capture files, with HMAC-SHA256
  pseudonymization applied when `redact_on_export: true`. Owns the
  zip library choice, the HMAC pass, and the capture-inclusion
  policy.
- **ADR-TBD (live push / `/api/events` SSE).** When a live-tail
  operator workflow is needed. Independent of this ADR; the events
  endpoint here is the historical companion.
- **Ledger follow-up: delete the `/adversary/dashboard` SD label in
  `src/utils/storage_overview.h:62`.** The label is inert now that
  the shell is flash-only; keeping it misleads the storage-overview
  screen. Not blocking.

## Amendment — 2026-12-14: implementation slice is 0271, not 0270

The Follow-ups list above names "slice-0270 (implementation)". That was
a numbering collision: this ADR itself took id 0270, and the next free
id when the implementation slice was scaffolded was 0271. The
implementation lives at
`slices/0271-dashboard-sessions-view-and-events-endpoint.md`; the
Follow-ups bullet should be read as pointing there.
