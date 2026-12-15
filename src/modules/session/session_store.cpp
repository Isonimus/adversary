/**
 * @file session_store.cpp
 * @brief On-SD session metadata store implementation.
 */

#include "modules/session/session_store.h"

#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#ifdef ESP32
#include <Arduino.h>
#include <esp_random.h>
#endif

namespace adversary {
namespace session {

namespace {

constexpr uint8_t SCHEMA_VERSION = 1;
constexpr size_t HMAC_KEY_BYTES = 32;
// MAX_RESUME_COUNT is defined in session_store.h (slice-0267) so the recorder
// can emit a saturation sidecar without duplicating the constant.
// Matches the listSessions walk ceiling: one fixed stack array, no growth.
constexpr size_t MAX_DISK_SCAN = 32;

// Default id generator: "<yyyymmdd_hhmmss>_<4hex>". Only called from the
// store itself, which has already clamped tests via setIdGeneratorForTest.
void defaultIdGenerator(SessionId& out) {
    std::time_t now = std::time(nullptr);
    struct tm tmbuf;
#ifdef _WIN32
    gmtime_s(&tmbuf, &now);
#else
    gmtime_r(&now, &tmbuf);
#endif
    uint16_t nonce = 0;
#ifdef ESP32
    nonce = static_cast<uint16_t>(esp_random() & 0xFFFFu);
#else
    static uint16_t counter = 0x1234;
    nonce = counter++;
#endif
    // Clamp components so gcc can prove each %0Nd/%04x fits; otherwise the int
    // tm_year+1900 is treated as full-width int and -Wformat-truncation= fires.
    const unsigned year = static_cast<unsigned>(tmbuf.tm_year + 1900) % 10000u;
    const unsigned mon  = static_cast<unsigned>(tmbuf.tm_mon + 1) % 100u;
    const unsigned day  = static_cast<unsigned>(tmbuf.tm_mday) % 100u;
    const unsigned hh   = static_cast<unsigned>(tmbuf.tm_hour) % 100u;
    const unsigned mm   = static_cast<unsigned>(tmbuf.tm_min) % 100u;
    const unsigned ss   = static_cast<unsigned>(tmbuf.tm_sec) % 100u;
    std::snprintf(out.value, SESSION_ID_LEN, "%04u%02u%02u_%02u%02u%02u_%04x",
                  year, mon, day, hh, mm, ss, nonce);
}

// Default HMAC generator: 32 random bytes -> 64 hex chars. Caller allocates
// a 65-char buffer (64 + NUL).
void defaultHmacGenerator(char* out_hex, size_t cap) {
    if (!out_hex || cap < SESSION_HMAC_HEX_LEN) {
        if (out_hex && cap > 0) out_hex[0] = '\0';
        return;
    }
    uint8_t key[HMAC_KEY_BYTES];
#ifdef ESP32
    for (size_t i = 0; i < HMAC_KEY_BYTES; i += 4) {
        uint32_t r = esp_random();
        std::memcpy(key + i, &r, 4);
    }
#else
    // Native default: monotonic byte pattern so tests that do not override
    // this helper still get a stable 64-hex string. Real randomness is
    // asserted in the on-device path only.
    static uint8_t seed = 0;
    for (size_t i = 0; i < HMAC_KEY_BYTES; ++i) key[i] = seed++;
#endif
    for (size_t i = 0; i < HMAC_KEY_BYTES; ++i) {
        std::snprintf(out_hex + i * 2, 3, "%02x", key[i]);
    }
    out_hex[SESSION_HMAC_HEX_LEN - 1] = '\0';
}

time_t defaultNow() { return std::time(nullptr); }

const char* stateToString(SessionState s) {
    return s == SessionState::Active ? "active" : "ended";
}

bool parseState(const char* s, SessionState& out) {
    if (!s) return false;
    if (!std::strcmp(s, "active")) { out = SessionState::Active; return true; }
    if (!std::strcmp(s, "ended"))  { out = SessionState::Ended;  return true; }
    return false;
}

bool parseClockSource(const char* s, clock::ClockSource& out) {
    if (!s) return false;
    if (!std::strcmp(s, "gps"))       { out = clock::ClockSource::GPS;       return true; }
    if (!std::strcmp(s, "ntp_prior")) { out = clock::ClockSource::NTP_PRIOR; return true; }
    if (!std::strcmp(s, "rtc_only"))  { out = clock::ClockSource::RTC_ONLY;  return true; }
    return false;
}

void copyField(char* dst, size_t cap, const char* src) {
    if (!src) { dst[0] = '\0'; return; }
    std::strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
}

}  // namespace

SessionStore::SessionStore(SessionIO& io)
    : io_(io)
    , hasCurrent_(false)
    , current_{}
    , onDeleted_(nullptr)
    , onActivated_(nullptr)
    , onEnded_(nullptr)
    , onResumed_(nullptr)
    , idGenerator_(defaultIdGenerator)
    , hmacGenerator_(defaultHmacGenerator)
    , nowFn_(defaultNow) {}

void SessionStore::generateId_(SessionId& out) const { idGenerator_(out); }
void SessionStore::generateHmac_(char* out, size_t cap) const { hmacGenerator_(out, cap); }
time_t SessionStore::now_() const { return nowFn_(); }

size_t SessionStore::serializeMeta(const CurrentSession& s, char* out_buf, size_t cap) {
    // ArduinoJson v7 moved to JsonDocument (the capped doc types are
    // deprecated aliases). Memory is bounded by the META_JSON_CAP write
    // budget enforced below, which matches the slice's "<1 KB" target.
    JsonDocument doc;
    doc["schema_version"] = SCHEMA_VERSION;
    doc["id"] = s.id.value;
    doc["name"] = s.name;
    doc["state"] = stateToString(s.state);
    doc["created_at"] = static_cast<uint32_t>(s.created_at);
    // ended_at is 0 while active, non-zero after end. ArduinoJson writes 0 as a
    // plain number, not null, which keeps the schema rectangular for downstream
    // parsers (one field, one type).
    doc["ended_at"] = static_cast<uint32_t>(s.ended_at);
    doc["scope_csv"] = s.scope_csv;
    doc["redact_on_export"] = s.redact_on_export;
    doc["clock_source_at_start"] = clock::toString(s.clock_source_at_start);
    doc["hmac_key_hex"] = s.hmac_key_hex;
    doc["last_resumed_at"] = static_cast<uint32_t>(s.last_resumed_at);
    doc["resume_count"] = s.resume_count;
    // days[] is reserved for the per-day NDJSON rotation slice (ADR-0246
    // decision 8). Emit an empty array so the schema is complete from day
    // one; the v7 subscript-to form replaces the deprecated createNestedArray.
    doc["days"].to<JsonArray>();

    const size_t n = serializeJson(doc, out_buf, cap);
    if (n == 0 || n >= cap) return 0;
    return n;
}

bool SessionStore::parseMeta(const char* json, CurrentSession& out) {
    if (!json) return false;
    JsonDocument doc;
    const DeserializationError err = deserializeJson(doc, json);
    if (err) return false;
    if (doc["schema_version"].as<uint8_t>() != SCHEMA_VERSION) return false;
    const char* id = doc["id"].as<const char*>();
    const char* name = doc["name"].as<const char*>();
    const char* state = doc["state"].as<const char*>();
    const char* scope = doc["scope_csv"].as<const char*>();
    const char* cks = doc["clock_source_at_start"].as<const char*>();
    const char* hmac = doc["hmac_key_hex"].as<const char*>();
    if (!id || !state || !cks || !hmac) return false;
    // scope_csv may be ""; name may be ""; both are permitted but must exist.
    if (!name) name = "";
    if (!scope) scope = "";

    SessionState st;
    clock::ClockSource ck;
    if (!parseState(state, st)) return false;
    if (!parseClockSource(cks, ck)) return false;

    copyField(out.id.value, SESSION_ID_LEN, id);
    copyField(out.name, SESSION_NAME_LEN, name);
    copyField(out.scope_csv, SESSION_SCOPE_PATH_LEN, scope);
    out.state = st;
    out.clock_source_at_start = ck;
    out.created_at = static_cast<time_t>(doc["created_at"].as<uint32_t>());
    out.ended_at = static_cast<time_t>(doc["ended_at"].as<uint32_t>());
    out.redact_on_export = doc["redact_on_export"].as<bool>();
    copyField(out.hmac_key_hex, SESSION_HMAC_HEX_LEN, hmac);
    // Missing on pre-slice-0250 metas: ArduinoJson yields 0, the correct
    // "never resumed" default.
    out.last_resumed_at = static_cast<time_t>(doc["last_resumed_at"].as<uint32_t>());
    out.resume_count = doc["resume_count"].as<uint8_t>();
    return true;
}

bool SessionStore::createSession(const char* name,
                                 const char* scope_csv_path,
                                 bool redact_on_export,
                                 clock::ClockSource source_at_start,
                                 SessionId* out_id) {
    // Fail loud (CLAUDE.md §3): refusing a second active session instead of
    // silently retiring the first is the only way the caller finds out their
    // state model is off. endSession() must come first.
    if (hasCurrent_) return false;
    // An Active meta on disk that is not in RAM is an unrehydrated orphan
    // (slice-0250): stacking a second [REC] session on it is the bug this
    // closes, so refuse rather than guess.
    if (diskHasActiveSession_()) return false;

    CurrentSession s{};
    generateId_(s.id);
    copyField(s.name, SESSION_NAME_LEN, name ? name : "");
    copyField(s.scope_csv, SESSION_SCOPE_PATH_LEN, scope_csv_path ? scope_csv_path : "");
    s.redact_on_export = redact_on_export;
    s.clock_source_at_start = source_at_start;
    s.state = SessionState::Active;
    s.created_at = now_();
    s.ended_at = 0;
    generateHmac_(s.hmac_key_hex, SESSION_HMAC_HEX_LEN);

    if (!io_.writeMeta(s)) return false;

    current_ = s;
    hasCurrent_ = true;
    if (out_id) *out_id = s.id;
    if (onActivated_) onActivated_(current_);
    return true;
}

bool SessionStore::resumeSession(const SessionId& id) {
    if (hasCurrent_) return false;
    CurrentSession s{};
    if (!io_.readMeta(id, s)) return false;
    s.state = SessionState::Active;
    s.ended_at = 0;
    s.last_resumed_at = now_();
    if (s.resume_count < MAX_RESUME_COUNT) ++s.resume_count;
    if (!io_.writeMeta(s)) return false;
    current_ = s;
    hasCurrent_ = true;
    if (onActivated_) onActivated_(current_);
    return true;
}

void SessionStore::installActiveFromDisk(const CurrentSession& session) {
    current_ = session;
    hasCurrent_ = true;
    if (onActivated_) onActivated_(current_);
    if (onResumed_) onResumed_(current_);
}

bool SessionStore::diskHasActiveSession_() {
    SessionId ids[MAX_DISK_SCAN];
    const size_t n = io_.listIds(ids, MAX_DISK_SCAN);
    for (size_t i = 0; i < n; ++i) {
        CurrentSession s{};
        if (io_.readMeta(ids[i], s) && s.state == SessionState::Active) return true;
    }
    return false;
}

bool SessionStore::endSession() {
    if (!hasCurrent_) return false;
    current_.state = SessionState::Ended;
    current_.ended_at = now_();
    if (!io_.writeMeta(current_)) return false;
    hasCurrent_ = false;
    if (onEnded_) onEnded_();
    return true;
}

bool SessionStore::deleteSession(const SessionId& id) {
    return deleteSession(id, nullptr);
}

bool SessionStore::deleteSession(const SessionId& id,
                                 SessionIO::DeleteProgress onStep) {
    const bool wasCurrent =
        hasCurrent_ && std::strcmp(current_.id.value, id.value) == 0;
    const bool removed = onStep ? io_.removeSession(id, onStep) : io_.removeSession(id);
    if (!removed) return false;
    if (wasCurrent) {
        // slice-0263: fire the end cascade BEFORE clearing current_ so the recorder
        // has a valid writer_ to emit session.end, and ScopeTable + CaptureRegistry
        // clear their session-scoped state. Without this, deleting the active
        // session left the recorder writing to the orphan directory and tagged
        // new captures against a dead id.
        if (onEnded_) onEnded_();
        hasCurrent_ = false;
        current_ = CurrentSession{};
    }
    if (onDeleted_) onDeleted_(id);
    return true;
}

size_t SessionStore::listSessions(SessionSummary* out, size_t cap) {
    if (!out || cap == 0) return 0;
    // Pull ids newest-first from the backend (it owns the ordering semantic),
    // then enrich each with meta.json fields. Entries whose meta.json fails
    // to parse are skipped rather than aborting the whole walk: one corrupt
    // directory should not take out the operator's entire session list.
    // Buffer the ids in a fixed-cap stack array so the id stride is never
    // conflated with sizeof(SessionSummary) (a bug fixed between v1 and v2).
    // MAX_LISTED_SESSIONS matches SessionsScreen's own cap; the hard ceiling
    // here keeps the store's walk bounded even if callers ever pass a larger
    // `cap`.
    constexpr size_t kMaxList = 32;
    SessionId ids[kMaxList];
    const size_t walk_cap = cap < kMaxList ? cap : kMaxList;
    const size_t n = io_.listIds(ids, walk_cap);
    size_t written = 0;
    for (size_t i = 0; i < n; ++i) {
        CurrentSession s{};
        if (!io_.readMeta(ids[i], s)) continue;
        out[written].id = s.id;
        copyField(out[written].name, SESSION_NAME_LEN, s.name);
        copyField(out[written].scope_csv, SESSION_SCOPE_PATH_LEN, s.scope_csv);
        out[written].created_at = s.created_at;
        out[written].ended_at = s.ended_at;
        out[written].state = s.state;
        ++written;
    }
    return written;
}

const CurrentSession* SessionStore::currentSession() const {
    return hasCurrent_ ? &current_ : nullptr;
}

}  // namespace session
}  // namespace adversary
