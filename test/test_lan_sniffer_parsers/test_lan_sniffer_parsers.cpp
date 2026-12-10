/**
 * @file test_lan_sniffer_parsers.cpp
 * @brief Native unit tests for the per-protocol parsers (slice-0234).
 *
 * Two tests per protocol: a happy-path parse and a malformed/edge case.
 */

#include <unity.h>

#include <cstring>
#include <vector>

#include "modules/network/lan_sniffer/lan_sniffer_parsers.h"
#include "modules/network/lan_recon/lan_host.h"

using namespace adversary;

// ============================================================================
// DHCP
// ============================================================================

// Build a minimal DHCP packet: BOOTP header (236 B) + magic cookie + options.
// options is a TLV byte sequence terminated with 0xFF. The op/htype/hlen trio
// is set to the Ethernet reply shape (op=2, htype=1, hlen=6) so slice-0236's
// CHADDR trust check is satisfied unless a test deliberately overwrites it.
static size_t buildDhcp(uint8_t* out, const uint8_t* options, size_t olen) {
    std::memset(out, 0, 240);
    out[0] = 0x02;  // op = BOOTREPLY
    out[1] = 0x01;  // htype = Ethernet
    out[2] = 0x06;  // hlen  = 6
    out[236] = 0x63; out[237] = 0x82; out[238] = 0x53; out[239] = 0x63;
    std::memcpy(out + 240, options, olen);
    return 240 + olen;
}

void test_dhcp_parse_hostname_and_vendor() {
    uint8_t opts[] = {
        53, 1, 3,                                        // DHCP REQUEST
        12, 7, 'c','a','r','p','u','t','r',              // host name
        60, 10, 'd','h','c','p','c','d','-','1','.','0', // vendor class
        0xFF
    };
    uint8_t buf[300];
    size_t n = buildDhcp(buf, opts, sizeof(opts));

    DhcpParseResult r;
    TEST_ASSERT_TRUE(parseDhcp(buf, n, &r));
    TEST_ASSERT_TRUE(r.has_hostname);
    TEST_ASSERT_EQUAL_STRING("carputr", r.host_name);
    TEST_ASSERT_TRUE(r.has_vendor_class);
    TEST_ASSERT_EQUAL_STRING("dhcpcd-1.0", r.vendor_class);
    TEST_ASSERT_EQUAL_UINT8(3, r.message_type);
}

void test_dhcp_rejects_bad_cookie() {
    uint8_t buf[260];
    std::memset(buf, 0, sizeof(buf));
    // Deliberately wrong cookie.
    buf[236] = 0x00; buf[237] = 0x00; buf[238] = 0x00; buf[239] = 0x00;
    DhcpParseResult r;
    TEST_ASSERT_FALSE(parseDhcp(buf, sizeof(buf), &r));
}

// slice-0236 regression: CHADDR + yiaddr lifted out of the BOOTP header.
void test_dhcp_parses_chaddr_and_yiaddr_from_bootp_header() {
    uint8_t opts[] = { 53, 1, 5, 0xFF };  // ACK
    uint8_t buf[300];
    size_t n = buildDhcp(buf, opts, sizeof(opts));
    // yiaddr at offset 16: 192.168.1.42
    buf[16] = 192; buf[17] = 168; buf[18] = 1; buf[19] = 42;
    // chaddr at offset 28: aa:bb:cc:dd:ee:ff (first 6 of the 16 B field)
    buf[28] = 0xAA; buf[29] = 0xBB; buf[30] = 0xCC;
    buf[31] = 0xDD; buf[32] = 0xEE; buf[33] = 0xFF;

    DhcpParseResult r;
    TEST_ASSERT_TRUE(parseDhcp(buf, n, &r));
    TEST_ASSERT_TRUE(r.has_chaddr);
    TEST_ASSERT_EQUAL_UINT8(0xAA, r.chaddr[0]);
    TEST_ASSERT_EQUAL_UINT8(0xBB, r.chaddr[1]);
    TEST_ASSERT_EQUAL_UINT8(0xFF, r.chaddr[5]);
    TEST_ASSERT_TRUE(r.has_yiaddr);
    // yiaddr_be is big-endian on the wire, memcpy'd verbatim: byte 0 = 192.
    TEST_ASSERT_EQUAL_UINT8(192, reinterpret_cast<const uint8_t*>(&r.yiaddr_be)[0]);
    TEST_ASSERT_EQUAL_UINT8(42,  reinterpret_cast<const uint8_t*>(&r.yiaddr_be)[3]);
}

