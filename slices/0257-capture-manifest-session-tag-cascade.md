---
id: '0257'
title: "Capture-manifest session_tag cascade"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Make capture rows in `manifest.bin` carry the id of the session that produced them, and
wire `SessionStore::setOnSessionDeleted` through to `ManifestStore` so that deleting a
session nulls the tag on its rows (capture data stays; session reference goes). This
closes the slice-0247 deferral (LEDGER): "SessionRecorder: deleteSession capture-manifest
cascade" and gives every follow-on tool (dashboard, exporter) a grouping key.

## Definition of Done

- **Given** a session is active and the recorder has stamped its id into
  `CaptureRegistry::setActiveSessionTag`
- **When** `addHandshake` persists a new `HandshakeRecord` through
  `persistRecordFromMetadata` or `persistStatus`
- **Then** the record's `session_tag` field holds the session id, and
  `flags2 & RF2_HAS_SESSION_TAG` is set

- **Given** no session is active (tag nulled via `setActiveSessionTag(nullptr)` on
  session end)
- **When** a new record is persisted
- **Then** `session_tag` is zero and `RF2_HAS_SESSION_TAG` is clear

- **Given** a `ManifestStore` with three records: two tagged for session `A`, one tagged
  for session `B`
- **When** `clearSessionTag("A")` runs
- **Then** both `A` records have cleared tag + flag, the `B` record is untouched, and all
  three still pass `handshakeRecordValid`

## Design

**Footprint.** Zero heap. One `char[21]` on each `HandshakeRecord`, carved from the
existing post-CRC `reserved[30]` pad (no format bump, pre-existing records parse with the
flag bit clear and the tag field read as zero). `ManifestStore::clearSessionTag` streams
through the manifest reusing `readEach`'s one-open pattern + one `writeAt` per match; no
auxiliary buffer. Contiguous ask: none.

**Field width.** Session ids are `YYYYMMDD_HHMMSS_XXXX` = 20 chars + NUL, per
`session_store.cpp:47`. 21 bytes fits in the post-CRC pad and leaves 9 bytes for the
next carve. A new constant `SESSION_TAG_LEN = 21` lives in `handshake_record.h` so
`manifest_store` is not coupled to `session_store.h` (the storage tree stays pure data,
not aware of the session module).

**Post-CRC vs CRC-covered.** The tag sits after `crc`, alongside `flags2`. Rationale:
session tag is bookkeeping metadata, not capture truth — a torn write leaves a row in the
wrong session, not corrupt. Making the tag CRC-covered would require `FORMAT_VERSION = 3`
and would drop every v2 record on next open, which is a hostile migration for a field
that already has a safe "untagged" default.

**Stamping sites.** `CaptureRegistry::persistRecordFromMetadata` (the re-capture hot
path) and `CaptureRegistry::persistStatus` (the deferred-bootstrap first state change)
are the only two places that build a fresh `HandshakeRecord`. Both learn to call a
file-local `stampSessionTag(rec)` that reads the registry's cached `activeSessionTag_`
and either copies it in + sets the flag, or zeros both. No code path appends to the
manifest without going through one of these two.

**Session wiring.** `SessionManager::SessionManager()` already installs
`setOnSessionActivated` / `setOnSessionEnded` lambdas (session_manager.cpp:99). Chain in:
- activated → `CaptureRegistry::getInstance().setActiveSessionTag(s.id.value)`
- ended → `setActiveSessionTag(nullptr)`
- new `setOnSessionDeleted` → calls `CaptureRegistry::getInstance().clearSessionTag(id.value)`
  which forwards to `ManifestStore::clearSessionTag`.

`setOnSessionDeleted` was previously unused on device (slice-0247 left it wired through
native tests only); this slice is its first consumer.

**Reuse / did not reuse.** `ManifestStore::readEach` is the house single-open streaming
read; `clearSessionTag` opens its own read+write loop instead of reusing `readEach` +
`writeAt` because callbacks from `readEach` cannot mutate without re-entering `SD.open`,
which is exactly the per-record churn `readEach` exists to avoid. Dedicated loop opens
r/w once, reads each slot, writes only the matches.

Credential-only sessions (no handshake captured) carry nothing to cascade: credentials
live in `credentialSSIDs_` (a `std::vector<std::string>`, no manifest row). Out of
scope for this slice.

## Verification

Native unit tests in `test/test_manifest_store/test_manifest_store.cpp`:
- `test_record_still_256_bytes_with_session_tag` — struct layout invariant unchanged.
- `test_session_tag_helpers_set_and_clear` — `handshakeRecordSetSessionTag` /
  `handshakeRecordClearSessionTag` toggle the flag + field; roundtrips through
  `handshakeRecordValid`.
- `test_pre_v2_record_reads_tag_as_empty` — a record with `flags2 = 0` has no tag.
- `test_manifest_clear_session_tag_matches_subset` — three records tagged A/A/B;
  `clearSessionTag("A")` clears only the two, leaves B intact, all still valid on
  re-read.
- `test_manifest_clear_session_tag_missing_id_is_noop` — clearing an unknown id leaves
  every row intact.

No device-side unit test for the `SessionManager` chain wiring: it's a trivial
captureless-lambda chain, same pattern as slice-0254/0255 where native coverage goes to
the storage/recorder core and the one-line wiring is read.

## As built

Shipped as designed. `HandshakeRecord` carved `session_tag[21]` + `reserved[9]` out of
the former `reserved[30]` pad, and gained `RF2_HAS_SESSION_TAG` in `flags2`. Size held at
256 bytes. `handshakeRecordSetSessionTag` / `handshakeRecordClearSessionTag` toggle the
field + flag; `ManifestStore::clearSessionTag(id)` iterates the manifest with one open and
rewrites only matching slots. `CaptureRegistry` gained `setActiveSessionTag` +
`clearSessionTag`, stamped at both record-building sites (`persistRecordFromMetadata`,
`persistStatus`). `SessionManager` chains `setActiveSessionTag` into the activated/ended
lambdas and newly wires `setOnSessionDeleted` to `clearSessionTag`. Native unit tests:
24/24 in `test_manifest_store` (6 new); 39/39 in `test_session_*`. Cardputer build: RAM
24.0% (78768 B, +16 B vs slice-0256); Flash 80.9% (2704435 B, +1048 B).
