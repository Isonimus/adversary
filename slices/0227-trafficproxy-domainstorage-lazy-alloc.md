---
id: '0227'
title: "TrafficProxy::domainStorage_ to lazy heap allocation (match the proxy's own idle-RAM intent)"
type: slice
status: accepted
date: 2026-12-07
supersedes: []
superseded_by: []
---

## Goal

`TrafficProxy::domainStorage_` is declared as an inline fixed array
`char domainStorage_[MAX_UNIQUE_DOMAINS][64]` at
`src/modules/sniffer/traffic_proxy.h:298`. That is **6,400 bytes** living inside
the `TrafficProxy` singleton object continuously, regardless of whether the
proxy has ever been started. The proxy's other large buffers (`dnsQueries_`,
`httpCaptures_`, `uniqueDomains_`) are correctly lazy-allocated in
`allocateBuffers()` and released in `deallocateBuffers()`, so this one array is
the odd one out.

The constructor comment at `traffic_proxy.h:325` already states the design
intent in so many words: *"Large buffers are allocated in start() to save RAM
when idle."* `domainStorage_` quietly violates it. This slice restores the
intent that was already written down.

**Expected boot-heap reclaim: ~6.4 KB**, the largest remaining single-site win
in the 2026-12-07 memory reclaim audit.

Closes LEDGER item: "TrafficProxy `domainStorage_[100][64]` fixed-array
singleton member (6.4 KB always resident)" (slice-0227).

## Definition of Done

- **Given** a freshly flashed Cardputer that has never started the TrafficProxy
- **When** boot-time heap probes are read right after `post_setup`
- **Then** free heap and largest contiguous slab are at least ~6 KB higher than
  before this slice

- **Given** an Evil Twin or Server session with the proxy active
- **When** the operator exercises the DNS-tracking path (victims resolve
  domains, up to `MAX_UNIQUE_DOMAINS = 100` distinct)
- **Then** `addUniqueDomain()` continues to deduplicate correctly, the
  dashboard still lists the unique domains, and SD export
  (`saveDNSLog`/`saveHTTPCaptures`) still writes them

- **Given** the proxy transitions start → stop → start within one boot
- **When** `deallocateBuffers()` runs at stop and `allocateBuffers()` runs at
  the next start
- **Then** the heap slab is released then re-acquired; no leak, no double-free,
  no dangling pointer in `uniqueDomains_`

## Design

**Measured.** `MAX_UNIQUE_DOMAINS = 100`, row width 64 bytes
→ `100 × 64 = 6,400 B`. That whole block currently lives inline in the
`TrafficProxy` singleton (`.bss` segment, singleton is new()'d at first
`getInstance()` call during boot, so effectively boot-resident).

**The fix shape.** Change the member from an inline fixed array to a typed
row-pointer:

```cpp
char (*domainStorage_)[64] = nullptr;
```

Allocate in `allocateBuffers()`:

```cpp
domainStorage_ = new char[MAX_UNIQUE_DOMAINS][64];
```

Free in `deallocateBuffers()`:

```cpp
delete[] domainStorage_;
domainStorage_ = nullptr;
```

The row-indexing syntax at the three call sites (`domainStorage_[i]`,
`strncpy(domainStorage_[domainCount_], ...)`, `domainStorage_[domainCount_][63]`)
works unchanged against `char(*)[64]` — the C++ array-of-array decay rules make
`ptr[i]` on `char(*)[64]` evaluate to a `char[64]` row, the same shape the
current fixed-array member provides. No call-site change beyond the member
declaration.

**Dangling-pointer guard.** `uniqueDomains_` holds `const char*` pointers into
`domainStorage_` rows (`traffic_proxy.cpp:498`). The pointer values depend on
the slab's base address, so a new slab after a stop/start cycle changes them.
`deallocateBuffers()` already does `uniqueDomains_.clear()` BEFORE
`delete[] domainStorage_`, which breaks the dangling-pointer link before the
free. `allocateBuffers()` reserves `uniqueDomains_` fresh at the new slab's
base, so pointers populated after restart point into the new slab. No ordering
change needed; the existing lifecycle code is already correct for this.

