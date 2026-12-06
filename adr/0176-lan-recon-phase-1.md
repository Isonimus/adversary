---
id: '0176'
title: "LAN recon Phase 1: STA-join, L2 probes, scanner-list UI"
type: architecture
status: superseded
date: 2026-11-30
supersedes: []
superseded_by: ['0214']
---

## Context

v0.13.0 "KNOWING THE WIRE" opens with the LAN recon family. Up to now the firmware
has only ever been *beside* a network: scanner, deauth, handshake, evil twin, karma.
Phase 1 is the first time The Adversary joins a WiFi network as a station and
enumerates what else is on the /24. It is reconnaissance only: no spoof, no poison,
no forwarding; those are Phase 2 (responders) and Phase 3 (ARP MITM) and will each
get their own ADR when they land.

The scope is small on purpose. The point of this slice is to lock two contracts
that Phase 2 and Phase 3 inherit: the engine shape and the SSID-keyed whitelist.
If those are wrong, every later LAN feature pays for it. Build mechanics (which
IDF call sits under which helper) are secondary; they can be swapped later as
long as the contracts hold. The LAN screen composes the existing shared UI
primitives (`ListScrollModel`, `ScrollableList`, `ActionMenu`, `FooterHints`)
directly, the same way the WiFi and BLE scanner screens already do: a
super-component wrapper around them would add a layer without adding clarity.

Phase 1 also serves a second audience: the post-join view from inside Evil Twin
and Karma AP. When a victim associates to our rogue AP, we *are* on their /24 (a
tiny /24, usually just us and them, but same shape). The same engine runs there
with a different parent context. Designed for, not built here.

## Decision

Phase 1 ships three things, in one slice (slice-0177), paired with this ADR:

1. **LAN recon engine** under `src/modules/network/lan_recon/`, exposing synchronous
   probe helpers over whatever association the current parent context holds:
   - `net_arp_tx(target_ip)` — raw ARP request over `esp_vfs_l2tap`.
   - `net_tcp_open(target_ip, port, timeout_ms)` — single-port connect probe.
   - `net_http_get(target_ip, port, path, timeout_ms)` — banner grab for ports
     80/8080/443; captures Server header and first N bytes of title.
   The engine exposes a `LanHost` row struct (IP, MAC, vendor-oui-tag, first-seen,
   last-seen, open-ports bitset for the probed set, banner snippet) and an iterator
   over the host table.

2. **STA-join via the existing WiFi-join plumbing.** Open and WPA2-PSK only in
   Phase 1 (same surface already used by `SavedNetworks` auto-connect). Enterprise
   networks are out of scope for Phase 1 and get a clear "not supported" error.
   The join is the parent context's responsibility: the engine never joins on its
   own. This keeps the engine reusable for the post-rogue-AP view (where *they*
   joined *us*) without a second code path.

3. **L2 path via `esp_vfs_l2tap`.** ARP requests go out as raw 802.3 frames on the
   encrypted data path so the radio handles WPA2 transparently. ARP replies feed
   the host table. We do **not** promisc-sniff while associated: Phase 1 is
   strictly a station, not a monitor. (Noted as a load-bearing caveat; see Caveats.)

### Phase 1 action-menu grammar

Each LAN host row's action menu is intentionally non-destructive:

- **Inspect details** — full view: IP, MAC, vendor, probed ports, banner.
- **Open in dashboard** — add this host to the dashboard's live LAN table; the
  dashboard then owns the live view.
- **Add to whitelist** — mark this host as "do not disturb" for any future Phase 2/3
  action on the current SSID (see whitelist model).
- **Remove from session** — drop this row from the current scan; it reappears on
  rediscovery.

No ARP-poison, no fake-service, no spoof. Those menu items arrive with Phase 3 and
only behind the arm gate.

### Whitelist model

Keyed by **SSID**, stored on SD under `/adversary/lan/whitelist/<ssid>.json`.
Entries hold `{ mac, ip_at_entry_time, note, added_at }`. MAC is authoritative;
IP is advisory (DHCP can reassign). The whitelist is a *precondition* for Phase 2
and Phase 3: when they ship, any action that targets a host first consults the
SSID's whitelist. Plumbing it now, with no action to gate yet, means Phase 2 and
Phase 3 inherit the contract instead of retrofitting it.

