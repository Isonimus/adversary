/**
 * @file test_multipart_boundary.cpp
 * @brief Regression for the slice-0222 multipart closing-delimiter truncation.
 *
 * The boundary parameter value is "----EpicAdversaryBoundary" (four leading
 * dashes). Per RFC 2046 §5.1.1 the closing delimiter is
 *     CRLF + "--" + boundary + "--" + CRLF
 * so the printable text is "------EpicAdversaryBoundary--" (SIX leading dashes).
 *
 * Slice-0222 hand-coded the footer with only four leading dashes, which left
 * the trailing boundary unmatched. WPA-SEC rejected every upload with
 * "Not a valid capture file." These tests pin both the boundary value and the
 * delimiter shape so the regression cannot recur.
 */

#include <cstdio>
#include <cstring>

#include <unity.h>

#include "modules/network/multipart_boundary.h"

using namespace adversary::multipart;

void setUp(void) {}
void tearDown(void) {}

void test_boundary_value_is_the_wire_default(void) {
    TEST_ASSERT_EQUAL_STRING("----EpicAdversaryBoundary", kBoundary);
}

void test_closing_delimiter_starts_with_crlf(void) {
    TEST_ASSERT_EQUAL_CHAR('\r', kClosingDelimiter[0]);
    TEST_ASSERT_EQUAL_CHAR('\n', kClosingDelimiter[1]);
}

void test_closing_delimiter_ends_with_crlf(void) {
    const size_t len = std::strlen(kClosingDelimiter);
    TEST_ASSERT_EQUAL_CHAR('\r', kClosingDelimiter[len - 2]);
    TEST_ASSERT_EQUAL_CHAR('\n', kClosingDelimiter[len - 1]);
}

void test_closing_delimiter_is_two_dashes_boundary_two_dashes(void) {
    // Expected printable body: "--" + boundary + "--".
    // Full literal: CRLF + that + CRLF. Hand-compose from kBoundary rather
    // than from the literal so a bad kBoundary edit still fails the test.
    char expected[64];
    std::snprintf(expected, sizeof(expected), "\r\n--%s--\r\n", kBoundary);
    TEST_ASSERT_EQUAL_STRING(expected, kClosingDelimiter);
}

void test_closing_delimiter_has_six_leading_dashes(void) {
    // The slice-0222 bug produced only four leading dashes. Guard that exact
    // shape so an edit that re-truncates the delimiter fails the test with
    // a readable diff.
    TEST_ASSERT_EQUAL_STRING_LEN("\r\n------Epic", kClosingDelimiter, 12);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_boundary_value_is_the_wire_default);
    RUN_TEST(test_closing_delimiter_starts_with_crlf);
    RUN_TEST(test_closing_delimiter_ends_with_crlf);
    RUN_TEST(test_closing_delimiter_is_two_dashes_boundary_two_dashes);
    RUN_TEST(test_closing_delimiter_has_six_leading_dashes);
    return UNITY_END();
}
