/**
 * @file test_lan_sanitize_display.cpp
 * @brief Native tests for `sanitizeDisplayText` (slice-0204, A7).
 *
 * Peer-supplied strings reach the device UI and (planned v0.14.0) the
 * SessionRecorder NDJSON. The sanitizer must drop control bytes, 0x80+
 * bytes, and decode only *printable-ASCII-resolving* XML entities so a
 * hostile `<title>` or `<friendlyName>` cannot inject escape sequences.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"

#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

void test_passthrough_printable_ascii(void) {
    char out[64];
    size_t n = sanitizeDisplayText("Apache/2.4.58 (Debian)", 22,
                                   out, sizeof(out), false);
    TEST_ASSERT_EQUAL_UINT32(22, n);
    TEST_ASSERT_EQUAL_STRING("Apache/2.4.58 (Debian)", out);
}

void test_strips_escape_control(void) {
    const char src[] = "Apache\x1b[2JEvil";
    char out[64];
    size_t n = sanitizeDisplayText(src, sizeof(src) - 1,
                                   out, sizeof(out), false);
    // ESC, [, 2, J all survive? No: ESC is 0x1b (dropped); [, 2, J are
    // printable (kept). The attack value is the ESC byte; dropping it
    // defuses the escape sequence.
    TEST_ASSERT_EQUAL_STRING("Apache[2JEvil", out);
    TEST_ASSERT_EQUAL_UINT32(13, n);
}

void test_strips_del_and_other_lowlevel(void) {
    const char src[] = "AB\x7f" "C\x01" "D";
    char out[64];
    size_t n = sanitizeDisplayText(src, sizeof(src) - 1,
                                   out, sizeof(out), false);
    TEST_ASSERT_EQUAL_STRING("ABCD", out);
    TEST_ASSERT_EQUAL_UINT32(4, n);
}

void test_strips_eight_bit(void) {
    const char src[] = {'A', (char)0x80, 'B', (char)0xff, 'C', '\0'};
    char out[64];
    size_t n = sanitizeDisplayText(src, 5, out, sizeof(out), false);
    TEST_ASSERT_EQUAL_STRING("ABC", out);
    TEST_ASSERT_EQUAL_UINT32(3, n);
}

void test_trims_whitespace(void) {
    char out[64];
    size_t n = sanitizeDisplayText("  \t Hello World \t ", 18,
                                   out, sizeof(out), false);
    TEST_ASSERT_EQUAL_STRING("Hello World", out);
    TEST_ASSERT_EQUAL_UINT32(11, n);
}

void test_clamps_to_out_len(void) {
    char out[8];  // 7 usable + nul
    size_t n = sanitizeDisplayText("ABCDEFGHIJ", 10, out, sizeof(out), false);
    TEST_ASSERT_EQUAL_UINT32(7, n);
    TEST_ASSERT_EQUAL_STRING("ABCDEFG", out);
}

void test_decodes_named_entities(void) {
    char out[64];
    size_t n = sanitizeDisplayText("AT&amp;T &lt;hi&gt; &quot;ok&quot; &apos;x&apos;",
                                   48, out, sizeof(out), true);
    (void)n;
    TEST_ASSERT_EQUAL_STRING("AT&T <hi> \"ok\" 'x'", out);
}

void test_decodes_numeric_printable(void) {
    char out[64];
    sanitizeDisplayText("&#65;-&#x41;-&#126;", 19, out, sizeof(out), true);
    TEST_ASSERT_EQUAL_STRING("A-A-~", out);
}

void test_keeps_numeric_nonprintable_literal(void) {
    // &#27; is ESC (0x1b). Must NOT decode to a control byte, and must not
    // leak via the entity; the sanitizer keeps the printable `&`, drops
    // nothing from the subsequent `#27;` (all printable).
    char out[64];
    sanitizeDisplayText("X&#27;Y", 7, out, sizeof(out), true);
    TEST_ASSERT_EQUAL_STRING("X&#27;Y", out);
}

void test_empty_result_returns_zero(void) {
    const char src[] = {0x01, 0x02, (char)0x80, (char)0xff, '\0'};
    char out[16];
    size_t n = sanitizeDisplayText(src, 4, out, sizeof(out), false);
    TEST_ASSERT_EQUAL_UINT32(0, n);
    TEST_ASSERT_EQUAL_CHAR('\0', out[0]);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_passthrough_printable_ascii);
    RUN_TEST(test_strips_escape_control);
    RUN_TEST(test_strips_del_and_other_lowlevel);
    RUN_TEST(test_strips_eight_bit);
    RUN_TEST(test_trims_whitespace);
    RUN_TEST(test_clamps_to_out_len);
    RUN_TEST(test_decodes_named_entities);
    RUN_TEST(test_decodes_numeric_printable);
    RUN_TEST(test_keeps_numeric_nonprintable_literal);
    RUN_TEST(test_empty_result_returns_zero);
    return UNITY_END();
}
