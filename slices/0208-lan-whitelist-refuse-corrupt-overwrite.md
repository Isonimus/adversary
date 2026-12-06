---
id: '0208'
title: "LAN recon: refuse to overwrite a corrupt whitelist (v0.13.0 release blocker C5)"
type: slice
status: accepted
date: 2026-12-06
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **C5** from the 2026-12-05 adversarial pre-ship review.
`loadWhitelistForSsid` returns `bool` and collapses five distinct outcomes into
"false" (file absent, file empty, file over the 4 KB cap, SD read error, JSON
parse error). `LanReconScreen::show()` at `lan_recon_screen.cpp:183` reads
that false as "no whitelist yet": it zeroes the in-memory buffer, writes the
current session SSID into it, and lets the next `W` toggle call
`saveWhitelist(whitelist_)`. For an operator whose SSID file is a hair over
4 KB, or whose SD read blipped once, or whose JSON got truncated on a prior
power-cut, the first toggle overwrites the real file with a single-entry
whitelist and the earlier state is gone.

Two codec-level defects live underneath the same bug: `parseWhitelist`
silently `continue`s past entries whose MAC string does not parse, so a
corrupt-MAC file round-trips with fewer entries than it started with; and
`serializeWhitelist` only checks for total failure (`n == 0`), not for the
output-buffer truncation that ArduinoJson returns as "wrote `out_len - 1`
and stopped". A whitelist that grows past the 4 KB cap serializes silently
truncated JSON and the next load parses the truncated prefix back as a
smaller whitelist, repeating the lossy cycle.

This slice makes load outcomes distinguishable and makes the codec
fail-loud, so "I could not read your whitelist" never gets silently turned
into "I will replace your whitelist."

## Definition of Done

- **Given** no whitelist file exists for the SSID yet
- **When** `show()` runs and the operator toggles `W`
- **Then** load reports `Absent`, the screen starts a fresh whitelist, the
  save writes a one-entry file: unchanged behaviour for the common case

- **Given** the SSID's whitelist file is corrupt JSON, over the 4 KB cap,
  or unreadable from SD
- **When** `show()` runs and the operator presses `W`
- **Then** no save fires; a toast reads `"whitelist corrupt"` and the
  real file on SD is left intact so the operator can recover it offline

- **Given** a whitelist JSON file where one entry has a malformed MAC
- **When** `parseWhitelist` is called
- **Then** it returns false and leaves `out` zeroed (not a partial list
  the save path would then flatten back onto SD)

- **Given** a whitelist large enough that its serialized JSON would not
  fit in the target buffer
- **When** `serializeWhitelist` is called
- **Then** it returns 0 (the save path already treats 0 as fail and
  surfaces "SD write failed" to the operator) instead of writing a
  truncated prefix that parses as a shorter whitelist on the next load

## Design

**Existing code considered.**
`loadWhitelistForSsid` at `lan_whitelist_sd.cpp:22-45` collapses five
failure modes to `false`. `saveWhitelist` at `:47-64` treats
`serializeWhitelist == 0` as fatal and surfaces "SD write failed"
upstream. `parseWhitelist` at `lan_whitelist.cpp:123-151` skips bad-MAC
entries via `continue`. `serializeWhitelist` at `:100-121` returns
`serializeJson`'s truncated byte count without comparing against
`measureJson`. The screen hydrates at `lan_recon_screen.cpp:181-187`
and saves on `W` at `:605-641`.

**Deliberately not reused / not changed.**
- The 4 KB cap (`kMaxWhitelistBytes`) stays. The pinned rationale in
  `lan_whitelist_sd.cpp` is a stack-vs-heap decision the prior ADR
  settled; raising it would resurrect the IDLE0 crash it closed.
