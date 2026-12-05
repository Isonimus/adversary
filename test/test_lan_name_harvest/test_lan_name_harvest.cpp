/**
 * @file test_lan_name_harvest.cpp
 * @brief Pure tests for slice-0182 SSDP friendly-name harvest helpers.
 *
 * Exercises the native-buildable parsers `parseSsdpLocation`,
 * `parseUpnpFriendlyName`, and `parseHttpUrl`. The device-only
 * `netHttpGetBody` / `netUdpProbeCapture` socket wrappers are not covered
 * here; their shape matches `netHttpGet` / `netUdpProbe`, which have no
 * native-side tests either.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_host.h"
#include "modules/network/lan_recon/lan_probe.h"

#include <cstdint>
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

// --- parseSsdpLocation ------------------------------------------------------

static const char kSsdpReply[] =
    "HTTP/1.1 200 OK\r\n"
    "CACHE-CONTROL: max-age=1800\r\n"
    "LOCATION: http://192.168.1.42:8060/device-desc.xml\r\n"
    "SERVER: Roku UPnP/1.0 Roku/9.4.0\r\n"
    "ST: upnp:rootdevice\r\n"
    "\r\n";

void test_parse_ssdp_location_extracts_url() {
    char url[128];
    bool ok = parseSsdpLocation(kSsdpReply, sizeof(kSsdpReply) - 1,
                                url, sizeof(url));
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_STRING("http://192.168.1.42:8060/device-desc.xml", url);
}

void test_parse_ssdp_location_case_insensitive_header() {
    static const char kMixedCase[] =
        "HTTP/1.1 200 OK\r\n"
        "Location: http://10.0.0.5/upnp.xml\r\n"
        "\r\n";
    char url[128];
    TEST_ASSERT_TRUE(parseSsdpLocation(kMixedCase, sizeof(kMixedCase) - 1,
                                       url, sizeof(url)));
    TEST_ASSERT_EQUAL_STRING("http://10.0.0.5/upnp.xml", url);
}

void test_parse_ssdp_location_absent_returns_false() {
    static const char kNoLoc[] =
        "HTTP/1.1 200 OK\r\n"
        "SERVER: X\r\n"
        "\r\n";
    char url[128];
    TEST_ASSERT_FALSE(parseSsdpLocation(kNoLoc, sizeof(kNoLoc) - 1,
                                        url, sizeof(url)));
    TEST_ASSERT_EQUAL_CHAR('\0', url[0]);
}

void test_parse_ssdp_location_small_buffer_truncates_safely() {
    char url[8];  // too small for the full URL
    parseSsdpLocation(kSsdpReply, sizeof(kSsdpReply) - 1, url, sizeof(url));
    TEST_ASSERT_EQUAL_CHAR('\0', url[sizeof(url) - 1]);  // nul-terminated
}

// --- parseUpnpFriendlyName --------------------------------------------------

void test_parse_upnp_friendly_name_simple() {
    static const char kXml[] =
        "<?xml version=\"1.0\"?>"
        "<root>"
        "<device>"
        "<friendlyName>Living Room Sonos</friendlyName>"
        "</device>"
        "</root>";
    char name[32];
    TEST_ASSERT_TRUE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                           name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Living Room Sonos", name);
}

void test_parse_upnp_friendly_name_trims_whitespace() {
    static const char kXml[] =
        "<friendlyName>\n    Kitchen Chromecast\n  </friendlyName>";
    char name[32];
    TEST_ASSERT_TRUE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                           name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Kitchen Chromecast", name);
}

void test_parse_upnp_friendly_name_case_insensitive_tag() {
    static const char kXml[] =
        "<device><FriendlyName>LG Smart TV</FriendlyName></device>";
    char name[32];
    TEST_ASSERT_TRUE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                           name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("LG Smart TV", name);
}

void test_parse_upnp_friendly_name_absent_returns_false() {
    static const char kXml[] =
        "<root><device><manufacturer>Acme</manufacturer></device></root>";
    char name[32] = "";
    TEST_ASSERT_FALSE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                            name, sizeof(name)));
    // Empty-prior case: still empty after false.
    TEST_ASSERT_EQUAL_CHAR('\0', name[0]);
}

void test_parse_upnp_friendly_name_absent_preserves_prior_name() {
    // slice-0203 / release-blocker A5: parser must not clobber a prior
    // mDNS-harvested name on an SSDP XML with no <friendlyName>.
    static const char kXml[] =
        "<root><device><manufacturer>Acme</manufacturer></device></root>";
    char name[32];
    strncpy(name, "Living Room Apple TV", sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    TEST_ASSERT_FALSE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                            name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Living Room Apple TV", name);
}

void test_parse_upnp_friendly_name_malformed_preserves_prior_name() {
    // Open tag with no close. Parser must still preserve the prior name.
    static const char kXml[] = "<friendlyName>Oops no end tag";
    char name[32];
    strncpy(name, "Living Room Apple TV", sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    TEST_ASSERT_FALSE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                            name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Living Room Apple TV", name);
}

void test_parse_upnp_friendly_name_decodes_entities(void) {
    // slice-0204 / A7: XML entities decoded; control-byte numeric refs
    // (&#27;) stay literal.
    static const char kXml[] =
        "<friendlyName>AT&amp;T &#x3C;Pwned&#x3E;&#27;</friendlyName>";
    char name[32] = "";
    TEST_ASSERT_TRUE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                           name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("AT&T <Pwned>&#27;", name);
}

void test_parse_upnp_friendly_name_success_overwrites_prior_name() {
    // The precedence rule (SSDP wins over mDNS) must still hold on success.
    static const char kXml[] =
        "<root><device><friendlyName>LG Smart TV</friendlyName></device></root>";
    char name[32];
    strncpy(name, "Living Room Apple TV", sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    TEST_ASSERT_TRUE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                           name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("LG Smart TV", name);
}

void test_parse_upnp_friendly_name_truncates_to_buffer() {
    static const char kXml[] =
        "<friendlyName>A very long device name that exceeds the "
        "host record field capacity for sure</friendlyName>";
    char name[16];
    parseUpnpFriendlyName(kXml, sizeof(kXml) - 1, name, sizeof(name));
    TEST_ASSERT_EQUAL_CHAR('\0', name[sizeof(name) - 1]);
    TEST_ASSERT_TRUE(strlen(name) <= sizeof(name) - 1);
}

void test_parse_upnp_friendly_name_malformed_returns_false() {
    // Open tag with no close.
    static const char kXml[] = "<friendlyName>Oops no end tag";
    char name[32];
    TEST_ASSERT_FALSE(parseUpnpFriendlyName(kXml, sizeof(kXml) - 1,
                                            name, sizeof(name)));
}

// --- parseHttpUrl -----------------------------------------------------------

void test_parse_http_url_basic() {
    uint32_t ip_be = 0;
    uint16_t port  = 0;
    char path[64];
    TEST_ASSERT_TRUE(parseHttpUrl("http://192.168.1.42:8060/device-desc.xml",
                                  &ip_be, &port, path, sizeof(path)));
    uint8_t* b = reinterpret_cast<uint8_t*>(&ip_be);
    TEST_ASSERT_EQUAL_UINT8(192, b[0]);
    TEST_ASSERT_EQUAL_UINT8(168, b[1]);
    TEST_ASSERT_EQUAL_UINT8(1,   b[2]);
    TEST_ASSERT_EQUAL_UINT8(42,  b[3]);
    TEST_ASSERT_EQUAL_UINT16(8060, port);
    TEST_ASSERT_EQUAL_STRING("/device-desc.xml", path);
}

void test_parse_http_url_default_port_80() {
    uint32_t ip_be = 0;
    uint16_t port  = 0;
    char path[64];
    TEST_ASSERT_TRUE(parseHttpUrl("http://10.0.0.1/rootDesc.xml",
                                  &ip_be, &port, path, sizeof(path)));
    TEST_ASSERT_EQUAL_UINT16(80, port);
    TEST_ASSERT_EQUAL_STRING("/rootDesc.xml", path);
}

void test_parse_http_url_no_path_defaults_to_slash() {
    uint32_t ip_be = 0;
    uint16_t port  = 0;
    char path[64];
    TEST_ASSERT_TRUE(parseHttpUrl("http://10.0.0.1:1900",
                                  &ip_be, &port, path, sizeof(path)));
    TEST_ASSERT_EQUAL_STRING("/", path);
}

void test_parse_http_url_rejects_dns_hostname() {
    uint32_t ip_be = 0;
    uint16_t port  = 0;
    char path[64];
    TEST_ASSERT_FALSE(parseHttpUrl("http://router.local/upnp",
                                   &ip_be, &port, path, sizeof(path)));
}

void test_parse_http_url_rejects_https() {
    uint32_t ip_be = 0;
    uint16_t port  = 0;
    char path[64];
    TEST_ASSERT_FALSE(parseHttpUrl("https://192.168.1.1/",
                                   &ip_be, &port, path, sizeof(path)));
}

// --- LanHost size pin -------------------------------------------------------

void test_lan_host_size_pinned_at_116() {
    TEST_ASSERT_EQUAL_UINT32(116, sizeof(LanHost));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_ssdp_location_extracts_url);
    RUN_TEST(test_parse_ssdp_location_case_insensitive_header);
    RUN_TEST(test_parse_ssdp_location_absent_returns_false);
    RUN_TEST(test_parse_ssdp_location_small_buffer_truncates_safely);
    RUN_TEST(test_parse_upnp_friendly_name_simple);
    RUN_TEST(test_parse_upnp_friendly_name_trims_whitespace);
    RUN_TEST(test_parse_upnp_friendly_name_case_insensitive_tag);
    RUN_TEST(test_parse_upnp_friendly_name_absent_returns_false);
    RUN_TEST(test_parse_upnp_friendly_name_truncates_to_buffer);
    RUN_TEST(test_parse_upnp_friendly_name_malformed_returns_false);
    RUN_TEST(test_parse_upnp_friendly_name_absent_preserves_prior_name);
    RUN_TEST(test_parse_upnp_friendly_name_malformed_preserves_prior_name);
    RUN_TEST(test_parse_upnp_friendly_name_success_overwrites_prior_name);
    RUN_TEST(test_parse_upnp_friendly_name_decodes_entities);
    RUN_TEST(test_parse_http_url_basic);
    RUN_TEST(test_parse_http_url_default_port_80);
    RUN_TEST(test_parse_http_url_no_path_defaults_to_slash);
    RUN_TEST(test_parse_http_url_rejects_dns_hostname);
    RUN_TEST(test_parse_http_url_rejects_https);
    RUN_TEST(test_lan_host_size_pinned_at_116);
    return UNITY_END();
}
