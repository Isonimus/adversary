---
id: '0197'
title: "RFID_TAG_LOST absence-timer (SessionRecorder precondition)"
type: slice
status: accepted
date: 2026-12-04
supersedes: []
superseded_by: []
---

## Goal

Close the fourth and last slice-0193 larger-gap precondition for the
SessionRecorder (ADR-0033 Phase 1, v0.14.0): `RFID_TAG_LOST`. Today only
`RFID_TAG_DETECTED` emits (`rfid_manager.cpp:160`); the LOST side never
fires, so a recorder subscribed to the RFID bus sees "tag X detected at
T1" and nothing closing it. The resulting intervals are open-ended, which
makes the deliverable's "tag X present T1..T2" report line uncomputable
from the stream alone.

The slice-0193 inventory called this out explicitly: "`RFID_AUDIT_*`
lifecycle + `RFID_TAG_LOST` absence-timer — audit-pass and key-found
events are central to RFID findings but only `RFID_TAG_DETECTED` emits;
closing the 'tag X present T1..T2' interval needs an absence threshold
with a tunable debounce, not a one-line edge." The `RFID_AUDIT_*` /
`RFID_KEY_FOUND` emission half is a separate follow-up (a direct lifting
from existing audit progress callbacks); this slice scopes just the
absence timer, because the design question that gates the recorder is the
debounce, not the audit event plumbing.

This closes the v0.14.0 SessionRecorder emission-surface precondition
list. SD/battery emitters shipped in slice-0194; wardriving row payload
shipped in slice-0196; this is the last.

## Definition of Done

- **Given** a tag present on the reader after a successful detect
- **When** the tag is physically removed and ~2 seconds elapse
- **Then** exactly one `RFID_TAG_LOST` event is published carrying the
  UID that was last detected

- **Given** a tag present on the reader after a successful detect
- **When** `update()` runs its presence re-verification while no RFID
  module (audit, dump, writer) has declared itself busy, and the probe
  succeeds
- **Then** no `RFID_TAG_LOST` event is published, and the absence
  counter stays at zero

- **Given** a tag present on the reader
- **When** the RFID screen launches `RfidAudit::runDictionaryAttack` and
  the audit is in progress
- **Then** `update()` does not probe the card for presence during the
  busy window, so the audit's own transceive traffic is not disturbed

- **Given** a `RFID_TAG_LOST` event was just published
- **When** the same UID is re-approached to the reader
- **Then** a fresh `RFID_TAG_DETECTED` fires for it (the tracker resets
  so re-approach is a new session, not a silent continuation)

- **Given** a single transient probe failure caused by a near-field
  glitch (one-shot missed response, card did not actually move)
- **When** the next probe succeeds within the debounce window
- **Then** no `RFID_TAG_LOST` is published (hysteresis: 1 failed probe is
  not enough, the threshold is 2 consecutive misses at 1 Hz = ~2 s)

## Design

**Existing code considered.** One emit site today, in `RFIDManager::update()`
at `src/hal/rfid/rfid_manager.cpp:160`: fires `RFID_TAG_DETECTED` on a new
UID, sets `m_hasTag = true`, records `m_lastTag.lastSeen = millis()`.
`m_hasTag` only flips back to `false` through explicit calls
(`clearTag` at `:231`, `deactivate` at `:247`, `resetForTest` at `:258`)
— no physical-absence path. The polling body deliberately skips `HALTA`
at `:168` so the tag stays ACTIVE for immediate auditing, which means
`PICC_IsNewCardPresent()` returns `false` for a card sitting on the
reader as well as for a card that left; the current `update()` cannot
distinguish the two without probing.

The one UI consumer is `src/ui/screens/rfid_screen.cpp`: it launches
`RfidAudit::runDictionaryAttack` (`:774`), `RfidWriter` (`:1264`), and
its own dump-read path. All three paths share one call site, which keeps
the busy-flag surface small: one screen, three operation wrappers.

**Deliberately not reused.** `m_lastScanTime` is the 5 Hz poll rhythm
guard and not an "activity" signal, so it stays separate from the
presence probe. The reselect helper in `rfid_reselect.cpp` is a tool for
the audit path (after a crypto session), not a presence-only probe —
HALT+WUPA+ReadCardSerial is what the absence timer needs, and that is
three line-level calls, not worth a new wrapper.

**Absence state machine (pure, native-testable).** New
`src/hal/rfid/rfid_absence_tracker.h` + `.cpp`:

