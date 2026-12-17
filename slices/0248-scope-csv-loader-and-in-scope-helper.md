---
id: '0248'
title: "Scope CSV loader, in-RAM scope table, and in_scope(target) helper"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Second slice under the ADR-0246 SessionRecorder epic. Slice-0247 shipped the
Sessions carousel, the scope-wizard (operator picks a `/config/*.csv`), and
`CurrentSession.scope_csv` (the chosen path). This slice makes that path
*mean* something: a pure CSV loader parses the file into a fixed-cap in-RAM
scope table, and an `in_scope(target)` helper gives every follower slice (REC
indicator, autohunt pre-gate, NDJSON `in_scope` field, PMF-badge, warned-
then-logged enforcement) the same yes/no answer.

The loader is a pure core over a `ScopeIO` backend (the same shape slice-0247
used for `SessionIO`), so native tests exercise the parser without Arduino SD.
On device, the SD-backed `ScopeIO` reads `CurrentSession.scope_csv`. One
session-start wiring call loads the table; one session-end call clears it.

Folds the `scope-csv-loader-and-in-scope-helper` deliverable from the ADR-0246
"Consumers" section (line 175 of the ADR). No ledger line is closed here: the
parent epic's ledger entry stays open until every consumer slice has shipped.

## Definition of Done

- **Given** a session with `scope_csv = /adversary/config/engagement_alpha.csv`
  and the CSV holds `ssid,CorpNet,` plus `bssid,AA:BB:CC:DD:EE:FF,`
  **When** `SessionStore::createSession` returns and the loader runs
  **Then** `in_scope(Target::ssid("CorpNet"))` is `true`,
  `in_scope(Target::bssid(0xAA,0xBB,0xCC,0xDD,0xEE,0xFF))` is `true`, and
  `in_scope(Target::ssid("GuestWifi"))` is `false`.

- **Given** a session whose `scope_csv` is the empty string
  **When** the loader runs
  **Then** the scope table is empty and every `in_scope(...)` call returns
  `false` (ADR-0246 decision 4: empty scope is treated as "everything is out
  of scope" for warning purposes, and this helper is the single yes/no primitive
  those warnings read).

- **Given** a CSV with a `bssid_prefix,AA:BB:CC,` row
  **When** the operator probes BSSID `AA:BB:CC:11:22:33`
  **Then** `in_scope(...)` is `true`; `AA:BB:DD:11:22:33` is `false`. The
  prefix row carries a 3-byte OUI (match) or any 1-5 byte prefix (not padded
  to a full BSSID).

- **Given** a CSV with a `channel_range,1-6,` row
  **When** channels 1, 6, 7 are tested
  **Then** 1 and 6 are in scope, 7 is not. A `channel_range,11,` single-channel
  row matches channel 11 only.

- **Given** a CSV holding 40 rows (above the `MAX_SCOPE_ENTRIES = 32` cap)
  **When** the loader runs
  **Then** the first 32 rows load, a `SCOPE_TRUNCATED` log line is emitted, and
  no allocation grows past the compile-time cap. The slice does NOT emit an
  NDJSON event for this (the NDJSON writer is a separate consumer slice); a
  Serial `log_i` is enough for v0.14.0.

