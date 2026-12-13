/**
 * @file scope_table.h
 * @brief Pure in-RAM engagement-scope table and in_scope() helper (slice-0248).
 *
 * Second slice under the ADR-0246 SessionRecorder epic. SessionsScreen (slice-0247)
 * already captures `CurrentSession.scope_csv` (the operator-picked CSV path);
 * this module parses the file into a fixed-cap `Entry entries[MAX_SCOPE_ENTRIES]`
 * and exposes `in_scope(Target)` as the single yes/no primitive every follower
 * slice (REC indicator, NDJSON `in_scope` field, autohunt pre-gate, PMF-badge,
 * warned-then-logged enforcement) reads.
 *
 * Heap posture (CLAUDE.md §3.5):
 *   - Steady state: 32 * sizeof(Entry) ~ 2.5 KB resident while a session is
 *     active; zero otherwise (table is cleared on session end).
 *   - Peak during load(): one caller-side 160-byte line buffer per readLines
 *     callback. No allocation grows with file size.
 *   - Contiguous ask: none above 8 KB. Runs comfortably under the post-WiFi
 *     43 KB ceiling, so loading a scope mid-engagement is safe.
 *
 * The parser is a pure core over a `ScopeIO` backend (the SessionIO shape from
 * slice-0247); native tests exercise it without Arduino SD.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {
namespace scope {

// ADR-0246 §Memory posture: 32 entries sized for small team engagements; above
// that the loader truncates and emits SCOPE_TRUNCATED once.
constexpr size_t MAX_SCOPE_ENTRIES = 32;
// Operator-visible tag per row, truncated on parse. 32 chars matches the
// SESSION_NAME_LEN width operators already see in the UI.
constexpr size_t SCOPE_NOTE_LEN = 32;
// SSIDs are 1-32 bytes per 802.11; +1 for NUL.
constexpr size_t SCOPE_SSID_LEN = 33;
// BSSIDs are always 6 bytes; a prefix is 1-5 bytes (shorter than a full BSSID
// by construction, so we store up to 5 and tag with a length).
constexpr size_t SCOPE_BSSID_LEN = 6;
constexpr size_t SCOPE_BSSID_PREFIX_MAX = 5;
// Per CSV line input cap. Rows above this are a SCOPE_BAD_ROW: the SD backend
// uses the same width.
constexpr size_t SCOPE_LINE_MAX = 160;
// Channel bounds: 1..196 leaves room for 5 GHz and 6 GHz plans.
constexpr uint8_t SCOPE_CHANNEL_MIN = 1;
constexpr uint8_t SCOPE_CHANNEL_MAX = 196;

enum class EntryKind : uint8_t { Ssid, Bssid, BssidPrefix, ChannelRange };

struct Entry {
    EntryKind kind;
    union {
        char    ssid[SCOPE_SSID_LEN];
        uint8_t bssid[SCOPE_BSSID_LEN];
        struct { uint8_t bytes[SCOPE_BSSID_PREFIX_MAX]; uint8_t len; } bssid_prefix;
        struct { uint8_t lo; uint8_t hi; }                              channel_range;
    };
    char note[SCOPE_NOTE_LEN];
};

/// Caller-built tagged union naming what to test against the table.
struct Target {
    enum class Kind : uint8_t { Ssid, Bssid, Channel } kind;
    union {
        const char* ssid_ptr;
        struct { uint8_t bytes[SCOPE_BSSID_LEN]; } bssid_val;
        uint8_t channel_val;
    };

    static Target ssid(const char* s);
    static Target bssid(uint8_t a, uint8_t b, uint8_t c,
                        uint8_t d, uint8_t e, uint8_t f);
    static Target channel(uint8_t ch);
};

/// Filesystem seam: one call pulls every non-empty, non-comment line out of
/// the scope CSV. Mirrors slice-0247's SessionIO backend split.
class ScopeIO {
public:
    virtual ~ScopeIO() = default;

    /// Read the CSV at `path` and invoke `on_line(text, line_no, ctx)` for
    /// every non-empty, non-comment line. Returns false if the file is
    /// missing or unreadable; true even if the file is empty (an empty
    /// scope is legal per ADR-0246 decision 4).
    virtual bool readLines(const char* path,
                           void (*on_line)(const char* text, size_t line_no, void* ctx),
                           void* ctx) = 0;
};

/// Test-replaceable logging seam. Device code wires this to a thin
/// `log_i`-calling trampoline; tests capture into a vector. Native unit tests
/// cannot link `<Arduino.h>`, which is why parsing does not call `log_i`
/// directly. A nullptr logger (the default) silently drops messages.
using ScopeLogger = void (*)(const char* msg);
void setScopeLogger(ScopeLogger fn);

class ScopeTable {
public:
    static ScopeTable& instance();

    /// Parse `path` via `io` into the table; previous contents are cleared
    /// before parsing. An empty or null `path` clears the table and returns
    /// true (ADR-0246 decision 4: empty scope is legal and matches nothing).
    bool load(ScopeIO& io, const char* path);

    /// Zero the table. Called on session end.
    void clear();

    /// Single yes/no primitive consumed by every ADR-0246 follower slice.
    bool in_scope(const Target& t) const;

    /// Current entry count (for tests and the future REC status line).
    size_t size() const;

private:
    ScopeTable();
    Entry entries_[MAX_SCOPE_ENTRIES];
    size_t count_;
};

}  // namespace scope
}  // namespace adversary
