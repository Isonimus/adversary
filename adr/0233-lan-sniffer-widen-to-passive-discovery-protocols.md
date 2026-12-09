---
id: '0233'
title: "Widen LanSniffer rx callback to DHCP / mDNS / SSDP / NBNS / LLMNR via a static dispatch table"
type: architecture
status: accepted
date: 2026-12-09
supersedes: []
superseded_by: []
---

## Context

`LanSniffer` (slice-0186) owns the WiFi promiscuous rx callback for LAN recon. Today it
only accepts ARP replies: the rx callback inlines the LLC/SNAP + ARP-ethertype signature,
pushes a fixed `LanSniffArpEntry { reply_mac, reply_ip_be }` struct into a 64-entry SPSC
ring, and the worker drains the ring into the recon engine's host inventory.

LAN recon's ethos is **passive**: the device listens, it does not probe. Four other
passive protocols leak useful discovery data through broadcast/multicast traffic any
STA on the LAN already sees, and the current rx-callback shape intentionally throws
them away:

- **DHCP** (UDP 67/68): the DISCOVER/REQUEST client carries Option 12 (hostname),
  Option 55 (parameter request list, a coarse OS fingerprint), Option 60 (vendor class,
  often identifies an IoT device family), Option 61 (client identifier). The OFFER/ACK
  server frames identify the authoritative gateway.
- **mDNS** (UDP 5353): unsolicited `.local` announcements for hostnames and service
  types (`_airplay._tcp`, `_googlecast._tcp`, `_ssh._tcp`, `_printer._tcp`,
  `_workstation._tcp`). Complements slice-0183's active query path by catching
  announcements the device did not solicit.
- **SSDP** (UDP 1900): `NOTIFY * HTTP/1.1` broadcasts carry `USER-AGENT:` and `SERVER:`
  headers identifying device model and OS build.
- **NBNS** (UDP 137): Windows NetBIOS name registrations and refreshes carry the host's
  NetBIOS name and workgroup.
- **LLMNR** (UDP 5355): the modern Windows link-local resolution protocol. Same DNS-wire
  parser shape as NBNS; folding it in here is a few extra lines on the same handler
  slot, not a separate slice.

ADR-0022 keeps this bus-factor-1 internal; the dispatch widening is the natural way to
test the scaling shape the ARP-only plumbing was designed for.

## Decision

`LanSniffer` grows a **static dispatch table** in the rx callback. The callback does the
minimum work to classify the frame; a single SPSC ring of tagged variant entries is
drained by the worker, which runs the per-protocol parser off the ISR path.

### Dispatch shape

Rx-callback steps (all cheap, IRAM-safe, no heap, no blocking):

1. Confirm LLC/SNAP header (unchanged from slice-0186).
2. Read the ethertype.
3. For **0x0806 (ARP)**: existing path, tag `kArp`, enqueue.
4. For **0x0800 (IPv4)**: read the IPv4 header length, then the L4 protocol byte.
   For UDP, read src/dst ports. Match against a **statically-compiled port table**:

   | Dst port | Tag          | Parser (worker) |
   |----------|--------------|-----------------|
   | 67 or 68 | `kDhcp`      | DHCP options 12/55/60/61 + server IP |
   | 137      | `kNbns`      | NetBIOS name |
   | 1900     | `kSsdp`      | HTTP header grep for USER-AGENT / SERVER / LOCATION |
   | 5353     | `kMdns`      | DNS wire format: PTR / SRV / TXT records |
   | 5355     | `kLlmnr`     | DNS wire format (same parser as mDNS, different handler key) |

5. Anything unmatched: drop (count it in a diagnostic drop counter, same as the existing
   ring-overflow counter).

The dispatch table is `constexpr` — the compiler turns it into a tight switch on the port
byte. No registration machinery, no vtable, no heap. This is the static-not-dynamic
choice the ADR makes explicit: handler registration is speculative generality until a
consumer outside LAN recon wants to subscribe.

### Ring entry

The ring entry becomes a tagged union:

```cpp
enum class LanSniffKind : uint8_t { kArp, kDhcp, kMdns, kSsdp, kNbns, kLlmnr };

struct LanSniffEntry {
    LanSniffKind kind;
    uint8_t      sender_mac[6];      // always the L2 source
    uint16_t     payload_len;        // bytes of raw L4 payload copied below
    uint32_t     sender_ip_be;       // populated for ARP + DHCP (0 for the DNS-wire protocols,
                                     // which carry addressing in-payload)
    uint8_t      payload[kMaxPayload];
};
```

The callback copies up to `kMaxPayload` bytes of the L4 payload into the ring entry so
the worker has a self-contained copy and does not touch the WiFi buffer after the
callback returns. All parsing happens in the worker.

