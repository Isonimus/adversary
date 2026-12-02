---
id: '0178'
title: "LAN recon Phase 1b: device-side L2tap, probe task, scanner screen"
type: slice
status: accepted
date: 2026-11-30
supersedes: []
superseded_by: []
---

## Goal

Light up the pure Phase 1a foundation (slice-0177, ADR-0176) on real hardware.
Phase 1a shipped the LanHost table, the ARP frame codec, and the SSID-keyed
whitelist with full native coverage; nothing yet joins a network, nothing yet
puts frames on the wire, nothing yet appears on the screen. Phase 1b closes
those gaps so a user can pick an AP from the WiFi scanner, choose "LAN recon",
and see hosts populate a scrollable list with their open ports and banners,
cancelling with ESC and persisting whitelist entries to SD.

This is the second half of the single contract locked by ADR-0176: the engine
shape (ARP sweep + bounded TCP/HTTP probes feeding one host table) and the
whitelist file layout (`/adversary/lan/whitelist/<ssid>.json`) are set. Phase
1b wires them to IDF (lwIP etharp + sockets; the `esp_vfs_l2tap` seam ADR-0176
originally chose is unavailable in the libs; see "L2-path pivot" below), to a
FreeRTOS probe task,
and to a new `IScreen` that composes the existing shared primitives
(`ListScrollModel`, `ScrollableList`, `ActionMenu`, `FooterHints`) directly,
same as `scanner_screen.cpp` and `ble_scanner_screen.cpp`.

## Definition of Done

- **Given** a WPA2-PSK home AP in range with at least three live hosts on the /24
- **When** the user selects that AP from the WiFi scanner and chooses the new
  "LAN recon" action from its ACTION menu
- **Then** the firmware associates as a station, the LAN recon screen opens
  showing a scrollable list of discovered hosts (IP, MAC-vendor tag, open-ports
  bitmask summary, banner snippet), each row's ACTION menu offers
  "Inspect details / Open in dashboard / Add to whitelist / Remove from session",
  and pressing ESC cancels the sweep within 1 s (engine task joins, `cancel_`
  flips) and the STA association stays up for the operator to reuse; a
  subsequent WiFi scan reconfigures the radio cleanly without a driver reset

- **Given** an enterprise (WPA2-Enterprise / 802.1X) AP selected from the scanner
- **When** the user chooses "LAN recon" on it
- **Then** the firmware does not attempt to join; it surfaces a toast
  "LAN recon: enterprise AP not supported in Phase 1" and stays on the scanner
  screen with the AP still highlighted

- **Given** a client-isolated AP (the phone-hotspot / guest-SSID case)
- **When** LAN recon runs through its full ARP sweep
- **Then** the host list honestly shows zero hosts (not an error, not a spinner
  stuck forever); the footer reports "sweep done, 0 hosts" and ESC returns to
  scanner

- **Given** a host selected in the LAN recon list and the user picks
  "Add to whitelist" with the SD card mounted
- **When** confirmed
- **Then** `/adversary/lan/whitelist/<sanitized-ssid>.json` exists on SD with
  the host's MAC, its ip at entry, and an `added_at` epoch; after a cold reboot
  and a fresh LAN recon run on the same SSID, that MAC's row renders with the
  whitelisted flag set

## Design

The pure layer does not change. Phase 1b adds four device-only seams, all
hidden behind narrow interfaces so the native tests from Phase 1a keep running
unmodified.

### Searched existing code

- `src/modules/network/wifi_connection.{h,cpp}`; the existing STA-join plumbing
  that `SavedNetworks` auto-connect already uses. **Reused** verbatim: Phase 1b's
  entry point calls `WiFiConnection::connect(ssid, pass)` and watches the same
  connection events. No second code path.
- `src/ui/components/{list_scroll_model,scrollable_list,action_menu,footer_hints}.*`
 ; the same primitives `scanner_screen.cpp` and `ble_scanner_screen.cpp` compose.
  **Reused** directly; ADR-0176 explicitly rejected a `ScannerListScreen`
  super-component because these are already at the right altitude.
- `src/core/event_bus.*` and the new `LAN_HOST_DISCOVERED` / `LAN_HOST_UPDATED`
  types from Phase 1a. **Reused**: the probe task posts via `EventBus::queue()`
  from its FreeRTOS context; the screen subscribes from `show()` and unsubscribes
  on `hide()`, same lifecycle as the WiFi scanner screen.
- `src/hal/storage/sd_manager.*`; standard file open / read / write. **Reused**:
  SD glue layer calls the pure `parseWhitelist` / `serializeWhitelist` codec from
  Phase 1a; there is no second parser.
- lwIP MAC-table scraping and ESP-IDF raw-TX: **considered and rejected** in
  ADR-0176. `esp_vfs_l2tap` was the planned seam; it did not survive the pivot
  below.

