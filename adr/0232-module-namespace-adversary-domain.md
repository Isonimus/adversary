---
id: '0232'
title: "Every src/modules/<domain>/ lives under namespace adversary::<domain>"
type: architecture
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Context

Most of `src/modules/` already follows a consistent namespace wrap: each domain lives
under `namespace adversary::<domain> { }`. The three sibling attack modules
`beacon_spam.h`, `deauth.h`, `probe_flood.h` are inside `namespace adversary`; the storage
tree, the scanner tree, the pcap tree, the GPS tree, and the capture tree likewise.

Two pockets are inconsistent with the rest:

- **Attack pocket.** `src/modules/attack/evil_twin.{h,cpp}` and
  `src/modules/attack/karma_ap.{h,cpp}` sit under a bare `namespace attack { }` at
  **global** scope. Their `.cpp` files have to full-qualify `adversary::` throughout
  (`adversary::` appears 7x in `evil_twin.cpp`, 20x in `karma_ap.cpp`) because the
  surrounding namespace is not the project's.
- **AP pocket.** The entire `src/modules/ap/*` tree (`ap_types.h`, `arduino_captive.h`,
  `arduino_captive.cpp`, plus the retired `portal_template_manager.h` deleted by
  slice-0230) sits under a bare `namespace ap { }` at global scope.

Both pockets are collision-prone. `ap::` and `attack::` are generic English words a
future vendored library may own, and both read to a cold reader as "third-party library"
rather than "our code". The anomaly has been tracked in LEDGER.md since the house style
settled, waiting for a quiet window and a standing rule so the fix does not simply recur
the next time a new module is added.

## Decision

Every directory under `src/modules/<domain>/` lives inside

```cpp
namespace adversary::<domain> { ... }
```

No bare `namespace <domain> { }` at global scope, no `using namespace` at file scope to
hide a bare namespace. The domain name matches the directory name. The rule is uniform;
the two outlier pockets are brought into line in slice-0231, which is the single atomic
refactor this ADR authorizes.

The rule is enforced going forward by a project invariant recorded in `CLAUDE.md`
alongside the other architectural principles, so a reviewer (human or tooling) can point
at the rule rather than argue it.

## Consequences

- The two pockets are refactored in one atomic commit (slice-0231): the module headers
  and sources move from `namespace attack`/`namespace ap` to `namespace adversary::attack`
  and `namespace adversary::ap`; the now-redundant `adversary::` qualifications inside
  the `.cpp` files are dropped; the ~four use sites in screens and one test file get
  the `adversary::` prefix on the type names they reference.
- The refactor is behaviour-neutral: it changes names the linker resolves, not any
  runtime path. Verified by `pio test -e native` (1480 tests) and serial device builds
  for both `cardputer` and `m5stick`.
- Build-time collision risk from the bare namespaces is removed. A future vendored
  library that happens to use `namespace ap` or `namespace attack` at the top level no
  longer silently merges symbols into ours.
- The CLAUDE.md invariant makes the rule discoverable at design time; a new module
  author writes the correct wrap on the first draft rather than catching the mistake at
  review.
- No existing ADR is superseded; this is a new standing rule for a dimension not
  previously decided.
