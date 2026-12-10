---
id: '0243'
title: "LAN recon attribution hygiene (v0.13.2 bundle)"
type: slice
status: accepted
date: 2026-12-10
supersedes: []
superseded_by: []
---

## Goal

Three small LAN-recon fixes bundled for the v0.13.2 point release. Two are
attribution bugs where a sniffed frame can seed the wrong host row; one is a
log-only counter reset. Draining the remaining LAN-recon `[bug]` queue before
cutting v0.13.2 keeps v0.14.0 (SessionRecorder) opening on a clean floor.

The three fixes (ledger lines deleted in this slice):

1. **Rogue DHCP server-id can hijack `gateway_ip_`** (LEDGER `[bug]`).
   `ingestDispatched` promotes any sniffed DHCP Server Identifier (Option 54)
   to `gateway_ip_` whenever ours is still 0. A hostile OFFER from any rogue
   DHCP server on the segment seeds the wrong gateway, and `ingestArpReply`
   then sets `LAN_HOST_FLAG_GATEWAY` on the matching row. Low-probability,
   high-impact when it fires (hostile AP, DHCP snooping bypass). Fix: gate the
   sniffed-DHCP gateway promotion on `message_type == ACK` AND the DHCP yiaddr
   matches our own station IP, so a stray OFFER cannot poison us.

2. **Non-DHCP passive frame with `sender_ip == 0` still hits the
   gateway-BSSID trap** (LEDGER `[bug]`). The slice-0236 round-2 hotfix closed
   the DHCP DISCOVER/REQUEST path by binding on CHADDR when
   `has_chaddr && !has_yiaddr`, but mDNS/SSDP/NBNS/LLMNR arriving with
   `sender_ip == 0` still falls into the `upsertArp(entry.sender_mac, 0)`
   fallback, and on a bridged wired frame `entry.sender_mac` is the gateway
   BSSID. Fix: when `sender_ip == 0` and the sniffer-frame sender MAC equals
   our connected-AP BSSID, refuse to ingest the attribution (no reliable
   origin). Explicitly carried over from slice-0242's out-of-scope note.

3. **`LanSniffer::pushed_` counter not reset in `start()`** (LEDGER `[bug]`).
   On engine restart the `sweep done:` log reports cumulative `pushed` across
   sessions. Cosmetic (log only, no correctness implication). Fix:
   `pushed_.store(0)` in `start()` alongside the existing `dropped_` / `head_`
   / `tail_` resets.

## Definition of Done

- **Given** the engine is running with `gateway_ip_ == 0` (STA join seen but
  DHCP not yet complete)
- **When** a sniffed DHCP OFFER from a rogue server arrives on the segment
  carrying `Option 54 = <rogue IP>` and either `message_type != ACK` or
  `yiaddr != station IP`
- **Then** `gateway_ip_` stays 0 and no host row is tagged
  `LAN_HOST_FLAG_GATEWAY` from that frame

- **Given** the engine is running and associated to an AP whose BSSID is `B`
- **When** a passive mDNS/SSDP/NBNS/LLMNR frame arrives with `sender_ip == 0`
  and `entry.sender_mac == B` (bridged wired-host case)
- **Then** the frame is not ingested as an ARP row (`upsertArp(B, 0)` is not
  called) and no host row is created from it

- **Given** the engine has been started, run, and stopped once with some
  frames pushed
- **When** `start()` is called again
- **Then** `pushed_.load() == 0` at the top of the new session (matches the
  `dropped_` reset behaviour already in place)

## Design

Three local, additive edits. No new helpers, no module boundaries crossed.

**Fix 1 — rogue DHCP server-id.** Tighten the gateway-promotion branch inside
`ingestDispatched`'s DHCP handling. The authoritative gateway is already
captured on the STA join path (`WiFi.gatewayIP()` on `WL_CONNECTED`), so the
sniffed path is a best-effort pre-DHCP shortcut. Guard it on
`parsed.dhcp.message_type == DHCP_MSGTYPE_ACK` AND
`parsed.dhcp.yiaddr == station_ip_`: ACK is the only DHCP step that promises
the Server Identifier belongs to the server our station just bound to. A
rogue OFFER fails both predicates.

