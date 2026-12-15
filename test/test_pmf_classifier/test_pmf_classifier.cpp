/**
 * @file test_pmf_classifier.cpp
 * @brief Unit tests for classifyPmfTier (ADR-0271, slice-0275).
 *
 * The classifier is pure: it takes `{rsnProtected, mfpc, mfpr, akmMask}` and
 * returns the four-tier label. These tests pin the priority order (OPEN
 * overrides every bit, HARD overrides TRAN, TRAN overrides VULN) and the
 * widened VULN fallback: any RSN row that is not MFPR=1 and not the PSK+SAE
 * transition pair is deauth-vulnerable in practice (ADR-0271 amendment).
 */

#include <unity.h>

#include "utils/pmf_classifier.h"

using adversary::utils::classifyPmfTier;
using adversary::utils::PmfTier;
using adversary::utils::pmfTierLabel;
using adversary::utils::AKM_PSK;
using adversary::utils::AKM_SAE;
using adversary::utils::AKM_8021X;

void setUp() {}
void tearDown() {}

void test_open_wins_regardless_of_bits(void) {
    // No RSN -> OPEN, no matter what the (meaningless) bit inputs look like.
    TEST_ASSERT_EQUAL(PmfTier::OPEN, classifyPmfTier(false, false, false, 0));
    TEST_ASSERT_EQUAL(PmfTier::OPEN, classifyPmfTier(false, true,  true,
                                                     AKM_PSK | AKM_SAE));
}

void test_mfpr_is_hard(void) {
    // The classic WPA3-only shape (SAE, MFPC=1, MFPR=1) and a well-formed
    // WPA2-PMF-required shape (PSK, MFPC=1, MFPR=1) both land in HARD.
    TEST_ASSERT_EQUAL(PmfTier::HARD, classifyPmfTier(true, true, true, AKM_SAE));
    TEST_ASSERT_EQUAL(PmfTier::HARD, classifyPmfTier(true, true, true, AKM_PSK));
}

void test_mfpr_without_mfpc_is_not_hard(void) {
    // Spec-invalid beacon (MFPR=1, MFPC=0): no compliant client negotiates
    // PMF, deauth still works, operator-facing tier is VULN. Catches the
    // earlier "MFPR is the actionable bit" misclassification.
    TEST_ASSERT_EQUAL(PmfTier::VULN, classifyPmfTier(true, false, true, AKM_PSK));
    TEST_ASSERT_EQUAL(PmfTier::VULN, classifyPmfTier(true, false, true, AKM_SAE));
}

void test_tran_needs_both_psk_and_sae(void) {
    // MFPC=1, MFPR=0, PSK+SAE -> transition.
    TEST_ASSERT_EQUAL(PmfTier::TRAN,
        classifyPmfTier(true, true, false, AKM_PSK | AKM_SAE));
}

void test_mfpc_only_without_both_akms_is_vuln(void) {
    // MFPC=1, MFPR=0, AKMs do not advertise both PSK and SAE. In the wild this
    // is WPA2-PSK advertising optional PMF (home routers like DIGIFIBRA-216A),
    // or WPA2-Enterprise with optional PMF. Clients that do not negotiate PMF
    // are still deauth-vulnerable, which is the operator-facing VULN criterion.
    TEST_ASSERT_EQUAL(PmfTier::VULN,
        classifyPmfTier(true, true, false, AKM_PSK));
    TEST_ASSERT_EQUAL(PmfTier::VULN,
        classifyPmfTier(true, true, false, AKM_SAE));
    TEST_ASSERT_EQUAL(PmfTier::VULN,
        classifyPmfTier(true, true, false, AKM_8021X));
    TEST_ASSERT_EQUAL(PmfTier::VULN,
        classifyPmfTier(true, true, false, 0));
}

void test_vuln_is_rsn_with_no_pmf(void) {
    // Classic WPA2-PSK: RSN protected but neither capable nor required.
    TEST_ASSERT_EQUAL(PmfTier::VULN,
        classifyPmfTier(true, false, false, AKM_PSK));
    // Enterprise WPA2 without PMF is also VULN against deauth.
    TEST_ASSERT_EQUAL(PmfTier::VULN,
        classifyPmfTier(true, false, false, AKM_8021X));
}

void test_labels(void) {
    TEST_ASSERT_EQUAL_STRING("HARD", pmfTierLabel(PmfTier::HARD));
    TEST_ASSERT_EQUAL_STRING("TRAN", pmfTierLabel(PmfTier::TRAN));
    TEST_ASSERT_EQUAL_STRING("VULN", pmfTierLabel(PmfTier::VULN));
    TEST_ASSERT_EQUAL_STRING("OPEN", pmfTierLabel(PmfTier::OPEN));
    TEST_ASSERT_EQUAL_STRING("?",    pmfTierLabel(PmfTier::UNKNOWN));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_open_wins_regardless_of_bits);
    RUN_TEST(test_mfpr_is_hard);
    RUN_TEST(test_mfpr_without_mfpc_is_not_hard);
    RUN_TEST(test_tran_needs_both_psk_and_sae);
    RUN_TEST(test_mfpc_only_without_both_akms_is_vuln);
    RUN_TEST(test_vuln_is_rsn_with_no_pmf);
    RUN_TEST(test_labels);
    return UNITY_END();
}
