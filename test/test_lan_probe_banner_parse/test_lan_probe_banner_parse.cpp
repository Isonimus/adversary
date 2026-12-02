/**
 * @file test_lan_probe_banner_parse.cpp
 * @brief Pure banner parser for LAN recon HTTP probe (slice-0178).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

void test_banner_prefers_server_header() {
    const char* resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html\r\n"
        "Server: lighttpd/1.4.59\r\n"
        "Content-Length: 12\r\n"
        "\r\n"
        "<html></html>";
    char out[48];
    TEST_ASSERT_TRUE(parseHttpBanner(resp, strlen(resp), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("lighttpd/1.4.59", out);
}

void test_banner_server_header_is_case_insensitive() {
    const char* resp =
        "HTTP/1.1 200 OK\r\n"
        "SERVER:  nginx/1.24.0  \r\n"
        "\r\n";
    char out[48];
    TEST_ASSERT_TRUE(parseHttpBanner(resp, strlen(resp), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("nginx/1.24.0", out);
}

void test_banner_handles_lf_only_line_endings() {
    const char* resp =
        "HTTP/1.0 200 OK\n"
        "Server: BusyBox-httpd\n"
        "\n"
        "body";
    char out[48];
    TEST_ASSERT_TRUE(parseHttpBanner(resp, strlen(resp), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("BusyBox-httpd", out);
}

void test_banner_falls_back_to_title() {
    const char* resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html\r\n"
        "\r\n"
        "<html><head><TITLE>Admin Panel</TITLE></head></html>";
    char out[48];
    TEST_ASSERT_TRUE(parseHttpBanner(resp, strlen(resp), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Admin Panel", out);
}

void test_banner_truncates_to_buffer() {
    const char* resp =
        "HTTP/1.1 200 OK\r\n"
        "Server: this-is-a-very-long-banner-that-must-be-cut-to-fit-inside-the-small-buffer\r\n"
        "\r\n";
    char out[16];
    TEST_ASSERT_TRUE(parseHttpBanner(resp, strlen(resp), out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(15, strlen(out));
    TEST_ASSERT_EQUAL_STRING_LEN("this-is-a-very-", out, 15);
}

void test_banner_rejects_garbage() {
    char out[48];
    strcpy(out, "preexisting");
    TEST_ASSERT_FALSE(parseHttpBanner("not an http response at all", 27, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);
}

void test_banner_rejects_empty_input() {
    char out[48] = "x";
    TEST_ASSERT_FALSE(parseHttpBanner("", 0, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);
    TEST_ASSERT_FALSE(parseHttpBanner(nullptr, 0, out, sizeof(out)));
}

void test_banner_rejects_zero_buffer() {
    char out[4];
    TEST_ASSERT_FALSE(parseHttpBanner("HTTP/1.1 200 OK\r\nServer: x\r\n\r\n", 30, out, 0));
}

void test_banner_skips_unclosed_title() {
    const char* resp =
        "HTTP/1.1 200 OK\r\n"
        "\r\n"
        "<html><title>no closing tag here at all";
    char out[48];
    TEST_ASSERT_FALSE(parseHttpBanner(resp, strlen(resp), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_banner_prefers_server_header);
    RUN_TEST(test_banner_server_header_is_case_insensitive);
    RUN_TEST(test_banner_handles_lf_only_line_endings);
    RUN_TEST(test_banner_falls_back_to_title);
    RUN_TEST(test_banner_truncates_to_buffer);
    RUN_TEST(test_banner_rejects_garbage);
    RUN_TEST(test_banner_rejects_empty_input);
    RUN_TEST(test_banner_rejects_zero_buffer);
    RUN_TEST(test_banner_skips_unclosed_title);
    return UNITY_END();
}