SSID-keyed, not BSSID-keyed, because the operator thinks about "my home network",
not "the specific AP I joined this time". A roaming client on the same SSID is
the same whitelist entry.

### Dashboard presentation

The LAN host table feeds the dashboard's existing device view (same embed pipeline
as the other scanners after slice-0169). It is also the first structured
deliverable for ADR-0033's SessionRecorder reconnaissance report when Phase 0 of
that work (EventBus inventory) arrives later in v0.13.0. Rows published through
the EventBus (see below) are what the recorder captures.

### EventBus contract

One new event type: `LAN_HOST_DISCOVERED` with payload `{ ssid, mac, ip, ports_mask,
banner_snippet }`. Published when a host is first seen. Updates (new port on an
existing host) publish `LAN_HOST_UPDATED` with the same shape. These are the only
new events in Phase 1; the host table itself is queried directly by the screen,
not reconstructed from events.

### RAM budget

Worst case /24: 254 hosts × ~96 B per row ≈ **24 KB**. The 205 KB envelope
absorbs it comfortably. The row struct is pinned in the engine header with a
static assert so drift reds the build.

## Design

**Engine shape.**
```
src/modules/network/lan_recon/
├── lan_recon.h          # LanHost struct, static_assert on sizeof, public API
├── lan_recon.cpp        # host-table maintenance, event publish
├── net_l2tap.h          # esp_vfs_l2tap wrapper (open, send, recv, close)
├── net_l2tap.cpp
├── net_arp.h            # net_arp_tx, parse ARP reply frames
├── net_arp.cpp
├── net_probe.h          # net_tcp_open, net_http_get
└── net_probe.cpp
```

Keep probes on a dedicated task, not on the UI task. The task runs a bounded work
queue: ARP sweep first (one pass of the /24, ~2s on a quiet LAN), then per-host
probes drained one at a time with a short yield between. A queued probe is
cancellable by ESC through the screen. No background scanning across screens;
when the user leaves the LAN screen, the task is stopped and the host table is
kept in memory until the parent context tears down.

**Reuse inspection.**
- *Reused:* existing WiFi-join plumbing (`WifiManager::connect(ssid, psk)`);
  existing event bus; existing SD write helpers; the two existing scanner screens
  as the model for `ScannerListScreen`.
- *Considered and not reused:* lwIP's `netif_igmp_data` MAC-table scraping, since
  it only sees hosts we already spoke to; ARP sweep is the honest primitive. Also
  considered but rejected: a cross-screen "always on" LAN watcher — not worth the
  radio time budget and would collide with scanner/attack screens.
- *Rule-of-three trigger:* `ScannerListScreen` extraction is the whole point of
  touching the existing screens in this slice; the migration lands in the same
  commit as the new LAN screen.