```cpp
struct AbsenceVerdict {
    bool lostFired;      // true on the presence->absence edge, exactly once
};

class RfidAbsenceTracker {
public:
    void reset();                       // call on new DETECTED
    void onProbeSuccess(uint32_t now);  // refresh lastSeen, zero the counter
    AbsenceVerdict onProbeFailed();     // increment; fire at threshold
    bool isLost() const;

private:
    uint8_t   m_absentCount = 0;
    bool      m_lost = false;
    static constexpr uint8_t kAbsenceThreshold = 2;  // 2 consecutive misses at 1 Hz = ~2 s
};
```

No timer, no millis() reads, no event emission — the caller (`RFIDManager::update()`)
owns the cadence and does the publish. The tracker just answers "should
LOST fire now?". This keeps the unit test to a few line-level cases
(fresh-after-detect, one-miss, two-miss edge, miss-then-recover, idempotent
after lost) without pulling in any MFRC522 or EventBus mocking.

**Presence probe inside `update()`.** After the current "no new card"
early-return at `rfid_manager.cpp:91` — i.e., the branch that today just
returns without doing anything when `m_hasTag==true` and a tag is sitting
on the reader — add a 1 Hz gated probe:

```cpp
// Absence timer (slice-0197): verify presence at ~1 Hz when no module is busy.
if (m_hasTag && !m_busy &&
    (millis() - m_lastPresenceProbeMs) >= kPresenceProbeIntervalMs) {
    m_lastPresenceProbeMs = millis();

    // Short HALT + WUPA + re-select; non-destructive for a card that is still there.
    m_rfid->PICC_HaltA();
    byte atqa[2]; byte atqaSize = sizeof(atqa);
    const bool present =
        m_rfid->PICC_WakeupA(atqa, &atqaSize) == MFRC522_I2C::STATUS_OK &&
        m_rfid->PICC_ReadCardSerial();

    if (present) {
        m_absenceTracker.onProbeSuccess(millis());
        m_lastTag.lastSeen = millis();
    } else {
        const auto verdict = m_absenceTracker.onProbeFailed();
        if (verdict.lostFired) {
            EventData evt(EventType::RFID_TAG_LOST);
            strncpy(evt.payload.network.ssid, m_lastTag.uid.c_str(), 32);
            EventBus::getInstance().publish(evt);
            m_hasTag = false;
            m_lastNotifiedUid = "";  // re-approach fires a fresh DETECTED
            m_rfid->PCD_StopCrypto1();  // mirror clearTag()'s crypto reset
        }
    }
}
```

**Busy guard (one-method API).** `RFIDManager::setBusy(bool)` toggles
`m_busy`. The RFID screen wraps its audit / dump / writer calls:

```cpp
m_manager.setBusy(true);
int keys = m_audit->runDictionaryAttack(...);
m_manager.setBusy(false);
```

RAII guard not scoped here — one screen, three call sites, three pairs of
`setBusy` toggles is less surface than a helper class. The screen already
owns the full operation lifetime, so the toggles are co-located with the
long operations, not scattered.

**Reusing `RFIDEventData` vs new payload.** Today's `RFID_TAG_DETECTED`
emit at `:160` stuffs the UID into `payload.network.ssid`, not into the
existing `RFIDEventData` struct. The simplest match for the recorder is
to mirror that (also use `payload.network.ssid`) so DETECTED and LOST
rows have the same UID shape downstream. `RFIDEventData` carrying the
full UID bytes + SAK + ATQA is the right eventual shape, but changing
`RFID_TAG_DETECTED` to use it is a separate ergonomic cleanup, outside
the recorder-gate scope.

**Why 1 Hz, threshold 2 (~2 s).** An operator lifting a tag between two
reader taps takes well under a second; a "same tap" interval is ~100-300
ms. A 1 Hz probe with a 2-miss threshold means LOST fires 1-2 s after
real removal, which is well below the "interval granularity" any human
report consumes, and above the single-miss false-positive noise observed
in-field on cheap MF cards (see rfid_audit.cpp:179 for the comparable
"first transceive after HALT often misses" note the audit retry handles
at a lower level). If the recorder needs tighter closure later, the
threshold moves — the state machine does not.

**Not touched in this slice.** `RFID_AUDIT_PROGRESS` / `RFID_AUDIT_COMPLETED`
/ `RFID_KEY_FOUND` emissions: the audit already surfaces progress via a
callback into the screen; wiring those into the bus is a mechanical
lift from the callback payload to an EventData emit, with no design
question. Carve as a separate sub-slice when the SessionRecorder's
consumer actually subscribes.

