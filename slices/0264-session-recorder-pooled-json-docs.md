---
id: '0264'
title: "Pool JsonDocument members in SessionRecorder + writer (fragmentation fix)"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Close the fourth Tier-1 finding from the 2026-12-13 adversarial review: up to
three concurrent heap-backed `ArduinoJson::JsonDocument`s per logged event
fragment the ~43 KB post-WiFi contiguous slab on a long session. Replace the
per-call doc allocation pattern with long-lived member docs that `clear()`
between appends, so the AJ7 variant pool warms to the steady-state size and
stays resident instead of churning.

## Definition of Done

- **Given** the SessionRecorder is attached and a session is active
- **When** 100 bus events are published in rapid succession (handshake / scope /
  rfid payloads)
- **Then** each event appends exactly one NDJSON line, the on-disk bytes match
  the pre-refactor output byte-for-byte, and no `logAppendFailure` fires

- **Given** the writer is partway through a day
- **When** a payload is embedded by reference from the recorder's pooled
  `payload_doc_`
- **Then** the writer's `serializeJson` reads the still-live payload (ordering
  guarantee: recorder clears its doc only after `appendEvent` returns)

- **Given** an empty payload (payload-less events like `session.end`)
- **When** `appendEvent(type)` is called
- **Then** the envelope serializes `"payload":{}` exactly as before

## Design

**Footprint.** Steady-state resident per writer: one `JsonDocument` member, pool
warmed to the largest-event size. Measured upper bound for our shapes (credential
has the longest: `ssid[33]` + `username[64]` + `password[64]` + `clientMac[6]` →
~200 B when hex-formatted) ≈ 300 B. Per recorder: one `JsonDocument`, same
bound. Total: ~600 B BSS/heap-resident vs. ~600 B transient allocated-and-freed
per event today. Contiguous ask: none (pool growth happens once, early in the
session's life, and never shrinks).

**Why not snprintf-direct for the five fixed shapes?** The memory agent
suggested it as an alternative. Rejected because:
- AJ7 handles string escaping (quotes, backslashes, control chars) that a
  hand-rolled snprintf would re-invent per shape; our SSID/username/password
  fields are operator-supplied and must round-trip.
- Six shapes × ~15 lines each = ~90 lines of fragile escape handling vs. ~8
  lines of pooled-doc setup.
- The real fragmentation driver is the alloc-free cycle, not the API; a pooled
  doc eliminates the cycle without giving up AJ7's round-trip guarantees.

**Why not `StaticJsonDocument<N>`?** AJ7 removed it in v7 (see migration guide).
Pooled member is the v7-idiomatic alternative.

**Lifetime ordering for by-reference payload embedding.** Current behavior:
`logHandshakeCaptured_` builds a local payload doc, passes a `JsonVariantConst`
to `appendEvent`, which embeds by reference into its envelope doc and serializes
to a buffer. After `appendEvent` returns, both docs go out of scope. With pooled
members, the recorder's `payload_doc_` must NOT be cleared until `appendEvent`
has returned (its `serializeJson` reads through the ref). Ensured by: the
recorder's log methods call `appendEvent` AND THEN return — no clearing between
the embed and the return, no clearing before. The writer clears its own
`envelope_doc_` only on entry, not on exit; that leaves the serialized state
briefly stale but harmless since the pooled buffer is overwritten next call.

**API unchanged.** Public signatures of `SessionEventWriter::appendEvent` and
`SessionRecorder::logXxx_` do not change. Only the internal doc lifetime shifts.

**Reuse / did not reuse.** The pooled-member pattern is used elsewhere in this
codebase (e.g. `session_event_writer.h::serializeMeta`'s char[1536] buffer is
the equivalent for serialization output; this slice adds the mirror for the
parsing/building side). Did not reuse `metadataSlot_` in CaptureRegistry —
that's a per-record struct, not a JsonDocument, different purpose.

## Verification

Native tests: `test_session_recorder` (22 cases, all slice-0262-era) and
`test_session_event_writer` (18 cases) must stay green byte-for-byte — the
on-disk NDJSON output is unchanged. No new tests required: the pool is an
invariant internal to the writer/recorder, and the existing output-shape
assertions will catch any regression.

Device build on cardputer confirms Flash delta stays small; RAM may drop
slightly (one less transient allocation on the stack).

## As built

Shipped as designed. `SessionEventWriter::envelope_doc_` and
`SessionRecorder::payload_doc_` now hold the AJ7 docs as members; every log site
and both cap emit paths `clear()` and reuse rather than allocate a fresh doc.
API unchanged. All callsites that passed a local JsonDocument by const-ref now
pass `payload_doc_` by const-ref — the recorder's log methods never clear
between the embed and the return, so the by-reference embedding in the writer
remains valid through `serializeJson`.

Native tests: 40/40 across `test_session_recorder` + `test_session_event_writer`
(byte-for-byte NDJSON output unchanged — the slice's invariant that the
on-disk shape is identical is proven by the existing output-shape assertions).

Cardputer: RAM 24.1% (78904 B, +128 B vs slice-0263 — the two pooled docs as
permanent BSS); Flash 81.1% (2709239 B, -1252 B — fewer per-call allocation
setup instructions). Net posture: per-event transient heap ~300 B → 0; +128 B
BSS is a cheap trade against the ~43 KB post-WiFi contiguous ceiling.