// slice-0236 regression: non-Ethernet htype or wrong hlen must not populate
// has_chaddr. An htype=0 relay sentinel or hlen=16 (Token Ring et al.) pads
// CHADDR differently and must not land as a MAC on the host table.
void test_dhcp_skips_chaddr_for_non_ethernet_htype() {
    uint8_t opts[] = { 53, 1, 5, 0xFF };
    uint8_t buf[300];
    size_t n = buildDhcp(buf, opts, sizeof(opts));
    buf[1] = 0x00;  // htype = unknown
    buf[16] = 192; buf[17] = 168; buf[18] = 1; buf[19] = 42;
    buf[28] = 0xAA; buf[29] = 0xBB; buf[30] = 0xCC;
    buf[31] = 0xDD; buf[32] = 0xEE; buf[33] = 0xFF;

    DhcpParseResult r;
    parseDhcp(buf, n, &r);
    TEST_ASSERT_FALSE(r.has_chaddr);
    // yiaddr still parses: it is a BOOTP field, not link-type-dependent.
    TEST_ASSERT_TRUE(r.has_yiaddr);
}

void test_dhcp_truncated_option_stops_cleanly() {
    uint8_t opts[] = {
        12, 20, 'a','b','c'  // claims 20 bytes but only 3 follow
    };
    uint8_t buf[260];
    size_t n = buildDhcp(buf, opts, sizeof(opts));
    DhcpParseResult r;
    // Should not crash; may return false since nothing was fully parsed.
    parseDhcp(buf, n, &r);
    TEST_ASSERT_FALSE(r.has_hostname);
}

// ============================================================================
// DNS wire (mDNS / LLMNR)
// ============================================================================

void test_dns_wire_parses_service_type() {
    // Minimal DNS response: 1 answer, name "_googlecast._tcp.local", PTR type,
    // empty rdata.
    uint8_t buf[] = {
        0x00, 0x00, 0x84, 0x00,                 // id + flags (response, AA)
        0x00, 0x00,                             // qd=0
        0x00, 0x01,                             // an=1
        0x00, 0x00, 0x00, 0x00,                 // ns + ar = 0
        // name: _googlecast._tcp.local
        11, '_','g','o','o','g','l','e','c','a','s','t',
        4,  '_','t','c','p',
        5,  'l','o','c','a','l',
        0x00,
        0x00, 0x0C,                             // type PTR
        0x00, 0x01,                             // class IN
        0x00, 0x00, 0x00, 0x78,                 // TTL
        0x00, 0x00                              // rdlength 0
    };
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf, sizeof(buf), &r));
    TEST_ASSERT_TRUE(r.has_service_type);
    TEST_ASSERT_EQUAL_STRING("_googlecast._tcp.local", r.service_type);
}

void test_dns_wire_rejects_too_short() {
    uint8_t buf[8] = {};
    DnsWireParseResult r;
    TEST_ASSERT_FALSE(parseDnsWire(buf, sizeof(buf), &r));
}

void test_dns_wire_pointer_chase_bounded() {
    // Self-referential pointer at the question section — should bail, not loop.
    uint8_t buf[] = {
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x01,  // 1 question
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x0C,  // pointer back to itself (offset 12)
        0x00, 0x01, 0x00, 0x01
    };
    DnsWireParseResult r;
    // Depth cap kicks in; parseDnsWire returns false but does not crash.
    parseDnsWire(buf, sizeof(buf), &r);
    TEST_ASSERT_FALSE(r.has_service_type);
}

// ============================================================================
// SSDP
// ============================================================================

void test_ssdp_parses_user_agent_server_location() {
    const char* msg =
        "NOTIFY * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "USER-AGENT: Linux/5.15 UPnP/1.0 MiniUPnPd/2.3\r\n"
        "SERVER: Linux/5.15 UPnP/1.0 MiniUPnPd/2.3\r\n"
        "LOCATION: http://192.168.1.1:5000/desc.xml\r\n"
        "\r\n";
    SsdpParseResult r;
    TEST_ASSERT_TRUE(parseSsdp(reinterpret_cast<const uint8_t*>(msg),
                               std::strlen(msg), &r));
    TEST_ASSERT_TRUE(r.has_user_agent);
    TEST_ASSERT_EQUAL_STRING("Linux/5.15 UPnP/1.0 MiniUPnPd/2.3", r.user_agent);
    TEST_ASSERT_TRUE(r.has_server);
    TEST_ASSERT_TRUE(r.has_location);
    TEST_ASSERT_EQUAL_STRING("http://192.168.1.1:5000/desc.xml", r.location);
}

