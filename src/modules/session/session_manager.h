/**
 * @file session_manager.h
 * @brief Boot-owned SessionStore + orphan reconciliation (ADR-0246, slice-0250).
 *
 * `reconcileOrphans` is the pure core: it scans a SessionStore for sessions
 * left `Active` on disk by a reboot and applies the auto-resume / two-in-ten
 * rules. `SessionManager` (device-only) owns the SD-backed store as a Meyers
 * singleton, wires the scope and REC-status callbacks at construction (so
 * they are live from boot, not from first SessionsScreen entry), and runs the
 * reconciliation once after SD init.
 *
 * Heap footprint (CLAUDE.md §3.5): one static SdSessionIO + SessionStore,
 * resident for the process; reconciliation uses a 16-entry stack array
 * (~2.3 KB) and no heap. No contiguous ask.
 */

#pragma once

#include "modules/session/session_store.h"
#ifdef ESP32
#include "modules/session/sd_session_io.h"
#endif

namespace adversary {
namespace session {

enum class RehydrationOutcome : uint8_t {
    None,             // no orphan on disk
    SingleResumed,    // one orphan, silently resumed
    MultipleOrphans,  // >= 2 orphans: older ended, operator prompt needed
    TwoInTenBlocked,  // a second auto-resume inside the window: operator prompt needed
};

/// Two auto-resumes closer than this mean a crash loop, not noise.
constexpr time_t TWO_IN_TEN_WINDOW_SEC = 600;

/// Upper bound on sessions inspected at boot; keeps the stack array small
/// (setup() runs on the 8 KB loop-task stack).
constexpr size_t MAX_RECONCILE_SCAN = 16;

/// Reconcile Active-on-disk orphans against `store`. `outCandidate` (optional)
/// receives the id the operator prompt should target (the chosen orphan).
RehydrationOutcome reconcileOrphans(SessionStore& store, time_t now,
                                    SessionId* outCandidate = nullptr);

#ifdef ESP32

class SessionManager {
public:
    static SessionManager& instance();

    SessionStore& store() { return store_; }

    /// Run reconcileOrphans once; call after SD init, before any screen.
    void rehydrateOnBoot();

    RehydrationOutcome rehydrationOutcome() const { return outcome_; }
    const SessionId& recoveryCandidate() const { return candidate_; }
    /// Mark the recovery prompt as handled so it fires once per boot.
    void clearRehydrationOutcome() { outcome_ = RehydrationOutcome::None; }

private:
    SessionManager();
    SdSessionIO io_;
    SessionStore store_;
    RehydrationOutcome outcome_;
    SessionId candidate_;
};

#endif  // ESP32

}  // namespace session
}  // namespace adversary
