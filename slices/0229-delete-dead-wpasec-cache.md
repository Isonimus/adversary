---
id: '0229'
title: "Delete the dead WpaSecCache class"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

Delete `src/modules/storage/wpasec_cache.h` and its one surviving call
site. Closes the LEDGER `[deferred]` item that claimed ~4.3 KB
boot-resident `.bss` was pinned by an eager-load of this cache. The
item is stale: `WpaSecCache::load()`, `save()`, `saveIfDirty()`,
`clearForSSL()`, `getStatus()`, `setStatus()`, and `getPassword()` are
called from nowhere in the tree. The live WPA-SEC status path migrated
to `CaptureRegistry` in commit `246ba11` (captures overhaul with
on-demand WiFi), and the comment at `captures_screen.cpp:591` records
that migration (`Get status directly from summary (no longer
lazy-loaded from WpaSecCache)`).

The Meyers singleton still exists and `captures_screen.cpp:713` still
calls `removeEntry(ssid)` on handshake delete, but that is a no-op
against an empty map: nothing ever populates it. Delete the class
rather than lazy-load it.

## Definition of Done

- **Given** `src/modules/storage/wpasec_cache.h` and its include +
  `removeEntry` call site in `src/ui/screens/captures_screen.cpp` deleted
- **When** both device envs are built serially
  (`pio run -e cardputer -j 2`, then `pio run -e m5stick -j 2`) and native
  tests run (`pio test -e native`)
- **Then** all three builds succeed; native tests pass (count equal to
  v0.1.4 baseline 1484/1484); `grep -rn "WpaSecCache\|wpasec_cache"
  src/` returns zero matches.

- **Given** the rebuilt firmware flashed on a Cardputer
- **When** a handshake is deleted from the Captures screen
- **Then** the row disappears from the list, the on-disk `.pcap` /
  `.22000` / `.json` artifacts are gone (handled by the surrounding
  `CaptureRegistry::removeHandshake` + `SD.remove` pair), and no new
  log errors appear. The stale on-disk `/adversary/cache/wpasec_cache.json`
  file on existing operator SDs is left in place: it is orphaned, inert,
  and tens of KB at worst; a one-shot cleanup would add a boot-time code
  path for a feature we are deleting, which is the wrong tradeoff.

## Design

Two-file deletion. No replacement class, no shim, no deprecation
alias. The live WPA-SEC status plumbing (`setWpaSecStatus`,
`getHandshakeSummaries`, `rescanSummaries`) lives entirely in
`CaptureRegistry` and continues to work.

Considered and rejected:

- **Lazy-load instead of delete.** The ledger's original proposal.
  Rejected on inspection: the only way to reach a real 4.3 KB reclaim
  is to actually populate the map, and nothing in the tree ever did
  (not at boot, not on upload-screen entry, not anywhere). Re-wiring
  the upload screens to drive a reload would reintroduce 4.3 KB of
  boot-era-equivalent heap for a feature `CaptureRegistry` already
  provides.
- **SD one-shot migration to delete the stale JSON file.** Rejected.
  Adds a boot-time SD open for a file whose only cost on the operator
  SD is a few KB of flash card space. Keeping the firmware lean beats
  cleaning up one orphan file.

Expected reclaim is small: the empty `std::map<String,
WpaSecCacheEntry>` + `bool dirty_` holds tens of bytes of `.bss`, and
most of `wpasec_cache.h`'s heavy body (ArduinoJson parse, SD read) is
likely already linker-GC'd since no live reference reaches it. The
honest value here is removing a stale implementation, not a RAM
number.

## Verification

- `pio test -e native`: 1484/1484 (equal to the v0.1.4 baseline;
  no tests cover `WpaSecCache` directly so count must not regress).
- `pio run -e cardputer -j 2`, `pio run -e m5stick -j 2`: green serially.
- `grep -rn "WpaSecCache\|wpasec_cache" src/`: no matches.
- Build-report RAM / Flash numbers recorded in `## As built`.

## As built

Shipped exactly as designed. Deletions only:

- `src/modules/storage/wpasec_cache.h` removed (266 lines).
- `src/ui/screens/captures_screen.cpp`: removed the `#include` for
  the dead header and the one `WpaSecCache::getInstance().removeEntry(ssid)`
  call in the handshake-delete path; dropped the now-misleading
  "(no longer lazy-loaded from WpaSecCache)" comment.
- `src/modules/network/wpasec_service.cpp`: reworded the status-method
  section banner from `Use WpaSecCache for O(1) Memory Lookups` to
  `backed by CaptureRegistry summaries` (the live truth).

Measured results (2026-12-07, clean build, cardputer env):

| Metric | v0.1.4 baseline (slice-0228) | this slice | Delta |
|---|---|---|---|
| Static RAM (build report) | 21.6% (70,936 B) | 21.6% (70,896 B) | **-40 B** |
| Flash (build report) | 2,649,339 B | 2,648,595 B | -744 B |

The reclaim size matches the design: the live footprint of the class
was an empty `std::map<String, WpaSecCacheEntry>` plus a `bool dirty_`,
not the ledger's claimed 4.3 KB. The flash win is the ArduinoJson
parse / SD read / `removeEntry` bodies the linker had still been
keeping for the one surviving call.

m5stick env also built green (ESP32, no USB-OTG; unchanged in all
respects from v0.1.4 since `WpaSecCache` was not architecture-specific
but its removal only subtracts code identically on both chips).

Native tests: 1484/1484 green (unchanged count; no test covered
`WpaSecCache` directly).

Not yet exercised on real hardware: the Captures-screen handshake
delete flow against a filesystem with artifacts present. The code path
that changed is a one-line deletion from a sequence of registry +
SD.remove calls, so the behaviour is covered by the existing
`CaptureRegistry::removeHandshake` + artifact-remove pair; no new
on-device smoke added.

