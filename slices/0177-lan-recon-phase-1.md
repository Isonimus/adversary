---
id: '0177'
title: "LAN recon Phase 1: STA-join, L2 probes, scanner-list UI"
type: slice
status: accepted
date: 2026-11-30
supersedes: []
superseded_by: []
---

## Goal

Open the v0.13.0 "KNOWING THE WIRE" LAN family with the first station-side feature:
join a selected WiFi network (open or WPA2-PSK) and enumerate what else lives on
the /24, read-only. Ships the two contracts [[0176-lan-recon-phase-1]] locks:
the `lan_recon` engine under `src/modules/network/lan_recon/` and the SSID-keyed
whitelist on SD. The LAN screen composes the existing shared UI primitives
(`ListScrollModel`, `ScrollableList`, `ActionMenu`, `FooterHints`) the same way
the WiFi and BLE scanner screens already do: a super-component wrapper was
considered and rejected (composition already at the right altitude). Closes the
ledger's `[feature] LAN recon Phase 1`.

## Definition of Done

- **Given** an operator on the WiFi scanner with a known-good open or WPA2-PSK
  AP highlighted
- **When** they open the action menu and pick "LAN recon"
- **Then** the device associates to that AP, switches to the new LAN scanner
  screen, and begins populating the host table from ARP responses on the /24;
  within ~3 seconds on a quiet LAN at least the gateway appears, and the screen
  shows a "scanning..." footer until the sweep completes

- **Given** the LAN scanner screen with at least one discovered host
- **When** the operator selects a host and opens its action menu
- **Then** the four Phase 1 actions appear in this order: Inspect details, Open in
  dashboard, Add to whitelist, Remove from session; no destructive action is
  shown; "Add to whitelist" writes `/adversary/lan/whitelist/<ssid>.json` with the
  host's MAC, IP at entry time, and timestamp, and the row shows a whitelist
  badge on return

- **Given** the operator presses ESC while a probe sweep is running
- **When** the screen handles the cancel
- **Then** the probe task drains to the next yield point within one second, the
  task is stopped, the host table is retained in memory, and the association is
  released by the screen on exit (`WifiManager::disconnect()` called once)

## Design

See [[0176-lan-recon-phase-1]] for the full architecture record; this section
only records how the slice executes the decision.

**Reuse inspection.**
- *Reused:* `WifiManager::connect(ssid, psk)` (existing STA join path, same one
  `SavedNetworks` auto-connect uses); `EventBus` singleton for the two new event
  types; `SDManager` for whitelist JSON; the shared UI primitives
  `ListScrollModel`, `ScrollableList`, `ActionMenu`, `FooterHints` (composed
  directly by the LAN screen, same as the two existing scanner screens).
- *Considered and not reused:* lwIP MAC-table scraping (only sees hosts we have
  already spoken to; ARP sweep is the honest primitive); building raw frames in
  the radio TX path (would require leaving STA mode, defeats the point); a
  cross-screen always-on LAN watcher (radio time budget collides with scanner
  and attack screens); a `ScannerListScreen` super-component wrapping the four
  primitives (indirection without clarity; the primitives are already at the
  right altitude and each screen's sort/status/popup specifics would not
  factor in).

**Probe task layout.** Dedicated FreeRTOS task, 4 KB stack, priority one below
the UI task. Work queue: ARP sweep of the /24 (one pass, bounded ~2 s on quiet
LAN) then drain per-host TCP/HTTP probes one at a time with `vTaskDelay(10)`
between. Cancellable through a shared `std::atomic<bool> cancel_` the screen
flips on ESC.

**L2 path.** `esp_vfs_l2tap_fd` opened with `ETHERTYPE_ARP`; frames sent with
`write()`, replies read with `read()`; the radio's WPA2 cipher handles the
encryption transparently. No touching `esp_wifi_80211_tx` here; this is the
encrypted data plane.

**Whitelist file shape.** One JSON file per SSID at
`/adversary/lan/whitelist/<sanitized-ssid>.json`, object `{ "ssid": "...",
"entries": [ { "mac": "aa:bb:cc:dd:ee:ff", "ip_at_entry": "192.168.1.1",
"note": "", "added_at": "2026-11-30T12:34:56Z" } ] }`. SSID is the key; MAC is
the identity; IP is advisory only. Plumbed-and-empty is acceptable in Phase 1:
Phase 2/3 are the first readers, so Phase 1 just has to write the shape
correctly.

**Row struct, RAM-pinned.**
```cpp
struct LanHost {
    uint32_t ip;              // 4
    uint8_t  mac[6];           // 6
    char     vendor_tag[12];   // 12
    uint32_t first_seen_ms;    // 4
    uint32_t last_seen_ms;     // 4
    uint32_t ports_mask;       // 4   bit per probed port
    char     banner[48];       // 48
    uint8_t  flags;            // 1   whitelist, gateway, self, etc.
    uint8_t  _pad[3];          // 3
};
static_assert(sizeof(LanHost) == 88, "LanHost size pinned for /24 RAM budget");
```
254 × 88 B = **22.4 KB** worst case; under the 24 KB envelope stated in the ADR.

**Events.**
- `LAN_HOST_DISCOVERED` — first time a MAC appears on the current SSID.
- `LAN_HOST_UPDATED` — subsequent probe added a port or banner.
Both carry `{ ssid[33], mac[6], ip, ports_mask, banner[48] }` in
`event_data.h`'s new `lan_host` union member.

**Phase-2/3 non-scope.** No responder tricks, no ARP poisoning, no routing/NAT.
The action menu is the contract surface; adding destructive items later is a
menu-grammar change behind an explicit arm, not a schema break.

## Verification

Native unit tests (Unity, `pio test -e native`):

- `test_lan_recon_host_table.cpp` — adding a host sets first-seen and last-seen;
  re-adding with the same MAC updates last-seen only; `LanHost` size assertion
  holds.
- `test_lan_recon_port_mask.cpp` — probe-result merging ORs the port bit, does
  not clobber existing bits; banner is overwritten by the latest probe (small
  field, last-writer-wins is fine).
- `test_lan_recon_whitelist.cpp` — write-then-read round-trip of the whitelist
  JSON; SSID sanitizer rejects `/` and `..`; MAC lookup is case-insensitive;
  missing file reads as empty, not as an error.
- `test_lan_recon_arp_frame.cpp` — ARP request builder produces a frame whose
  bytes match a captured reference frame for a representative `(src_mac, src_ip,
  target_ip)`.
On-device verification (recorded in As built at merge):
- Join open AP: host table populates within 3 s on a quiet /24 with gateway +
  one other host.
- Join WPA2-PSK AP: same.
- Join enterprise AP: screen shows the "not supported" error and does not
  associate.
- Client-isolated AP: screen shows "0 hosts discovered" honestly after a full
  sweep.
- ESC during sweep: task stops within 1 s; association released on exit.
- Whitelist round-trip on SD: entry written, visible, reloads on re-entry.
Gates: `pio test -e native` green, `pio run -e cardputer -j 2` green,
`pio run -e m5stick -j 2` green (serially), `node scripts/lint-docs.mjs` green,
`node scripts/build-index.mjs` run.

## As built

*(Filled in at merge.)*