- **Given** a CSV row with an unknown kind (`port,22,`), a malformed BSSID
  (`bssid,AA:BB,`), or a reversed range (`channel_range,6-1,`)
  **When** the loader runs
  **Then** the bad row is skipped, loading continues, and a one-line
  `SCOPE_BAD_ROW: line N, reason` goes to Serial. Fail-loud on the row, not on
  the whole file (CLAUDE.md §3 "fail loud" applies to the parse of each row,
  not to the operator's engagement).

- **Given** a session is ended via `SessionStore::endSession`
  **When** the loader's session-end hook runs
  **Then** the scope table is zeroed and `in_scope(...)` returns `false` for
  every target. The table does NOT survive across sessions.

## Design

### Approach

One header, one source, one ScopeIO backend. The table is a fixed-cap
`Entry entries[MAX_SCOPE_ENTRIES]` living inside a `ScopeTable` Meyers
singleton (same pattern as slice-0247's SessionStore client wiring).

```cpp
namespace adversary::scope {

constexpr size_t MAX_SCOPE_ENTRIES = 32;        // ADR-0246 §Memory posture
constexpr size_t SCOPE_NOTE_LEN    = 32;        // short operator tag

enum class EntryKind : uint8_t { Ssid, Bssid, BssidPrefix, ChannelRange };

struct Entry {
    EntryKind kind;
    union {
        char     ssid[33];                      // 32 + NUL
        uint8_t  bssid[6];
        struct { uint8_t bytes[5]; uint8_t len; } bssid_prefix;
        struct { uint8_t lo; uint8_t hi; }       channel_range;
    };
    char note[SCOPE_NOTE_LEN];
};

struct Target {                                 // tagged union, caller-built
    enum class Kind : uint8_t { Ssid, Bssid, Channel } kind;
    union {
        const char* ssid;
        struct { uint8_t bytes[6]; } bssid;
        uint8_t channel;
    };
    static Target ssid(const char* s);
    static Target bssid(uint8_t a, uint8_t b, uint8_t c,
                        uint8_t d, uint8_t e, uint8_t f);
    static Target channel(uint8_t ch);
};

class ScopeIO {                                 // one filesystem seam
public:
    virtual ~ScopeIO() = default;
    /// Read the CSV at `path` and call `on_line(line_text, line_no)` for every
    /// non-empty, non-comment line. Returns false if the file is missing or
    /// unreadable; true even if the file is empty (an empty scope is valid).
    virtual bool readLines(const char* path,
                           void (*on_line)(const char* text, size_t line_no, void* ctx),
                           void* ctx) = 0;
};

class ScopeTable {
public:
    static ScopeTable& instance();

    /// Parse `path` via `io` into the table; previous contents are cleared.
    /// An empty path clears the table and returns true (empty scope is legal
    /// per ADR-0246 decision 3 "no scope files on SD" branch).
    bool load(ScopeIO& io, const char* path);

    /// Zero the table. Called on session end.
    void clear();

    /// Single yes/no primitive consumed by every ADR-0246 follower.
    bool in_scope(const Target& t) const;

    size_t size() const;                        // for tests + the REC line
};

}  // namespace adversary::scope
```

### Existing code considered

- `src/utils/scope_csv_listing.{h,cpp}` — the sort-by-mtime helper from
  slice-0247. Considered extending it to also own the CSV *content* parser.
  Deliberately NOT reused: that helper is a 40-line sorting primitive for the
  picker screen; folding parse-and-match into it would conflate two unrelated
  roles. The picker needs a directory listing; the loader needs a line
  tokenizer. Kept separate; a future shared-picker promotion (CLAUDE.md §3
  rule of three) would still only touch the listing helper.
- `src/modules/session/session_store.{h,cpp}` — the pattern (pure core +
  injected IO backend + fixed-cap table + native-testable) comes from here;
  this slice copies the shape, not the module.
- `src/modules/network/lan_sniffer/dispatch_table.*` — the fixed-cap-table +
  bounded-parser style (ADR-0233) is the reference for "parse untrusted input
  under a measured cap"; same style applied to CSV rows.
- `ArduinoJson` — considered for the parser. Rejected: CSV is 4 kinds, a
  tokenizer on `,` with per-kind validators is ~120 LOC and pulls no deps.
- `std::vector<Entry>` — rejected per CLAUDE.md §3.5 rule 5 (bounded containers,
  measured widths). The cap IS the design constraint.

### Heap footprint and contiguous ask (CLAUDE.md §3.5)

- **Steady state**: 32 × `sizeof(Entry) ≈ 80 B` (biggest arm is the 33-byte
  SSID; `Entry` rounds to ~80 B with the note + kind + union discriminant) =
  **~2.5 KB resident** for the lifetime of a session. Zero otherwise.
- **Peak during `load()`**: one stack buffer `char line_buf[160]` per line
  callback (CSV rows are capped at 160 chars; longer rows are a `SCOPE_BAD_ROW`).
  No allocation grows with the file.
- **Contiguous ask**: none above 8 KB. The table lives inside the ScopeTable
  singleton; the parser stack frame is well under 1 KB. Runs comfortably under
  the post-WiFi-init 43 KB ceiling, so loading a scope mid-engagement (e.g. on
  resume) is safe even after WiFi screens have been entered.

### Session lifecycle wiring

The on-device bootstrap (same owning scope as the SessionStore in
slice-0247) installs two hooks into `SessionStore`:

- `onSessionActivated(const CurrentSession&)` → `ScopeTable::instance().load(
  sdScopeIO(), s.scope_csv)`.
- `onSessionEnded()` → `ScopeTable::instance().clear()`.

Slice-0247 did not add activation/deactivation callbacks to `SessionStore`;
this slice adds them (one-line additions to the header, trivial to the body).
The slice-0247 `## As built` was frozen at merge (stele:ADR-0001), so these
additions land in a new commit on top, not an amend.

### CSV grammar (one line of the spec)

```
# comment lines allowed
kind,value,note
```

- `kind ∈ { ssid, bssid, bssid_prefix, channel_range }`
- `value`:
  - `ssid`: 1-32 chars, verbatim; no CSV escapes in v0.14.0 (SSIDs with commas
    are a rare edge case → logged as `SCOPE_BAD_ROW: unquoted comma`).
  - `bssid`: `AA:BB:CC:DD:EE:FF` (case-insensitive, colons required).
  - `bssid_prefix`: 1-5 colon-separated bytes (`AA`, `AA:BB`, ..., `AA:BB:CC:DD:EE`).
  - `channel_range`: `N` or `N-M`, `1 <= N <= M <= 196` (room for 5 GHz / 6 GHz).
- `note`: free text, truncated to 31 chars + NUL. Optional (trailing comma
  with empty value is OK).

### Follower-slice contract

This slice SHIPS the primitive. It does NOT emit any NDJSON event
(`SCOPE_WARNING`, `SCOPE_OVERRIDE`, `in_scope: true|false` per-event field) —
those are the NDJSON writer slice's job. It does NOT touch the status-bar
indicator — that is the REC-indicator slice. It does NOT filter autohunt —
that is a v0.15.0 follower.

## Verification

Native unit tests under `test/test_scope_table/test_scope_table.cpp`, same
style as `test_session_meta_store`:

- `test_load_ssid_and_bssid_rows_match`
- `test_empty_scope_matches_nothing`
- `test_bssid_prefix_3byte_oui`
- `test_bssid_prefix_rejects_different_oui`
- `test_channel_range_inclusive_bounds`
- `test_channel_single_value`
- `test_cap_truncates_and_logs`
- `test_bad_row_skipped_loader_continues`
- `test_reversed_channel_range_rejected`
- `test_clear_empties_table`

The parser is pure (`load()` takes a `ScopeIO&` that is stubbed in-memory by
tests), so every case runs natively with no SD.

On-device spot check (not a unit test, single manual pass):
- Flash cardputer, create a session with `engagement_alpha.csv` holding
  one `ssid,CorpNet,` + one `bssid_prefix,AA:BB:CC,`. Watch Serial at session
  start: expect `SCOPE_LOADED: 2 entries from /adversary/config/engagement_alpha.csv`.
  No other deliverable yet (REC + warnings land in later slices).

Add the native source to `platformio.ini`'s `test_scope_table` build filter,
mirroring the `test_session_meta_store` entry added in slice-0247.

## As built

Shipped the pure scope CSV loader, the fixed-cap in-RAM table, and the
`in_scope(Target)` primitive, exactly as the Design section laid out.

New code lives under `src/modules/session/` alongside slice-0247:
`scope_table.h` + `scope_table.cpp` carry the parser and matcher under
`namespace adversary::scope` (ADR-0232), and `sd_scope_io.{h,cpp}` is the
device-only SD backend that streams the CSV one line at a time into a
stack-local `char line_buf[SCOPE_LINE_MAX]`. `ScopeTable` is a Meyers
singleton with a 32-entry `Entry entries_[]` array; peak heap during parse
stays well under 1 KB, matching the footprint line in `## Design`. The
parser speaks through a `ScopeLogger` seam (settable at runtime); the SD
backend installs a trampoline that forwards to `LOG_I("SCOPE", ...)`, and
the native tests install a capture sink so SCOPE_BAD_ROW / SCOPE_TRUNCATED
assertions do not need Arduino.

Session lifecycle wiring (the "one session-start, one session-end" hook pair
from the Design section) was added to `SessionStore` as
`setOnSessionActivated(OnSessionActivated)` and
`setOnSessionEnded(OnSessionEnded)`; `createSession`, `resumeSession` and
`endSession` fire them when installed. Because slice-0247 kept the
`SessionStore` instance screen-local on `SessionsScreen`, the smallest
correct wiring was to install both callbacks from `SessionsScreen::init()`:
activated loads `CurrentSession.scope_csv` into `ScopeTable::instance()` via
the device-only `scope::sdScopeIO()`, and ended clears it. No new global
owner was introduced.

DoD scenarios covered by the native suite (test names match the slice's
Verification list verbatim):

- `test_load_ssid_and_bssid_rows_match` covers the first DoD scenario: an
  SSID row and a full BSSID row both match, a different SSID does not.
- `test_empty_scope_matches_nothing` covers the empty-path DoD (ADR-0246
  decision 4): an empty `scope_csv` loads cleanly, `size()` is 0, and every
  `in_scope(...)` call returns `false`.
- `test_bssid_prefix_3byte_oui` and `test_bssid_prefix_rejects_different_oui`
  together cover the 3-byte OUI DoD: `AA:BB:CC` matches `AA:BB:CC:11:22:33`
  and does not match `AA:BB:DD:11:22:33`.
- `test_channel_range_inclusive_bounds` and `test_channel_single_value`
  cover the channel-range DoD: `1-6` matches 1 and 6 but not 7, and a bare
  `11` matches channel 11 only.
- `test_cap_truncates_and_logs` covers the 40-row DoD: 32 rows load, the
  remainder is dropped, and a `SCOPE_TRUNCATED` log line is emitted once.
- `test_bad_row_skipped_loader_continues` covers the malformed-row DoD:
  `port,22,` (unknown kind) and `bssid,AA:BB,` (short BSSID) are each
  logged as `SCOPE_BAD_ROW: line N` and skipped; a later valid row still
  loads.
- `test_reversed_channel_range_rejected` covers the reversed-range DoD:
  `6-1` is rejected with `SCOPE_BAD_ROW: line 1`, and `1-6` on the next row
  still loads.
- `test_clear_empties_table` covers the session-end DoD: after a loaded
  table, `clear()` zeroes `size()` and every `in_scope(...)` returns
  `false` again.

`platformio.ini` grew one entry under the native env's `build_src_filter`
(`+<modules/session/scope_table.cpp>`); `sd_scope_io.cpp` is `#ifdef ESP32`
guarded and is not in the native filter. All three envs are green:
cardputer SUCCESS (RAM 23.9%, Flash 80.3%), m5stick SUCCESS, and
`pio test -e native` 1596 tests pass (1586 prior + 10 new in
`test_scope_table`).

A commented CSV template shipped alongside the loader at
[`docs/templates/scope-example.csv`](../docs/templates/scope-example.csv): one
worked row per kind, inline explainers for the columns, and a trailing note
about the bad-row behaviour. Operators download it from the repo, edit the
examples for their engagement, rename, and drop at `/adversary/config/` on
the SD card. The Sessions wizard picks it up automatically.

Nothing else was emitted: this slice ships the primitive only. The NDJSON
`in_scope` field, the REC indicator, the autohunt pre-gate, the PMF-badge
and the warned-then-logged enforcement remain follower-slice work under
the same ADR-0246 ledger entry.
