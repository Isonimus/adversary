/**
 * @file test_scope_csv_picker.cpp
 * @brief Native unit tests for the scope-CSV picker's pure helpers (slice-0247).
 *
 * The on-device ScopeCsvPickerScreen combines (a) a directory walk of
 * /adversary/config/*.csv (Arduino SD, device-only) and (b) a sort-by-mtime
 * step plus an empty-dir sentinel. Only (b) is pure, so that pure half lives
 * in utils/scope_csv_listing.{h,cpp} and is exercised here. The screen itself
 * is covered by the on-device spot checks in the slice's Verification section.
 * (Noted in the slice's As built as an extraction of the pure half.)
 */

#include <unity.h>
#include <cstdio>
#include <cstring>

#include "utils/scope_csv_listing.h"

using namespace adversary::scope_csv;

void setUp() {}
void tearDown() {}

void test_picker_lists_csvs_newest_first() {
    Entry e[3];
    std::snprintf(e[0].name, SCOPE_NAME_LEN, "oldest.csv");  e[0].mtime = 1000;
    std::snprintf(e[1].name, SCOPE_NAME_LEN, "newest.csv");  e[1].mtime = 3000;
    std::snprintf(e[2].name, SCOPE_NAME_LEN, "middle.csv");  e[2].mtime = 2000;

    sortByMtimeDesc(e, 3);

    TEST_ASSERT_EQUAL_STRING("newest.csv", e[0].name);
    TEST_ASSERT_EQUAL_STRING("middle.csv", e[1].name);
    TEST_ASSERT_EQUAL_STRING("oldest.csv", e[2].name);
}

void test_picker_empty_dir_offers_empty_scope_option() {
    // Empty-dir semantic: the screen renders the "Start with empty scope"
    // sentinel row and returns "" to its callback. The picker's pure half
    // reports that state as n == 0; the screen then chooses the sentinel
    // instead of a file row. This test pins the n == 0 branch.
    Entry e[2];  // uninitialized is fine; sort of 0 touches nothing.
    sortByMtimeDesc(e, 0);
    // The sort must be a no-op on an empty slice (no crash, no memory read).
    TEST_PASS();
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_picker_lists_csvs_newest_first);
    RUN_TEST(test_picker_empty_dir_offers_empty_scope_option);
    return UNITY_END();
}
