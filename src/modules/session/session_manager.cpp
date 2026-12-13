/**
 * @file session_manager.cpp
 * @brief Orphan reconciliation core + device-side session singleton.
 */

#include "modules/session/session_manager.h"

#include <cstring>
#include <memory>

#include "modules/session/session_status.h"
#ifdef ESP32
#include "core/event_bus.h"
#include "modules/session/scope_table.h"
#include "modules/session/sd_scope_io.h"
#include "modules/session/session_recorder.h"
#include "modules/storage/capture_registry.h"
#include "utils/log.h"
#endif

namespace adversary {
namespace session {

namespace {

// Ended orphans keep ended_at == created_at: with no recorded end time, the
// honest record is that the session ended where it started.
bool retireOrphan(SessionStore& store, const SessionSummary& summary) {
    CurrentSession s{};
    if (!store.loadMeta(summary.id, s)) return false;
    s.state = SessionState::Ended;
    s.ended_at = s.created_at;
    return store.saveMeta(s);
}

// Gate + resume for the one chosen orphan. Returns true if it was resumed.
bool resumeOrBlock(SessionStore& store, const SessionId& id, time_t now) {
    CurrentSession s{};
    if (!store.loadMeta(id, s)) return false;
    if (s.resume_count >= 1 && now - s.last_resumed_at < TWO_IN_TEN_WINDOW_SEC) {
        return false;
    }
    if (s.resume_count < UINT8_MAX) ++s.resume_count;
    s.last_resumed_at = now;
    if (!store.saveMeta(s)) return false;
    store.installActiveFromDisk(s);
    setSessionRecording(true);
    return true;
}

}  // namespace

RehydrationOutcome reconcileOrphans(SessionStore& store, time_t now,
                                    SessionId* outCandidate) {
    // Heap-allocate the scratch: this runs on loopTask (8 KB stack) during
    // setup(), stacked under listSessions -> listIds (rows[32]=1280 B) ->
    // readMeta (buf[1536] + StaticJsonDocument). A 16-entry stack array
    // (~2.4 KB) tripped the stack canary on CardputerADV at boot. One-shot
    // call, boot heap is plentiful, released on function exit.
    auto summaries = std::make_unique<SessionSummary[]>(MAX_RECONCILE_SCAN);
    const size_t count = store.listSessions(summaries.get(), MAX_RECONCILE_SCAN);

    size_t orphanCount = 0;
    size_t newest = 0;
    for (size_t i = 0; i < count; ++i) {
        if (summaries[i].state != SessionState::Active) continue;
        if (orphanCount == 0 || summaries[i].created_at > summaries[newest].created_at) {
            newest = i;
        }
        ++orphanCount;
    }
    if (orphanCount == 0) return RehydrationOutcome::None;

    if (outCandidate) *outCandidate = summaries[newest].id;
    for (size_t i = 0; i < count; ++i) {
        if (i == newest || summaries[i].state != SessionState::Active) continue;
        // Fail loud: an orphan we cannot retire would leave a ghost [REC] row.
        if (!retireOrphan(store, summaries[i])) return RehydrationOutcome::MultipleOrphans;
    }

    const bool resumed = resumeOrBlock(store, summaries[newest].id, now);
    if (orphanCount > 1) return RehydrationOutcome::MultipleOrphans;
    return resumed ? RehydrationOutcome::SingleResumed : RehydrationOutcome::TwoInTenBlocked;
}

#ifdef ESP32

SessionManager& SessionManager::instance() {
    static SessionManager manager;
    return manager;
}

SessionManager::SessionManager()
    : io_()
    , store_(io_)
    , outcome_(RehydrationOutcome::None)
    , candidate_{} {
    // Moved here from SessionsScreen::init (slice-0250): the callbacks must be
    // live from boot so a rehydrated session loads its scope and lights REC.
    store_.setOnSessionActivated([](const CurrentSession& s) {
        scope::ScopeTable::instance().load(scope::sdScopeIO(), s.scope_csv);
        onSessionActivatedForStatus(s);
        SessionRecorder::instance().onSessionActivated(s);
        CaptureRegistry::getInstance().setActiveSessionTag(s.id.value);
    });
    store_.setOnSessionEnded([]() {
        scope::ScopeTable::instance().clear();
        onSessionEndedForStatus();
        SessionRecorder::instance().onSessionEnded();
        CaptureRegistry::getInstance().setActiveSessionTag(nullptr);
    });
    // slice-0257: cascade session deletion through the capture manifest. Nulls
    // session_tag on any row previously stamped with the deleted id; capture
    // rows survive, their session reference does not.
    store_.setOnSessionDeleted([](const SessionId& id) {
        const int cleared = CaptureRegistry::getInstance().clearSessionTag(id.value);
        if (cleared < 0) {
            LOG_W("SESSION", "clearSessionTag(%s) failed", id.value);
        } else if (cleared > 0) {
            LOG_I("SESSION", "clearSessionTag(%s): %d rows cleared", id.value, cleared);
        }
    });
    // slice-0255: subscribe the recorder to the four module events it maps to
    // log.* NDJSON lines. Permanent for the device's uptime; handlers gate
    // themselves on writer_.has_value() when no session is active.
    if (!SessionRecorder::instance().attachToBus(EventBus::getInstance())) {
        LOG_W("SESSION", "recorder failed to attach to EventBus");
    }
}

void SessionManager::rehydrateOnBoot() {
    outcome_ = reconcileOrphans(store_, std::time(nullptr), &candidate_);
    LOG_I("SESSION", "Rehydration outcome: %u", static_cast<unsigned>(outcome_));
}

#endif  // ESP32

}  // namespace session
}  // namespace adversary