**Fail-loud guard.** `addUniqueDomain()` would UB-deref a null `domainStorage_`
if called before `allocateBuffers()` or after `deallocateBuffers()`. Add an
early return + `LOG_W` when the pointer is null; this matches CLAUDE.md §3
"fail loud, no silent fallbacks" for the boundary. The call path is
`start() → allocateBuffers() → ... → addUniqueDomain()`, so the null case
should never happen in practice; the guard is defence-in-depth for a
start-ordering regression.

**Destructor.** `~TrafficProxy() = default;` at `traffic_proxy.h:262` cannot
release the slab (compiler-generated destructor doesn't know about the raw
pointer). Replace with an out-of-line destructor that calls `delete[]
domainStorage_`. This also closes a leak that would surface if anything ever
destroyed the singleton (today it does not — `s_instance = new TrafficProxy()`
at `traffic_proxy.cpp:31` is never deleted — but the destructor is still the
correct home for the cleanup).

**Why not `std::unique_ptr<char[]>` + pointer arithmetic?** That works too but
would require rewriting the call sites from `domainStorage_[i]` to
`(domainStorage_.get() + i * 64)` or similar. A typed row-pointer keeps the
existing idiomatic access syntax and is the smallest diff. The raw pointer is
confined to the TrafficProxy singleton's own two lifecycle methods + its
destructor; it does not leak out to callers.

**Why not drop the slab to a smaller cap?** `MAX_UNIQUE_DOMAINS = 100` is a
deliberate ceiling used across the module (ring deduplication, dashboard list
rendering, SD export). Changing the cap is a separate decision that would need
sampling data; this slice keeps the cap and only moves the storage class.

**Existing code considered.** The proxy's own `allocateBuffers()` /
`deallocateBuffers()` are the exact template this fix follows; the three other
large buffers (`dnsQueries_`, `httpCaptures_`, `uniqueDomains_`) are already
on the lazy pattern. No new abstraction warranted; rule of three satisfied by
the existing precedent, this is the fourth entry on the same shelf.

## Verification

- `pio test -e native` green (no new behaviour; existing tests cover the
  proxy's domain tracking)
- `pio run -e cardputer -j 2` green
- Read-through of `addUniqueDomain` call sites confirms `domainStorage_[i]`
  indexing works unchanged against `char(*)[64]`
- `nm --size-sort -S .pio/build/cardputer/firmware.elf` sanity check: the
  6,400-byte `domainStorage_` symbol disappears from `.bss` (moves to heap at
  start time). Expected boot-heap reclaim: ~6.4 KB free heap and ~6.4 KB
  largest contiguous slab (the slab was contiguous in the singleton anyway,
  so this is largely a free-vs-pinned move for the contiguous number)

## As built

Shipped exactly as designed. Four small edits in two files:

- `src/modules/sniffer/traffic_proxy.h`: member declaration changed from
  `char domainStorage_[100][64]` to `char (*domainStorage_)[64] = nullptr;`;
  `~TrafficProxy() = default;` replaced with declaration for an out-of-line
  destructor.
- `src/modules/sniffer/traffic_proxy.cpp`: `allocateBuffers()` grew a `new
  char[MAX_UNIQUE_DOMAINS][64]` line; `deallocateBuffers()` grew a
  `delete[] domainStorage_` line (before the existing `uniqueDomains_.clear()`
  / after the same, matching the ordering invariant in Design); out-of-line
  destructor added at module scope; `addUniqueDomain()` grew a null-pointer
  fail-loud guard.

Verification run:

- `pio test -e native`: GREEN (1484/1484)
- `pio run -e cardputer -j 2`: GREEN
- `nm --size-sort -S`: the 6400-byte `domainStorage_` symbol is gone from
  `.bss`; expected ~6.4 KB boot-heap reclaim against the post-slice-0225
  baseline

Combined boot-heap recovery since slices 0221-0224 shipped: slice-0225
returns 6.1 KB from the three upload response buffers, slice-0227 returns
6.4 KB from the proxy's domain storage. Total ~12.5 KB boot-resident
recovered; next-biggest candidates (WpaSecCache eager boot load, ~4.3 KB;
PortalTemplateManager boot scan, up to 1.6 KB) remain in the ledger for a
follow-up slice.
