/**
 * @file session_store.h
 * @brief On-SD session metadata store (ADR-0246, slice-0247).
 *
 * Owns the `/adversary/sessions/<id>/meta.json` layout and the in-RAM
 * "current session" handle. Every session is a directory under
 * `/adversary/sessions/`; the only file this slice writes is `meta.json`.
 * The per-day NDJSON files `meta.json.days[*]` are reserved for the rotation
 * slice (ADR-0246 decision 8) and left as `[]` here.
 *
 * Heap footprint (CLAUDE.md §3.5): one 24+32+64+32 B `CurrentSession` struct
 * resident while a session is active, zero otherwise. `listSessions()` walks
 * the directory on demand and writes into a caller-supplied fixed-cap array;
 * nothing grows with field data. `meta.json` I/O goes through a stack
 * `StaticJsonDocument<1024>`.
 *
 * Tests and the on-device build share the same code: a `SessionIO` backend
 * interface abstracts the four filesystem operations (listIds, readMeta,
 * writeMeta, removeSession), with an SD-backed default on device and an
 * in-memory stub in `test/test_session_meta_store/`.
 */

#pragma once

#include <cstdint>
#include <cstddef>
#include <ctime>
#include <functional>

#include "utils/clock_source.h"

namespace adversary {
namespace session {

// Fixed widths: SessionId is "<yyyymmdd_hhmmss>_<4hex>" (15 + 1 + 4 + NUL = 21,
// rounded up to 24 for alignment). The on-SD name matches the id verbatim.
// 20 bytes for "<yyyymmdd>_<hhmmss>_<4hex>" plus NUL; widened to 32 so the
// compiler's worst-case `snprintf` truncation check (unbounded year) stops
// warning about a theoretically oversized format.
constexpr size_t SESSION_ID_LEN = 32;
constexpr size_t SESSION_NAME_LEN = 33;        // 32 chars + NUL
constexpr size_t SESSION_SCOPE_PATH_LEN = 64;  // SD path, char[] over String (CLAUDE.md §3.5)
constexpr size_t SESSION_HMAC_HEX_LEN = 65;    // 32 bytes -> 64 hex + NUL

// slice-0267: exposed from session_store.cpp so SessionRecorder can surface a
// `resume_count_saturated: true` sidecar in the NDJSON log when the counter
// has pinned. Audit replay cannot distinguish 255 from 10000 without it.
constexpr uint8_t MAX_RESUME_COUNT = 255;

enum class SessionState : uint8_t {
    Active,
    Ended,
};

struct SessionId {
    char value[SESSION_ID_LEN];
};

struct CurrentSession {
    SessionId id;
    char name[SESSION_NAME_LEN];
    char scope_csv[SESSION_SCOPE_PATH_LEN];
    bool redact_on_export;
    time_t created_at;
    time_t ended_at;  // 0 while active
    clock::ClockSource clock_source_at_start;
    SessionState state;
    char hmac_key_hex[SESSION_HMAC_HEX_LEN];
    // Reboot-recovery bookkeeping (slice-0250). Additive meta fields: absent
    // on metas written by slices 0247-0249, which parse as 0 (never resumed).
    time_t last_resumed_at;  // 0 if never resumed
    uint8_t resume_count;    // saturates at 255
};

// One row per saved session, for the SessionsScreen list. The summary numbers
// are cheap derivations the screen computes separately; this struct carries
// only the fields the SessionStore itself reads straight out of meta.json.
struct SessionSummary {
    SessionId id;
    char name[SESSION_NAME_LEN];
    char scope_csv[SESSION_SCOPE_PATH_LEN];
    time_t created_at;
    time_t ended_at;
    SessionState state;
};

/// Backend interface the store uses for every filesystem touch. The device
/// build wires an SD-backed implementation; native tests pass an in-memory
/// stub. Keeps SessionStore deterministic under unit test without pulling
/// Arduino SD headers into the test binary.
class SessionIO {
public:
    virtual ~SessionIO() = default;

