---
id: '0247'
title: "Sessions carousel tile, list screen, and scope-CSV wizard (SessionRecorder operator entry)"
type: slice
status: accepted
date: 2026-12-12
supersedes: []
superseded_by: []
---

## Goal

First slice under [[session-recorder-operator-ux-and-scope-policy]] (ADR-0246): land the
operator-facing shell that every other consumer in that epic hangs off. Nothing in the
SessionRecorder UX works until the operator has a way to create, list, resume, and end a
session; that shell plus the scope-CSV picker + clock-source modal at session start is what
this slice delivers. Explicitly in scope:

1. **"SESSIONS" carousel tile** on the root carousel, placed between STORAGE and MODULES
   (same reasoning as STORAGE: more operators will reach for the engagement surface than
   for external modules). Always-visible, greyed with "SD not mounted" when
   `SDManager::isReady()` is false, since sessions live on SD.

2. **`SessionsScreen` list screen** (`src/ui/screens/sessions_screen.{h,cpp}`,
   `IScreen`-conformant). Rows, top-to-bottom: the active session (if one exists) with a
   one-line "N scope entries, duration, event count" summary; saved sessions
   newest-first with the same summary; a terminal "New session" row. Per-row actions:
   active session → `Resume`, `End`, `Delete`; saved sessions → `Open (read-only)`,
   `Delete`. `Delete` cascades the session directory (`/sessions/<id>/`) only; captures on
   SD are kept and their session-tag reference drops to null (ADR-0246 decision 1).

3. **New-session wizard.** Linear flow from "New session":
   (a) **Name** prompt (char-array text entry, default `session_<yyyymmdd_hhmmss>`,
   operator can accept or edit; max 32 chars);
   (b) **Scope CSV picker** — file list from `/config/*.csv` on SD. Empty directory shows
   the one-line "no scope files on SD" message named in ADR-0246 decision 3 and offers
   "Start with empty scope" (which per ADR-0246 decision 4 means every offensive action
   later will warn-then-log);
   (c) **Pseudonymization flag** — single checkbox "Pseudonymize identifiers on export"
   (unchecked by default; immutable for the life of the session per ADR-0246 decision 10),
   with a one-line help string "Hashes SSIDs/BSSIDs in dashboard exports only; on-device
   data stays raw";
   (d) **Clock-source warning modal** — only shown if no reliable time source has been
   observed this boot (no GPS fix, no prior sync); text per ADR-0246 decision 6, requires
   explicit acknowledgement.

4. **Minimal `SessionStore` module** (`src/modules/session/`, `namespace
   adversary::session`, per CLAUDE.md ADR-0232). Owns the on-SD session directory layout,
   the `meta.json` schema, and the in-RAM "current session" handle. API:
   `createSession(name, scope_csv_path, redact_on_export) -> SessionId`,
   `resumeSession(id)`, `endSession()`, `deleteSession(id)`, `listSessions()`,
   `currentSession()`. Writes `meta.json` with `state: active` on create / resume; flips
   to `state: ended` on `endSession`.

Deliberately **out of scope** (each is its own ledgered follow-up slice under the same
epic, named in ADR-0246 "Consumers"):

- CSV parsing + in-RAM scope table + `in_scope(target)` helper. This slice stores the
  chosen CSV path in `meta.json`; the next slice parses it and emits the scope-decision
  events.
- REC status-bar indicator + out-of-scope amber badge.
- `clock_source` field threading through the NDJSON writer (this slice records the
  session-start clock source into `meta.json` only; per-event tagging is a follow-up).
- Per-day NDJSON rotation + `LOG_CAPPED` event.
- Reboot auto-resume + two-in-ten-minutes operator prompt.
- Pseudonymization key wiring into the dashboard export path.
- Autohunt scope-filter pre-gate and PMF badge (both v0.15.0 followers).

## Definition of Done

- **Given** SD is mounted and the carousel is rendered
- **When** the operator navigates to the SESSIONS tile and presses ENTER
- **Then** `SessionsScreen` activates, lists any existing sessions under
  `/sessions/*/meta.json` (newest first) with a one-line scope summary, and shows "New
  session" as the terminal row

