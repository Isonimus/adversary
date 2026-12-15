/**
 * @file scope_table.cpp
 * @brief Pure engagement-scope CSV parser and in_scope() matcher (slice-0248).
 *
 * The grammar is the one spelled out in the slice:
 *   # comment lines allowed
 *   kind,value,note
 * where kind is one of {ssid,bssid,bssid_prefix,channel_range}. Per-kind
 * validators run on tokenised fields; any failure logs a one-line
 * SCOPE_BAD_ROW and the row is skipped (CLAUDE.md §3 "fail loud" applies to
 * each row, not to the whole file: the operator should not have their
 * engagement gated on a single typo).
 *
 * No Arduino include: this translation unit links natively for the
 * test_scope_table suite. The logger seam (setScopeLogger) is how device
 * builds route emissions to `log_i` without pulling that symbol into the
 * native binary.
 */

#include "modules/session/scope_table.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace adversary {
namespace scope {

namespace {

// Logger slot: nullptr = silent (the native default; tests install a capture).
ScopeLogger g_logger = nullptr;

void emitLog(const char* msg) {
    if (g_logger && msg) g_logger(msg);
}

// Lowercase ASCII compare; CSV kind keywords are ASCII-only.
bool eqIgnoreCase(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        const char ca = static_cast<char>(std::tolower(static_cast<unsigned char>(*a)));
        const char cb = static_cast<char>(std::tolower(static_cast<unsigned char>(*b)));
        if (ca != cb) return false;
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

// Trim leading/trailing ASCII whitespace in place by moving pointers.
void trimInPlace(char* s) {
    if (!s) return;
    size_t n = std::strlen(s);
    while (n > 0 && std::isspace(static_cast<unsigned char>(s[n - 1]))) {
        s[--n] = '\0';
    }
    size_t lead = 0;
    while (s[lead] && std::isspace(static_cast<unsigned char>(s[lead]))) ++lead;
    if (lead > 0) std::memmove(s, s + lead, n - lead + 1);
}

// Tokenise a line on the first two commas into (kind,value,note). The note
// is everything after the second comma verbatim (trailing newlines already
// stripped by the ScopeIO backend). Returns false if there is no first comma.
bool splitThreeCols(char* line, char*& kind, char*& value, char*& note) {
    kind = line;
    char* first = std::strchr(line, ',');
    if (!first) return false;
    *first = '\0';
    value = first + 1;
    char* second = std::strchr(value, ',');
    static char empty_note[1] = {'\0'};
    if (second) {
        *second = '\0';
        note = second + 1;
        trimInPlace(note);
    } else {
        // Note column omitted entirely: treat as empty. Point at a static
        // mutable zero so later trim passes never touch a string literal.
        empty_note[0] = '\0';
        note = empty_note;
    }
    trimInPlace(kind);
    trimInPlace(value);
    return true;
}

// Parse one hex byte "AA" (two chars, case-insensitive). Returns false if the
// input is not exactly two hex digits.
bool parseHexByte(const char* s, uint8_t& out) {
    if (!s || !std::isxdigit(static_cast<unsigned char>(s[0]))
           || !std::isxdigit(static_cast<unsigned char>(s[1]))
           || s[2] != '\0') {
        return false;
    }
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    out = static_cast<uint8_t>((hexVal(s[0]) << 4) | hexVal(s[1]));
    return true;
}

// Parse a colon-separated byte string into up to `max_bytes` bytes. `out_len`
// gets the number parsed. Returns false on a malformed byte or the wrong
// count.
bool parseColonBytes(const char* s, uint8_t* out, size_t max_bytes,
                     size_t min_bytes, size_t& out_len) {
    if (!s) return false;
    char buf[64];
    std::strncpy(buf, s, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    out_len = 0;
    char* save = nullptr;
    for (char* tok = ::strtok_r(buf, ":", &save);
         tok != nullptr;
         tok = ::strtok_r(nullptr, ":", &save)) {
        if (out_len >= max_bytes) return false;
        uint8_t b = 0;
        if (!parseHexByte(tok, b)) return false;
        out[out_len++] = b;
    }
    return out_len >= min_bytes && out_len <= max_bytes;
}

bool parseChannelRange(const char* s, uint8_t& lo, uint8_t& hi) {
    if (!s || !*s) return false;
    // Accept "N" or "N-M".
    int a = 0, b = 0;
    const char* dash = std::strchr(s, '-');
    if (dash) {
        if (std::sscanf(s, "%d-%d", &a, &b) != 2) return false;
    } else {
        if (std::sscanf(s, "%d", &a) != 1) return false;
        b = a;
    }
    if (a < SCOPE_CHANNEL_MIN || b > SCOPE_CHANNEL_MAX || a > b) return false;
    lo = static_cast<uint8_t>(a);
    hi = static_cast<uint8_t>(b);
    return true;
}

void copyNote(char* dst, const char* src) {
    if (!src) { dst[0] = '\0'; return; }
    std::strncpy(dst, src, SCOPE_NOTE_LEN - 1);
    dst[SCOPE_NOTE_LEN - 1] = '\0';
}

bool buildEntry(const char* kind, const char* value, const char* note,
                size_t line_no, Entry& out) {
    char reason[64];
    reason[0] = '\0';

    if (eqIgnoreCase(kind, "ssid")) {
        const size_t vlen = value ? std::strlen(value) : 0;
        if (vlen == 0 || vlen >= SCOPE_SSID_LEN) {
            std::snprintf(reason, sizeof(reason), "ssid length %u", static_cast<unsigned>(vlen));
        } else {
            out.kind = EntryKind::Ssid;
            std::memset(out.ssid, 0, SCOPE_SSID_LEN);
            std::strncpy(out.ssid, value, SCOPE_SSID_LEN - 1);
            copyNote(out.note, note);
            return true;
        }
    } else if (eqIgnoreCase(kind, "bssid")) {
        size_t n = 0;
        uint8_t bytes[SCOPE_BSSID_LEN] = {0};
        if (!parseColonBytes(value, bytes, SCOPE_BSSID_LEN, SCOPE_BSSID_LEN, n)) {
            std::snprintf(reason, sizeof(reason), "malformed bssid");
        } else {
            out.kind = EntryKind::Bssid;
            std::memcpy(out.bssid, bytes, SCOPE_BSSID_LEN);
            copyNote(out.note, note);
            return true;
        }
    } else if (eqIgnoreCase(kind, "bssid_prefix")) {
        size_t n = 0;
        uint8_t bytes[SCOPE_BSSID_PREFIX_MAX] = {0};
        if (!parseColonBytes(value, bytes, SCOPE_BSSID_PREFIX_MAX, 1, n)) {
            std::snprintf(reason, sizeof(reason), "malformed bssid_prefix");
        } else {
            out.kind = EntryKind::BssidPrefix;
            std::memset(out.bssid_prefix.bytes, 0, SCOPE_BSSID_PREFIX_MAX);
            std::memcpy(out.bssid_prefix.bytes, bytes, n);
            out.bssid_prefix.len = static_cast<uint8_t>(n);
            copyNote(out.note, note);
            return true;
        }
    } else if (eqIgnoreCase(kind, "channel_range")) {
        uint8_t lo = 0, hi = 0;
        if (!parseChannelRange(value, lo, hi)) {
            std::snprintf(reason, sizeof(reason), "bad channel_range");
        } else {
            out.kind = EntryKind::ChannelRange;
            out.channel_range.lo = lo;
            out.channel_range.hi = hi;
            copyNote(out.note, note);
            return true;
        }
    } else {
        // Cap the echoed kind so a long caller-supplied string cannot truncate
        // the rest of the reason (gcc -Wformat-truncation=). 32 chars is well
        // over any legitimate kind token and leaves room for the frame.
        std::snprintf(reason, sizeof(reason), "unknown kind '%.32s'", kind ? kind : "");
    }

    char msg[128];
    std::snprintf(msg, sizeof(msg), "SCOPE_BAD_ROW: line %u, %s",
                  static_cast<unsigned>(line_no), reason);
    emitLog(msg);
    return false;
}

// Parse context handed through the ScopeIO::readLines callback.
struct LoadCtx {
    Entry* entries;
    size_t cap;
    size_t count;
    bool truncated_logged;
};

void onLineCallback(const char* text, size_t line_no, void* raw) {
    auto* ctx = static_cast<LoadCtx*>(raw);
    if (!ctx || !text) return;

    // Enforce the per-line input cap. Longer rows are a SCOPE_BAD_ROW: the
    // SD backend gives us a bounded buffer anyway, but tests can hand us a
    // longer string and we fail loud on it rather than silently truncate.
    if (std::strlen(text) >= SCOPE_LINE_MAX) {
        char msg[96];
        std::snprintf(msg, sizeof(msg),
                      "SCOPE_BAD_ROW: line %u, over %u chars",
                      static_cast<unsigned>(line_no),
                      static_cast<unsigned>(SCOPE_LINE_MAX));
        emitLog(msg);
        return;
    }

    if (ctx->count >= ctx->cap) {
        if (!ctx->truncated_logged) {
            char msg[96];
            std::snprintf(msg, sizeof(msg),
                          "SCOPE_TRUNCATED: at %u entries, dropping remainder",
                          static_cast<unsigned>(ctx->cap));
            emitLog(msg);
            ctx->truncated_logged = true;
        }
        return;
    }

    char line_buf[SCOPE_LINE_MAX];
    std::strncpy(line_buf, text, SCOPE_LINE_MAX - 1);
    line_buf[SCOPE_LINE_MAX - 1] = '\0';

    char *kind = nullptr, *value = nullptr, *note = nullptr;
    if (!splitThreeCols(line_buf, kind, value, note)) {
        char msg[96];
        std::snprintf(msg, sizeof(msg),
                      "SCOPE_BAD_ROW: line %u, missing comma",
                      static_cast<unsigned>(line_no));
        emitLog(msg);
        return;
    }

    Entry e{};
    if (buildEntry(kind, value, note, line_no, e)) {
        ctx->entries[ctx->count++] = e;
    }
}

}  // namespace

// --- Target constructors -----------------------------------------------------

Target Target::ssid(const char* s) {
    Target t{};
    t.kind = Kind::Ssid;
    t.ssid_ptr = s;
    return t;
}

Target Target::bssid(uint8_t a, uint8_t b, uint8_t c,
                     uint8_t d, uint8_t e, uint8_t f) {
    Target t{};
    t.kind = Kind::Bssid;
    t.bssid_val.bytes[0] = a;
    t.bssid_val.bytes[1] = b;
    t.bssid_val.bytes[2] = c;
    t.bssid_val.bytes[3] = d;
    t.bssid_val.bytes[4] = e;
    t.bssid_val.bytes[5] = f;
    return t;
}

Target Target::channel(uint8_t ch) {
    Target t{};
    t.kind = Kind::Channel;
    t.channel_val = ch;
    return t;
}

// --- Logger seam -------------------------------------------------------------

void setScopeLogger(ScopeLogger fn) { g_logger = fn; }

// --- ScopeTable --------------------------------------------------------------

ScopeTable::ScopeTable() : count_(0) {
    std::memset(entries_, 0, sizeof(entries_));
}

ScopeTable& ScopeTable::instance() {
    static ScopeTable inst;
    return inst;
}

void ScopeTable::clear() {
    std::memset(entries_, 0, sizeof(entries_));
    count_ = 0;
}

bool ScopeTable::load(ScopeIO& io, const char* path) {
    clear();
    // Empty/null path: table stays empty, call succeeds. ADR-0246 decision 4
    // treats an empty scope as "matches nothing": the clear() above is the
    // whole deliverable for this path.
    if (!path || path[0] == '\0') return true;

    LoadCtx ctx{entries_, MAX_SCOPE_ENTRIES, 0, false};
    const bool ok = io.readLines(path, onLineCallback, &ctx);
    if (!ok) {
        // Failed to open or read the file. Leave the table empty and report;
        // the session still starts, matching nothing until the operator fixes
        // the file.
        char msg[96];
        std::snprintf(msg, sizeof(msg), "SCOPE_READ_FAIL: %s", path);
        emitLog(msg);
        count_ = 0;
        return false;
    }
    count_ = ctx.count;
    char msg[96];
    std::snprintf(msg, sizeof(msg), "SCOPE_LOADED: %u entries from %s",
                  static_cast<unsigned>(count_), path);
    emitLog(msg);
    return true;
}

size_t ScopeTable::size() const { return count_; }

bool ScopeTable::in_scope(const Target& t) const {
    if (count_ == 0) return false;
    for (size_t i = 0; i < count_; ++i) {
        const Entry& e = entries_[i];
        switch (t.kind) {
            case Target::Kind::Ssid:
                if (e.kind == EntryKind::Ssid && t.ssid_ptr &&
                    std::strcmp(e.ssid, t.ssid_ptr) == 0) {
                    return true;
                }
                break;
            case Target::Kind::Bssid:
                if (e.kind == EntryKind::Bssid &&
                    std::memcmp(e.bssid, t.bssid_val.bytes, SCOPE_BSSID_LEN) == 0) {
                    return true;
                }
                if (e.kind == EntryKind::BssidPrefix &&
                    e.bssid_prefix.len <= SCOPE_BSSID_LEN &&
                    std::memcmp(e.bssid_prefix.bytes, t.bssid_val.bytes,
                                e.bssid_prefix.len) == 0) {
                    return true;
                }
                break;
            case Target::Kind::Channel:
                if (e.kind == EntryKind::ChannelRange &&
                    t.channel_val >= e.channel_range.lo &&
                    t.channel_val <= e.channel_range.hi) {
                    return true;
                }
                break;
        }
    }
    return false;
}

}  // namespace scope
}  // namespace adversary
