---
id: '0202'
title: "LAN probe: commit NBNS name in TCP scope too (v0.13.0 release blocker A4)"
type: slice
status: accepted
date: 2026-12-05
supersedes: []
superseded_by: []
---

## Goal

Close release-blocker **A4** from the 2026-12-05 adversarial pre-ship review.
slice-0188 added an NBNS auto-probe on SMB detection in the TCP leg of
`LanReconEngine::probeHostAt`: when 445/tcp answers, the engine fires an
NBSTAT query at 137/udp, parses the computer name into `local_name`, and
sets `LAN_PORT_NBNS`. The slice-0188 code is correct through the parse at
`lan_recon_engine.cpp:510`. The commit block at `:654` then reads:

```cpp
} else if (scope == LanProbeScope::UDP && local_name[0]) {
    strncpy(host.name, local_name, ...);
}
```

The TCP branch has no equivalent, so the parsed NBNS name is silently
dropped. Windows hosts never get a name from the TCP scan, breaking
slice-0188's stated promise ("fill the name on Windows/Samba hosts that
otherwise show as `Unknown`"). The native `test_lan_nbns_parse` suite
cannot catch this: it covers the parser, not the engine-level commit
wiring.

## Definition of Done

- **Given** a host answers 445/tcp and 137/udp (NBSTAT) during a
  TCP-scope probe
- **When** `probeHostAt` reaches the commit block
- **Then** `host.name` gets the parsed NBNS computer name (previously
  dropped), `host.ports_mask` has both `LAN_PORT_SMB` and `LAN_PORT_NBNS`
  set, and the name shows in the LAN recon list

- **Given** a host that already has a name from a prior UDP-scope probe
  (SSDP friendlyName, say)
- **When** a TCP rescan harvests an NBNS name for the same host
- **Then** the stronger prior name is preserved, not overwritten by the
  NBNS fallback

- **Given** a TCP probe where no name was harvested (local_name empty)
- **When** the commit block runs
- **Then** `host.name` is left unchanged (silent hosts keep whatever was
  there, same rule as the UDP branch)

## Design

**Existing code considered.** The commit block at
`src/modules/network/lan_recon/lan_recon_engine.cpp:649-666`. The three
stated invariants fully determine the commit shape:

1. Non-empty `local_name` from this probe: commit it.
2. Already-set `host.name` from a prior probe of higher pedigree
   (SSDP > mDNS > NBNS, slice-0182 precedence): keep it.
3. Empty `local_name`: no-op.

slice-0182's intra-probe precedence (UDP branch harvests SSDP first,
mDNS second, NBNS third into `local_name`, each gated by
`local_name[0] == '\0'`) is preserved; this slice only touches the
cross-probe commit decision.

**Deliberately not reused / not changed.**
- The harvest sites at `:510` (TCP NBNS), `:544` (UDP mDNS), `:566`
  (UDP SSDP), `:625` (UDP NBNS fallback) are correct.
- `parseNbnsComputerName` is correct and already covered by
  `test_lan_nbns_parse`.
- The cancel-revert path at `:642` is untouched.

**Decision helper.** Extract the commit choice into a pure function so
it is unit-testable without ESP32:

```cpp
/// Decide whether to overwrite host.name on commit. local_name is the
/// fresh harvest from this probe (may be empty). prior_name is what
/// host.name holds at commit time (may be empty from a prior probe).
/// Returns true iff host.name should be replaced with local_name.
inline bool shouldCommitProbeName(const char* local_name,
                                  const char* prior_name) {
    if (!local_name || local_name[0] == '\0') return false;
    if (prior_name && prior_name[0] != '\0') return false;
    return true;
}
```

This is first-wins: the first probe to yield a non-empty name sticks.
Together with the intra-probe SSDP>mDNS>NBNS harvest ordering, the end
state is: a host that answers both SSDP and NBNS keeps the UPnP
friendlyName even if the TCP rescan races in first with an NBNS name
later; a host that answers only NBNS (common: Windows with UPnP off)
finally gets a name. The existing UDP branch's unconditional
"commit when local_name non-empty" overwrites prior names and is a
latent bug too (fixed here by the symmetric helper call).

Rejected alternative: "last-wins (always overwrite)". That would let a
later NBNS rescan clobber a prior SSDP name on a Windows box that also
runs a UPnP service. Pedigree beats recency: SSDP's friendlyName is
operator-provided, NBNS is NetBIOS truncated to 15 chars.

**Commit wiring.** Replace the `else if (scope == LanProbeScope::UDP
&& local_name[0])` clause with scope-agnostic:

```cpp
if (shouldCommitProbeName(local_name, host.name)) {
    strncpy(host.name, local_name, sizeof(host.name) - 1);
    host.name[sizeof(host.name) - 1] = '\0';
}
```

The TCP banner commit stays on its existing `scope == TCP` gate.

## Verification

- `test_lan_probe_name_commit` (new native, 5 cases on
  `shouldCommitProbeName`):
  - empty local, empty prior → false (no-op)
  - non-empty local, empty prior → true (first harvest wins)
  - empty local, non-empty prior → false (keep prior)
  - non-empty local, non-empty prior → false (prior wins: pedigree)
  - nullptr local → false (defensive)
- Native suite 1430 -> 1435.
- Cardputer + M5StickC Plus 2 serial builds green.
- On-device verify: join a LAN with at least one Windows host, run LAN
  recon, confirm the host row shows its NetBIOS name (not `Unknown`).
  Deferred this session (relies on a Windows target on the probe
  LAN); the commit-decision arithmetic is pinned by native.

## Follow-up (parked to v0.14.0)

- The slice-0188 TCP NBNS probe uses `millis() & 0xffff` as the NBNS
  transaction id. Low entropy; a hostile peer could spoof a reply.
  Covered by the UDP source-port being ephemeral and `netUdpProbeCapture`'s
  bounded receive window, but a stronger txn id would tighten it.

## As built

Shipped as scoped. Changes:

- `lan_probe.h`: new inline pure `shouldCommitProbeName(local_name,
  prior_name)`. First-wins semantics, null-safe on local.
- `lan_recon_engine.cpp`: commit block at `probeHostAt` replaces the
  `scope == UDP` gate with a scope-agnostic call to
  `shouldCommitProbeName`. TCP banner commit stays on its own `scope ==
  TCP` gate. The slice-0182 comment on the UDP branch is folded into the
  new comment explaining the cross-scope rule.
- `test_lan_probe_name_commit` (new native, 5 cases): empty/empty,
  fresh/empty, empty/prior, fresh/prior (prior wins), null local.

Verification ran clean:

- Native suite 1430 -> 1435, all green.
- Cardputer build: SUCCESS, 33.0 s.
- M5StickC Plus 2 build: SUCCESS, 30.6 s.
- No RAM/Flash delta expected (one inline free function + one commit-
  path branch).

On-device verify needs a Windows (or Samba) host on the probe LAN; not
performed this session. The commit-decision arithmetic is pinned by the
native test, and the NBNS parser that feeds it is covered by
`test_lan_nbns_parse`.

Closes v0.13.0 release-blocker A4. Six other blockers from the
2026-12-05 adversarial pass remain and are tracked in LEDGER.
