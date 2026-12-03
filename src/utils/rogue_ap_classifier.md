# ROGUE_AP classifier: rule set + policy

This classifier is behavioural, not signature-based. There is no upstream
signature database to credit: the "database" is the session-wide
`RogueApHistory` table the scanner builds as it runs, and the rules are
the ones specified in slice-0191.

## Scope

Flags WiFi access points that appear to be impersonators of a known SSID.
"Known" here means "seen on a different BSSID earlier in this session";
there is no SD-backed canonical table yet (deferred to a future slice;
see LEDGER).

Does not apply to BLE: SSIDs are a WiFi concept.

## Rule table

For each row with a non-empty SSID, look up the SSID in history and count
distinct BSSIDs + distinct OUIs seen in the session:

| Distinct BSSIDs | Distinct OUIs | Tier | Label | Rationale |
|---|---|---|---|---|
| 1 | 1 | NONE | — | Single AP, no evidence |
| >=2 | 1 | POSSIBLE | `rogue: mesh?` | Likely mesh/repeater; off the row gutter |
| >=2 | 2 | LIKELY | `rogue: clone` | Vendor mismatch is a strong impersonator signal |
| >=2 | >=3 | NONE | — | Noise filter: carrier/guest SSID (xfinitywifi, attwifi, etc.) |

No `CONFIRMED` tier is reachable in this slice; cross-session signal alone
is not strong enough. Opening a CONFIRMED tier needs a sticky SD-backed
canonical-BSSID table (deferred).

## False-positive stance

The rule set is open-ears, open-eyes:

- **Legitimate mesh / repeater / enterprise WAP** → `POSSIBLE` tier, which
  stays off the compact row gutter (per ADR-0189 Decision 3). The badge
  still shows on the details screen and still fires `BADGE_HIT`, so an
  operator who wants to see it can, but the scanner list stays clean.
- **Carrier/guest SSIDs** → three-plus-OUI filter drops them. A field
  calibration in a crowded coffee-shop sanity-checks this before merge.
- **Hidden SSIDs** → always NONE. An empty SSID matches nothing in the
  history and matching on something else would be a guess.

## Scope limitations (documented, not hidden)

- No sticky history across reboots. Fresh boot sees the whole list as
  single-BSSID rows and badges nothing until a second scan or a second
  AP on the same SSID lands.
- Eviction on overflow is LRU-by-scan-seq. In a very mobile operator
  (driving down a highway), an SSID observed 50 scans ago may fall out
  of history and re-badge on reappearance. Not a bug: that is exactly the
  "lost the comparison baseline" case.
- `kMaxBssidsPerSsid = 4` BSSIDs per SSID. If a legit enterprise mesh
  has seven+ APs, the seventh BSSID is dropped. Verdict sticks at
  `LIKELY` (the carrier-noise filter needs three+ distinct *OUIs*, so a
  single-vendor mesh never hits it regardless of BSSID count).

## What this classifier does NOT do

- Does not run active probes (per ADR-0189: no sockets).
- Does not compare against a published vendor list.
- Does not persist across reboots.
- Does not consider RSSI / channel / security changes as corroborating
  signals — vendor-list-consulting enrichment is a natural follow-up
  slice, scoped out here.

## Hardware verification

A hardware spot-check is tracked in LEDGER for post-merge: scan near an
airport / coffee shop and confirm no ROGUE_AP badges appear on carrier
guest networks (noise filter effective in the field). If a persistent
single-OUI mesh network triggers the `POSSIBLE` mesh badge and the
operator finds that noise, we can tighten the rule in a follow-up slice
(for example, require distinct channels in addition to distinct BSSIDs
for the POSSIBLE tier).
