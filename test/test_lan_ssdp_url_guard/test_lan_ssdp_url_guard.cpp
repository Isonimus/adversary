/**
 * @file test_lan_ssdp_url_guard.cpp
 * @brief Native tests for `decideSsdpHttpFollowup` (slice-0200, A2 SSRF guard).
 *
 * The guard is pure: (url, target_ip) -> (decision, parsed fields). A hostile
 * SSDP responder on a shared LAN cannot steer the engine into firing an HTTP
 * GET at anywhere except the IP it was already probing, on a port in the
 * UPnP allow-list.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"

#include <cstdint>
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

namespace {

constexpr uint32_t ipv4_be(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return static_cast<uint32_t>(a)
         | (static_cast<uint32_t>(b) << 8)
         | (static_cast<uint32_t>(c) << 16)
         | (static_cast<uint32_t>(d) << 24);
}

struct Decision {
    SsdpFollowupDecision d;
    uint32_t ip_be;
    uint16_t port;
    char path[96];
};

Decision run(const char* url, uint32_t target_be) {
    Decision r{};
    r.path[0] = '\0';
    r.d = decideSsdpHttpFollowup(url, target_be, &r.ip_be, &r.port,
                                 r.path, sizeof(r.path));
    return r;
}

} // namespace

void test_same_host_port_80_ok(void) {
    Decision r = run("http://192.168.1.10:80/desc.xml",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::OK),
                      static_cast<int>(r.d));
    TEST_ASSERT_EQUAL_UINT16(80, r.port);
    TEST_ASSERT_EQUAL_STRING("/desc.xml", r.path);
}

void test_same_host_ephemeral_49200_ok(void) {
    Decision r = run("http://192.168.1.10:49200/d",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::OK),
                      static_cast<int>(r.d));
    TEST_ASSERT_EQUAL_UINT16(49200, r.port);
}

void test_cross_host_rejected(void) {
    // Hostile peer answers with a gateway IP to steer us at router admin.
    Decision r = run("http://192.168.1.1/admin",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::CROSS_HOST),
                      static_cast<int>(r.d));
}

void test_same_host_ssh_port_rejected(void) {
    // Hostile peer points at its own SSH; even though host matches, port
    // must be in the UPnP allow-list.
    Decision r = run("http://192.168.1.10:22/",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::BAD_PORT),
                      static_cast<int>(r.d));
}

void test_same_host_smb_port_rejected(void) {
    Decision r = run("http://192.168.1.10:445/",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::BAD_PORT),
                      static_cast<int>(r.d));
}

void test_same_host_port_8080_ok(void) {
    Decision r = run("http://192.168.1.10:8080/d",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::OK),
                      static_cast<int>(r.d));
}

void test_https_scheme_rejected(void) {
    // parseHttpUrl requires the http:// scheme; https:// is a BAD_URL.
    Decision r = run("https://192.168.1.10/",
                     ipv4_be(192,168,1,10));
    TEST_ASSERT_EQUAL(static_cast<int>(SsdpFollowupDecision::BAD_URL),
                      static_cast<int>(r.d));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_same_host_port_80_ok);
    RUN_TEST(test_same_host_ephemeral_49200_ok);
    RUN_TEST(test_cross_host_rejected);
    RUN_TEST(test_same_host_ssh_port_rejected);
    RUN_TEST(test_same_host_smb_port_rejected);
    RUN_TEST(test_same_host_port_8080_ok);
    RUN_TEST(test_https_scheme_rejected);
    return UNITY_END();
}