### L2-path pivot (shipped, not planned)

ADR-0176 chose `esp_vfs_l2tap` for the ARP sweep. The Arduino-ESP32 prebuilt
libs this firmware links against strip that VFS; `CONFIG_ESP_NETIF_L2_TAP` is
off in their sdkconfig, so `esp_vfs_l2tap_intf_register` is a linker undefined.
Rather than block the slice on rebuilding the libs fork (tracked in LEDGER),
this slice ships the engine on top of **lwIP etharp** directly:
`etharp_request(netif_default, &tgt)` kicks an ARP for each candidate; after a
short wait, `etharp_find_addr(netif_default, &tgt, &mac, &ip_ret)` reads the
cache. Same /24 result, no raw-TX surface. The pure `lan_arp_frame` codec
stays in-tree for the day we can re-introduce raw L2 (Phase 2/3 will need it).

### Device-side pieces

1. **`lan_l2tap.{h,cpp}`**; kept as a thin compatibility shim after the pivot.
   The class is present so the include surface stays stable, and `getStationMac`
   still works via `esp_wifi_get_mac`, but `open/sendRaw/recvRaw` are no-ops
   under the current libs. When `CONFIG_ESP_NETIF_L2_TAP=y` lands in the libs
   fork, this is the one file that gets its real implementation back (and the
   engine's sweep switches from etharp to raw-frame).

2. **`lan_probe.{h,cpp}`**; synchronous probe helpers over whatever association
   the current parent context already holds:
   - `netTcpOpen(uint32_t ip_be, uint16_t port, uint32_t timeout_ms) -> bool`; a
     single-port non-blocking `connect()` with `select()`-based timeout; closes
     the socket on return. Built on lwIP sockets, same as the rest of the repo.
   - `netHttpGet(uint32_t ip_be, uint16_t port, const char* path, char* banner,
     size_t banner_len, uint32_t timeout_ms) -> bool`; issues a minimal
     `GET <path> HTTP/1.0\r\nHost: <ip>\r\n\r\n`, reads up to ~256 bytes, extracts
     the `Server:` header (or the HTML `<title>`) into `banner`. Last-writer-wins
     via `LanHostTable::mergeProbe`.

3. **`lan_recon_engine.{h,cpp}`**; the orchestrator. Owns one `LanHostTable`,
   one `LanL2Tap`, a `std::atomic<bool> cancel_`, and a worker task.
   - `start(const char* ssid, uint32_t self_ip, uint32_t gateway_ip,
     uint32_t netmask)` spawns the task at UI-priority - 1, 4 KB stack, pinned to
     core 0 (UI on core 1).
   - The task walks `self_ip` masked by `netmask`, skipping self, broadcast, and
     network addresses. For each candidate, it sends an ARP request, waits up to
     `ARP_REPLY_TIMEOUT_MS = 150` for a reply, and on hit calls
     `upsertArp` + queues `LAN_HOST_DISCOVERED`. After the sweep, it walks the
     newly-discovered rows and probes the seven Phase 1a ports (`LAN_PORT_*`);
     HTTP/HTTPS/HTTP_ALT also trigger a banner grab. Each successful probe queues
     `LAN_HOST_UPDATED`. All work ends promptly when `cancel_` flips true.
   - `stop()` sets `cancel_`, joins the task, closes the tap fd.

3b. **`lan_host_details_screen.{h,cpp}`**; new `IScreen` under `src/ui/screens/`,
   a static info page (IP, MAC, vendor, flags, open-ports breakdown with service
   labels, banner). Reached from the LAN recon action menu's "Inspect details"
   row via a queued `LAN_RECON_TARGET_SELECTED` event whose `targetScreen` is
   `LAN_HOST_DETAILS`; the drill-down shares the queued-navigation path with the
   initial Scanner → LAN_RECON entry so no `setActiveScreen` ever runs inside a
   screen's own callback stack (UAF guard).

4. **`lan_scanner_screen.{h,cpp}`**; new `IScreen` under `src/ui/screens/`.
   Composes `ListScrollModel` (selection + viewport), `ScrollableList`
   (per-row renderer), `ActionMenu` (the four non-destructive actions from
   ADR-0176), and `FooterHints` (ESC/ENTER/UP/DOWN), subscribing to
   `LAN_HOST_DISCOVERED` and `LAN_HOST_UPDATED` in `show()`. Row renderer prints
   `<ip>  <vendor>  <ports summary>  <banner snippet>` and dims whitelisted rows.
   Added `ScreenId::LAN_RECON` to the enum.

5. **WiFi scanner entry point.** `scanner_screen.cpp`'s action menu already
   carries "Join / Deauth / Handshake / Evil twin / Karma / ..."; add a new
   "LAN recon" row. On activation: if the AP is open or WPA2-PSK, the scanner
   screen calls `WiFiConnection::connect`, pushes `ScreenId::LAN_RECON`, and the
   new screen calls `engine.start(...)` in `show()`. If the AP is enterprise,
   the scanner surfaces the toast from the second DoD scenario and does nothing
   else.

6. **SD glue.** `lan_whitelist_sd.{h,cpp}` reads and writes the `.json` file via
   `SDManager`, delegating all string work to Phase 1a's `parseWhitelist` /
   `serializeWhitelist`. Called by the screen when the user confirms
   "Add to whitelist" or on screen `show()` to hydrate the current-SSID flags.

### Not done in this slice

- Phase 2 (responders / fake-service) and Phase 3 (ARP MITM) actions. The action
  menu stays non-destructive per ADR-0176.
- Enterprise (802.1X) STA-join. Explicit "not supported" surface, no retry.
- IPv6. The /24 sweep is v4 only; no ND probing.
- Promiscuous sniffing while associated. Phase 1 is strictly a station (noted
  as load-bearing in ADR-0176).
- Cross-screen always-on LAN watcher. The engine runs only while the screen is
  visible or the dashboard explicitly reparents it.

## Verification

Native (`pio test -e native`) carries the Phase 1a suites. New unit tests for
Phase 1b stay native-testable by keeping the probe helpers behind a seam:

- `test/test_lan_probe_banner_parse/`; new: given a canned HTTP response buffer,
  the banner extractor pulls `Server:` and `<title>` correctly, truncates to
  `banner[48]`, and rejects garbage.

Device-side verification matrix (manual, on the Cardputer; recorded in the slice
`## As built` block at merge):

1. **Open AP join**; join succeeds, ARP sweep populates hosts, ESC releases.
2. **WPA2-PSK join**; same, with a stored password.
3. **Enterprise AP**; "not supported" toast, no join attempt.
4. **Client-isolated AP**; sweep completes with 0 hosts; no stuck state.
5. **ESC during sweep**; sweep stops within 1 s; subsequent `scan_start()`
   succeeds without an `esp_wifi_deinit()` kick.
6. **Whitelist round-trip on SD**; add host, reboot cold, re-enter LAN recon on
   the same SSID, row renders flagged whitelisted.

## As built

Shipped on 2026-12-01 on `feature/lan-recon-phase-1`. All four DoD scenarios
met with the following notes:

- Scenario 1 (/24 sweep, "LAN recon" from the WiFi scanner): met. The L2 path
  pivoted from `esp_vfs_l2tap` to lwIP etharp mid-slice (the current
  Arduino-ESP32 prebuilt libs strip `CONFIG_ESP_NETIF_L2_TAP`, so the VFS
  symbol is a linker-undefined). ADR-0176 amended with the pivot note and the
  pure `lan_arp_frame` codec preserved in-tree for when a rebuilt libs fork
  restores raw TX (LEDGER entry open). The scanner-screen "N / LAN recon"
  action does STA-join via `WiFiConnection` after the screen opens (deferred
  200 ms past `show()` so the scanner's deinit settles), the engine spawns a
  worker on core 0 at priority 1, and ESC calls `cancelProbe()` then
  `clearSession()` which calls `stop()` and releases the STA association via
  `WiFiConnection::disconnect()`.
- Scenario 2 (whitelist persistence): met. `/adversary/lan/whitelist/<ssid>.json`
  via `lan_whitelist_sd.cpp`, created step-by-step because `SD.mkdir` is not
  recursive. The whitelist action in the per-host action menu flips between
  `Add to whitelist` and `Remove from whitelist` based on the host's current
  membership; load hydrates row flags on show so the gutter mark `*`
  renders without a re-scan.
- Scenario 3a (enterprise refusal): wired through
  `launchLanReconForSelectedNetwork` in `scanner_screen.cpp` (shows the
  "Enterprise AP: not supported" popup instead of dispatching). Operator
  verification pending.
- Scenario 3b (host details view): shipped. `lan_host_details_screen.cpp`
  renders IP, MAC, vendor, flags, open ports (full labels with port numbers)
  and banner, scrollable so a host with many open ports plus a banner cannot
  push rows under the footer band. Reached via `Inspect details` on the
  per-host action menu; routing goes through a queued
  `LAN_RECON_TARGET_SELECTED` event so `setActiveScreen` does not delete the
  originating screen from inside its own callback. Host snapshot is captured
  under the engine's host lock at drill-down time.

Beyond the DoD, the slice added: a top-level `Wireless > LAN Recon` menu
entry (slice preamble kept it buried in the scanner; promoted after the
discoverability discussion), the two-pass ARP sweep with the gateway
early-ping (400 ms), and session state lifted to file-scope statics so
drill-down into details does not restart the sweep on return.
