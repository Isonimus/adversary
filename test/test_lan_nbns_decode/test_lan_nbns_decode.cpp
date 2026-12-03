/**
 * @file test_lan_nbns_decode.cpp
 * @brief Native tests for NBNS NBSTAT query builder + response parser (slice-0187).
 *
 * `buildNbnsNodeStatusQuery` is asserted byte-for-byte against RFC 1002 4.2.17.
 * `parseNbnsComputerName` is a pure function over an untrusted datagram, so
 * every error path is exercised: suffix-00 pick, group-bit skip, trailing-space
 * trim, wrong answer RR type (NB vs NBSTAT), truncated RDATA, no qualifying
 * entry, and control-byte rejection.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"

#include <cstdint>
#include <cstring>
#include <vector>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

namespace {

// Push a 16-bit big-endian value.
void pushU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v >> 8));
    buf.push_back(static_cast<uint8_t>(v & 0xff));
}

// Push a 32-bit big-endian value.
void pushU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v >> 24));
    buf.push_back(static_cast<uint8_t>(v >> 16));
    buf.push_back(static_cast<uint8_t>(v >> 8));
    buf.push_back(static_cast<uint8_t>(v & 0xff));
}

// The 34-byte mirrored query name "*" + 15 nulls, first-level encoded.
void pushMirroredName(std::vector<uint8_t>& buf) {
    buf.push_back(0x20);
    buf.push_back('C'); buf.push_back('K');
    for (int i = 0; i < 30; ++i) buf.push_back('A');
    buf.push_back(0x00);
}

// Push one 18-byte NBSTAT name entry: 15-byte padded name + 1-byte suffix + 2 flags.
void pushEntry(std::vector<uint8_t>& buf, const char* name,
               uint8_t suffix, uint16_t flags) {
    uint8_t padded[15] = { ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ' };
    size_t nlen = std::strlen(name);
    if (nlen > 15) nlen = 15;
    std::memcpy(padded, name, nlen);
    for (int i = 0; i < 15; ++i) buf.push_back(padded[i]);
    buf.push_back(suffix);
    pushU16(buf, flags);
}

// Build a complete NBSTAT response with the given entries + answer RR type.
std::vector<uint8_t> buildNbstatResponse(
    uint16_t txn_id, uint16_t ancount, uint16_t atype,
    std::initializer_list<std::tuple<const char*, uint8_t, uint16_t>> entries,
    bool truncate_rdata = false) {
    std::vector<uint8_t> r;
    pushU16(r, txn_id);
    pushU16(r, 0x8400);    // Flags: QR=1, AA=1
    pushU16(r, 1);         // QDCOUNT
    pushU16(r, ancount);   // ANCOUNT
    pushU16(r, 0);         // NSCOUNT
    pushU16(r, 0);         // ARCOUNT
    pushMirroredName(r);
    pushU16(r, 0x0021);    // QTYPE  = NBSTAT
    pushU16(r, 0x0001);    // QCLASS = IN
    pushMirroredName(r);   // answer name (no compression; parser handles both)
    pushU16(r, atype);     // answer TYPE
    pushU16(r, 0x0001);    // CLASS = IN
    pushU32(r, 0);         // TTL
    const uint16_t rdlength = static_cast<uint16_t>(1 + entries.size() * 18);
    pushU16(r, rdlength);
    r.push_back(static_cast<uint8_t>(entries.size()));  // NUM_NAMES
    size_t count = 0;
    for (const auto& e : entries) {
        if (truncate_rdata && count == entries.size() - 1) break;
        pushEntry(r, std::get<0>(e), std::get<1>(e), std::get<2>(e));
        ++count;
    }
    return r;
}

} // namespace

// --- builder ---------------------------------------------------------------

void test_buildNbnsNodeStatusQuery_bytes() {
    uint8_t out[50] = {0};
    size_t n = buildNbnsNodeStatusQuery(out, sizeof(out), 0xBEEF);
    TEST_ASSERT_EQUAL_size_t(50, n);

    // Header: txn_id, flags=0, QDCOUNT=1, rest zero.
    TEST_ASSERT_EQUAL_UINT8(0xBE, out[0]);
    TEST_ASSERT_EQUAL_UINT8(0xEF, out[1]);
    TEST_ASSERT_EQUAL_UINT8(0x00, out[2]);
    TEST_ASSERT_EQUAL_UINT8(0x00, out[3]);
    TEST_ASSERT_EQUAL_UINT8(0x00, out[4]);
    TEST_ASSERT_EQUAL_UINT8(0x01, out[5]);
    for (int i = 6; i < 12; ++i) TEST_ASSERT_EQUAL_UINT8(0x00, out[i]);

    // Encoded name: 0x20 "CK" + 30*'A' + 0x00.
    TEST_ASSERT_EQUAL_UINT8(0x20, out[12]);
    TEST_ASSERT_EQUAL_UINT8('C',  out[13]);
    TEST_ASSERT_EQUAL_UINT8('K',  out[14]);
    for (int i = 15; i < 45; ++i) TEST_ASSERT_EQUAL_UINT8('A', out[i]);
    TEST_ASSERT_EQUAL_UINT8(0x00, out[45]);

    // QTYPE NBSTAT, QCLASS IN.
    TEST_ASSERT_EQUAL_UINT8(0x00, out[46]);
    TEST_ASSERT_EQUAL_UINT8(0x21, out[47]);
    TEST_ASSERT_EQUAL_UINT8(0x00, out[48]);
    TEST_ASSERT_EQUAL_UINT8(0x01, out[49]);
}

void test_buildNbnsNodeStatusQuery_rejectsShortBuffer() {
    uint8_t out[49] = {0};
    TEST_ASSERT_EQUAL_size_t(0, buildNbnsNodeStatusQuery(out, sizeof(out), 0x1234));
}

// --- parser ---------------------------------------------------------------

void test_parseNbnsComputerName_singleName() {
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0021,
                                 {{"WIN10-DESK", 0x00, 0x0400}});
    char out[32] = {0};
    TEST_ASSERT_TRUE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("WIN10-DESK", out);
}

void test_parseNbnsComputerName_picksSuffix00() {
    // Workgroup entry first (suffix 0x00, but group bit set → skip),
    // then the unique computer name entry (suffix 0x00, unique → pick).
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0021, {
        {"WORKGROUP",  0x00, 0x8400},   // group bit set
        {"DESKTOP-ABC", 0x00, 0x0400},  // unique → winner
    });
    char out[32] = {0};
    TEST_ASSERT_TRUE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("DESKTOP-ABC", out);
}

void test_parseNbnsComputerName_skipsGroupBit() {
    // Only entry has group bit set → no qualifying unique suffix-00 → false.
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0021,
                                 {{"GROUPNAME", 0x00, 0x8400}});
    char out[32] = {0};
    TEST_ASSERT_FALSE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);
}

void test_parseNbnsComputerName_rejectsTruncated() {
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0021, {
        {"GOODNAME", 0x00, 0x0400},
        {"CUTOFF",   0x00, 0x0400},
    }, /*truncate_rdata=*/true);
    // NUM_NAMES says 2 but only 1 entry's worth of RDATA is present.
    // RDLENGTH was written for 2; truncate just drops the last 18 bytes after
    // the fact, so dgram is short. Trim to be exact:
    r.resize(r.size());  // no-op; buildNbstatResponse already truncated the push.
    char out[32] = {0};
    TEST_ASSERT_FALSE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
}

