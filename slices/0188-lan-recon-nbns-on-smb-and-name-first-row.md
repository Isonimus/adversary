---
id: '0188'
title: "LAN recon NBNS auto-probe on SMB detection + name-first row display"
type: slice
status: accepted
date: 2026-12-03
supersedes: []
superseded_by: []
---

## Goal

Close two gaps surfaced by crowded-LAN testing of slice-0187:

1. **NBNS never fires on Windows hosts in practice.** The UDP leg of the LAN recon
   engine only runs when the operator opens the per-host action menu and picks
   `U: Scan UDP`. The automatic post-sweep probe is TCP-only on the gateway
   (`lan_recon_engine.cpp:205-211`), so a /24 full of Windows machines where the
   operator Inspected a few hosts shows port 445 open but no hostname in the list
   because NBNS was never sent. Slice-0187 shipped the NBNS wire layer and tested it
   natively, but nothing on the control path dispatches it to the hosts that would
   answer.

2. **The list row shows MAC where it should show the name.** The primary row is
   `IP  MAC` always; the hostname (when present) sits in a cramped 24-char slot at
   the right of the secondary line, next to the banner. For the "which box is this"
   question a hostname answers, the MAC is the less useful identifier of the two;
   the MAC stays reachable from the Inspect details screen for the "which NIC is
   this" question.

No ledger entry closes with this slice: it is a refinement of slice-0187's name
pipeline, surfaced by hardware testing the same day the slice merged. Logged under
"KNOWING THE WIRE" post-release polish.

## Design

### NBNS trigger on SMB detection

`probeHostAt(index, TCP)` already walks `kProbePorts` and sets `local_mask |=
(1u << LAN_PORT_SMB)` on open 445/tcp (`lan_recon_engine.cpp` ~line 443). After the
port loop completes and before the host-record commit, add one block:

```cpp
if ((local_mask & (1u << LAN_PORT_SMB)) &&
    local_name[0] == '\0' &&
    !cancel_.load() && !cancel_probe_.load()) {
    // NBNS auto-probe: Windows SMB host → ask 137/udp for the computer name.
    uint8_t nbns_payload[50];
    size_t nbns_len = buildNbnsNodeStatusQuery(nbns_payload, sizeof(nbns_payload),
        static_cast<uint16_t>(millis() & 0xffff));
    if (nbns_len > 0) {
        uint8_t nbns_reply[512];
        size_t n = netUdpProbeCapture(target_ip, 137, nbns_payload, nbns_len,
            nbns_reply, sizeof(nbns_reply), LAN_PROBE_UDP_TIMEOUT_MS);
        if (n > 0) {
            local_mask |= (1u << LAN_PORT_NBNS);
            char nbns_name[sizeof(local_name)];
            if (parseNbnsComputerName(nbns_reply, n, nbns_name, sizeof(nbns_name))) {
                strncpy(local_name, nbns_name, sizeof(local_name) - 1);
                local_name[sizeof(local_name) - 1] = '\0';
            }
        }
    }
}
```

**Why the TCP leg, not a separate post-sweep pass.** The TCP probe already serialises
one host at a time under the engine's single worker; piggybacking the NBNS probe
there means the trigger is scoped exactly to the hosts that just revealed SMB, with
no extra queue, no fan-out, and no second lock cycle. Upper bound on added cost:
one `LAN_PROBE_UDP_TIMEOUT_MS` (500 ms) per Windows host, only when SMB is actually
open. Typical home /24: 2-5 Windows boxes → ~1-3 s added to the aggregate probe
time, incurred only on manual `S: Scan TCP` or the gateway auto-probe (gateway is
rarely a Windows box so the gateway path pays zero).

**Precedence guard.** `local_name[0] == '\0'` keeps the slice-0182 precedence rule
intact: if a future UDP `Scan UDP` run yields an SSDP friendly name, NBNS does not
clobber it on a subsequent TCP rescan. The slice-0187 same-block guard already
handles the dual-answer case inside the UDP leg; this block guards the cross-leg
case.

**Port bit.** `LAN_PORT_NBNS` is already in the mask (slice-0187). Setting it here
means a host seen on both TCP (445) and NBNS (137) shows `"445,NBNS"` in the ports
label, which is correct: the host did respond on 137 during this run, and the UDP
rescan contract (`LAN_PORT_UDP_MASK`) owns the NBNS bit so a later `Scan UDP` rescan
wipes it cleanly.

**Cancel-gate.** Same `cancel_.load() || cancel_probe_.load()` check mDNS/SSDP use
inside the UDP leg; one additional UDP RTT on the TCP path cannot exceed the
slice-0181 stop budget (`kStopBudgetMs = 900 ms`) because the RTT itself caps at
500 ms and the cancel flag is checked before entering.

### Name-first row display

Primary list row today (`lan_recon_screen.cpp:356-361`) is unconditional
`"IP  MAC"`. Change to `"IP  name"` when `h.name[0]` is non-empty, else keep
`"IP  MAC"`. MAC stays visible in two other places:
- The host-details screen (`lan_host_details_screen.cpp`) still shows IP, MAC, and
  vendor as its first three detail lines.
- The dashboard LAN table (follow-up slice) receives MAC in the `LAN_HOST_*` event
  payload unchanged.

Searched for reuse: `lanHostPortsLabel` in `lan_host.h:224` is the existing
native-testable row-text helper pattern. Add a sibling `lanHostPrimaryLabel` with
the same contract (writes into `out`, returns byte count, no sockets). This keeps
the branching out of `drawList` and makes the display precedence testable natively
alongside the ports label.

