/**
 * @file test_lan_mdns_decode.cpp
 * @brief Native tests for `parseMdnsInstanceName` (slice-0183).
 *
 * The decoder is a pure function over an untrusted datagram, so every error
 * path is exercised directly: valid literal PTR, compression pointer through
 * the question section, pointer loop, out-of-range pointer, ancount=0,
 * oversize label byte, long-label truncation, and non-printable-byte filter.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"

#include <cstdint>
#include <cstring>
#include <vector>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

// --- helpers ----------------------------------------------------------------

namespace {

// Push a literal DNS NAME: a sequence of (len, bytes...) + terminating 0.
void pushLiteralName(std::vector<uint8_t>& buf,
                     std::initializer_list<const char*> labels) {
    for (const char* lab : labels) {
        size_t n = std::strlen(lab);
        buf.push_back(static_cast<uint8_t>(n));
        for (size_t i = 0; i < n; ++i) buf.push_back(static_cast<uint8_t>(lab[i]));
    }
    buf.push_back(0);
}

// Push a 16-bit big-endian value.
void pushU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v >> 8));
    buf.push_back(static_cast<uint8_t>(v & 0xff));
}

void pushU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v >> 24));
    buf.push_back(static_cast<uint8_t>(v >> 16));
    buf.push_back(static_cast<uint8_t>(v >> 8));
    buf.push_back(static_cast<uint8_t>(v & 0xff));
}

// DNS header: id, flags, qd, an, ns, ar.
void pushHeader(std::vector<uint8_t>& buf, uint16_t id, uint16_t flags,
                uint16_t qd, uint16_t an, uint16_t ns, uint16_t ar) {
    pushU16(buf, id);
    pushU16(buf, flags);
    pushU16(buf, qd);
    pushU16(buf, an);
    pushU16(buf, ns);
    pushU16(buf, ar);
}

} // namespace

// --- happy path: literal PTR ------------------------------------------------

void test_parse_mdns_valid_literal_ptr() {
    // QD=1 asking for _services._dns-sd._udp.local PTR,
    // AN=1 answering with `MyMac._airplay._tcp.local` as the PTR RDATA.
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 1, 1, 0, 0);
    // Question
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);  // QTYPE PTR
    pushU16(buf, 1);   // QCLASS IN
    // Answer
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);  // TYPE PTR
    pushU16(buf, 1);   // CLASS IN
    pushU32(buf, 120); // TTL
    // RDLENGTH and RDATA (name)
    std::vector<uint8_t> rdata;
    pushLiteralName(rdata, {"MyMac", "_airplay", "_tcp", "local"});
    pushU16(buf, static_cast<uint16_t>(rdata.size()));
    buf.insert(buf.end(), rdata.begin(), rdata.end());

    char out[32]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("MyMac", out);
}

// --- compression pointer ----------------------------------------------------

void test_parse_mdns_with_compression_pointer() {
    // Same reply shape but the answer NAME uses a 0xC00C pointer back
    // to the question name (which starts at offset 12 = sizeof(header)).
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 1, 1, 0, 0);
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    // Answer NAME = pointer to offset 12.
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    pushU16(buf, 12);  // TYPE PTR
    pushU16(buf, 1);   // CLASS IN
    pushU32(buf, 120); // TTL
    // RDATA name: "iPhone" + pointer back to "_services._dns-sd._udp.local"
    //   to prove pointer following works inside RDATA too.
    std::vector<uint8_t> rdata;
    rdata.push_back(6);
    const char* name = "iPhone";
    for (int i = 0; i < 6; ++i) rdata.push_back(static_cast<uint8_t>(name[i]));
    rdata.push_back(0xC0);
    rdata.push_back(0x0C);
    pushU16(buf, static_cast<uint16_t>(rdata.size()));
    buf.insert(buf.end(), rdata.begin(), rdata.end());

    char out[32]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("iPhone", out);
}

// --- pointer loop rejected --------------------------------------------------

void test_parse_mdns_pointer_loop_rejected() {
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    // Answer NAME: a self-pointing compression pointer at offset 12.
    // 0xC00C points back to 12 itself, which is a loop.
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    pushU16(buf, 0);  // zero-length RDATA

    char out[32]{};
    out[0] = 'x';  // sentinel
    TEST_ASSERT_FALSE(parseMdnsInstanceName(buf.data(), buf.size(),
                                            out, sizeof(out)));
    TEST_ASSERT_EQUAL_CHAR('\0', out[0]);
}

// --- out-of-range pointer ---------------------------------------------------

void test_parse_mdns_out_of_range_pointer_rejected() {
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    // Pointer targets offset 0xFF00, well past the datagram length.
    buf.push_back(0xC0 | 0xFF);
    buf.push_back(0x00);
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    pushU16(buf, 0);

    char out[32]{};
    TEST_ASSERT_FALSE(parseMdnsInstanceName(buf.data(), buf.size(),
                                            out, sizeof(out)));
}

// --- empty answer section ---------------------------------------------------

void test_parse_mdns_zero_ancount_returns_false() {
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 0, 0, 0);
    char out[32]{};
    TEST_ASSERT_FALSE(parseMdnsInstanceName(buf.data(), buf.size(),
                                            out, sizeof(out)));
    TEST_ASSERT_EQUAL_CHAR('\0', out[0]);
}

// --- not a response (QR=0) --------------------------------------------------

void test_parse_mdns_not_a_response_returns_false() {
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x0000, 1, 0, 0, 0);  // QR=0, qd=1
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    char out[32]{};
    TEST_ASSERT_FALSE(parseMdnsInstanceName(buf.data(), buf.size(),
                                            out, sizeof(out)));
}

// --- invalid length byte ----------------------------------------------------

void test_parse_mdns_oversize_label_rejected() {
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    // Answer NAME starts with a length byte of 128: top 2 bits = 10, which is
    // neither a literal label length (<= 63) nor a compression pointer (11).
    buf.push_back(128);
    buf.push_back('A');
    // No room to progress; the walker should return false before reading past n.
    char out[32]{};
    TEST_ASSERT_FALSE(parseMdnsInstanceName(buf.data(), buf.size(),
                                            out, sizeof(out)));
}

// --- truncation to buffer ---------------------------------------------------

void test_parse_mdns_truncates_long_instance_name() {
    // 48-byte first label; output buffer 16 → expect 15-char prefix + nul.
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    // Skip question (ancount=1 but no qd); so above pushLiteralName is wrong.
    // Redo: regenerate buf cleanly.
    buf.clear();
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    // Answer NAME: literal "root.local"
    pushLiteralName(buf, {"root", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    // RDATA: literal instance name of 48 bytes + .local
    std::vector<uint8_t> rdata;
    rdata.push_back(48);
    for (int i = 0; i < 48; ++i) rdata.push_back(static_cast<uint8_t>('A' + (i % 26)));
    rdata.push_back(5);
    const char* local = "local";
    for (int i = 0; i < 5; ++i) rdata.push_back(static_cast<uint8_t>(local[i]));
    rdata.push_back(0);
    pushU16(buf, static_cast<uint16_t>(rdata.size()));
    buf.insert(buf.end(), rdata.begin(), rdata.end());

    char out[16]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_CHAR('\0', out[sizeof(out) - 1]);
    TEST_ASSERT_EQUAL_UINT(15, std::strlen(out));
    TEST_ASSERT_EQUAL_CHAR('A', out[0]);
}

// --- non-printable byte filter ----------------------------------------------

void test_parse_mdns_strips_control_bytes() {
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    pushLiteralName(buf, {"root", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    // RDATA first label contains interspersed 0x01 (SOH) and 0x7f (DEL) bytes.
    std::vector<uint8_t> rdata;
    const uint8_t first_label[] = {'I', 0x01, 'k', 0x7f, 'e', 'r'};
    rdata.push_back(static_cast<uint8_t>(sizeof(first_label)));
    for (uint8_t b : first_label) rdata.push_back(b);
    rdata.push_back(0);
    pushU16(buf, static_cast<uint16_t>(rdata.size()));
    buf.insert(buf.end(), rdata.begin(), rdata.end());

    char out[16]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Iker", out);
}

// --- instance name wins over service-type fallback --------------------------

void test_parse_mdns_skips_service_type_takes_instance() {
    // Two PTR records: first PTR RDATA is a service type (_airplay._tcp.local),
    // second is an instance (Apple TV._airplay._tcp.local). The service type
    // is kept as a fallback (slice-0197 blocker fix), but a concrete instance
    // name in the same reply must take precedence.
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 2, 0, 0);
    // Record 1
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    std::vector<uint8_t> rdata1;
    pushLiteralName(rdata1, {"_airplay", "_tcp", "local"});
    pushU16(buf, static_cast<uint16_t>(rdata1.size()));
    buf.insert(buf.end(), rdata1.begin(), rdata1.end());
    // Record 2
    pushLiteralName(buf, {"_airplay", "_tcp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    std::vector<uint8_t> rdata2;
    pushLiteralName(rdata2, {"Apple TV", "_airplay", "_tcp", "local"});
    pushU16(buf, static_cast<uint16_t>(rdata2.size()));
    buf.insert(buf.end(), rdata2.begin(), rdata2.end());

    char out[32]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Apple TV", out);
}

// --- service-type-only reply falls back to stripped service type -----------

void test_parse_mdns_service_type_only_returns_stripped_type() {
    // Real-world: a `_services._dns-sd._udp.local` meta-query answer carries
    // only service-type PTRs (RFC 6763 §9), e.g. `_googlecast._tcp.local`.
    // Without a follow-up per-type query there is no instance name on the
    // wire, so the decoder returns the first service type with the leading
    // underscore stripped. This converts a would-be empty name ("dead feature
    // on real LANs") into a useful "what is this device" hint.
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 1, 0, 0);
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    std::vector<uint8_t> rdata;
    pushLiteralName(rdata, {"_googlecast", "_tcp", "local"});
    pushU16(buf, static_cast<uint16_t>(rdata.size()));
    buf.insert(buf.end(), rdata.begin(), rdata.end());

    char out[32]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("googlecast", out);
}

void test_parse_mdns_service_type_fallback_takes_first_only() {
    // When no instance name is present, the FIRST service type wins (stable
    // naming: a host advertising multiple services always surfaces the same
    // row text across sweeps).
    std::vector<uint8_t> buf;
    pushHeader(buf, 0x1234, 0x8400, 0, 2, 0, 0);
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    std::vector<uint8_t> rdata1;
    pushLiteralName(rdata1, {"_googlecast", "_tcp", "local"});
    pushU16(buf, static_cast<uint16_t>(rdata1.size()));
    buf.insert(buf.end(), rdata1.begin(), rdata1.end());
    pushLiteralName(buf, {"_services", "_dns-sd", "_udp", "local"});
    pushU16(buf, 12);
    pushU16(buf, 1);
    pushU32(buf, 120);
    std::vector<uint8_t> rdata2;
    pushLiteralName(rdata2, {"_spotify-connect", "_tcp", "local"});
    pushU16(buf, static_cast<uint16_t>(rdata2.size()));
    buf.insert(buf.end(), rdata2.begin(), rdata2.end());

    char out[32]{};
    TEST_ASSERT_TRUE(parseMdnsInstanceName(buf.data(), buf.size(),
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("googlecast", out);
}

// --- short datagram ---------------------------------------------------------

void test_parse_mdns_short_datagram_returns_false() {
    uint8_t buf[11] = {0};  // under 12-byte header
    char out[32]{};
    TEST_ASSERT_FALSE(parseMdnsInstanceName(buf, sizeof(buf), out, sizeof(out)));
    TEST_ASSERT_EQUAL_CHAR('\0', out[0]);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_mdns_valid_literal_ptr);
    RUN_TEST(test_parse_mdns_with_compression_pointer);
    RUN_TEST(test_parse_mdns_pointer_loop_rejected);
    RUN_TEST(test_parse_mdns_out_of_range_pointer_rejected);
    RUN_TEST(test_parse_mdns_zero_ancount_returns_false);
    RUN_TEST(test_parse_mdns_not_a_response_returns_false);
    RUN_TEST(test_parse_mdns_oversize_label_rejected);
    RUN_TEST(test_parse_mdns_truncates_long_instance_name);
    RUN_TEST(test_parse_mdns_strips_control_bytes);
    RUN_TEST(test_parse_mdns_skips_service_type_takes_instance);
    RUN_TEST(test_parse_mdns_service_type_only_returns_stripped_type);
    RUN_TEST(test_parse_mdns_service_type_fallback_takes_first_only);
    RUN_TEST(test_parse_mdns_short_datagram_returns_false);
    return UNITY_END();
}
