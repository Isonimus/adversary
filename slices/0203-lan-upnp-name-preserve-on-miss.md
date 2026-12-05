---
id: '0203'
title: "LAN probe: parseUpnpFriendlyName preserves prior name on miss (v0.13.0 release blocker A5)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **A5** from the 2026-12-05 adversarial pre-ship review.
`parseUpnpFriendlyName` in `lan_probe.cpp:599` opens with an unconditional:

```cpp
out_name[0] = '\0';
```

Then it hunts for `<friendlyName>...</friendlyName>` and returns false on any
miss (no element found, element truncated, inner text empty). The caller in
`LanReconEngine::probeHostAt` at `:588` runs it against `local_name`, which
may already hold an mDNS-derived name harvested two blocks above at `:541`.
On any SSDP XML miss (empty-body response, missing `<friendlyName>`,
truncated XML past the 768-byte buffer) the unconditional zero wipes the
mDNS name. The host row then shows blank, even though mDNS resolved
seconds ago.

The engine's comment at `:538` already encodes the right intent:

> "SSDP's friendly name overwrites if present, giving the slice-0182
> precedence rule for free (no explicit guard needed here)."

"If present" is the broken half: the parser erases the prior value even
when nothing is present to overwrite it with. Weaponizable by any peer
that answers SSDP M-SEARCH but either serves no XML (common on cheap IoT)
or serves an XML body with no `<friendlyName>`: the attacker's one UDP
reply strips the operator's view of what device is at that IP.

## Definition of Done

- **Given** `out_name` contains `"Living Room Apple TV"` from a prior
  harvest
- **When** `parseUpnpFriendlyName` is called on an XML body that has no
  `<friendlyName>` element and returns false
- **Then** `out_name` still contains `"Living Room Apple TV"`

- **Given** `out_name` contains `"Living Room Apple TV"` from a prior
  harvest
- **When** `parseUpnpFriendlyName` is called on a well-formed XML with a
  `<friendlyName>LG Smart TV</friendlyName>` element and returns true
- **Then** `out_name` is overwritten to `"LG Smart TV"` (the SSDP-wins-
  over-mDNS precedence rule still holds on a successful harvest)

- **Given** `out_name` is an empty C-string
- **When** `parseUpnpFriendlyName` returns false for any reason
- **Then** `out_name` stays empty (same observable behavior as before for
  the empty-prior case, which is the common case on a fresh probe)

- **Given** `out_name` is a null pointer or `out_name_len` is zero
- **When** `parseUpnpFriendlyName` is called
- **Then** it returns false without touching memory

## Design

**Existing code considered.** The parser body at
`src/modules/network/lan_recon/lan_probe.cpp:596-647`. One caller in
`lan_recon_engine.cpp:588`. Two broken tests in
`test/test_lan_name_harvest/test_lan_name_harvest.cpp`:

- `test_parse_upnp_friendly_name_absent_returns_false` asserts
  `name[0] == '\0'` after a false return, but on a stack-local buffer
  that was never initialized — the current parser's entry-zero made the
  assertion pass; with the new contract it needs to pre-initialize the
  buffer to assert preservation explicitly.
- `test_parse_upnp_friendly_name_truncates_to_buffer` calls the parser
  with an uninitialized `name[16]` and only checks the nul terminator at
  the end. Still works after the change (success path writes the whole
  truncated string).

**Deliberately not reused / not changed.**
- The scan-and-extract loop body. The bug is in the entry-point zero;
  the loop itself is correct.
- The caller site at `lan_recon_engine.cpp:588`. Once the parser
  contract is fixed, the existing caller is correct as written (and the
  `:538` comment finally becomes true).
- `parseNbnsComputerName` and `parseMdnsInstanceName` have the same
  entry-zero shape but are not in the hot preservation path (they run
  before any name is in `local_name`). Leave them for A4-adjacent
  review; the fix here is scoped to the actual A5 bug.

**New contract.** Move the `out_name[0] = '\0'` out of the success-
preparation block. The parser leaves `out_name` untouched unless it
returns true. The function still guards against null/zero-size out
buffers. The small-but-visible footgun ("I return false, you lose your
prior value") is removed at the source.

Rejected alternative: pass a scratch `char upnp_name[sizeof(local_name)]`
at the call site, parse into it, copy into `local_name` only on true.
Works, but leaves the parser footgun in place for any future caller.
The parser-level fix is strictly better because it can only *not* cause
harm (callers who want the old pre-clear behavior still have
`out_name[0] = '\0'` one line above their call site).

## Verification

- `test_lan_name_harvest` grows two new cases:
  - `test_parse_upnp_friendly_name_absent_preserves_prior_name`: seed
    `name[]` with `"Living Room Apple TV"`, call the parser on XML with
    no `<friendlyName>`, expect false and the original string intact.
  - `test_parse_upnp_friendly_name_malformed_preserves_prior_name`:
    seed `name[]` with `"Living Room Apple TV"`, call the parser on the
    "open tag with no close" XML, expect false and the original string
    intact.
  - Existing `test_parse_upnp_friendly_name_absent_returns_false` is
    reinforced to pre-initialize `name[]` to `""` and assert it stays
    `""` after the false return (so it still passes on the new
    contract and documents the empty-prior case).
- Native suite 1435 -> 1437 (two new cases; the reinforced existing
  test is still one count).
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify: this closes a UI-visible regression. On a LAN with
  a device that answers SSDP M-SEARCH but serves no (or minimal) XML,
  confirm the row that previously flickered mDNS->empty now stays on
  the mDNS name. Not performed this session (depends on an SSDP-
  answering-but-XML-empty device on the probe LAN).

## Follow-up (parked to v0.14.0)

- `parseNbnsComputerName` and `parseMdnsInstanceName` have the same
  "zero on entry, scan, fail quietly" shape. Audit whether any future
  caller could hit a preservation case; harden symmetrically if so.
- When the SSDP sender-address check lands (parked by slice-0200), a
  peer that answers SSDP without serving XML can still strip the row's
  prior-good name via this bug; after this fix, even a confirmed-same-
  host SSDP responder without XML will no longer regress the display.

## As built

Shipped as scoped. Changes:

- `lan_probe.cpp::parseUpnpFriendlyName`: entry `out_name[0] = '\0'`
  dropped. Null/zero-size guards preserved. Body unchanged.
- `lan_probe.h`: doxygen updated to spell out the new contract (touch
  on success, leave untouched on failure).
- `test/test_lan_name_harvest/test_lan_name_harvest.cpp`: existing
  `test_parse_upnp_friendly_name_absent_returns_false` reinforced to
  pre-initialize `name[]` to `""` and document the empty-prior case.
  Three new cases pin the preservation contract:
  - absent + prior name → false + prior intact
  - malformed + prior name → false + prior intact
  - success + prior name → true + prior overwritten (SSDP precedence
    still holds).

Verification ran clean:

- Native suite 1435 -> 1438, all green.
- Cardputer build: SUCCESS, 33.5 s.
- M5StickC Plus 2 build: SUCCESS, 31.7 s.
- No RAM/Flash delta expected (removed one line, added one comment
  block).

On-device verify (a device that answers SSDP M-SEARCH but serves no
`<friendlyName>`) not performed this session; the preservation arithmetic
is pinned by the three new native cases.

Closes v0.13.0 release-blocker A5. Five other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