void test_ssdp_rejects_non_http_payload() {
    uint8_t buf[] = { 'f', 'o', 'o', 'b', 'a', 'r', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    SsdpParseResult r;
    TEST_ASSERT_FALSE(parseSsdp(buf, sizeof(buf), &r));
}

// ============================================================================
// NBNS
// ============================================================================

void test_nbns_decodes_computer_name() {
    // Encode "CARPUTR        " (15 chars space-padded) + <20> suffix.
    const char raw[] = "CARPUTR        ";  // 15 chars
    uint8_t encoded[32];
    for (int i = 0; i < 15; ++i) {
        uint8_t b = static_cast<uint8_t>(raw[i]);
        encoded[i * 2]     = static_cast<uint8_t>('A' + ((b >> 4) & 0x0F));
        encoded[i * 2 + 1] = static_cast<uint8_t>('A' + (b & 0x0F));
    }
    encoded[30] = 'C';  // suffix byte 0x20 high nibble = 2 → 'A' + 2 = 'C'
    encoded[31] = 'A';  // suffix byte 0x20 low nibble = 0 → 'A' + 0 = 'A'

    uint8_t buf[12 + 1 + 32 + 1 + 4];
    std::memset(buf, 0, sizeof(buf));
    buf[12] = 0x20;
    std::memcpy(buf + 13, encoded, 32);
    buf[45] = 0x00;  // root label terminator
    // qtype + qclass follow (46..49).

    NbnsParseResult r;
    TEST_ASSERT_TRUE(parseNbns(buf, sizeof(buf), &r));
    TEST_ASSERT_TRUE(r.has_name);
    TEST_ASSERT_EQUAL_STRING("CARPUTR", r.netbios_name);
    TEST_ASSERT_EQUAL_UINT8(0x20, r.suffix);
}

void test_nbns_rejects_bad_length() {
    uint8_t buf[50];
    std::memset(buf, 0, sizeof(buf));
    buf[12] = 0x10;  // wrong length byte (expected 0x20)
    NbnsParseResult r;
    TEST_ASSERT_FALSE(parseNbns(buf, sizeof(buf), &r));
}

// Encode a 15-char padded name + suffix byte into a 32-byte NBNS first-level buffer.
static void encodeNbns(const char* name15, uint8_t suffix, uint8_t out[32]) {
    for (int i = 0; i < 15; ++i) {
        uint8_t b = static_cast<uint8_t>(name15[i]);
        out[i * 2]     = static_cast<uint8_t>('A' + ((b >> 4) & 0x0F));
        out[i * 2 + 1] = static_cast<uint8_t>('A' + (b & 0x0F));
    }
    out[30] = static_cast<uint8_t>('A' + ((suffix >> 4) & 0x0F));
    out[31] = static_cast<uint8_t>('A' + (suffix & 0x0F));
}

// Parser hygiene regression: group registrations (NB_FLAGS G bit) must set is_group
// so the engine skips them. Crafted WORKGROUP<00> registration with a single NB RR in
// the additional section whose RDATA starts with 0x80 (G=1).
void test_nbns_group_flag_set_when_g_bit_is_on() {
    uint8_t buf[12 + 1 + 32 + 1 + 4 + 2 + 2 + 2 + 4 + 2 + 6];
    std::memset(buf, 0, sizeof(buf));
    buf[10] = 0x00; buf[11] = 0x01;              // arcount = 1
    buf[12] = 0x20;
    uint8_t encoded[32];
    encodeNbns("WORKGROUP      ", 0x00, encoded);
    std::memcpy(buf + 13, encoded, 32);
    buf[45] = 0x00;                              // question root
    buf[46] = 0x00; buf[47] = 0x20;              // qtype = NB
    buf[48] = 0x00; buf[49] = 0x01;              // qclass = IN
    // Additional RR: 0xC0 0x0C pointer, type NB, class IN, TTL=0, rdlen=6, flags+ip.
    size_t rpos = 50;
    buf[rpos++] = 0xC0; buf[rpos++] = 0x0C;
    buf[rpos++] = 0x00; buf[rpos++] = 0x20;      // type NB
    buf[rpos++] = 0x00; buf[rpos++] = 0x01;      // class IN
    buf[rpos++] = 0x00; buf[rpos++] = 0x00; buf[rpos++] = 0x00; buf[rpos++] = 0x00;  // TTL
    buf[rpos++] = 0x00; buf[rpos++] = 0x06;      // rdlen 6
    buf[rpos++] = 0x80;                          // NB_FLAGS G=1
    buf[rpos++] = 0x00;
    buf[rpos++] = 192; buf[rpos++] = 168; buf[rpos++] = 1; buf[rpos++] = 10;

    NbnsParseResult r;
    TEST_ASSERT_TRUE(parseNbns(buf, rpos, &r));
    TEST_ASSERT_EQUAL_STRING("WORKGROUP", r.netbios_name);
    TEST_ASSERT_TRUE(r.is_group);
}

// Parser hygiene regression: unique-name registration (NB_FLAGS G=0) keeps is_group=false.
void test_nbns_group_flag_clear_when_g_bit_is_off() {
    uint8_t buf[80];
    std::memset(buf, 0, sizeof(buf));
    buf[10] = 0x00; buf[11] = 0x01;
    buf[12] = 0x20;
    uint8_t encoded[32];
    encodeNbns("LAPTOP01       ", 0x00, encoded);
    std::memcpy(buf + 13, encoded, 32);
    buf[45] = 0x00;
    buf[46] = 0x00; buf[47] = 0x20;
    buf[48] = 0x00; buf[49] = 0x01;
    size_t rpos = 50;
    buf[rpos++] = 0xC0; buf[rpos++] = 0x0C;
    buf[rpos++] = 0x00; buf[rpos++] = 0x20;
    buf[rpos++] = 0x00; buf[rpos++] = 0x01;
    buf[rpos++] = 0x00; buf[rpos++] = 0x00; buf[rpos++] = 0x00; buf[rpos++] = 0x00;
    buf[rpos++] = 0x00; buf[rpos++] = 0x06;
    buf[rpos++] = 0x00;                          // NB_FLAGS G=0
    buf[rpos++] = 0x00;
    buf[rpos++] = 192; buf[rpos++] = 168; buf[rpos++] = 1; buf[rpos++] = 20;

    NbnsParseResult r;
    TEST_ASSERT_TRUE(parseNbns(buf, rpos, &r));
    TEST_ASSERT_EQUAL_STRING("LAPTOP01", r.netbios_name);
    TEST_ASSERT_FALSE(r.is_group);
}

// Parser hygiene regression: reverse-DNS PTR owner must not populate host_name.
void test_dns_wire_rejects_reverse_dns_owner() {
    uint8_t buf[] = {
        0x00, 0x00, 0x84, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        // name: 5.1.168.192.in-addr.arpa
        1, '5', 1, '1', 3, '1','6','8', 3, '1','9','2',
        7, 'i','n','-','a','d','d','r', 4, 'a','r','p','a',
        0x00,
        0x00, 0x0C, 0x00, 0x01,                 // PTR, IN
        0x00, 0x00, 0x00, 0x78,
        0x00, 0x00                              // rdlen 0
    };
    DnsWireParseResult r;
    // False return is fine: nothing to extract. The point is host_name must be empty.
    parseDnsWire(buf, sizeof(buf), &r);
    TEST_ASSERT_FALSE(r.has_host_name);
}

// Parser hygiene regression: PTR rdata carrying a service instance
// ("bender._nfs._tcp.local") splits into instance=bender + service=_nfs._tcp.local.
void test_dns_wire_splits_ptr_service_instance() {
    uint8_t buf[] = {
        0x00, 0x00, 0x84, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        // owner: _nfs._tcp.local
        4, '_','n','f','s', 4, '_','t','c','p', 5, 'l','o','c','a','l', 0x00,
        0x00, 0x0C, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x78,
        0x00, 0x17,                              // rdlen = 23
        // rdata: bender._nfs._tcp.local
        6, 'b','e','n','d','e','r',
        4, '_','n','f','s', 4, '_','t','c','p', 5, 'l','o','c','a','l', 0x00
    };
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf, sizeof(buf), &r));
    TEST_ASSERT_TRUE(r.has_host_name);
    TEST_ASSERT_EQUAL_STRING("bender", r.host_name);
    TEST_ASSERT_TRUE(r.has_service_type);
    TEST_ASSERT_EQUAL_STRING("_nfs._tcp.local", r.service_type);
}

