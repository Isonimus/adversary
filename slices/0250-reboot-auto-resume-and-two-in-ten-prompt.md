---
id: '0250'
title: "Reboot auto-resume + two-in-ten-minutes prompt (close orphan [REC] bug)"
type: slice
status: accepted
date: 2026-12-13
supersedes: []
superseded_by: []
---

## Goal

Fourth slice under the ADR-0246 SessionRecorder epic, closing ADR-0246
decision 9 and the orphaned-`[REC]` ledger bug surfaced during slice-0249
on-device verification.

Today `SessionStore::createSession` only checks the in-RAM `hasCurrent_`
flag to refuse a second active session. The flag resets to `false` on every
boot, so a session whose `endSession()` was never called (power yanked,
crash, operator reboot mid-engagement) stays `state: active` on disk
forever. Create another session next boot and the sessions list now carries
two (or more) rows all tagged `[REC]`, with no way to end the ghosts and no
way to tell the real "we are recording right now" from leftover state.

This slice hoists `SessionStore` out of `SessionsScreen` into a Meyers
singleton owned at boot, and makes `main.cpp::setup()` reconcile orphaned
active sessions before any screen renders. A single orphan auto-resumes
silently with a `RESUMED_AFTER_REBOOT` hook fired for the future NDJSON
writer; multiple orphans trigger an operator prompt. If two auto-resumes
land inside 10 minutes the operator also gets the prompt (two crashes in a
row is a real fault, not noise).

## Definition of Done

- **Given** no `/adversary/sessions/*/meta.json` has `state: active`
- **When** the device boots
- **Then** `session::isSessionRecording()` is `false`, no REC dot shows,
  no prompt is surfaced, and no `[REC]` tags appear in the sessions list

- **Given** exactly one `meta.json` on SD has `state: active`
- **When** the device boots and `SessionManager::rehydrateOnBoot()` runs
- **Then** that session becomes the active session in RAM
  (`SessionStore::currentSession()` returns it), `isSessionRecording()`
  returns `true`, the REC dot is drawn on every screen, and the registered
  `OnSessionResumed` callback is invoked exactly once with the rehydrated
  `CurrentSession`

- **Given** two or more `meta.json` files on SD have `state: active`
- **When** the device boots
- **Then** the newest-by-`created_at` is picked as the candidate; the older
  orphans are flipped to `state: ended` with `ended_at = created_at` (the
  honest record: we have no end time, so it ends where it started) and the
  operator is routed to the orphan-recovery prompt on first SessionsScreen
  entry, listing the candidate and the retired orphans

- **Given** a session was auto-resumed at boot
- **When** the device boots **again** within 10 minutes of the previous
  auto-resume (tracked by `last_resumed_at` persisted in that session's
  `meta.json` plus a `resume_count` counter)
- **Then** the Recorder does **not** silently auto-resume a second time;
  instead it leaves `hasCurrent_ = false` and routes the operator to a
  three-option prompt: **Resume** (one more try), **End** (stamp `ended_at
  = now`), **Discard** (delete the session directory)

- **Given** `createSession` is called on a fresh boot
- **When** the boot-time rehydrator has not yet run (ordering fault)
- **Then** the call still fails loud rather than silently stacking a
  second active session: `createSession` additionally scans the backend
  for any `state: active` meta before accepting, and returns `false` if
  one is found that is not already the in-RAM `current_`

- **Given** `SessionsScreen` is opened
- **When** the screen's `init()` or `show()` runs
- **Then** it reads the already-constructed `SessionManager::instance()`
  rather than owning its own `SessionStore`; the scope-table and
  session-status callbacks from slices 0248 and 0249 are registered on
  the singleton at boot, not at screen entry

## Design

### Approach

Four pieces, all heap-cheap:

1. **`SessionManager` (Meyers singleton)** at `src/modules/session/
   session_manager.{h,cpp}`. Holds one `SdSessionIO` instance and one
   `SessionStore`, both constructed on first access. Exposes
   `SessionManager::instance().store()` for callers that need the store
   handle, and `SessionManager::rehydrateOnBoot()` which performs the
   scan + reconciliation described below.

2. **Boot-time rehydration**, called from `main.cpp::setup()` after SD
   init but before any screen renders. Walks `/adversary/sessions/*/
   meta.json` via `SessionStore::listSessions`, filters for
   `state: Active`, and applies the DoD rules above. On a successful
   single-orphan auto-resume it installs `current_` directly (bypassing
   `createSession`'s invariant since the session already exists on
   disk), stamps `last_resumed_at = now`, bumps `resume_count`, writes
   the meta back, flips the `session_status` flag, and fires
   `OnSessionResumed`.

3. **Two-in-ten-minutes gate.** Two new `CurrentSession` fields:
   `time_t last_resumed_at` (0 if never resumed) and `uint8_t
   resume_count` (0 if never resumed). The gate triggers when
   `resume_count >= 1` and `now - last_resumed_at < 600` at the next
   boot. `meta.json` schema stays at `schema_version: 1`; the two fields
   are additive (missing-field read returns 0, which is the safe
   default for a never-resumed session, so the rehydrator stays
   backward-compatible with existing on-disk metas written by slices
   0247-0249).