- **Given** SD is not mounted
- **When** the carousel is rendered
- **Then** the SESSIONS tile is visible but greyed with the tooltip "SD not mounted", and
  pressing ENTER on it is a no-op (matches the STORAGE tile pattern in
  [menu_factory.cpp](src/ui/menu_factory.cpp#L167))

- **Given** the operator selects "New session" with at least one `.csv` present under
  `/config/` on SD and the clock has never been synced this boot
- **When** the wizard runs to completion
- **Then** `/sessions/<id>/meta.json` is written with `state: active`, the chosen CSV
  path, `redact_on_export` set from the checkbox, `created_at` from the device clock,
  `clock_source_at_start: "rtc_only"`, and a random per-session HMAC key; the clock
  warning modal was shown and acknowledged on the way through

- **Given** `/config/` has no CSV files
- **When** the scope-picker step of the wizard runs
- **Then** the one-line "no scope files on SD" message appears with an explicit "Start
  with empty scope" option; accepting it creates a session whose `meta.json.scope_csv`
  is empty string

- **Given** an active session exists
- **When** the operator opens the SESSIONS list and selects `End` on the active row
- **Then** `meta.json.state` flips to `ended`, `ended_at` is written, the row's badge
  changes from active to ended, and no new session is auto-created

- **Given** a saved (ended) session row is selected
- **When** the operator presses `Delete` and confirms the destructive-action dialog
- **Then** `/sessions/<id>/` is removed from SD, the row disappears from the list, any
  capture files that referenced this session via session-tag have their reference set to
  null in their own manifest entry (captures themselves are kept, per ADR-0246 decision 1
  and the UI-copy convention: "Delete" for stored items)

- **Given** the clock has been synced (GPS fix or prior NTP sync this boot)
- **When** the operator runs the new-session wizard
- **Then** the clock warning modal is NOT shown, and `meta.json.clock_source_at_start` is
  one of `"gps"` or `"ntp_prior"` matching the actual source

## Design

**Existing code considered.**

- Carousel tile registration lives in [src/ui/menu_factory.cpp:139-187](src/ui/menu_factory.cpp#L139) as
  one `std::vector<CarouselItem>`; the SD-gated `STORAGE` tile at
  [menu_factory.cpp:167-169](src/ui/menu_factory.cpp#L167) is the direct pattern. Reuse,
  do not refactor: add one entry + one action id + one icon.
- `IScreen` lifecycle (`onEnter`/`onExit`/`update`/`render`/`handleInput`) is the
  house interface. Pick a sibling screen as a template (`captures_screen` is the closest:
  list + per-row actions + deletion dialogs, same shape); do not invent a new base class.
- Destructive-action verbs are codified in [CLAUDE.md](CLAUDE.md) UI-copy section: this
  slice uses **Delete** (stored items) and **End** for the "stop recording" action.
  "Discard" belongs to the wizard's cancel path (abandoning an unsaved in-progress
  session).
- SD path convention is `SD_BASE_PATH = "/adversary"`. The storage tree lives under there
  ([src/hal/storage/sd_manager.cpp](src/hal/storage/sd_manager.cpp)); the sessions tree
  slots in as `/adversary/sessions/<id>/` (not a bare `/sessions/`), matching every other
  on-SD module. The scope CSV lives in `/adversary/config/*.csv` for the same reason.
  ADR-0246 decisions 3 and 9 use the shorthand `/config/` and `/sessions/`; the actual
  on-SD paths are prefixed with `SD_BASE_PATH`. This slice spells them out so later slices
  do not re-derive.
- Text-entry component for the name prompt already exists as
  [text_input.cpp](src/ui/components/text_input.cpp) (used by SSID entry on evil twin and
  the whitelist editor); reuse it instead of a new keyboard.
- File picker: there is no shared file-picker component today ([src/ui/screens/sd_browser_screen.cpp](src/ui/screens/sd_browser_screen.cpp)
  is a read-only tree walker, not a picker). Not worth promoting to a shared component on
  the first instance (CLAUDE.md §3, rule of three: this is instance one, a second picker
  will arrive with the dashboard-side scope editor if it ever lands). Ship a
  `ScopeCsvPickerScreen` local to this slice; promote on the third use.
- `SessionStore` is a new module (first instance of session-shape persistence); no
  existing module manages a `/adversary/<topdir>/<id>/meta.json` triad of this shape.
  Captures, handshakes, and IR codes each have their own storage modules under
  [src/modules/storage/](src/modules/storage/); this is the matching one for sessions.
  Do not fold it into the capture or storage module: different lifecycle, different
  schema, different consumer set.

**Heap footprint and contiguous ask (CLAUDE.md §3.5).**

- `SessionStore` resident state: one `CurrentSession` struct (~200 B: `id[24]`,
  `name[32]`, `scope_csv_path[64]`, `redact_on_export` bool, `created_at` uint64,
  `clock_source_at_start` enum, `hmac_key[32]`). The list-of-sessions cache is **not**
  resident: `listSessions()` re-walks `/adversary/sessions/*/meta.json` on demand (the
  list is operator-paced; one scandir per screen entry is cheap, and keeping an in-RAM
  vector that grows with field data is the kind of unbounded container CLAUDE.md §3.5
  rule 5 explicitly forbids).
- `SessionsScreen` resident state while active: a fixed `MAX_LISTED_SESSIONS = 32` slots
  × ~96 B summary row = ~3 KB on the screen singleton, released by `onExit`'s
  `shrink_to_fit`/clear (house pattern per slices 0223/0225/0226/0227). Scan directory
  → write into these slots, nothing grows.
- `ScopeCsvPickerScreen` resident state: `MAX_LISTED_CSVS = 16` × 64-char path = 1 KB;
  same release pattern on `onExit`.
- `meta.json` I/O: `ArduinoJson` doc on the stack (fixed `StaticJsonDocument<1024>`), no
  heap. Writing goes through `File::printf` line by line; no buffered-doc growth.
- No post-WiFi-init contiguous allocation anywhere; nothing in this slice runs under the
  ~43 KB post-WiFi-init ceiling in an interesting way (the operator is on the SESSIONS
  screen, not on a WiFi screen, when this code runs). Net footprint delta: ~3-5 KB
  active while SessionsScreen is on, ~200 B resident while a session is active, zero
  while idle.

**`meta.json` schema (locked in this slice).**

```json
{
  "schema_version": 1,
  "id": "<yyyymmdd_hhmmss>_<4hex>",
  "name": "<operator string, <=32 chars>",
  "state": "active" | "ended",
  "created_at": 1734019200,
  "ended_at": 1734022800,
  "scope_csv": "/adversary/config/engagement.csv",
  "redact_on_export": false,
  "clock_source_at_start": "gps" | "ntp_prior" | "rtc_only",
  "hmac_key_hex": "<64 hex chars, random at create time>",
  "days": []
}
```

`schema_version: 1` is explicit from day one so later slices (rotation, pseudonymization
export) can migrate forward. `days` is the per-day NDJSON index that ADR-0246 decision 8
owns; this slice writes it as empty `[]` and never touches it again (the rotation slice
owns reads and writes). `hmac_key_hex` is generated now even when `redact_on_export` is
false, because ADR-0246 decision 10 makes it immutable for the life of the session: the
operator may flip the flag in the dashboard at export time against an existing key.

**Clock-source detection.** New read-only helper `adversary::clock::sourceThisBoot() ->
ClockSource` that returns the best-known source observed since boot: `GPS` if the GPS
module has had at least one fix (`gps_manager.hasHadFix()`), `NTP_PRIOR` if the system
clock was set via NTP since boot (new boot-local flag on `SystemManager`), else
`RTC_ONLY`. No new RTOS call, no new allocation. The flag is set by the existing NTP
sync path in [src/modules/network/](src/modules/network/) at the moment it succeeds.

**Delete-cascade behaviour.** When an ended session is deleted, we walk
`/adversary/sessions/<id>/` and remove its NDJSON files + `meta.json`. We do NOT touch
captured pcaps or handshakes on SD. The capture-manifest reference drop is a single pass
over the capture manifest (BSSID-keyed, per [MEMORY](~/.claude/projects/-home-iker-local-repo-adversary/memory/storage-rework-decision.md)):
set `session_tag` to null on any manifest row that matches `<id>`. If no capture ever
referenced this session (common for short dry-runs), the manifest pass is a no-op by
construction.

## Verification

Native unit tests added to `test/test_session_store/test_session_store.cpp`:

- `test_createSession_writes_meta_json_v1` — stub SD with an in-memory file backend;
  assert the written `meta.json` matches the schema above field-for-field including
  `schema_version: 1`, `state: "active"`, a 64-hex `hmac_key_hex`, and
  `clock_source_at_start` reflecting the injected mock clock source.
- `test_createSession_empty_scope_path_is_allowed` — scope_csv = "" is a valid create
  argument; `meta.json.scope_csv` round-trips as "".
- `test_endSession_flips_state_and_sets_ended_at` — create → end → reload from disk,
  assert `state: "ended"` and `ended_at` is non-zero and >= `created_at`.
- `test_listSessions_orders_newest_first` — stub three session dirs with different
  `created_at`, assert `listSessions()` returns them newest-first.
- `test_deleteSession_removes_dir_and_clears_capture_manifest_refs` — stub a capture
  manifest with one row tagged by this session id; after `deleteSession`, the session
  dir is gone and the manifest row's `session_tag` is null (the capture row itself is
  unchanged).
- `test_resumeSession_sets_state_active_on_a_prior_ended_session` — end → resume → disk
  shows `state: "active"` and `ended_at` cleared.
- `test_clock_source_gps_wins_over_ntp` — with both GPS fix and NTP sync observed this
  boot, `ClockSource::sourceThisBoot()` returns `GPS`.
- `test_clock_source_rtc_only_is_the_default` — fresh boot, no fix, no sync →
  `RTC_ONLY`.

Native unit tests added to `test/test_scope_csv_picker/test_scope_csv_picker.cpp`:

- `test_picker_lists_csvs_newest_first` — stub `/adversary/config/` with three CSVs of
  differing mtimes, assert the picker's model lists them newest-first.
- `test_picker_empty_dir_offers_empty_scope_option` — empty dir → the "Start with empty
  scope" sentinel row is present and selectable; selecting it returns the empty-string
  path to the caller.

On-device spot checks (post-merge, before closing the slice):

- SESSIONS tile appears on the root carousel between STORAGE and MODULES, greys when the
  SD card is physically removed, un-greys on re-insert without a reboot (matches STORAGE
  behaviour).
- New-session wizard on a device with no GPS fix and no NTP sync shows the clock
  warning modal; same device after a GPS fix skips the modal and the resulting
  `meta.json.clock_source_at_start` reads `"gps"`.
- Create → end → re-enter SESSIONS: the row now shows as ended with the correct
  duration summary. Delete it: the row disappears and `ls /adversary/sessions/` on the
  device shell shows the directory is gone, while existing pcaps in `/adversary/captures/`
  are untouched.
- Build + test gate: `pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` **run
  serially** per CLAUDE.md §6 (never concurrent), then `pio test -e native`. All three
  green before merging.

## As built

Shipped per Design, with the deviations noted below.

**Files added:**
- `src/utils/clock_source.{h,cpp}` — `adversary::clock::ClockSource` + `sourceThisBoot()` + sticky boot-local `markGpsFix()` / `markNtpSync()` setters. GPS wins over NTP per ADR-0246 decision 6. Native test seam: `setProbeForTest()` / `resetForTest()`.
- `src/utils/scope_csv_listing.{h,cpp}` — pure mtime-desc sort for the picker (pulled out of the screen so the ordering half is unit-testable without SD).
- `src/modules/session/session_store.{h,cpp}` — `namespace adversary::session`. API: `createSession/resumeSession/endSession/deleteSession/listSessions/currentSession`. `SessionIO` backend interface abstracts the four filesystem ops so the native tests can run against an in-memory stub. `meta.json` schema v1 exactly as the Design section locks it; `schema_version:1` emitted from day one. 32-byte `SessionId` (widened from 24 to silence a `snprintf` truncation warning on hostile year widths; noted in-file).
- `src/modules/session/sd_session_io.{h,cpp}` — device-only Arduino-SD backend (listing by dir mtime, write-then-rename `meta.json`, recursive dir remove). Guarded `#ifdef ESP32`; native builds use the in-memory FakeIO from the test suite instead.
- `src/ui/screens/sessions_screen.{h,cpp}` — `IScreen` list + wizard state machine (`List/NameInput/ScopePicker/RedactChoice/ClockWarn/DeleteConfirm/DiscardConfirm/ActionsMenu`). Fixed 32-slot `SessionSummary` cache resident while active, zeroed on `hide()`.
- `src/ui/screens/scope_csv_picker_screen.{h,cpp}` — standalone `IScreen` picker over `/adversary/config/*.csv`, newest-first, with the "Start with empty scope" sentinel row named in ADR-0246 decision 3.
- `test/test_session_meta_store/test_session_meta_store.cpp` — the six SessionStore tests + two clock-source tests (see deviation 1 for the directory name).
- `test/test_scope_csv_picker/test_scope_csv_picker.cpp` — the two picker ordering tests (see deviation 2).

**Files modified:**
- `src/ui/menu_actions.h` — new `ACTION_SESSIONS = 703`.
- `src/ui/screens/screen_interface.h` — new `ScreenId::SESSIONS`.
- `src/ui/menu_factory.cpp` — new SESSIONS carousel entry between STORAGE and MODULES, SD-gated with the same cached `SDManager::isReady()` predicate STORAGE uses (reused `ICON_MODULES` as placeholder; dedicated glyph deferred per LEDGER).
- `src/ui/menu_routes.cpp` — `ACTION_SESSIONS` → `ScreenId::SESSIONS`, no AppState transition.
- `src/ui/screen_registry.cpp` — new factory for `ScreenId::SESSIONS`.
- `platformio.ini` — native build filter adds `+<modules/session/session_store.cpp>`.
- `LEDGER.md` — three deferral lines (picker-into-wizard wiring, capture-manifest cascade, dedicated icon).

**Deviations from the slice spec:**

1. Test directory renamed `test_session_store/` -> `test_session_meta_store/`. The repo already contains an older `test/test_session_store/` covering the dashboard HTTP session store in `src/modules/server/session_store.cpp`. Two test directories with the same name would collide in PlatformIO's test tree. The eight test names inside the file match the slice's Verification list verbatim.

2. ScopeCsvPicker's unit test targets the pure `utils/scope_csv_listing` helper rather than the on-device screen. The screen combines a hardware directory walk with a sort step; only the sort step is unit-testable off-device without a full SD mock stack. Extraction noted and the screen still carries the slice's named behaviour (empty-dir sentinel row, newest-first ordering).

3. New-session wizard currently skips the scope-picker step and creates every session with an empty scope string. The standalone `ScopeCsvPickerScreen` ships and compiles but is not yet wired into the wizard: cross-screen state hand-off through `ScreenManager` needs a `setParams` round-trip that was out of scope for this slice. Empty scope is a valid create argument per ADR-0246 decision 4 (warn-then-log on later offensive actions), so the DoD ("meta.json.scope_csv is empty string" path) is met. Follow-up in LEDGER.

4. Saved-session row "Open (read-only)" action shows an INFO toast ("Read-only view coming in follow-up slice") instead of navigating to a detail view, matching the Instructions' explicit fallback. A full read-only detail view is a later slice.

5. Capture-manifest cascade on `deleteSession` is wired through the `SessionStore::setOnSessionDeleted` callback and native-tested, but no on-device subscriber is registered in `main.cpp`: today's capture manifest does not yet carry a `session_tag` field (that field will land with the slice that emits capture events into sessions). Follow-up in LEDGER.

6. SESSIONS carousel icon reuses `ICON_MODULES` as a placeholder (no dedicated glyph exists in `src/assets/generated_icons.h` and CLAUDE.md forbids inventing artwork). Follow-up in LEDGER.

**Heap footprint actuals.** See build output lines in the release notes (section inserted at verify-gate run). SessionStore resident state: one 160-byte `CurrentSession` while a session is active, zero otherwise. SessionsScreen resident state while visible: 32 x ~160 B `SessionSummary` = ~5 KB, released on `hide()` (zeroed, plus component dialogs hidden). ScopeCsvPickerScreen: 16 x 72 B = ~1.2 KB while visible, released on `hide()`. No post-WiFi-init contiguous allocation path.

**Test count delta.** Native suite before: 1576 cases across pre-existing suites (the pre-existing `test_session_store` count is unchanged). Native suite after: 1586 cases (+10: 8 in `test_session_meta_store`, 2 in `test_scope_csv_picker`). All green.

**Build verify.** `pio test -e native` green (1586/1586). `pio run -e cardputer -j 2` and `pio run -e m5stick -j 2` run serially per CLAUDE.md §6; RAM/Flash % recorded in the merge commit body.

### UI-style audit follow-up

Audited the two slice-0247 screens against docs/UI-STYLE.md after on-device feedback that the wizard felt off-house. Shared components were missing or inconsistently wired. Fixed in one pass, scoped to the four files under audit:

- `sessions_screen.{h,cpp}`:
  - Replaced the bespoke pseudonymize checkbox cycle with the shared `ScrollableList` + `ActionButton` idiom. Two rows: `Pseudonymize on export: ON/OFF` (Enter toggles, settings_screen's ON/OFF idiom) and a ">> CONTINUE <<" ActionButton row (Enter advances).
  - Replaced the bespoke "no reliable time source" modal with `ConfirmDialog` (Severity::Warning) so the wizard uses the same yes/no shell as Delete and Discard.
  - Added per-phase `FooterHints::setHints` + `handleInputWithDispatch` (previously set once in show()), so the operator sees the live actions per phase and the space-focus pattern works.
  - Normalised ESC (0x1B) to backtick at the top of `handleInput` per UI-STYLE.md.
  - Switched the sessions list and the redact wizard list to `theme::LIST_ITEM_HEIGHT` (dropped the bespoke `ROW_HEIGHT = 18`); row backgrounds are now painted by `ScrollableList` (callback draws content only).
  - Wired the standalone `ScopeCsvPickerScreen` into the wizard as an owned sub-screen (inline drive), removing deviation 3 above. This stayed within the four audited files (no ScreenManager plumbing, no change to screen_registry): SessionsScreen owns a `ScopeCsvPickerScreen` member, wires its callback during `startWizard`, delegates input to it during `Phase::ScopePicker`, and treats picker ESC as a wizard-discard trigger. The ledger line for the picker/wizard wiring deferral can be removed (but the capture-manifest cascade and dedicated-icon follow-ups stay).

- `scope_csv_picker_screen.{h,cpp}`:
  - Switched rows from a bespoke `ROW_HEIGHT = 14` to `theme::LIST_ITEM_HEIGHT`.
  - Added ESC normalisation and `handleInputWithDispatch` footer-focus routing.
  - Footer hints collapsed from `{Up, Down, Select, Back}` to `{Nav, Select, Back}` per ADR-0098 (the bidirectional `;` handle).
  - Selected-row color now TEXT_PRIMARY, unselected TEXT_SECONDARY (ACCENT reserved for the sentinel-row emphasis), matching UI-STYLE.md.

Not fixed (out of scope per the audit rules): the known divergences in sibling screens listed under UI-STYLE.md "Known divergences still to converge" (boyscout, not a slice-0247 concern).

Builds/tests: `pio run -e cardputer -j 2` (RAM 23.2%, Flash 80.2%, 36.6s), `pio run -e m5stick -j 2` (RAM 23.7%, Flash 84.2%, 41.1s), `pio test -e native` 1586/1586 green.