// ============================================================================
// slice-0239: mDNS TXT key/value harvest (md/model/am/product + fn/ty)
// ============================================================================

namespace {

// Build a minimal mDNS response: id/flags/counts header, one TXT RR with the
// caller-supplied rdata, no questions.
void buildMdnsWithTxt(std::vector<uint8_t>& buf,
                      const std::vector<std::vector<uint8_t>>& txt_substrings) {
    // Header: id=0, flags=0x8400 (response, AA), qd=0, an=1, ns=0, ar=0.
    buf = {0x00, 0x00, 0x84, 0x00,
           0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
    // Owner name: `dev._googlecast._tcp.local`.
    static const char* labels[] = {"dev", "_googlecast", "_tcp", "local"};
    for (const char* lab : labels) {
        size_t n = std::strlen(lab);
        buf.push_back(static_cast<uint8_t>(n));
        for (size_t i = 0; i < n; ++i) buf.push_back(static_cast<uint8_t>(lab[i]));
    }
    buf.push_back(0);
    // rtype 16 (TXT), class IN, TTL 120.
    buf.push_back(0x00); buf.push_back(0x10);
    buf.push_back(0x00); buf.push_back(0x01);
    buf.push_back(0x00); buf.push_back(0x00); buf.push_back(0x00); buf.push_back(0x78);
    // Build rdata.
    std::vector<uint8_t> rdata;
    for (const auto& s : txt_substrings) {
        if (s.size() > 255) continue;  // invalid shape; test should supply <=255
        rdata.push_back(static_cast<uint8_t>(s.size()));
        rdata.insert(rdata.end(), s.begin(), s.end());
    }
    uint16_t rdlen = static_cast<uint16_t>(rdata.size());
    buf.push_back(static_cast<uint8_t>(rdlen >> 8));
    buf.push_back(static_cast<uint8_t>(rdlen & 0xff));
    buf.insert(buf.end(), rdata.begin(), rdata.end());
}

std::vector<uint8_t> kv(const char* s) {
    std::vector<uint8_t> v;
    for (; *s != '\0'; ++s) v.push_back(static_cast<uint8_t>(*s));
    return v;
}

} // namespace

void test_txt_extracts_md_and_fn() {
    std::vector<uint8_t> buf;
    buildMdnsWithTxt(buf, {kv("md=Chromecast Ultra"), kv("fn=Living Room TV")});
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_TRUE(r.has_txt_model);
    TEST_ASSERT_EQUAL_STRING("Chromecast Ultra", r.txt_model);
    TEST_ASSERT_TRUE(r.has_txt_friendly);
    TEST_ASSERT_EQUAL_STRING("Living Room TV", r.txt_friendly);
}

void test_txt_prefers_md_over_model() {
    std::vector<uint8_t> buf;
    // Order shouldn't matter: emit weaker rank first to prove precedence.
    buildMdnsWithTxt(buf, {kv("model=WrongPick"), kv("md=RightPick")});
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_EQUAL_STRING("RightPick", r.txt_model);
}

void test_txt_prefers_fn_over_ty() {
    std::vector<uint8_t> buf;
    buildMdnsWithTxt(buf, {kv("ty=WrongPick"), kv("fn=RightPick")});
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_EQUAL_STRING("RightPick", r.txt_friendly);
}

void test_txt_falls_back_to_am_when_only_apple() {
    std::vector<uint8_t> buf;
    buildMdnsWithTxt(buf, {kv("am=Airport4,117")});
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_TRUE(r.has_txt_model);
    TEST_ASSERT_EQUAL_STRING("Airport4,117", r.txt_model);
}

void test_txt_ignores_unknown_keys() {
    std::vector<uint8_t> buf;
    buildMdnsWithTxt(buf, {kv("vs=42"), kv("rs=idle"), kv("uuid=deadbeef")});
    DnsWireParseResult r;
    // parseDnsWire returns true iff any output was populated; with no
    // recognised key and a TXT-only payload, nothing is populated.
    parseDnsWire(buf.data(), buf.size(), &r);
    TEST_ASSERT_FALSE(r.has_txt_model);
    TEST_ASSERT_FALSE(r.has_txt_friendly);
}

void test_txt_truncates_long_values_without_oob() {
    std::vector<uint8_t> big = kv("fn=");
    // Push 120 bytes of 'X' into the value.
    for (int i = 0; i < 120; ++i) big.push_back('X');
    std::vector<uint8_t> buf;
    buildMdnsWithTxt(buf, {big});
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_TRUE(r.has_txt_friendly);
    // Field is 32 bytes incl. nul; value is all-X so the trailing nul is the
    // 32nd byte.
    TEST_ASSERT_EQUAL_UINT32(31, std::strlen(r.txt_friendly));
    for (size_t i = 0; i < 31; ++i) TEST_ASSERT_EQUAL_CHAR('X', r.txt_friendly[i]);
}

// ============================================================================
// slice-0240: mDNS SRV (rtype 33) port harvest → ports_mask bits
// ============================================================================

namespace {

// Build a minimal mDNS response: one SRV RR with rdata {prio, weight, port, target}.
// `target_labels` may be empty, meaning target = root (just the terminating 0 byte).
void buildMdnsWithSrv(std::vector<uint8_t>& buf, uint16_t port, uint16_t rdlen_override = 0) {
    buf = {0x00, 0x00, 0x84, 0x00,
           0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
    // Owner name: `inst._foo._tcp.local`
    static const char* labels[] = {"inst", "_foo", "_tcp", "local"};
    for (const char* lab : labels) {
        size_t n = std::strlen(lab);
        buf.push_back(static_cast<uint8_t>(n));
        for (size_t i = 0; i < n; ++i) buf.push_back(static_cast<uint8_t>(lab[i]));
    }
    buf.push_back(0);
    // rtype SRV (33), class IN.
    buf.push_back(0x00); buf.push_back(0x21);
    buf.push_back(0x00); buf.push_back(0x01);
    // TTL.
    buf.push_back(0x00); buf.push_back(0x00); buf.push_back(0x00); buf.push_back(0x78);
    // rdata: {prio(2)=0, weight(2)=0, port(2), target(1 byte: root)}.
    std::vector<uint8_t> rdata = {
        0x00, 0x00,
        0x00, 0x00,
        static_cast<uint8_t>(port >> 8), static_cast<uint8_t>(port & 0xff),
        0x00  // target = root label
    };
    uint16_t rdlen = rdlen_override != 0 ? rdlen_override
                                          : static_cast<uint16_t>(rdata.size());
    buf.push_back(static_cast<uint8_t>(rdlen >> 8));
    buf.push_back(static_cast<uint8_t>(rdlen & 0xff));
    buf.insert(buf.end(), rdata.begin(), rdata.end());
}

} // namespace

// slice-0241: crafted DNS datagram whose first question decodes cleanly
// (sets `consumed` to a non-zero value) and whose second name starts with
// a reserved length byte (0x40). Pre-fix, `decodeDnsName` early-returned 0
// without zeroing `*consumed`, and `parseDnsWire`'s shared `consumed` local
// retained the first decode's value so the guard
// `if (n == 0 && consumed == 0) return false;` missed, letting the parser
// step forward into attacker-controlled bytes. The fix (`*consumed = 0;`
// at entry to decodeDnsName) ensures a malformed-decode always surfaces.
void test_dns_wire_rejects_crafted_reserved_length_byte() {
    uint8_t buf[] = {
        // header: qd=2, an=0, ns=0, ar=0
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        // question 1: "a" (clean, consumed=3)
        0x01, 'a', 0x00,
        0x00, 0x01,  // qtype A
        0x00, 0x01,  // qclass IN
        // question 2: owner begins with reserved 0x40
        0x40,
        // Padding bytes the attacker would hope the parser steps into.
        0xDE, 0xAD, 0xBE, 0xEF,
    };
    DnsWireParseResult r;
    // False return is the correct outcome; the critical invariant is that no
    // attacker bytes landed in the output struct.
    parseDnsWire(buf, sizeof(buf), &r);
    TEST_ASSERT_FALSE(r.has_host_name);
    TEST_ASSERT_FALSE(r.has_service_type);
    TEST_ASSERT_FALSE(r.has_txt_model);
    TEST_ASSERT_FALSE(r.has_txt_friendly);
    TEST_ASSERT_EQUAL_UINT32(0, r.srv_ports_mask);
}

void test_srv_record_sets_port_bit_for_known_port() {
    std::vector<uint8_t> buf;
    buildMdnsWithSrv(buf, 5900);  // VNC
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_NOT_EQUAL(0u, r.srv_ports_mask & (1u << LAN_PORT_VNC));
}

void test_srv_multiple_records_or_bits() {
    // Two SRV answers in one response, ports 22 and 445.
    std::vector<uint8_t> buf = {0x00, 0x00, 0x84, 0x00,
                                 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00};
    auto appendSrv = [&](uint16_t port) {
        static const char* labels[] = {"inst", "_foo", "_tcp", "local"};
        for (const char* lab : labels) {
            size_t n = std::strlen(lab);
            buf.push_back(static_cast<uint8_t>(n));
            for (size_t i = 0; i < n; ++i) buf.push_back(static_cast<uint8_t>(lab[i]));
        }
        buf.push_back(0);
        buf.push_back(0x00); buf.push_back(0x21);
        buf.push_back(0x00); buf.push_back(0x01);
        buf.push_back(0x00); buf.push_back(0x00); buf.push_back(0x00); buf.push_back(0x78);
        buf.push_back(0x00); buf.push_back(0x07);  // rdlen = 7
        buf.push_back(0x00); buf.push_back(0x00);
        buf.push_back(0x00); buf.push_back(0x00);
        buf.push_back(static_cast<uint8_t>(port >> 8));
        buf.push_back(static_cast<uint8_t>(port & 0xff));
        buf.push_back(0x00);
    };
    appendSrv(22);
    appendSrv(445);
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    uint32_t expected = (1u << LAN_PORT_SSH) | (1u << LAN_PORT_SMB);
    TEST_ASSERT_EQUAL_UINT32(expected, r.srv_ports_mask);
}

void test_srv_unknown_port_sets_no_bit() {
    std::vector<uint8_t> buf;
    buildMdnsWithSrv(buf, 8009);  // Google Cast, deliberately unmapped
    DnsWireParseResult r;
    parseDnsWire(buf.data(), buf.size(), &r);
    TEST_ASSERT_EQUAL_UINT32(0, r.srv_ports_mask);
}

void test_srv_truncated_rdata_does_not_crash() {
    std::vector<uint8_t> buf;
    // Force rdlen = 3 (below the 6-byte port offset). walk_rrs will see
    // rdlen=3 but the SRV branch gates on rdlen >= 6 so the port read is
    // skipped. parseDnsWire still returns true iff something else fires;
    // the invariant here is "no crash + no bit".
    buildMdnsWithSrv(buf, 5900, /*rdlen_override=*/3);
    DnsWireParseResult r;
    parseDnsWire(buf.data(), buf.size(), &r);
    TEST_ASSERT_EQUAL_UINT32(0, r.srv_ports_mask);
}

void test_srv_port_to_bit_lookup() {
    LanProbedPort out;
    TEST_ASSERT_TRUE(srvPortToBit(22,    &out));  TEST_ASSERT_EQUAL_INT(LAN_PORT_SSH,          out);
    TEST_ASSERT_TRUE(srvPortToBit(445,   &out));  TEST_ASSERT_EQUAL_INT(LAN_PORT_SMB,          out);
    TEST_ASSERT_TRUE(srvPortToBit(9100,  &out));  TEST_ASSERT_EQUAL_INT(LAN_PORT_PRINTER_RAW,  out);
    TEST_ASSERT_TRUE(srvPortToBit(62078, &out));  TEST_ASSERT_EQUAL_INT(LAN_PORT_LOCKDOWN,     out);
    TEST_ASSERT_FALSE(srvPortToBit(8009, &out));  // unmapped
    TEST_ASSERT_FALSE(srvPortToBit(0,    &out));
}

// ============================================================================
// slice-0240: NBNS suffix role-tag helper
// ============================================================================

void test_nbns_suffix_tag_unique_workstation() {
    TEST_ASSERT_EQUAL_STRING("WS", nbnsSuffixTag(0x00));
}
void test_nbns_suffix_tag_server() {
    TEST_ASSERT_EQUAL_STRING("SRV", nbnsSuffixTag(0x20));
}
void test_nbns_suffix_tag_messenger_user() {
    TEST_ASSERT_EQUAL_STRING("USR", nbnsSuffixTag(0x03));
}
void test_nbns_suffix_tag_unknown_suffix() {
    TEST_ASSERT_EQUAL_STRING("", nbnsSuffixTag(0x42));
    TEST_ASSERT_EQUAL_STRING("", nbnsSuffixTag(0x1B));  // domain master: group-only
}

void test_txt_handles_zero_length_substring() {
    std::vector<uint8_t> buf;
    buildMdnsWithTxt(buf, {std::vector<uint8_t>{}, kv("md=Foo")});
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf.data(), buf.size(), &r));
    TEST_ASSERT_EQUAL_STRING("Foo", r.txt_model);
}