4. **Orphan-recovery UI**, a `ConfirmDialog`-style three-choice modal
   routed through `SessionsScreen` on its first `show()` after a boot
   that detected either multiple orphans or a two-in-ten hit. The
   choice set:
   - **Resume** - call the normal resume path on the candidate.
   - **End** - stamp `ended_at = now` on the candidate, leave as ended.
   - **Discard** - `store.deleteSession(candidate.id)`.
   The reason the dialog is deferred to screen entry (rather than fired
   during `setup()`) is that `setup()` has no `IScreen` context and no
   input loop; routing through SessionsScreen reuses the existing
   wizard shell from slice-0247.

### Existing code considered

- `SessionStore` already has the surfaces needed: `listSessions`,
  `writeMeta`, `deleteSession`. No new public API is added to the store
  itself beyond one setter: `installResumeHook(OnSessionResumed)`, matching
  the `OnSessionActivated` / `OnSessionEnded` pattern slice-0248 added.
- `SessionsScreen::store_` (screen-local, slice-0247) is replaced by a
  reference to `SessionManager::instance().store()`. The scope and
  session-status callback registrations move from `SessionsScreen::init()`
  into `SessionManager`'s constructor so they are live from boot, not from
  first screen entry. This also fixes a latent bug: today the callbacks
  only arm after the operator opens SessionsScreen once per boot.
- `RESUMED_AFTER_REBOOT` as an EventBus event type is *not* added yet,
  because the NDJSON writer that would log it does not exist (follower
  slice). A function-pointer hook is enough for now; the writer slice
  swaps to EventBus if it needs to.
- `main.cpp::setup()` already has an SD init step (`sdManager.init()`
  around line 407). `SessionManager::rehydrateOnBoot()` slots in right
  after the SD ready check, and before `initializeMenu()`.
- Deliberately **not** reused: a boot-time full UI prompt is not shown
  during `setup()` itself. No screen manager is alive yet; routing the
  dialog through the first SessionsScreen entry is the smaller change.

### Known gap, deferred

- The `RESUMED_AFTER_REBOOT` event hook exists (function pointer) but
  nothing listens for it until the NDJSON writer slice registers. That is
  fine: a `nullptr` hook is a no-op, and the `session_status` flag is
  flipped regardless, so the REC dot is visible from boot.
- Reboot cause detection (planned-reboot vs crash vs power-loss) is not
  attempted. Every reboot that leaves an orphan is treated the same.
- A single-screen in-`setup()` modal for "recovery needed" is not built;
  the operator sees the prompt the first time they open SessionsScreen.
  If they never do, the orphan sits as `active` in RAM and ready to be
  ended normally.

### Heap footprint

- Resident: one `SessionManager` static (one `SdSessionIO` + one
  `SessionStore`), lazy-initialized on first `instance()` call. The new
  `CurrentSession` fields add `sizeof(time_t) + sizeof(uint8_t)` = 9
  bytes. Rehydration stack: one `SessionSummary` array capped at the
  existing `MAX_SESSIONS_PER_SCAN` constant.
- Peak: during rehydration one `CurrentSession` on the stack for each
  orphan read (~160 B, popped after writeMeta). No growing container.
- Contiguous ask: none. CLAUDE.md §3.5 heap-review line: satisfied
  trivially.

## Verification

Native unit tests (`test/test_session_rehydrate/`):

- `test_rehydrate_no_orphans_leaves_no_current` - empty FakeIO list,
  `rehydrateOnBoot` leaves `currentSession() == nullptr`.
- `test_rehydrate_single_orphan_auto_resumes` - one Active meta in
  FakeIO, after rehydrate `currentSession()->id` matches it and
  `isSessionRecording()` is true.
- `test_rehydrate_fires_onResumed_once` - callback counter increments
  exactly once.
- `test_rehydrate_multiple_orphans_picks_newest_ends_others` - three
  Active metas with distinct `created_at`, after rehydrate only the
  newest remains Active on disk; older two are `Ended` with
  `ended_at == created_at`; `currentSession()->id` matches the newest.
- `test_rehydrate_bumps_resume_count_and_stamps_last_resumed_at` -
  after rehydrate the chosen meta on disk shows `resume_count = 1`
  and `last_resumed_at = fakeNow()`.
- `test_rehydrate_two_in_ten_minutes_blocks_auto_resume` - orphan has
  `resume_count = 1`, `last_resumed_at = now - 300` (5 min ago).
  After rehydrate `currentSession() == nullptr`, a "needs recovery"
  flag is set, and `isSessionRecording()` is false.
- `test_rehydrate_backcompat_missing_fields_default_to_zero` -
  `meta.json` from slice-0247 (no `last_resumed_at`, no
  `resume_count`) parses cleanly and auto-resumes as a first-time
  resume.