- The save path keeps its two outcomes (`"whitelisted"` / "SD write
  failed"). The new "whitelist corrupt" case is a pre-save guard in the
  screen, not a third save outcome, so the save path itself stays
  simple.
- The load does not try to repair a corrupt file. "Refuse to overwrite"
  is the safe default; auto-repair is a follow-up that wants its own
  slice and backup file shape.

**New load surface.** Replace the `bool` with a four-state enum in
`lan_whitelist_sd.h`:

```cpp
enum class LoadWhitelistResult : uint8_t {
    Loaded,     // file read and parsed; `out` populated
    Absent,     // no file on SD for this SSID (safe to start fresh)
    TooLarge,   // file size >= kMaxWhitelistBytes; refuse to touch
    ReadError,  // SD read returned !success
    ParseError, // JSON did not parse, or parseWhitelist rejected a MAC
};

LoadWhitelistResult loadWhitelistForSsid(const char* ssid, LanWhitelist& out);
```

`Absent` is the only outcome the caller is allowed to treat as "safe to
start fresh and save". The other three all mean "a real file is on SD and
I could not interpret it"; for those, the screen refuses the next save.

**Screen wiring** in `lan_recon_screen.h`: a new `bool whitelist_corrupt_;`
instance member, reset to false in the constructor and in `show()` before
the load. Hydrate:

```cpp
memset(&whitelist_, 0, sizeof(whitelist_));
whitelist_corrupt_ = false;
if (g_sessionTarget.valid) {
    const auto r = loadWhitelistForSsid(g_sessionTarget.ssid, whitelist_);
    if (r == LoadWhitelistResult::Loaded || r == LoadWhitelistResult::Absent) {
        if (r == LoadWhitelistResult::Absent) {
            strncpy(whitelist_.ssid, g_sessionTarget.ssid,
                    sizeof(whitelist_.ssid) - 1);
        }
    } else {
        whitelist_corrupt_ = true;
    }
}
```

`W` toggle at `:605-641`: before touching `whitelist_`, bail if corrupt:

```cpp
if (whitelist_corrupt_) {
    ToastManager::getInstance().show("whitelist corrupt");
    break;
}
```

That is the whole contract: a corrupt-on-load screen cannot mutate or
save the whitelist. The operator can still browse hosts, probe, inspect
details; only the whitelist write path is locked.

**Codec changes.**
- `parseWhitelist`: replace `continue` on bad-MAC with
  `memset(out, 0, sizeof(*out)); return false;`. A single mangled MAC
  invalidates the parse rather than silently shrinking the list. The
  caller (SD glue) surfaces this through `ParseError`.
- `serializeWhitelist`: before writing, call
  `size_t needed = measureJson(doc);` and return 0 if
  `needed + 1 > out_len`. ArduinoJson's `serializeJson` truncates on
  overflow and returns the truncated count; `measureJson` is the only
  pre-flight check that catches this. After the write, assert `n > 0`
  (unchanged) and keep the return value.

**Testing shape.** Codec is native-testable; four new cases in
`test_lan_whitelist.cpp`:
- `parse_rejects_bad_mac_entry`: entry with `"mac":"zz:not:a:mac"` →
  `parseWhitelist` returns false, `out.count == 0`.
- `parse_rejects_mixed_good_and_bad_mac`: a two-entry list where one
  MAC is garbage → false, `count == 0` (no silent drop of the bad one,
  no silent keep of the good one).
- `serialize_rejects_undersized_buffer`: a whitelist of 10 entries into
  a 64-byte buffer → returns 0 (no truncated write).
- `serialize_round_trip_with_tight_but_sufficient_buffer`: pick a size
  equal to `measureJson + 1` → writes and parses back equal.

The load-outcome enum is ESP32-only (SDManager is ESP32-gated); the
switch in the screen is a straight read-through. No new native test on
the load wrapper itself.

## Verification

- Native suite: four new whitelist cases; 1451 -> 1455 all green.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify not required: codec semantics are pinned natively;
  the screen guard is a two-arm branch over the enum.

## Follow-up (parked to v0.14.0)

- Backup-and-replace shape: on `Loaded` success, keep a single-rotation
  backup alongside the file, so corruption can be recovered on-device
  instead of only "refuse to overwrite". Needs ADR on where the backup
  lives and the upgrade path for files without one.
- Audit the other JSON writers in the project (settings, pcap index,
  wardriving) for the same `serializeJson` truncation pattern. Not
  this slice because each has its own ceiling and its own call-site
  contract; folding them together would smear scope.

## As built

Shipped as scoped. Changes:

- `lan_whitelist_sd.h`: new `LoadWhitelistResult` enum (`Loaded` /
  `Absent` / `TooLarge` / `ReadError` / `ParseError`);
  `loadWhitelistForSsid` returns it instead of `bool`.
- `lan_whitelist_sd.cpp`: body split by outcome. Empty file maps to
  `Absent` (prior save that crashed before writing content); file
  at/over the cap maps to `TooLarge`; `sd.readFile` failure maps to
  `ReadError`; `parseWhitelist` failure maps to `ParseError`. `out`
  is zeroed on every non-`Loaded` outcome.
- `lan_whitelist.cpp`:
  - `parseWhitelist`: a malformed MAC zeros `out` and returns false
    instead of `continue`-ing past the entry.
  - `serializeWhitelist`: new pre-flight `measureJson(doc)` check;
    returns 0 when the buffer cannot hold the full JSON plus nul, so
    the caller cannot write a truncated prefix that parses back as
    a shorter whitelist.
- `lan_recon_screen.h`: new `bool whitelist_corrupt_` instance member.
- `lan_recon_screen.cpp`:
  - ctor initializes `whitelist_corrupt_(false)`.
  - `show()` branches on the load enum: `Absent` → start fresh with
    the session SSID; `Loaded` → use the parsed list; anything else
    → mark the session corrupt.
  - `W` toggle guards on `whitelist_corrupt_` and toasts
    `"whitelist corrupt"` before touching `whitelist_` or calling
    `saveWhitelist`.
- `test_lan_whitelist.cpp`: four new cases.
  - `parse_rejects_bad_mac_entry`: one entry with `"zz:not:a:mac"`
    returns false, `count == 0`.
  - `parse_rejects_mixed_good_and_bad_mac`: a good entry + a bad
    MAC returns false, `count == 0` (no silent drop).
  - `serialize_rejects_undersized_buffer`: 10 entries into 64 bytes
    returns 0.
  - `serialize_round_trip_with_tight_buffer`: a buffer sized exactly
    to `n + 1` round-trips.

Verification ran clean:

- Native suite: 1451 -> 1455, all green.
- Cardputer build: SUCCESS, 41.0 s.
- M5StickC Plus 2 build: SUCCESS, 37.8 s.
- On-device verify not required: codec semantics pinned natively;
  screen guard is a two-arm branch over a load-outcome enum.

Closes v0.13.0 release-blocker C5. All five C-blockers from the
2026-12-05 adversarial pass are now closed; the remaining LEDGER
cleanup items (a-i) and parked v0.14.0 follow-ups stay open.