// ============================================================================
// slice-0242: filter + parser hygiene
// ============================================================================

// A PTR answer whose owner is the DNS-SD meta-query `_services._dns-sd._udp.local`
// must NOT land in `out->service_type`: it is a meta-query key, not a service
// the host provides.
void test_dns_wire_rejects_services_meta_query_as_service_type() {
    uint8_t buf[] = {
        0x00, 0x00, 0x84, 0x00,
        0x00, 0x00,                                           // qd=0
        0x00, 0x01,                                           // an=1
        0x00, 0x00, 0x00, 0x00,
        // name: _services._dns-sd._udp.local
        9,  '_','s','e','r','v','i','c','e','s',
        7,  '_','d','n','s','-','s','d',
        4,  '_','u','d','p',
        5,  'l','o','c','a','l',
        0x00,
        0x00, 0x0C,                                           // type PTR
        0x00, 0x01,                                           // class IN
        0x00, 0x00, 0x00, 0x78,                               // TTL
        0x00, 0x00                                            // rdlength 0
    };
    DnsWireParseResult r;
    parseDnsWire(buf, sizeof(buf), &r);
    TEST_ASSERT_FALSE(r.has_service_type);
    TEST_ASSERT_FALSE(r.has_host_name);
}

// mDNS answer payloads with arbitrary rdata can carry the ASCII bytes "HTTP"
// in the first 32 bytes without being HTTP. The tightened check requires
// "HTTP/1." so incidental bytes do not reach the SSDP parser.
void test_ssdp_rejects_payload_with_incidental_http_bytes() {
    uint8_t buf[32] = {
        0x00, 0x00, 'H','T','T','P', 0xAB, 0xCD,
        'f','o','o', 0,0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
    };
    SsdpParseResult r;
    TEST_ASSERT_FALSE(parseSsdp(buf, sizeof(buf), &r));
}

