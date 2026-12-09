---
id: '0231'
title: "Normalize attack/ and ap/ module pockets to namespace adversary::<domain>"
type: slice
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Goal

Implement the standing rule set by ADR-0232: every `src/modules/<domain>/` lives under
`namespace adversary::<domain>`. Two pockets are inconsistent with the rest of the tree
and are brought into line in this slice.

Folds in the LEDGER's long-standing "namespace normalization" line (open since the house
style settled); that line is deleted in the same commit.

- **Attack pocket**: `src/modules/attack/evil_twin.{h,cpp}` and `karma_ap.{h,cpp}` move
  from bare `namespace attack` to `namespace adversary::attack`. The sibling attack
  modules (`beacon_spam`, `deauth`, `probe_flood`) are already correct; this slice
  brings the two outliers alongside them.
- **AP pocket**: `src/modules/ap/ap_types.h`, `arduino_captive.{h,cpp}` move from bare
  `namespace ap` to `namespace adversary::ap`. (The retired `portal_template_manager.*`
  was already deleted in slice-0230, so the pocket is these three files.)

## Definition of Done

- **Given** every file under `src/modules/attack/` and `src/modules/ap/` wraps its
  content in `namespace adversary::<domain>` (never bare `namespace attack` /
  `namespace ap`)
- **When** `grep -rn "^namespace attack {\|^namespace ap {" src/` is run from the
  repo root
- **Then** it returns zero matches.

- **Given** the use sites in `src/ui/screens/evil_twin_screen.{h,cpp}`,
  `src/ui/screens/karma_screen.{h,cpp}`, and `test/test_karma_ap/test_karma_ap.cpp`
  are updated to the new fully-qualified `adversary::attack::` and `adversary::ap::`
  names
- **When** both device envs build serially (`pio run -e cardputer -j 2`, then
  `pio run -e m5stick -j 2`) and native tests run (`pio test -e native`)
- **Then** both builds succeed and native tests pass at the slice-0230 baseline
  (1480/1480) with no behavioural change.

## Design

### What existing code was considered

Searched the full tree with `grep -rn "^namespace " src/` to find every bare module
namespace. Three attack modules (`beacon_spam.h`, `deauth.h`, `probe_flood.h`) already
wrap `namespace adversary`; the storage, scanner, pcap, gps, and capture trees do the
same. So the house pattern is established and uncontested; the fix is to bring the two
outliers into it, not to invent a new scheme.

Reuse: none applicable. This is a textual refactor, not new behaviour.

### Scope

Six module files change namespace declaration:

| File | From | To |
|---|---|---|
| `src/modules/attack/evil_twin.h` | `namespace attack {` | `namespace adversary::attack {` |
| `src/modules/attack/evil_twin.cpp` | `namespace attack {` | `namespace adversary::attack {` |
| `src/modules/attack/karma_ap.h` | `namespace attack {` | `namespace adversary::attack {` |
| `src/modules/attack/karma_ap.cpp` | 3 bare `namespace attack {` blocks | `namespace adversary::attack {` |
| `src/modules/ap/ap_types.h` | `namespace ap {` | `namespace adversary::ap {` |
| `src/modules/ap/arduino_captive.h` | 2 bare `namespace ap {` blocks | `namespace adversary::ap {` |
| `src/modules/ap/arduino_captive.cpp` | `namespace ap {` | `namespace adversary::ap {` |