    /// Fill `out[]` (up to `cap` entries) with directory names under
    /// `/adversary/sessions/`, newest-first by directory mtime. Returns the
    /// number of entries written (clamped to `cap`).
    virtual size_t listIds(SessionId* out, size_t cap) = 0;

    /// Read `meta.json` for `id`. Returns false if the file is missing or
    /// malformed (schema_version != 1, missing required fields).
    virtual bool readMeta(const SessionId& id, CurrentSession& out) = 0;

    /// Write `meta.json` for `session.id`, creating the directory if needed.
    /// Overwrites any existing file atomically (write-then-rename on device).
    virtual bool writeMeta(const CurrentSession& session) = 0;

    /// Remove `/adversary/sessions/<id>/` recursively. Returns true if the
    /// directory is gone afterwards (either removed or never existed).
    virtual bool removeSession(const SessionId& id) = 0;

    /// Progress callback: invoked after each file unlink during a
    /// recursive session-directory removal, with the cumulative file count
    /// so the UI can update a status line. Slice-0272.
    using DeleteProgress = std::function<void(size_t filesRemoved)>;

    /// Same as `removeSession(id)` but invokes `onStep` after every file
    /// unlink + yields between steps so a UI thread can animate a busy
    /// overlay instead of looking frozen. Default implementation ignores
    /// the callback and falls through to the atomic form, so stubs (test
    /// FakeIO) need no update.
    virtual bool removeSession(const SessionId& id, DeleteProgress onStep) {
        (void)onStep;
        return removeSession(id);
    }
};

/// Callback fired when a session is deleted, so other subsystems (e.g. the
/// capture manifest) can clear their references to its id. Pass `nullptr`
/// (the default) to skip the step. Reference clearing in the capture
/// manifest is deferred to a follow-up: this slice's manifest does not yet
/// carry a `session_tag` field, so there is nothing to clear here today.
using OnSessionDeleted = void (*)(const SessionId& id);

/// Callback fired when a session becomes the active one, so subsystems that
/// read `scope_csv` or other session fields can load their state. Added in
/// slice-0248 so `ScopeTable` can load the scope CSV at session start without
/// SessionStore itself knowing about the scope module. Fires on both
/// createSession and resumeSession.
using OnSessionActivated = void (*)(const CurrentSession& session);

/// Callback fired when the active session is ended (state flips to Ended).
/// Used by ScopeTable to clear its in-RAM table so matching returns to
/// "empty" between engagements.
using OnSessionEnded = void (*)();

/// Callback fired when a session is re-installed as active after a reboot
/// (slice-0250), after `OnSessionActivated`. A function pointer rather than an
/// EventBus event: the NDJSON writer that would log RESUMED_AFTER_REBOOT does
/// not exist yet.
using OnSessionResumed = void (*)(const CurrentSession& session);

class SessionStore {
public:
    /// Construct bound to the given backend (device SD or test stub). Not a
    /// singleton: the device build creates one at startup and owns it.
    explicit SessionStore(SessionIO& io);

    /// Create a new session. Fails if a session is already active (in RAM or,
    /// as an orphan not yet rehydrated, on disk), or if the
    /// backend write fails. Allocates a new SessionId formed from the
    /// device clock (`<yyyymmdd_hhmmss>`) and a 16-bit random nonce.
    bool createSession(const char* name,
                       const char* scope_csv_path,
                       bool redact_on_export,
                       clock::ClockSource source_at_start,
                       SessionId* out_id);

    /// Mark a session active again, clearing `ended_at` and bumping the resume
    /// bookkeeping (`resume_count`, `last_resumed_at`). Fails if the
    /// id does not exist on disk, if a different session is already active,
    /// or if the backend write fails.
    bool resumeSession(const SessionId& id);

    /// Flip the active session to `ended`, stamping `ended_at`. No-op if
    /// there is no active session.
    bool endSession();

    /// Remove `/adversary/sessions/<id>/` and clear the in-RAM handle if it
    /// pointed at `id`. Fires `onDeleted` if one is installed, so the
    /// capture manifest can null its references in the same pass.
    bool deleteSession(const SessionId& id);

