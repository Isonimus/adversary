/**
 * @file test_lan_probe_state.cpp
 * @brief Pure tests for the slice-0179 probe-state row labels and action-label helper.
 *
 * Exercises the helpers in `lan_host.h` that drive LanReconScreen row rendering and
 * action-menu composition: `lanHostPortsLabel` and `probeActionLabel`. Covers the four
 * row-label states and the rescan-replaces-mask contract.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_host.h"

#include <cstring>

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

static LanHost makeHost() {
    LanHost h{};
    h.ip = 0;
    memset(h.mac, 0, 6);
    h.vendor_tag[0] = '\0';
    h.first_seen_ms = 1000;
    h.last_seen_ms  = 1000;
    h.ports_mask    = 0;
    h.last_probed_ms = 0;
    h.banner[0]     = '\0';
    h.flags         = 0;
    h.probing       = 0;
    return h;
}

void test_row_label_not_probed() {
    LanHost h = makeHost();
    char out[32];
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("(not probed)", out);
}

void test_row_label_probing_overrides_other_state() {
    LanHost h = makeHost();
    h.probing        = 1;
    h.last_probed_ms = 5000;        // would normally mean "probed"
    h.ports_mask     = (1u << LAN_PORT_HTTP);  // would normally list "80"
    char out[32];
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("probing...", out);
}

void test_row_label_no_open_ports() {
    LanHost h = makeHost();
    h.last_probed_ms = 5000;
    h.ports_mask     = 0;
    char out[32];
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("(no open ports)", out);
}

void test_row_label_has_ports() {
    LanHost h = makeHost();
    h.last_probed_ms = 5000;
    h.ports_mask     = (1u << LAN_PORT_SSH) | (1u << LAN_PORT_HTTP) |
                       (1u << LAN_PORT_HTTPS);
    char out[32];
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("22,80,443", out);
}

void test_row_label_truncates_safely() {
    LanHost h = makeHost();
    h.last_probed_ms = 5000;
    h.ports_mask     = 0x7F;  // all seven bits set
    char out[6];              // too small for the full list
    lanHostPortsLabel(h, out, sizeof(out));
    // Must still be nul-terminated and not overrun.
    TEST_ASSERT_EQUAL_CHAR('\0', out[sizeof(out) - 1]);
}

void test_action_label_toggle_scan_vs_rescan() {
    LanHost h = makeHost();
    TEST_ASSERT_EQUAL_STRING("Scan ports", probeActionLabel(h));
    h.last_probed_ms = 1;
    TEST_ASSERT_EQUAL_STRING("Rescan ports", probeActionLabel(h));
}

void test_rescan_replaces_mask_contract() {
    // Simulate the engine's probeHostAt rescan contract: on entry the mask and banner
    // are wiped before new probes run. The row label after the wipe + a successful
    // single-port result should reflect ONLY the fresh result, not the merged union.
    LanHost h = makeHost();
    h.last_probed_ms = 1000;
    h.ports_mask     = (1u << LAN_PORT_SSH) | (1u << LAN_PORT_HTTP);
    strncpy(h.banner, "lighttpd/1.4.59", sizeof(h.banner) - 1);

    // Engine's rescan step 1: wipe.
    h.ports_mask = 0;
    h.banner[0]  = '\0';
    h.probing    = 1;

    // Engine's rescan step 2: new result (only HTTPS open now).
    h.ports_mask |= (1u << LAN_PORT_HTTPS);
    h.probing = 0;
    h.last_probed_ms = 2000;

    char out[32];
    lanHostPortsLabel(h, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("443", out);
    TEST_ASSERT_EQUAL_CHAR('\0', h.banner[0]);
    TEST_ASSERT_EQUAL_UINT32(2000u, h.last_probed_ms);
}

void test_row_label_bounds_check() {
    LanHost h = makeHost();
    // out_len == 0 must be a no-op (no write past out).
    char guard[2] = { 'A', 'B' };
    lanHostPortsLabel(h, guard, 0);
    TEST_ASSERT_EQUAL_CHAR('A', guard[0]);
    TEST_ASSERT_EQUAL_CHAR('B', guard[1]);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_row_label_not_probed);
    RUN_TEST(test_row_label_probing_overrides_other_state);
    RUN_TEST(test_row_label_no_open_ports);
    RUN_TEST(test_row_label_has_ports);
    RUN_TEST(test_row_label_truncates_safely);
    RUN_TEST(test_action_label_toggle_scan_vs_rescan);
    RUN_TEST(test_rescan_replaces_mask_contract);
    RUN_TEST(test_row_label_bounds_check);
    return UNITY_END();
}