**L2 path.** `esp_vfs_l2tap` sits at the Ethernet layer under the WPA2 cipher,
which is why it works transparently while associated. The alternative (building
frames in the radio's raw-tx path) would require leaving STA mode. ADR-0008 /
the `ieee80211_raw_frame_sanity_check` WEAK overlay are *not* in this path; this
is the encrypted data plane, not the management-frame injection plane.

**UI composition.** The LAN screen is a new `IScreen` that composes the existing
shared primitives directly, mirroring how `ScannerScreen` and `BleScannerScreen`
already do it: `ListScrollModel` for selection/scroll state, `ScrollableList` as
the renderer, `ActionMenu` for per-row actions, `FooterHints` for the hint
strip. A wrapper super-component was considered and rejected: the composition
is already extracted at the right altitude, and adding another layer would be
indirection without clarity (CLAUDE.md §3).

## Caveats (load-bearing)

These are not nice-to-haves; they determine what Phase 2 and Phase 3 can do, and
they are called out here so future decisions do not quietly violate them.

1. **Single-radio exclusion with sniffing.** While associated as STA, the radio
   cannot do promiscuous capture. A LAN recon session and a handshake/sniffer
   session are mutually exclusive; the UI must disable the other entry when one
   is running. (Mirror of the existing scan-vs-attack exclusion.)

2. **AP client isolation defeats broadcast-scope modes.** Many consumer and all
   enterprise APs isolate clients at L2; ARP replies then never reach us. Phase 1
   must report "0 hosts discovered" honestly in that case, not fabricate from
   gateway-only visibility. Phase 2/3 inherit this: no responder trick works
   through client isolation.

3. **Teardown must release association cleanly.** `WifiManager::disconnect()` is
   called on screen exit; the parent context (Evil Twin / Karma) keeps the
   association in its post-join variant. The engine never unilaterally disconnects
   a parent's association.

4. **Forwarding-mode decisions deferred to Phase 3.** Phase 1 never sets
   `IP_NAPT_ENABLE` or touches routing. Any decision about dual-radio forwarding,
   NAT, or captive redirects is a Phase 3 ADR, not a Phase 1 default.

5. **No enterprise / 802.1X join in Phase 1.** Explicitly out of scope; the screen
   greys the option and shows "enterprise network: join not supported in this
   release" when the scanner-selected target is enterprise.

6. **IPv6 is out of scope.** The host table is IPv4 /24 only. IPv6 neighbour
   discovery is a later addition.

## Consequences

**Positive.**
- Three contracts locked once (engine seams, scanner-list UI, SSID whitelist),
  inherited by Phase 2, Phase 3, and the post-rogue-AP view.
- Rule-of-three debt on scanner screens paid down as a side effect, not a
  separate slice.
- First structured reconnaissance deliverable for ADR-0033.

**Negative.**
- Non-trivial screen-migration diff lands in slice-0177 (two existing scanners
  reworked in the same commit as the new LAN screen). Reviewer cost paid up front
  so the three screens do not drift.
- Enterprise and IPv6 blind spots, documented, not fixed.
- Client-isolation defeats the whole scope on some networks; the honest "0 hosts"
  outcome is a feature, not a bug, but the operator-facing copy must say so.

**Neutral.**
- Phase 1 adds one task and ~24 KB worst-case heap during a LAN scan. Budget is
  comfortable; measurement goes in the slice's As-built.

## Related

- `adr/0033-session-recorder.md` — reconnaissance report consumer.
- `adr/0092-scanner-routed-config-targets.md` — scanner-list idiom this ADR
  codifies as a shared component.
- `adr/0121-whats-new-codename-first-line.md` — unrelated, cited only because
  v0.13.0 codename will cover this family.
- `slices/0177-lan-recon-phase-1.md` — the implementation slice (to be written
  next, before code).

## Amendment — 2026-11-30 (pivot: L2 path)

The decision above mandates `esp_vfs_l2tap` as the L2 path for the ARP sweep.
Slice-0178 pivoted off it. The Arduino-ESP32 prebuilt libs this firmware
links against strip `esp_vfs_l2tap`: their default sdkconfig turns
`CONFIG_ESP_NETIF_L2_TAP` off, so `esp_vfs_l2tap_intf_register` is a linker
undefined. The engine shipped on lwIP etharp directly (`etharp_request` to
kick, `etharp_find_addr` to read the cache), which gives the same /24
discovery result with no raw-TX surface.

Pure `lan_arp_frame` codec stays in-tree for the day we can re-introduce raw
L2. Phase 2 (fake-service responders, poisoned ARP replies) and Phase 3
(frame rewrite between associated clients) need it. Rebuilding the libs
fork with `CONFIG_ESP_NETIF_L2_TAP=y` is tracked in LEDGER; when it lands,
the engine's sweep reverts to the raw-ARP path and a follow-up ADR amends
item 3 above in turn.

This amendment changes the implementation of decision item 3, not the
contract: the engine still owns the ARP sweep behind a single seam, still
exposes the same `LanHost` row to callers, and still refuses to
promisc-sniff while associated. Caveats 1-6 stand unchanged.