**Fix 2 — sender_ip==0 gateway-BSSID trap.** One additional `if` in
`ingestDispatched`'s ARP fallback: before `upsertArp(entry.sender_mac, 0)`,
refuse when `sender_ip == 0 && entry.sender_mac == bssid_`. Falls into the
same shape as the slice-0236 round-2 CHADDR guard; this just extends it to
the non-DHCP passive protocols. `bssid_` is already cached on the
WL_CONNECTED edge.

**Fix 3 — pushed_ counter reset.** One line in `LanSniffer::start()`:
`pushed_.store(0);` immediately after the existing `dropped_.store(0);`.

**Heap / fragmentation (CLAUDE.md §5).** Zero new allocations. Three in-place
branch guards and one `.store(0)`. No change to `LanHost`, `LanSniffEntry`,
or any ring size. Post-WiFi-init ceiling (~43 KB contiguous) irrelevant.

**Considered existing code.** The 2 engine-side fixes sit inside
`ingestDispatched`'s existing DHCP + ARP-fallback branches, reusing
`parsed.dhcp` fields and the cached `bssid_` / `station_ip_` — no new
predicate needs to be lifted. The counter reset follows the exact pattern of
the surrounding `dropped_` / `head_` / `tail_` resets.

## Verification

- `test/test_lan_sniffer_parsers/test_lan_sniffer_parsers.cpp` — parser-level
  tests are not applicable here (both engine fixes live past the parser in
  `lan_recon_engine.cpp`, and the `pushed_` reset is in `lan_sniffer.cpp`).
  The two engine behaviours sit behind the ESP-IDF WiFi state + sniffer
  trampoline, so like slice-0242's `__MSBROWSE__` and `looksLikeHexInstanceId`
  entries, they are covered by code review + hardware smoke test rather than
  unit test, per this slice's explicit fallback clause.
- Hardware smoke test (Cardputer ADV): on a live LAN, the engine must still
  populate the gateway row from the authoritative STA-join path, mDNS/SSDP
  hosts behind a wired bridge must not collapse onto the gateway row, and the
  `sweep done:` serial log must show `pushed` restarting from 0 across
  engine start/stop/start cycles.
- Full native suite (`pio test -e native`) must stay green (no regression in
  the 1535 slice-0242 tests).

## As built

Shipped as designed. Three local edits:

- **Fix 1 (rogue DHCP server-id).** `lan_recon_engine.cpp` gate on
  `r.has_server_ip && r.message_type == 5 (ACK) && r.has_yiaddr &&
  r.yiaddr_be == self_ip_`. A rogue OFFER or an ACK for someone else now
  fails both predicates and does not seed `gateway_ip_`. Named constant
  `kDhcpMsgtypeAck` in the scope (CLAUDE.md §3 no-magic-values).

- **Fix 2 (sender_ip==0 gateway-BSSID trap).** Cached the connected-AP BSSID
  on `start()` via `esp_wifi_sta_get_ap_info` into a new `ap_bssid_[6]`
  engine field. The ARP-fallback branch (`else` at the bottom of the
  per-kind dispatch commit scope) now refuses ingestion when
  `sender_ip == 0` AND `sender_mac == ap_bssid_` AND the BSSID is known.
  Legitimate non-bridged traffic with `sender_ip == 0` (link-local
  first-announce from a direct wireless peer) still commits because its
  sender_mac is not the gateway BSSID.

- **Fix 3 (`pushed_` counter reset).** Both `start()` overloads in
  `lan_sniffer.cpp` now `pushed_.store(0)` alongside the existing
  `dropped_`/`head_`/`tail_` resets.

Build: Cardputer flash clean (RAM unchanged at 70896 B / 21.6%, Flash
+256 B at 2656559 B / 79.5%); native suite 1535/1535 green; smoke-tested on
hardware against the live LAN (2026-12-10). No unit tests added: both
engine fixes sit past the parser and behind the ESP-IDF WiFi state +
sniffer trampoline; same code-review + hardware-verification fallback as
slice-0242's `__MSBROWSE__` and `looksLikeHexInstanceId` entries.
