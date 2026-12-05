/**
 * @file test_lan_probe_name_commit.cpp
 * @brief Native tests for `shouldCommitProbeName` (slice-0202, A4).
 *
 * First-wins across probes. Combined with the intra-probe SSDP > mDNS > NBNS
 * ordering in `probeHostAt`, this keeps the highest-pedigree name sticky
 * across a later TCP rescan that only harvests NBNS.
 */

#include <unity.h>
#include "modules/network/lan_recon/lan_probe.h"

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

void test_empty_local_empty_prior_no_commit(void) {
    TEST_ASSERT_FALSE(shouldCommitProbeName("", ""));
}

void test_fresh_name_empty_prior_commits(void) {
    TEST_ASSERT_TRUE(shouldCommitProbeName("WORKSTATION", ""));
}

void test_empty_local_keeps_prior(void) {
    TEST_ASSERT_FALSE(shouldCommitProbeName("", "Livingroom-TV"));
}

void test_fresh_name_vs_prior_name_prior_wins(void) {
    // A later TCP NBNS harvest must not clobber a prior UDP SSDP friendlyName.
    TEST_ASSERT_FALSE(shouldCommitProbeName("WORKSTATION", "Livingroom-TV"));
}

void test_null_local_no_commit(void) {
    TEST_ASSERT_FALSE(shouldCommitProbeName(nullptr, ""));
    TEST_ASSERT_FALSE(shouldCommitProbeName(nullptr, "something"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_empty_local_empty_prior_no_commit);
    RUN_TEST(test_fresh_name_empty_prior_commits);
    RUN_TEST(test_empty_local_keeps_prior);
    RUN_TEST(test_fresh_name_vs_prior_name_prior_wins);
    RUN_TEST(test_null_local_no_commit);
    return UNITY_END();
}