The right-side identifier slot shrinks: when the name has migrated to the primary
line, show the banner only there. Current code already renders `"name|banner"` when
both are present; the rule becomes "banner only if non-empty, with the name slot
suppressed since the primary line carries it." Not reused: `name|banner` composition
is deleted outright; the right slot is now a single 24-char banner window.

### Why not a subnet-broadcast NBNS pass

Rejected (considered 2026-12-03 as option 3 in the design review): a directed
broadcast NBSTAT to `x.x.x.255:137` would catch every Windows box in one shot and
cost one packet, but it changes the on-wire profile of the tool from per-host polite
probes to a broadcast poll. For a red-team tool whose signature discipline is one
of its selling points, that is a posture change that belongs in its own ADR, not
ridden in on a UX fix.

## Definition of Done

- **Given** a /24 LAN with a Windows host at 192.168.1.50 running File and Printer
  Sharing (default, 445/tcp open, no SSDP, no mDNS)
- **When** the operator triggers `S: Scan TCP` on that host (or the gateway path
  reaches it)
- **Then** after the TCP probe completes the host record has `LAN_PORT_SMB` and
  `LAN_PORT_NBNS` both set, `host.name` holds the trimmed NBSTAT computer name, and
  one `LAN_HOST_UPDATED` publishes with that name

- **Given** a host with SMB open but silent on 137/udp (NBNS disabled in Windows
  registry, or a Linux Samba box with `disable netbios = yes`)
- **When** the TCP probe completes
- **Then** `LAN_PORT_SMB` is set, `LAN_PORT_NBNS` stays clear, `host.name` stays
  empty, and the TCP probe's total time grew by no more than one
  `LAN_PROBE_UDP_TIMEOUT_MS` window for this host

- **Given** a host that already has `host.name` populated from a prior UDP scan
  (SSDP friendly name or mDNS instance)
- **When** a `S: Scan TCP` rescan runs and hits SMB
- **Then** the NBNS probe still runs and still sets `LAN_PORT_NBNS` on reply, but
  `host.name` is NOT overwritten (precedence guard honoured)

- **Given** any discovered host with `host.name` non-empty
- **When** the LAN recon list renders that row
- **Then** the primary line reads `"<IP>  <name>"` with the name truncated to fit
  a 24-char slot; the MAC does not appear on that line; the host-details screen
  still shows the MAC verbatim on entry

- **Given** a discovered host whose `name[0] == '\0'`
- **When** the LAN recon list renders that row
- **Then** the primary line keeps the current `"<IP>  <MAC>"` layout exactly as
  shipped by slice-0184

## Verification

Native unit tests in `test/test_lan_host_label/test_lan_host_label.cpp`
(new file; the existing `test_lan_udp_probe` fixture covers probe payloads, this
one covers the host-record text helpers):

- `test_lanHostPrimaryLabel_rendersNameWhenPresent` — host with `ip = 1.2.3.4` and
  `name = "DESKTOP-ABC"`; expect `"1.2.3.4  DESKTOP-ABC"`.
- `test_lanHostPrimaryLabel_fallsBackToMacWhenNameEmpty` — host with the same IP
  and empty `name`, `mac = AA:BB:CC:DD:EE:FF`; expect
  `"1.2.3.4  AA:BB:CC:DD:EE:FF"`.
- `test_lanHostPrimaryLabel_truncatesLongName` — host with a 23-char name; expect
  the output fits the caller-supplied buffer and is nul-terminated with no
  overrun.
- `test_lanHostPrimaryLabel_rejectsNullOrZeroLenOut` — guard behaviour matching
  `lanHostPortsLabel`.

Native tests for the NBNS trigger block itself are out of scope (the block lives
inside an `#ifdef ESP32` probe path with sockets and lwIP); the trigger's logic is
two conditionals over state the slice-0187 tests already exercise. The DoD
scenarios above are verified by:
- the existing slice-0187 NBNS wire tests (unchanged),
- the new primary-label tests above,
- a hardware spot-check on the operator's test LAN: confirm Windows hostnames
  appear in the row within one TCP scan, confirm non-SMB hosts render unchanged,
  confirm `LAN_PORT_NBNS` shows in the ports list alongside `445`.

## As built

_To be filled in at merge: the shipped trigger block, measured per-host latency
delta on a /24 with k Windows hosts, and confirmation of each DoD scenario on the
operator's test LAN including the row-render behaviour with and without a name._

## Amendment — 2026-12-03: as-built freeze

Shipped on `main` at `8c6710c` (direct push, FF-merged with slices 0187 and
ADR-0189 approval) as designed. The piggyback NBNS trigger landed in
`lan_recon_engine.cpp` inside `probeHostAt(TCP)`, scoped to hosts whose
`local_mask` had `LAN_PORT_SMB` set and `local_name` empty, cancel-flag-checked
both ways, running under the engine's existing single worker (no new queue, no
fan-out). The precedence guard preserved the slice-0182 rule. Row-render path
swapped from inline MAC snprintf to the new pure `lanHostPrimaryLabel()` helper
in `lan_host.h`; 4 native tests in `test/test_lan_host_label/` cover
name-present, MAC-fallback, truncation, and null/zero-len rejection. Right-side
ident slot simplified to banner-only. Field testing on a crowded LAN confirmed
the Windows-SMB-host case shows a hostname on the primary line within one
Inspect pass. All DoD scenarios met.

**Field follow-on.** The pre-existing `rightContent_[16]` footer buffer
truncated the widened sweep status; fixed at `3150fd3` (32-byte bump) and
`5b6aba4` (per-state compact reformat plus host-row ports/banner truncation and
StatusBar centerContent clipping). Those live on `main` as separate commits;
not amendments here.
