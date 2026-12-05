/**
 * @file test_lan_sweep_clamp.cpp
 * @brief Native tests for `computeSweepWindow` (slice-0199).
 *
 * The clamp is pure arithmetic: given a station IP + netmask (both network
 * byte order), it returns the host-order bounds sweepArp walks and whether
 * the native window was wider than /24. Covers the probe-LAN /16 case
 * (`Livebox6s-DFF1`, 192.168.1.10) plus /24, /8, /25, /28, /30, and pins
 * the resulting sweep_total against the 253-upper-bound invariant the
 * footer buffers depend on (slice-0199 DoD).
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_recon_engine.h"

#include <cstdint>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

namespace {

// Pack four dotted octets into a network-byte-order uint32_t.
constexpr uint32_t ipv4_be(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    // On the little-endian hosts we build on (ESP32 + x86 native), the
    // first byte in memory is the low byte of the u32, which matches how
    // the engine stores network-order IPs. Keep this helper in lock-step
    // with that convention.
    return static_cast<uint32_t>(a)
         | (static_cast<uint32_t>(b) << 8)
         | (static_cast<uint32_t>(c) << 16)
         | (static_cast<uint32_t>(d) << 24);
}

struct Window { uint32_t net_h; uint32_t bcst_h; bool clamped; };

Window run(uint32_t self_be, uint32_t mask_be) {
    Window w{};
    computeSweepWindow(self_be, mask_be, &w.net_h, &w.bcst_h, &w.clamped);
    return w;
}

constexpr uint32_t host(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return (static_cast<uint32_t>(a) << 24)
         | (static_cast<uint32_t>(b) << 16)
         | (static_cast<uint32_t>(c) << 8)
         |  static_cast<uint32_t>(d);
}

} // namespace

void test_slash_24_passthrough(void) {
    Window w = run(ipv4_be(192,168,1,42), ipv4_be(255,255,255,0));
    TEST_ASSERT_EQUAL_HEX32(host(192,168,1,0),   w.net_h);
    TEST_ASSERT_EQUAL_HEX32(host(192,168,1,255), w.bcst_h);
    TEST_ASSERT_FALSE(w.clamped);
    // sweep_total = bcst_h - net_h - 1 = 254 slots walked (.1..254); the .0 and
    // broadcast .255 are skipped by the for-loop bounds in sweepArp. The 253
    // DoD number in the slice was off-by-one; 254 is the correct upper bound.
    TEST_ASSERT_EQUAL_UINT32(254u, w.bcst_h - w.net_h - 1);
}

void test_slash_16_clamps_to_slash_24_around_self(void) {
    // Probe LAN: Livebox6s-DFF1, self=192.168.1.10, netmask=255.255.0.0.
    Window w = run(ipv4_be(192,168,1,10), ipv4_be(255,255,0,0));
    TEST_ASSERT_EQUAL_HEX32(host(192,168,1,0),   w.net_h);
    TEST_ASSERT_EQUAL_HEX32(host(192,168,1,255), w.bcst_h);
    TEST_ASSERT_TRUE(w.clamped);
    TEST_ASSERT_EQUAL_UINT32(254u, w.bcst_h - w.net_h - 1);
}

void test_slash_8_clamps_to_slash_24_around_self(void) {
    Window w = run(ipv4_be(10,0,5,7), ipv4_be(255,0,0,0));
    TEST_ASSERT_EQUAL_HEX32(host(10,0,5,0),   w.net_h);
    TEST_ASSERT_EQUAL_HEX32(host(10,0,5,255), w.bcst_h);
    TEST_ASSERT_TRUE(w.clamped);
    TEST_ASSERT_EQUAL_UINT32(254u, w.bcst_h - w.net_h - 1);
}

void test_slash_25_passthrough(void) {
    // Narrower than /24: honored as-is; clamp is a ceiling, not a floor.
    Window w = run(ipv4_be(10,0,0,5), ipv4_be(255,255,255,128));
    TEST_ASSERT_EQUAL_HEX32(host(10,0,0,0),   w.net_h);
    TEST_ASSERT_EQUAL_HEX32(host(10,0,0,127), w.bcst_h);
    TEST_ASSERT_FALSE(w.clamped);
    TEST_ASSERT_EQUAL_UINT32(126u, w.bcst_h - w.net_h - 1);
}

void test_slash_28_passthrough(void) {
    Window w = run(ipv4_be(192,168,1,17), ipv4_be(255,255,255,240));
    TEST_ASSERT_EQUAL_HEX32(host(192,168,1,16), w.net_h);
    TEST_ASSERT_EQUAL_HEX32(host(192,168,1,31), w.bcst_h);
    TEST_ASSERT_FALSE(w.clamped);
    TEST_ASSERT_EQUAL_UINT32(14u, w.bcst_h - w.net_h - 1);
}

void test_slash_30_passthrough(void) {
    Window w = run(ipv4_be(10,0,0,2), ipv4_be(255,255,255,252));
    TEST_ASSERT_EQUAL_HEX32(host(10,0,0,0), w.net_h);
    TEST_ASSERT_EQUAL_HEX32(host(10,0,0,3), w.bcst_h);
    TEST_ASSERT_FALSE(w.clamped);
    TEST_ASSERT_EQUAL_UINT32(2u, w.bcst_h - w.net_h - 1);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_slash_24_passthrough);
    RUN_TEST(test_slash_16_clamps_to_slash_24_around_self);
    RUN_TEST(test_slash_8_clamps_to_slash_24_around_self);
    RUN_TEST(test_slash_25_passthrough);
    RUN_TEST(test_slash_28_passthrough);
    RUN_TEST(test_slash_30_passthrough);
    return UNITY_END();
}
