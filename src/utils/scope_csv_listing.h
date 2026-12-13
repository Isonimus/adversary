/**
 * @file scope_csv_listing.h
 * @brief Pure ordering helper for the scope-CSV picker (slice-0247).
 *
 * The on-device `ScopeCsvPickerScreen` walks /adversary/config .csv files and
 * drives a list widget. The directory walk itself needs Arduino SD, but the
 * sort-by-mtime-desc step is pure: this helper takes a caller-filled array
 * of `(name, mtime)` entries and orders it newest-first in place, so the
 * screen's sort step can be unit-tested without a filesystem.
 *
 * Split out as a free helper (not a shared component) because the slice is
 * instance one; promotion to a shared picker is deferred to the dashboard
 * follow-up per CLAUDE.md §3 rule-of-three (noted in the slice's Design
 * section under "Existing code considered").
 */

#pragma once

#include <cstddef>
#include <ctime>

namespace adversary {
namespace scope_csv {

constexpr size_t MAX_LISTED_CSVS = 16;
constexpr size_t SCOPE_NAME_LEN = 64;

struct Entry {
    char name[SCOPE_NAME_LEN];  // basename including the .csv extension
    time_t mtime;               // seconds since epoch
};

/// In-place insertion sort of `entries[0..n)` by mtime descending (newest
/// first). Stable within equal mtimes.
void sortByMtimeDesc(Entry* entries, size_t n);

}  // namespace scope_csv
}  // namespace adversary
