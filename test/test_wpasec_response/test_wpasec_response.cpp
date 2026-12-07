/**
 * @file test_wpasec_response.cpp
 * @brief Pure-function tests for the WPA-SEC upload-response classifier (slice-0222).
 *
 * Pins every marker the pre-slice inline code matched; the marker strings and the
 * priority order are the behavioural contract the service relies on.
 */

#include <cstring>
#include <unity.h>

#include "modules/network/wpasec_response.h"

using adversary::wpaSecClassifyResponse;
using adversary::WpaSecVerdict;

void setUp(void) {}
void tearDown(void) {}

static WpaSecVerdict classify(const char* body) {
    return wpaSecClassifyResponse(body, std::strlen(body));
}

// --- Duplicate --------------------------------------------------------------

void test_duplicate_marker_matches(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::Duplicate),
                      static_cast<int>(classify("HTTP/1.1 200 OK\r\n\r\nalready in database")));
}

void test_duplicate_wins_over_uploaded_in_mixed_response(void) {
    // Priority rule: Duplicate takes precedence; a response that somehow carries both
    // markers must still classify as Duplicate so the capture is not re-uploaded.
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::Duplicate),
                      static_cast<int>(classify("Uploaded ... but already in database")));
}

// --- InvalidNoHandshakes ----------------------------------------------------

void test_invalid_no_valid_handshakes_marker(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::InvalidNoHandshakes),
                      static_cast<int>(classify("No valid handshakes")));
}

void test_invalid_zero_eapol_marker(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::InvalidNoHandshakes),
                      static_cast<int>(classify("summary: 0 EAPOL pairs written")));
}

// --- UploadedNew ------------------------------------------------------------

void test_uploaded_marker_alone(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UploadedNew),
                      static_cast<int>(classify("Uploaded 1 handshake.")));
}

void test_eapol_pairs_marker_alone(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UploadedNew),
                      static_cast<int>(classify("3 EAPOL pairs written to /tmp/x.hc22000")));
}

void test_uploaded_and_eapol_both_present(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UploadedNew),
                      static_cast<int>(classify("Uploaded.\n1 EAPOL pairs written")));
}

// --- UploadedPmkidOnly ------------------------------------------------------

void test_pmkid_only_marker(void) {
    // A PMKID-only capture: no `Uploaded`, no `EAPOL pairs written`, only the PMKID line.
    // Must classify as UploadedPmkidOnly (not UnrecognisedServerError) or the capture
    // stays NOT_UPLOADED and gets re-uploaded forever.
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UploadedPmkidOnly),
                      static_cast<int>(classify("PMKID written to 22000 hash file")));
}

void test_uploaded_wins_over_pmkid_when_both_present(void) {
    // Priority rule: `Uploaded` takes precedence over the PMKID-only marker when the
    // server includes both (the mixed case the pre-slice code also accepted).
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UploadedNew),
                      static_cast<int>(classify("Uploaded; PMKID written to 22000 hash file")));
}

// --- UnrecognisedServerError -----------------------------------------------

void test_unrecognised_html_server_error(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UnrecognisedServerError),
                      static_cast<int>(classify("<html>500 Internal Server Error</html>")));
}

void test_unrecognised_empty_body(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UnrecognisedServerError),
                      static_cast<int>(classify("")));
}

void test_unrecognised_nullptr(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UnrecognisedServerError),
                      static_cast<int>(wpaSecClassifyResponse(nullptr, 0)));
}

// --- Length bound -----------------------------------------------------------

void test_len_bound_prevents_match_past_end(void) {
    // A buffer that would match "Uploaded" past its declared length must not match:
    // the ring accumulator passes in the true length, not a strlen of the whole slab.
    const char* buf = "Uploaded";
    TEST_ASSERT_EQUAL(static_cast<int>(WpaSecVerdict::UnrecognisedServerError),
                      static_cast<int>(wpaSecClassifyResponse(buf, 3))); // only "Upl"
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_duplicate_marker_matches);
    RUN_TEST(test_duplicate_wins_over_uploaded_in_mixed_response);
    RUN_TEST(test_invalid_no_valid_handshakes_marker);
    RUN_TEST(test_invalid_zero_eapol_marker);
    RUN_TEST(test_uploaded_marker_alone);
    RUN_TEST(test_eapol_pairs_marker_alone);
    RUN_TEST(test_uploaded_and_eapol_both_present);
    RUN_TEST(test_pmkid_only_marker);
    RUN_TEST(test_uploaded_wins_over_pmkid_when_both_present);
    RUN_TEST(test_unrecognised_html_server_error);
    RUN_TEST(test_unrecognised_empty_body);
    RUN_TEST(test_unrecognised_nullptr);
    RUN_TEST(test_len_bound_prevents_match_past_end);
    return UNITY_END();
}