## Verification

- `test_rfid_absence_tracker` (new, native): 7 tests covering the full
  state machine without any MFRC522 or EventBus deps:
  - initial `isLost() == false`, no fire
  - one `onProbeFailed` → `lostFired == false`
  - two consecutive `onProbeFailed` → `lostFired == true` once
  - after fire, `isLost() == true` and further failures do not re-fire
  - `reset()` clears the lost state and counter
  - miss-then-success (one failed probe, then success) → counter zeroes
    and the next consecutive failed probes still need two in a row
  - threshold value documented and asserted (2 misses ≡ ~2 s at 1 Hz)
- No new test for the MFRC522 probe sequence (hardware-dependent, covered
  by the existing on-device integration path the RFID screen exercises).
- Device build (cardputer + m5stick serial, `-j 2`) confirms the probe
  branch compiles with the real driver.
- Native suite moves 1402 → 1409 (seven new tests).
- On-device: approach a MIFARE Classic, confirm `RFID_TAG_DETECTED`
  serial line; leave it on the reader 5 s, confirm no `RFID_TAG_LOST`
  fires (probe succeeds, tag still there); remove it, confirm one
  `RFID_TAG_LOST` within ~2 s; re-approach same tag, confirm fresh
  `RFID_TAG_DETECTED`. Launch an audit while tag present: confirm no
  LOST during the audit (the busy-guard holds).

## As built

Shipped the frozen design with one UI follow-through the DoD implied but did not
spell out:

- `src/hal/rfid/rfid_absence_tracker.h` (new, header-only): the pure state
  machine from the Design section. 7 native tests cover initial state, single
  miss, two-miss edge, no re-fire after lost, reset, miss-then-success re-arm,
  and the pinned threshold constant.
- `src/hal/rfid/rfid_manager.{h,cpp}`: `m_busy`, `setBusy()`, `isBusy()`,
  `m_lastPresenceProbeMs`, `m_absenceTracker`, and the 1 Hz
  HALT+WUPA+ReadCardSerial probe inside the "no new card" early-return. On the
  presence->absence edge the manager publishes `RFID_TAG_LOST` with the UID in
  `payload.network.ssid` (mirroring DETECTED), clears `m_hasTag`, resets
  `m_lastNotifiedUid` so re-approach fires a fresh DETECTED, and runs
  `PCD_StopCrypto1()`. The tracker is also reset on each fresh-UID DETECTED,
  on `clearTag()`, and on `resetForTest()`.
- `src/ui/screens/rfid_screen.cpp`:
  - Wrapped the audit (`runDictionaryAttack` at the pre-existing site) and the
    writer (`RfidWriter::restore` at the pre-existing site) with
    `setBusy(true/false)`, so the probe does not steal transceive cycles.
    The audit's own block-readout path runs inside `runDictionaryAttack`, so
    it is covered by the audit wrap; `saveDump` is SD-only and did not need a
    wrap. Two sites, not three as the design sketched.
  - **UX fix the probe surfaced**: the screen was only calling
    `m_manager.update()` while in `IDLE`/`READING`, which is where the pre-
    slice flow needed it. Once the screen flipped to `RESULT` on first detect,
    the manager stopped ticking and the probe could never run (verified
    on-device with a one-shot `poll new=X hasTag=X busy=X` diagnostic log that
    stopped after `Tag Detected`). Now `update()` is called unconditionally;
    additionally, when the probe clears `m_hasTag` while in `RESULT`, the
    screen snaps back to `IDLE` so the UI matches reality instead of showing
    a stale result card for a removed tag.
- Not shipped (deliberately deferred): `RFID_AUDIT_*` / `RFID_KEY_FOUND`
  emissions. The design carved these as a separate sub-slice; this one is just
  the absence timer.

Verification:

- Native suite: 1402 -> 1409, all 7 new tests pass.
- Cardputer build: RAM 26.5%, Flash 78.8% (unchanged within rounding).
- M5StickC Plus 2 build: clean.
- On-device (Cardputer, MIFARE Classic Gen1a with UID 23FF9C1E):
  `Tag Detected` on approach, `Tag Lost: 23FF9C1E` within ~2 s of removal,
  fresh `Tag Detected` on re-approach, no spurious `Tag Lost` during audit.

Closes the fourth and last slice-0193 SessionRecorder emission-surface
precondition; the ADR-0033 Phase 1 emission surface is complete for v0.14.0.