    /// Same as `deleteSession(id)` but forwards a per-file progress
    /// callback to the backend so the UI can animate during the SD walk
    /// (slice-0272). The callback runs on the caller's thread between
    /// per-file yields.
    bool deleteSession(const SessionId& id, SessionIO::DeleteProgress onStep);

    /// Walk `/adversary/sessions/*/meta.json` (newest-first by directory
    /// mtime) and fill `out[]` up to `cap`. Returns the count written.
    size_t listSessions(SessionSummary* out, size_t cap);

    /// Non-owning view of the active session, or nullptr if none is active.
    const CurrentSession* currentSession() const;

    /// Install the capture-manifest cascade callback. The default is nullptr.
    void setOnSessionDeleted(OnSessionDeleted cb) { onDeleted_ = cb; }

    /// Install the session-activated callback (slice-0248). The default is
    /// nullptr. Fired at the end of createSession and resumeSession, after
    /// the in-RAM CurrentSession is in place.
    void setOnSessionActivated(OnSessionActivated cb) { onActivated_ = cb; }

    /// Install the resumed-after-reboot callback (slice-0250). Default nullptr.
    void setOnSessionResumed(OnSessionResumed cb) { onResumed_ = cb; }

    /// Install `session` as the in-RAM active session without any I/O and
    /// without the createSession invariants: the session already exists on
    /// disk (boot rehydration). Fires `onActivated` then `onResumed`.
    void installActiveFromDisk(const CurrentSession& session);

    /// Read one session's full meta (including resume bookkeeping).
    bool loadMeta(const SessionId& id, CurrentSession& out) { return io_.readMeta(id, out); }

    /// Persist `session`'s meta as-is, without touching the in-RAM handle.
    bool saveMeta(const CurrentSession& session) { return io_.writeMeta(session); }

    /// Install the session-ended callback (slice-0248). The default is
    /// nullptr. Fired at the end of endSession, after the state flip is
    /// persisted.
    void setOnSessionEnded(OnSessionEnded cb) { onEnded_ = cb; }

    /// Test seam: override the id generator. The default uses the device
    /// clock plus `esp_random()` (on-device) or a monotonic counter natively.
    using IdGenerator = void (*)(SessionId& out);
    void setIdGeneratorForTest(IdGenerator gen) { idGenerator_ = gen; }

    /// Test seam: override the HMAC key generator. The default fills 32 bytes
    /// from `esp_random()` on device. Signature is `void(char out_hex[65])`.
    using HmacGenerator = void (*)(char* out_hex, size_t cap);
    void setHmacGeneratorForTest(HmacGenerator gen) { hmacGenerator_ = gen; }

    /// Test seam: override the wall clock the store stamps meta.json with.
    using NowFn = time_t (*)();
    void setNowForTest(NowFn fn) { nowFn_ = fn; }

    /// Serialize `session` to a NUL-terminated JSON buffer. Public so tests
    /// can assert the schema directly without touching the filesystem.
    /// Returns the number of bytes written (excluding the NUL) or 0 on
    /// overflow.
    static size_t serializeMeta(const CurrentSession& session,
                                char* out_buf,
                                size_t cap);

    /// Parse the opposite direction. Returns false if `schema_version != 1`
    /// or any required field is missing.
    static bool parseMeta(const char* json, CurrentSession& out);

private:
    SessionIO& io_;
    bool hasCurrent_;
    CurrentSession current_;
    OnSessionDeleted onDeleted_;
    OnSessionActivated onActivated_;
    OnSessionEnded onEnded_;
    OnSessionResumed onResumed_;
    IdGenerator idGenerator_;
    HmacGenerator hmacGenerator_;
    NowFn nowFn_;

    void generateId_(SessionId& out) const;
    void generateHmac_(char* out_hex, size_t cap) const;
    time_t now_() const;
    bool diskHasActiveSession_();
};

}  // namespace session
}  // namespace adversary