- `test_createSession_rejects_if_disk_has_active_orphan` - with a
  pre-seeded Active meta the FakeIO has not yet been rehydrated from,
  `createSession` returns `false` rather than silently stacking.

On-device spot check (recorded in `## As built`):

1. Create a session, pull power, reboot: red REC dot is visible
   immediately on boot; `last_resumed_at` + `resume_count` incremented
   on inspection.
2. Pull power again within 10 minutes: no REC dot at boot, sessions
   list opens on the orphan-recovery prompt with three choices
   (Resume / End / Discard); each choice does the right thing.
3. Create two sessions in short succession without ending the first
   (simulated by direct SD edit): on next boot the older one is
   `Ended` with `ended_at == created_at`, the newer becomes active,
   and SessionsScreen opens the recovery prompt listing both.

## As built

(Filled at merge.)

## Amendment — 2026-12-14: As-built backfill + ledger closure

The `## As built` block above shipped empty at merge (`44b9cd1`). This amendment
records what the merged slice actually delivered, and closes the LEDGER
"orphaned Active sessions survive reboot and tag every row `[REC]`" item that
pointed at this slice for the fix.

What shipped in `44b9cd1`:

- `reconcileOrphans(store, now, outCandidate)` pure core in
  `src/modules/session/session_manager.cpp`: walks `/adversary/sessions/*/meta.json`
  (via `SessionStore::listSessions`), retires every Active orphan except the
  newest to `state=Ended` with `ended_at = created_at` (the honest record is
  that the session ended where it started), and auto-resumes the newest via
  `installActiveFromDisk`. Returns `None` / `SingleResumed` / `MultipleOrphans`
  / `TwoInTenBlocked` based on orphan count and the two-in-ten gate.
- Two-in-ten gate in `resumeOrBlock`: if `resume_count >= 1` and
  `now - last_resumed_at < TWO_IN_TEN_WINDOW_SEC`, block the auto-resume (the
  session stays Active on disk, no REC dot lights, the Sessions screen opens
  on the orphan-recovery prompt). First-in-ten silently resumes.
- `MAX_RECONCILE_SCAN` cap + heap-allocated scratch: a 16-entry stack
  `SessionSummary[]` at ~2.4 KB tripped the CardputerADV boot stack canary
  stacked under `listSessions -> listIds -> readMeta (buf[1536] +
  StaticJsonDocument)`; `std::make_unique` on loopTask boot heap is plentiful
  and released on function exit.
- `SessionManager` singleton owns the store + scope/recorder/capture-manifest
  callbacks from boot (moved out of `SessionsScreen::init` so a rehydrated
  session loads its scope and lights REC immediately, not on first screen
  entry); `rehydrateOnBoot` is called once from `main.cpp:476` after SD
  mount, before any screen.
- `SessionsScreen::show` (`src/ui/screens/sessions_screen.cpp:83-90`) reads
  the one-shot `rehydrationOutcome()` on first entry per boot: on
  `MultipleOrphans` or `TwoInTenBlocked` it routes the operator to
  `showOrphanRecovery` with the Resume / End / Discard choices.
- `SessionRecorder::onSessionActivated` (slice-0254) branches on
  `s.resume_count`: `== 0` emits `session.start`, `>= 1` emits
  `session.resumed`. The boot-rehydration path takes the `installActiveFromDisk`
  branch with `resume_count` already bumped by `resumeOrBlock`, so the NDJSON
  journal carries a distinct `session.resumed` line without needing a separate
  `RESUMED_AFTER_REBOOT` EventType (the one ADR-0246 decision 9 named). This
  is intentional: the recorder reads the state field, not the transition.

Definition-of-Done confirmation:

- **Scenario 1 (orphan, within 10 min window → silent resume, REC immediate):**
  reconcileOrphans returns `SingleResumed`; `installActiveFromDisk` fires
  `onActivated` which lights `REC` via `setSessionRecording(true)` and the
  status-bar dot subscription (slice-0247). Native-covered by
  `test_recorder_resumed_on_installfromdisk_emits_session_resumed`
  (`test/test_session_recorder/test_session_recorder.cpp:177`).
- **Scenario 2 (second reboot inside window → no silent resume, operator
  prompt):** `resumeOrBlock` returns false; `SessionsScreen::show` reads
  `TwoInTenBlocked` and opens the recovery prompt. Covered by the
  `test_session_manager` reconciliation suite (two-in-ten branch).
- **Scenario 3 (multiple orphans → older retired, newer rehydrated, prompt):**
  reconcileOrphans retires all but the newest, returns `MultipleOrphans` so
  the prompt still opens (the operator sees what happened).

Journal event coverage: the `session.resumed` NDJSON line is pinned by both
the installActiveFromDisk path and the manual resumeSession path
(`test_recorder_resumed_on_resumesession_emits_session_resumed`,
line 196). The saturated `resume_count` case
(`resume_count_saturated: true` payload field) is pinned at line 951.

LEDGER cleanup: the "orphaned Active sessions survive reboot and tag every
row `[REC]`" line (which named this slice as the closer) was deleted in the
same commit as this amendment.