Inside the `.cpp` files, redundant `adversary::` qualifications are dropped (they were
only needed because the surrounding namespace was not the project's).

Five use sites change:

- `src/ui/screens/evil_twin_screen.{h,cpp}`: `attack::` -> `adversary::attack::`,
  `ap::` -> `adversary::ap::`
- `src/ui/screens/karma_screen.{h,cpp}`: `attack::` -> `adversary::attack::`,
  `ap::` -> `adversary::ap::`
- `test/test_karma_ap/test_karma_ap.cpp`: `ap::` -> `adversary::ap::`

### Considered and rejected

- **A `using namespace attack;` / `using namespace ap;` aliasing shim** so the use sites
  do not change. Rejected: this is the pattern ADR-0232 explicitly forbids. The point of
  the rule is that readers see `adversary::` and know it is our code.
- **Renaming the modules** (e.g. `attack` -> `wifi_attacks`). Out of scope. The directory
  name is the domain name by convention, and renaming the directory is a separate
  question that is not part of the ADR this slice implements.

## Verification

- `pio test -e native`: 1480/1480 green (equal to the slice-0230 baseline).
- `pio run -e cardputer -j 2`: green.
- `pio run -e m5stick -j 2`: green.
- `grep -rn "^namespace attack {\|^namespace ap {" src/`: zero matches.
- Flash and RAM report figures unchanged (within +/- a few bytes of symbol-mangling
  noise); recorded in `## As built`.

## As built

Shipped exactly as designed. Behaviour-neutral textual refactor.

### Module files rewrapped

- `src/modules/attack/evil_twin.{h,cpp}`: `namespace attack` -> `namespace adversary::attack`.
- `src/modules/attack/karma_ap.{h,cpp}`: `namespace attack` -> `namespace adversary::attack`
  (karma_ap.cpp had three separate bare blocks per the UNIT_TEST / Arduino split; all
  three rewrapped).
- `src/modules/ap/ap_types.h`: `namespace ap` -> `namespace adversary::ap`.
- `src/modules/ap/arduino_captive.{h,cpp}`: `namespace ap` -> `namespace adversary::ap`
  (arduino_captive.h had two blocks for the host-test stub split; both rewrapped).

Redundant `adversary::` qualifications inside the `.cpp` bodies were dropped since the
enclosing namespace is now `adversary::<domain>`, so bare `EventData`, `EventType`,
`EventBus`, `wifi_utils::...`, `DeauthAttack`, `SettingsManager`, `TrafficProxy`,
`config::...`, and `CaptureRegistry` all resolve via enclosing-namespace lookup.

### Use-site edits

Grep for direct use sites missed one test originally. Final set:

- The four screen files (`evil_twin_screen.{h,cpp}`, `karma_screen.{h,cpp}`) **required
  no change**: they are inside `namespace adversary { ... }`, so `attack::EvilTwin`
  resolves to `adversary::attack::EvilTwin` and `ap::CaptivePortalConfig` resolves to
  `adversary::ap::CaptivePortalConfig` via sibling-namespace lookup. The grep-pass that
  expected changes here was pessimistic.
- `test/test_karma_ap/test_karma_ap.cpp`: `using namespace attack;` ->
  `using namespace adversary::attack;` plus `namespace ap = adversary::ap;` namespace
  alias to keep the existing `ap::CaptivePortalConfig` references valid without
  polluting the test's lookup with all of `adversary::ap`.
- `test/test_rogue_ap/test_rogue_ap.cpp`: `using namespace ap;` + `using namespace
  attack;` -> `using namespace adversary::ap;` + `using namespace adversary::attack;`.
  This file was missed by the initial grep (it used bare `KarmaAP` and
  `CaptivePortalConfig` names reached through the `using`), surfaced by the native build
  on first run and fixed in the same session.

### Verified

- `pio test -e native`: **1480/1480** green, equal to the slice-0230 baseline.
- `pio run -e cardputer -j 2`: SUCCESS. RAM 70,896 B (unchanged vs slice-0230), Flash
  2,648,291 B (-64 B vs slice-0230).
- `pio run -e m5stick -j 2`: SUCCESS. RAM 72,280 B (unchanged), Flash 2,616,951 B
  (-64 B vs slice-0230).
- `grep -rn "^namespace attack {\|^namespace ap {" src/ test/`: zero matches.

Flash deltas are symbol-mangling noise in the expected direction (slightly shorter
mangled names in a couple of templates). RAM is unchanged because the refactor only
touches name lookup, not any `.bss` footprint.

### CLAUDE.md invariant

The CLAUDE.md rule "Every `src/modules/<domain>/` lives under
`namespace adversary::<domain>`" was added alongside the other Architecture Principles
in the same commit, citing ADR-0232. New modules written after this commit meet the rule
on the first draft.

### LEDGER delete

The long-standing `[deferred] Normalize two outlier module pockets into
namespace adversary::<domain>` line under `### Architecture` was deleted in this commit
(closure by deletion, per the LEDGER header).

