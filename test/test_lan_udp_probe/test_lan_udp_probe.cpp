/**
 * @file test_lan_udp_probe.cpp
 * @brief Pure tests for slice-0180 UDP payload builders and TCP/UDP mask semantics.
 *
 * Exercises the mDNS PTR / SSDP M-SEARCH builders in `lan_probe.h` and the
 * `LAN_PORT_TCP_MASK` / `LAN_PORT_UDP_MASK` orthogonality used by the per-protocol
 * rescan contract. All tests are native-build; the socket-side `netUdpProbe` is
 * ESP32-only and not covered here.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_host.h"
#include "modules/network/lan_recon/lan_probe.h"

#include <cstdint>
#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

// --- mDNS PTR query ---------------------------------------------------------

void test_mdns_query_size_and_header() {
    uint8_t buf[64]{};
    size_t n = buildMdnsServicesQuery(buf, sizeof(buf), 0xBEEFu);
    TEST_ASSERT_EQUAL_UINT32(46, n);
    // Txn id placed in big-endian.
    TEST_ASSERT_EQUAL_UINT8(0xBE, buf[0]);
    TEST_ASSERT_EQUAL_UINT8(0xEF, buf[1]);
    // Flags: QR=0, OP=0, RD=0 => both bytes zero.
    TEST_ASSERT_EQUAL_UINT8(0x00, buf[2]);
    TEST_ASSERT_EQUAL_UINT8(0x00, buf[3]);
    // QDCOUNT = 1.
    TEST_ASSERT_EQUAL_UINT8(0x00, buf[4]);
    TEST_ASSERT_EQUAL_UINT8(0x01, buf[5]);
    // ANCOUNT, NSCOUNT, ARCOUNT all zero.
    for (int i = 6; i < 12; ++i) TEST_ASSERT_EQUAL_UINT8(0x00, buf[i]);
}

void test_mdns_query_qname_labels() {
    uint8_t buf[64]{};
    buildMdnsServicesQuery(buf, sizeof(buf), 0x0001u);
    // QNAME starts at offset 12. Length-prefixed labels:
    // 9"_services" 7"_dns-sd" 4"_udp" 5"local" 0
    TEST_ASSERT_EQUAL_UINT8(9, buf[12]);
    TEST_ASSERT_EQUAL_MEMORY("_services", &buf[13], 9);
    TEST_ASSERT_EQUAL_UINT8(7, buf[22]);
    TEST_ASSERT_EQUAL_MEMORY("_dns-sd", &buf[23], 7);
    TEST_ASSERT_EQUAL_UINT8(4, buf[30]);
    TEST_ASSERT_EQUAL_MEMORY("_udp", &buf[31], 4);
    TEST_ASSERT_EQUAL_UINT8(5, buf[35]);
    TEST_ASSERT_EQUAL_MEMORY("local", &buf[36], 5);
    TEST_ASSERT_EQUAL_UINT8(0, buf[41]);
}

void test_mdns_query_qtype_qclass() {
    uint8_t buf[64]{};
    buildMdnsServicesQuery(buf, sizeof(buf), 0x1234u);
    // Trailer: QTYPE=PTR (0x000c), QCLASS=IN (0x0001).
    TEST_ASSERT_EQUAL_UINT8(0x00, buf[42]);
    TEST_ASSERT_EQUAL_UINT8(0x0c, buf[43]);
    TEST_ASSERT_EQUAL_UINT8(0x00, buf[44]);
    TEST_ASSERT_EQUAL_UINT8(0x01, buf[45]);
}

void test_mdns_query_rejects_small_buffer() {
    uint8_t buf[45]{};
    size_t n = buildMdnsServicesQuery(buf, sizeof(buf), 0x0001u);
    TEST_ASSERT_EQUAL_UINT32(0, n);
}

// --- SSDP M-SEARCH ----------------------------------------------------------

void test_ssdp_msearch_payload_shape() {
    char buf[256]{};
    // 192.168.1.42 in network order: 42.01.a8.c0 on little-endian host.
    uint32_t ip_be = 0;
    uint8_t* b = reinterpret_cast<uint8_t*>(&ip_be);
    b[0] = 192; b[1] = 168; b[2] = 1; b[3] = 42;
    size_t n = buildSsdpMsearch(buf, sizeof(buf), ip_be);
    TEST_ASSERT_TRUE(n > 0);
    // Headers present verbatim.
    TEST_ASSERT_NOT_NULL(strstr(buf, "M-SEARCH * HTTP/1.1\r\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "HOST:192.168.1.42:1900\r\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "MAN:\"ssdp:discover\"\r\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "MX:1\r\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "ST:ssdp:all\r\n"));
    // Ends with the required blank line (empty line after headers).
    TEST_ASSERT_EQUAL_STRING_LEN("\r\n\r\n", buf + n - 4, 4);
}

void test_ssdp_msearch_rejects_small_buffer() {
    char buf[32]{};
    uint32_t ip_be = 0;
    size_t n = buildSsdpMsearch(buf, sizeof(buf), ip_be);
    TEST_ASSERT_EQUAL_UINT32(0, n);
}

// --- Mask orthogonality (per-protocol rescan contract) ----------------------

void test_tcp_and_udp_masks_are_disjoint() {
    TEST_ASSERT_EQUAL_UINT32(0, LAN_PORT_TCP_MASK & LAN_PORT_UDP_MASK);
}

void test_tcp_mask_covers_all_tcp_bits() {
    // Every TCP enum from SSH..PRINTER_RAW must be in the mask.
    uint32_t expected = 0;
    for (uint8_t bit = LAN_PORT_SSH; bit <= LAN_PORT_TCP_LAST; ++bit) {
        expected |= (1u << bit);
    }
    TEST_ASSERT_EQUAL_UINT32(expected, LAN_PORT_TCP_MASK);
}

void test_udp_mask_covers_mdns_and_ssdp() {
    uint32_t expected = (1u << LAN_PORT_MDNS) | (1u << LAN_PORT_SSDP) |
                        (1u << LAN_PORT_NBNS);
    TEST_ASSERT_EQUAL_UINT32(expected, LAN_PORT_UDP_MASK);
}

void test_rescan_scope_tcp_preserves_udp_bits() {
    // Simulated rescan semantics: wipe only TCP bits before accumulating new result.
    uint32_t mask = (1u << LAN_PORT_SSH) | (1u << LAN_PORT_HTTP) | (1u << LAN_PORT_MDNS);
    uint32_t after_wipe = mask & ~LAN_PORT_TCP_MASK;
    TEST_ASSERT_EQUAL_UINT32((1u << LAN_PORT_MDNS), after_wipe);
}

void test_rescan_scope_udp_preserves_tcp_bits() {
    uint32_t mask = (1u << LAN_PORT_SSH) | (1u << LAN_PORT_MDNS) | (1u << LAN_PORT_SSDP);
    uint32_t after_wipe = mask & ~LAN_PORT_UDP_MASK;
    TEST_ASSERT_EQUAL_UINT32((1u << LAN_PORT_SSH), after_wipe);
}

// --- Port label coverage ----------------------------------------------------

void test_ports_label_renders_mixed_tcp_udp() {
    LanHost h{};
    h.last_probed_ms = 1000;
    h.ports_mask = (1u << LAN_PORT_SSH) | (1u << LAN_PORT_HTTP) |
                   (1u << LAN_PORT_LOCKDOWN) | (1u << LAN_PORT_MDNS);
    char out[64]{};
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_NOT_NULL(strstr(out, "22"));
    TEST_ASSERT_NOT_NULL(strstr(out, "80"));
    TEST_ASSERT_NOT_NULL(strstr(out, "62078"));
    TEST_ASSERT_NOT_NULL(strstr(out, "mDNS"));
}

void test_ports_label_renders_new_ports_in_order() {
    LanHost h{};
    h.last_probed_ms = 1000;
    h.ports_mask = (1u << LAN_PORT_PRINTER_RAW) | (1u << LAN_PORT_SSDP);
    char out[64]{};
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_NOT_NULL(strstr(out, "9100"));
    TEST_ASSERT_NOT_NULL(strstr(out, "SSDP"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_mdns_query_size_and_header);
    RUN_TEST(test_mdns_query_qname_labels);
    RUN_TEST(test_mdns_query_qtype_qclass);
    RUN_TEST(test_mdns_query_rejects_small_buffer);
    RUN_TEST(test_ssdp_msearch_payload_shape);
    RUN_TEST(test_ssdp_msearch_rejects_small_buffer);
    RUN_TEST(test_tcp_and_udp_masks_are_disjoint);
    RUN_TEST(test_tcp_mask_covers_all_tcp_bits);
    RUN_TEST(test_udp_mask_covers_mdns_and_ssdp);
    RUN_TEST(test_rescan_scope_tcp_preserves_udp_bits);
    RUN_TEST(test_rescan_scope_udp_preserves_tcp_bits);
    RUN_TEST(test_ports_label_renders_mixed_tcp_udp);
    RUN_TEST(test_ports_label_renders_new_ports_in_order);
    return UNITY_END();
}
