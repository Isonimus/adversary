/**
 * @file sd_session_io.cpp
 * @brief Arduino-SD backed SessionIO implementation.
 *
 * Directory layout: `/adversary/sessions/<id>/meta.json`. `listIds()` walks
 * the top-level sessions dir, keeping only subdirectories; the ordering is
 * sorted newest-first by directory mtime in a fixed-cap array (no heap).
 * `removeSession()` deletes every file inside the dir, then the dir itself:
 * the slice does not touch pcaps in `/adversary/captures/`, so the delete
 * scope is intentionally narrow (ADR-0246 decision 1).
 */

#ifdef ESP32

#include "modules/session/sd_session_io.h"

#include "config/config.h"
#include "utils/log.h"

#include <Arduino.h>
#include <FS.h>
#include <SD.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace adversary {
namespace session {

namespace {

constexpr const char* SESSIONS_ROOT = "/adversary/sessions";
constexpr const char* META_FILENAME = "meta.json";
constexpr size_t META_BUF_CAP = 1536;

void sessionDir(const SessionId& id, char* out, size_t cap) {
    std::snprintf(out, cap, "%s/%s", SESSIONS_ROOT, id.value);
}

void metaPath(const SessionId& id, char* out, size_t cap) {
    std::snprintf(out, cap, "%s/%s/%s", SESSIONS_ROOT, id.value, META_FILENAME);
}

bool ensureSessionsRoot() {
    if (SD.exists(SESSIONS_ROOT)) return true;
    // mkdir does not auto-create parents on the Arduino SD driver, so we
    // create /adversary first if needed. Fail loud: an SD that cannot hold
    // the sessions tree is a hardware condition the caller must handle, not
    // one this layer silently papers over (CLAUDE.md §3).
    if (!SD.exists(config::SD_BASE_PATH)) {
        if (!SD.mkdir(config::SD_BASE_PATH)) return false;
    }
    return SD.mkdir(SESSIONS_ROOT);
}

bool removeDirRecursive(const char* path) {
    File dir = SD.open(path);
    if (!dir) return true;  // already gone
    if (!dir.isDirectory()) { dir.close(); return SD.remove(path); }
    File entry = dir.openNextFile();
    while (entry) {
        char child[128];
        std::snprintf(child, sizeof(child), "%s/%s", path, entry.name());
        const bool isDir = entry.isDirectory();
        entry.close();
        if (isDir) {
            if (!removeDirRecursive(child)) { dir.close(); return false; }
        } else {
            if (!SD.remove(child)) { dir.close(); return false; }
        }
        entry = dir.openNextFile();
    }
    dir.close();
    return SD.rmdir(path);
}

/// slice-0272: identical walk to removeDirRecursive but invokes `onStep`
/// after each file unlink and yields between steps so the UI task can
/// animate a busy overlay. `counter` threads through the recursion so the
/// callback sees the cumulative file count, not the per-directory one.
bool removeDirRecursiveWithProgress(const char* path,
                                    SessionIO::DeleteProgress& onStep,
                                    size_t& counter) {
    File dir = SD.open(path);
    if (!dir) return true;
    if (!dir.isDirectory()) {
        dir.close();
        const bool ok = SD.remove(path);
        if (ok) { ++counter; onStep(counter); yield(); }
        return ok;
    }
    File entry = dir.openNextFile();
    while (entry) {
        char child[128];
        std::snprintf(child, sizeof(child), "%s/%s", path, entry.name());
        const bool isDir = entry.isDirectory();
        entry.close();
        if (isDir) {
            if (!removeDirRecursiveWithProgress(child, onStep, counter)) {
                dir.close();
                return false;
            }
        } else {
            if (!SD.remove(child)) { dir.close(); return false; }
            ++counter;
            onStep(counter);
            yield();
        }
        entry = dir.openNextFile();
    }
    dir.close();
    return SD.rmdir(path);
}

}  // namespace

SdSessionIO::SdSessionIO() {}

size_t SdSessionIO::listIds(SessionId* out, size_t cap) {
    if (!out || cap == 0) return 0;
    if (!SD.exists(SESSIONS_ROOT)) return 0;

    // Fixed-cap pairs: (id, mtime). We overwrite the oldest slot once the
    // array is full, so nothing grows with field data (CLAUDE.md §3.5).
    struct Row { SessionId id; uint32_t mtime; };
    Row rows[32];
    size_t n = 0;

    File root = SD.open(SESSIONS_ROOT);
    if (!root) return 0;
    File entry = root.openNextFile();
    while (entry && n < sizeof(rows) / sizeof(rows[0])) {
        if (entry.isDirectory()) {
            std::snprintf(rows[n].id.value, SESSION_ID_LEN, "%s", entry.name());
            rows[n].mtime = static_cast<uint32_t>(entry.getLastWrite());
            ++n;
        }
        entry.close();
        entry = root.openNextFile();
    }
    if (entry) entry.close();
    root.close();

    // Sort newest-first by mtime (stable not required: ids differ by a 4-hex
    // nonce even within the same second).
    std::sort(rows, rows + n,
              [](const Row& a, const Row& b) { return a.mtime > b.mtime; });

    const size_t out_n = (n < cap) ? n : cap;
    for (size_t i = 0; i < out_n; ++i) out[i] = rows[i].id;
    return out_n;
}

bool SdSessionIO::readMeta(const SessionId& id, CurrentSession& out) {
    char path[128];
    metaPath(id, path, sizeof(path));
    File f = SD.open(path, FILE_READ);
    if (!f) return false;
    char buf[META_BUF_CAP];
    const size_t n = f.readBytes(buf, sizeof(buf) - 1);
    f.close();
    buf[n] = '\0';
    return SessionStore::parseMeta(buf, out);
}

bool SdSessionIO::writeMeta(const CurrentSession& session) {
    if (!ensureSessionsRoot()) return false;
    char dir[128];
    sessionDir(session.id, dir, sizeof(dir));
    if (!SD.exists(dir)) {
        if (!SD.mkdir(dir)) return false;
    }
    char path[128];
    metaPath(session.id, path, sizeof(path));
    char buf[META_BUF_CAP];
    const size_t n = SessionStore::serializeMeta(session, buf, sizeof(buf));
    if (n == 0) return false;

    // Write-then-rename over a temp sibling so a crash mid-write leaves the
    // previous meta.json intact. The temp name includes ".tmp" to keep it out
    // of listSessions, which does not open non-dir entries. Buffer sized to
    // hold `path` plus ".tmp" so gcc -Wformat-truncation= is satisfied.
    char tmp[sizeof(path) + 4];
    std::snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    File f = SD.open(tmp, FILE_WRITE);
    if (!f) return false;
    const size_t w = f.write(reinterpret_cast<const uint8_t*>(buf), n);
    f.close();
    if (w != n) { SD.remove(tmp); return false; }
    if (SD.exists(path)) SD.remove(path);
    return SD.rename(tmp, path);
}

bool SdSessionIO::removeSession(const SessionId& id) {
    char dir[128];
    sessionDir(id, dir, sizeof(dir));
    return removeDirRecursive(dir);
}

bool SdSessionIO::removeSession(const SessionId& id, DeleteProgress onStep) {
    if (!onStep) return removeSession(id);
    char dir[128];
    sessionDir(id, dir, sizeof(dir));
    size_t counter = 0;
    return removeDirRecursiveWithProgress(dir, onStep, counter);
}

}  // namespace session
}  // namespace adversary

#endif  // ESP32