### Heap and contiguous-ask posture (per CLAUDE.md §5)

- `kMaxPayload` chosen by the 95th-percentile observed payload for the widest of the
  five protocols (SSDP NOTIFY is the largest, typically ~500 B; mDNS announces with many
  SRV records can reach ~800 B). Pick **512 B** as the ceiling: SSDP and mDNS are the
  two that might be truncated and both carry the identifying headers in the first bytes,
  so truncation loses TXT/metadata but keeps the hostname and service type. Measured in
  the slice; adjust once if the measurement says otherwise. A larger ceiling is a
  footprint cost at every ring slot.
- Ring: **32 entries × 528 B = ~17 KB**, allocated on the heap when the LAN recon
  engine is constructed (the sniffer is a member of `LanReconEngine`, which is itself
  owned by `std::unique_ptr` in the screen). So the §5 concern is the **contiguous
  ask at engine construction**, not static `.bss`: 17 KB must fit inside the
  post-WiFi-init ~43 KB contiguous ceiling. Both device builds confirm 0 B static
  delta against the slice-0231 baseline. Steady-state cost outside a LAN recon session
  is zero. Raising depth to 64 (~34 KB) is explicitly forbidden without a follow-up
  ADR: it would land on the ragged edge of the post-init ceiling, where field reports
  of allocation failure are plausible.
- Per-protocol parser state in the worker is bounded: host-inventory entries already
  have hostname/service/OS slots that these parsers fill. No new containers.
- ISR path remains zero-heap; the rx callback never touches `malloc`.

### ISR / concurrency rules

Unchanged from slice-0186: the callback is SPSC-producer only. One new rule: the
callback must not parse DNS wire or HTTP headers in-ISR — it copies raw bytes and
tags. This is the §3 Concurrency rule for ISR safety in CLAUDE.md, repeated here because
it is easy to accidentally parse "just one field" in the callback.

### What is intentionally out

- **Active probes** of any kind (M-SEARCH, ICMP, SYN, banner grab) — out of scope. Those
  cross the passive-ethos line and get their own ADR (see LEDGER entries added
  alongside this ADR).
- **IPv6** (DHCPv6, RA/RS, MLD): ledgered as a separate passive extension, since none
  of the current parsers have IPv6 code paths and the IPv6 flow would fork the dispatch
  table at the ethertype. Not now.
- **p0f-style TCP SYN fingerprint**: ledgered separately; needs a TCP-flag filter in the
  callback and a flash-resident fingerprint DB in the worker. Different enough that it
  deserves its own ADR.
- **TLS SNI capture**: ledgered separately. Same TCP path as p0f; share a slice with it
  when both are picked up.
- **LLDP / CDP**: ledgered separately. Rare on the consumer networks this firmware
  targets; defer until a tester asks.

### Dispatch-table vs parallel rings

Chosen: dispatch table + one ring. Considered and rejected:

- **Parallel per-protocol rings** (one ring per `kind`). Rejected: would duplicate the
  ring code five times, multiply the `.bss` cost, and add a fairness problem (which ring
  does the worker drain first under load?). The tagged variant is the shape the slice-0186
  ring was designed around.
- **Registration-based handler table** (handlers register themselves at module init,
  stored in a heap vector). Rejected: speculative generality (no consumer outside LAN
  recon wants in), and heap on the ISR edge. Reach for it on the third external consumer.

## Consequences

- `LanSniffer` grows a slightly wider public API: `pop()` returns a `LanSniffEntry`
  whose `kind` the worker switches on. The ARP path's semantics are unchanged (the
  worker sees `kind == kArp`, reads `sender_mac` + `sender_ip_be`, and feeds the engine
  as today).
- The LAN recon engine grows one worker handler per protocol, each folding findings into
  the existing host-inventory entry (hostname, services, OS hint, vendor).
- The ring entry is 512+ B instead of 12 B; `.bss` footprint goes from ~0.8 KB to ~17 KB
  at the recommended 32-slot depth, which is a measurable chunk of the post-WiFi-init
  contiguous budget. The slice records the measured delta against the LAN recon
  baseline.
- Field data shows what breaks: if the SSDP/mDNS 512 B ceiling truncates useful metadata
  in practice, the slice carries a note on raising `kMaxPayload` and measuring the
  impact. If the 32-slot ring overflows under beacon-dense LANs, the slice's drop
  counter surfaces that and the ring depth is raised.
- No change to the LAN recon UI; the new findings surface through the same host-detail
  screen with existing hostname/services/OS fields.
- Future passive extensions (p0f, TLS SNI, LLDP/CDP, IPv6) each add one more `kind` +
  handler and reuse the same ring. The dispatch-table shape is tested with 5 consumers
  in this ADR, not 2, so the scaling claim has some weight behind it.
