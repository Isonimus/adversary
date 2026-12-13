/**
 * @file scope_csv_listing.cpp
 * @brief In-place mtime-descending sort for the scope-CSV picker.
 */

#include "utils/scope_csv_listing.h"

#include <cstring>

namespace adversary {
namespace scope_csv {

void sortByMtimeDesc(Entry* entries, size_t n) {
    // Stable insertion sort: n <= MAX_LISTED_CSVS (16), so O(n^2) is cheaper
    // than pulling <algorithm> into a path that could be reached without the
    // STL on some minimal builds.
    for (size_t i = 1; i < n; ++i) {
        Entry key = entries[i];
        size_t j = i;
        while (j > 0 && entries[j - 1].mtime < key.mtime) {
            entries[j] = entries[j - 1];
            --j;
        }
        entries[j] = key;
    }
}

}  // namespace scope_csv
}  // namespace adversary