void test_parseNbnsComputerName_rejectsWrongAnswerType() {
    // Answer RR says NB (0x0020), not NBSTAT (0x0021). Parser must reject.
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0020,
                                 {{"ANYTHING", 0x00, 0x0400}});
    char out[32] = {0};
    TEST_ASSERT_FALSE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
}

void test_parseNbnsComputerName_trimsTrailingSpaces() {
    // "AB" + 13 spaces in the 15-byte slot → "AB".
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0021,
                                 {{"AB", 0x00, 0x0400}});
    char out[32] = {0};
    TEST_ASSERT_TRUE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("AB", out);
}

void test_parseNbnsComputerName_rejectsControlBytes() {
    // Name byte 0x01 in slot 0 → control byte → reject whole parse.
    auto r = buildNbstatResponse(0xBEEF, 1, 0x0021,
                                 {{"\x01OOPS", 0x00, 0x0400}});
    char out[32] = {0};
    TEST_ASSERT_FALSE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
}

void test_parseNbnsComputerName_rejectsAncount0() {
    std::vector<uint8_t> r;
    pushU16(r, 0xBEEF);
    pushU16(r, 0x8400);
    pushU16(r, 1);  // QDCOUNT
    pushU16(r, 0);  // ANCOUNT = 0 → no answer
    pushU16(r, 0);
    pushU16(r, 0);
    pushMirroredName(r);
    pushU16(r, 0x0021);
    pushU16(r, 0x0001);
    char out[32] = {0};
    TEST_ASSERT_FALSE(parseNbnsComputerName(r.data(), r.size(), out, sizeof(out)));
}

void test_parseNbnsComputerName_rejectsShortBuffer() {
    const uint8_t stub[8] = {0};
    char out[32] = {0};
    TEST_ASSERT_FALSE(parseNbnsComputerName(stub, sizeof(stub), out, sizeof(out)));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_buildNbnsNodeStatusQuery_bytes);
    RUN_TEST(test_buildNbnsNodeStatusQuery_rejectsShortBuffer);
    RUN_TEST(test_parseNbnsComputerName_singleName);
    RUN_TEST(test_parseNbnsComputerName_picksSuffix00);
    RUN_TEST(test_parseNbnsComputerName_skipsGroupBit);
    RUN_TEST(test_parseNbnsComputerName_rejectsTruncated);
    RUN_TEST(test_parseNbnsComputerName_rejectsWrongAnswerType);
    RUN_TEST(test_parseNbnsComputerName_trimsTrailingSpaces);
    RUN_TEST(test_parseNbnsComputerName_rejectsControlBytes);
    RUN_TEST(test_parseNbnsComputerName_rejectsAncount0);
    RUN_TEST(test_parseNbnsComputerName_rejectsShortBuffer);
    return UNITY_END();
}