// A legitimate SSDP M-SEARCH (request-line form) still parses, because
// "HTTP/1." appears in the request line within the first 32 bytes.
void test_ssdp_accepts_m_search_request_line() {
    const char* msg =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "USER-AGENT: iOS/17.0 UPnP/1.1 iTunes/17\r\n"
        "\r\n";
    SsdpParseResult r;
    TEST_ASSERT_TRUE(parseSsdp(reinterpret_cast<const uint8_t*>(msg),
                               std::strlen(msg), &r));
    TEST_ASSERT_TRUE(r.has_user_agent);
}

// A clean Answer-section A record followed by a malformed Additional-section
// OPT (owner starts with reserved length byte 0x40) must preserve the
// Answer-section findings. Pre-slice behaviour: walk_rrs on arcount returned
// false and the whole payload was discarded.
void test_dns_wire_preserves_answer_on_malformed_additional() {
    uint8_t buf[] = {
        0x00, 0x00, 0x84, 0x00,
        0x00, 0x00,                                           // qd=0
        0x00, 0x01,                                           // an=1
        0x00, 0x00,                                           // ns=0
        0x00, 0x01,                                           // ar=1
        // Answer: owner "foo.local" A record
        3,  'f','o','o',
        5,  'l','o','c','a','l',
        0x00,
        0x00, 0x01,                                           // type A
        0x00, 0x01,                                           // class IN
        0x00, 0x00, 0x00, 0x78,                               // TTL
        0x00, 0x04,                                           // rdlength 4
        0xC0, 0xA8, 0x01, 0x01,                               // 192.168.1.1
        // Additional: owner begins with reserved length byte 0x40
        0x40,
        0xDE, 0xAD, 0xBE, 0xEF,
    };
    DnsWireParseResult r;
    TEST_ASSERT_TRUE(parseDnsWire(buf, sizeof(buf), &r));
    TEST_ASSERT_TRUE(r.has_host_name);
    TEST_ASSERT_EQUAL_STRING("foo.local", r.host_name);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_dhcp_parse_hostname_and_vendor);
    RUN_TEST(test_dhcp_rejects_bad_cookie);
    RUN_TEST(test_dhcp_parses_chaddr_and_yiaddr_from_bootp_header);
    RUN_TEST(test_dhcp_skips_chaddr_for_non_ethernet_htype);
    RUN_TEST(test_dhcp_truncated_option_stops_cleanly);
    RUN_TEST(test_dns_wire_parses_service_type);
    RUN_TEST(test_dns_wire_rejects_too_short);
    RUN_TEST(test_dns_wire_pointer_chase_bounded);
    RUN_TEST(test_dns_wire_rejects_reverse_dns_owner);
    RUN_TEST(test_dns_wire_splits_ptr_service_instance);
    RUN_TEST(test_ssdp_parses_user_agent_server_location);
    RUN_TEST(test_ssdp_rejects_non_http_payload);
    RUN_TEST(test_nbns_decodes_computer_name);
    RUN_TEST(test_nbns_rejects_bad_length);
    RUN_TEST(test_nbns_group_flag_set_when_g_bit_is_on);
    RUN_TEST(test_nbns_group_flag_clear_when_g_bit_is_off);
    // slice-0239: TXT key harvest
    RUN_TEST(test_txt_extracts_md_and_fn);
    RUN_TEST(test_txt_prefers_md_over_model);
    RUN_TEST(test_txt_prefers_fn_over_ty);
    RUN_TEST(test_txt_falls_back_to_am_when_only_apple);
    RUN_TEST(test_txt_ignores_unknown_keys);
    RUN_TEST(test_txt_truncates_long_values_without_oob);
    RUN_TEST(test_txt_handles_zero_length_substring);
    // slice-0240: SRV port harvest + NBNS suffix role tag
    RUN_TEST(test_srv_record_sets_port_bit_for_known_port);
    RUN_TEST(test_srv_multiple_records_or_bits);
    RUN_TEST(test_srv_unknown_port_sets_no_bit);
    RUN_TEST(test_srv_truncated_rdata_does_not_crash);
    RUN_TEST(test_srv_port_to_bit_lookup);
    RUN_TEST(test_nbns_suffix_tag_unique_workstation);
    RUN_TEST(test_nbns_suffix_tag_server);
    RUN_TEST(test_nbns_suffix_tag_messenger_user);
    RUN_TEST(test_nbns_suffix_tag_unknown_suffix);
    // slice-0241 adversarial-pass fix
    RUN_TEST(test_dns_wire_rejects_crafted_reserved_length_byte);
    // slice-0242: filter + parser hygiene
    RUN_TEST(test_dns_wire_rejects_services_meta_query_as_service_type);
    RUN_TEST(test_ssdp_rejects_payload_with_incidental_http_bytes);
    RUN_TEST(test_ssdp_accepts_m_search_request_line);
    RUN_TEST(test_dns_wire_preserves_answer_on_malformed_additional);
    return UNITY_END();
}
