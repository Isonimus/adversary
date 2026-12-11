/**
 * @file pwncrack_service.cpp
 * @brief pwncrack.org cloud cracking service implementation
 */

#include "pwncrack_service.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include "pwncrack_response.h"
#include "pwncrack_potfile.h"
#include "pwncrack_breaker.h"
#include "multipart_boundary.h"
#include "../storage/settings_manager.h"
#include "../storage/capture_registry.h"
#include "tls_upload.h"

#ifndef ESP32
#include "../../test/common/arduino_mocks.h"
#endif

#include "../../ui/components/toast_manager.h"
#include "../../config/config.h"
#include "utils/log.h"

#if defined(ESP32) || defined(ARDUINO)
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <SD.h>
#include "../wifi/wifi_connection.h"
#endif

namespace adversary {

// Stop draining the potfile stream after this long with no new bytes: a stalled or half-closed TLS
// socket must not hang the fetch. TCP flow control throttles the sender while we parse, so a slow
// drain never loses data; only a genuine stall trips this (ADR-0149).
constexpr unsigned long POTFILE_IDLE_TIMEOUT_MS = 5000;

// API key check helper (referenced from the header's hasApiKey()).
bool _pwncrackHasApiKey() {
    return SettingsManager::getInstance().hasPwncrackKey();
}

WpaSecStatus PwncrackService::getStatus(const char* ssid) const {
#ifdef ESP32
    if (!ssid) return WpaSecStatus::NOT_UPLOADED;
    const auto& summaries = CaptureRegistry::getInstance().getHandshakeSummaries();
    for (const auto& s : summaries) {
        if (strcmp(s.ssid, ssid) == 0) return s.pwncrackStatus;
    }
    return WpaSecStatus::NOT_UPLOADED;
#else
    (void)ssid;
    return WpaSecStatus::NOT_UPLOADED;
#endif
}

UploadResult PwncrackService::uploadHandshake(const char* filepath, const char* ssidArg, bool quiet) {
#ifdef ESP32
    const uint32_t now = static_cast<uint32_t>(millis());
    if (pwncrack_breaker::isBreakerOpen(now, breakerUntilMs_)) {
        if (!quiet) showToast("pwncrack: service down, skipped");
        LOG_D("PWNCRACK", "breaker open (until %lu, now %lu), skipping %s",
              (unsigned long)breakerUntilMs_, (unsigned long)now, filepath ? filepath : "");
        return UploadResult::failed("service down");
    }

    UploadResult result = tryUploadHandshake(filepath, ssidArg, quiet);

    // A success (or an already-uploaded reply from the server) resets the
    // breaker: the service answered, that's the signal we care about.
    if (result.outcome == UploadOutcome::Sent ||
        result.outcome == UploadOutcome::AlreadyUploaded) {
        consecutiveFailures_ = 0;
        breakerUntilMs_ = 0;
    } else if (result.outcome == UploadOutcome::Failed &&
               pwncrack_breaker::isServiceHealthFailure(result.reason)) {
        if (++consecutiveFailures_ >= pwncrack_breaker::kFailureThreshold) {
            breakerUntilMs_ = now + pwncrack_breaker::kCooldownMs;
            LOG_W("PWNCRACK",
                  "breaker tripped after %u consecutive failures, cooldown %lus",
                  (unsigned)consecutiveFailures_,
                  (unsigned long)(pwncrack_breaker::kCooldownMs / 1000UL));
        }
    }
    // Local failures (no wifi, low heap, bad file, ...) do not touch state.
    return result;
#else
    (void)filepath; (void)ssidArg; (void)quiet;
    return UploadResult::failed("not supported");
#endif
}

UploadResult PwncrackService::tryUploadHandshake(const char* filepath, const char* ssidArg, bool quiet) {
#ifdef ESP32
    if (!hasApiKey()) {
        showErrorToast("No pwncrack key");
        return UploadResult::failed("no pwncrack key");
    }

    // SSID keys the manifest status; passed in (not derived from the sanitized filename)
    // so special-char SSIDs record status against the right record (ADR-0141).
    String ssid(ssidArg ? ssidArg : "");

    // Skip if already uploaded/cracked (pure RAM lookup, no SD).
    WpaSecStatus current = getStatus(ssid.c_str());
    if (current == WpaSecStatus::UPLOADED || current == WpaSecStatus::CRACKED) {
        if (!quiet) showToast("pwncrack: already sent");
        return UploadResult::already();
    }

    // Open briefly only for size, then close before TLS allocation.
    File file = SD.open(filepath, FILE_READ);
    if (!file) {
        // Fail loud: under a bulk sync the canvas is purged and this toast is
        // invisible, so name the missing path on the serial log (ADR-0142). This
        // is the bail that hid every mis-named PMKID .22000 before ADR-0141.
        LOG_W("PWNCRACK", "upload: cannot open .22000: %s", filepath);
        showErrorToast("No .22000 file");
        return UploadResult::failed("no .22000 file");
    }
    size_t fileSize = file.size();
    file.close();

    // pwncrack rejects >100KB; an empty file is nothing to send.
    if (fileSize == 0 || fileSize > 100 * 1024) {
        LOG_W("PWNCRACK", "upload: bad .22000 size %u: %s", (unsigned)fileSize, filepath);
        showErrorToast("Bad .22000 size");
        return UploadResult::failed("bad .22000 size");
    }

    const char* apiKey = SettingsManager::getInstance().getPwncrackKey();

    if (!WiFi.isConnected()) {
        showErrorToast("WiFi connection required");
        return UploadResult::failed("no wifi");
    }
    if (!tls_upload::timeSyncedForTls()) {
        showErrorToast("Time not synced");
        LOG_W("PWNCRACK", "Clock not NTP/GPS-synced, skipping");
        return UploadResult::failed("time not synced");
    }
    tls_upload::assertHeapPurgedForTls("pwncrack");

    if (tls_upload::heapTooLowForTls()) {
        showErrorToast("Low heap, try again");
        LOG_W("PWNCRACK", "Heap too low for TLS, skipping");
        return UploadResult::failed("low heap");
    }

    WiFiClientSecure client;
    tls_upload::applyCaBundle(client);
    client.setTimeout(15000);

    if (!tls_upload::connectWithRetry(client, PWNCRACK_HOST, PWNCRACK_PORT, "pwncrack")) {
        showErrorToast("Connection failed");
        LOG_E("PWNCRACK", "connect failed (heap: %lu)", ESP.getFreeHeap());
        return UploadResult::failed("connection failed");
    }

    // Multipart body: text field "key" then file field "handshake" (.hc22000).
    // Stack-built (slice-0222) to avoid String churn inside the TLS window.
    // Boundary + closing delimiter live in multipart_boundary.h with a compile-time
    // check pinning the RFC 2046 "--" + boundary + "--" invariant.
    const char* const kBoundary = multipart::kBoundary;
    const char* const kFooter = multipart::kClosingDelimiter;
    const size_t footerLen = sizeof(multipart::kClosingDelimiter) - 1;

    char preamble[384];
    const int preambleLen = std::snprintf(preamble, sizeof(preamble),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"key\"\r\n\r\n"
        "%s\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"handshake\"; filename=\"%s.hc22000\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n",
        kBoundary, apiKey, kBoundary, ssid.c_str());
    if (preambleLen < 0 || static_cast<size_t>(preambleLen) >= sizeof(preamble)) {
        client.stop();
        LOG_E("PWNCRACK", "multipart preamble overflow (SSID/key too long?)");
        showErrorToast("Preamble overflow");
        return UploadResult::failed("preamble overflow");
    }

    const size_t contentLength = static_cast<size_t>(preambleLen) + fileSize + footerLen;

    char request[320];
    const int requestLen = std::snprintf(request, sizeof(request),
        "POST /upload_handshake HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Content-Type: multipart/form-data; boundary=%s\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n\r\n",
        PWNCRACK_HOST, kBoundary, static_cast<unsigned>(contentLength));
    if (requestLen < 0 || static_cast<size_t>(requestLen) >= sizeof(request)) {
        client.stop();
        LOG_E("PWNCRACK", "HTTP request-line overflow");
        showErrorToast("Request overflow");
        return UploadResult::failed("request overflow");
    }
    client.print(request);
    client.print(preamble);

    // Reopen for streaming (TLS buffers already allocated, file was closed).
    file = SD.open(filepath, FILE_READ);
    if (!file) {
        client.stop();
        LOG_W("PWNCRACK", "upload: cannot reopen %s", filepath);
        showErrorToast("Cannot reopen file");
        return UploadResult::failed("cannot reopen file");
    }

    char streamErr[48] = {0};
    if (!tls_upload::streamFile(client, file, fileSize, "pwncrack", streamErr, sizeof(streamErr))) {
        LOG_W("PWNCRACK", "upload: stream failed: %s", streamErr[0] ? streamErr : "unknown");
        showErrorToast(streamErr[0] ? streamErr : "Upload failed");
        return UploadResult::failed("upload failed");
    }

    client.print(kFooter);

    // Read response.
    unsigned long timeout = millis();
    while (client.connected() && !client.available()) {
        if (millis() - timeout > 10000) {
            client.stop();
            LOG_W("PWNCRACK", "upload: response timeout for %s", filepath);
            showErrorToast("Upload timeout");
            return UploadResult::failed("upload timeout");
        }
        delay(10);
    }

    // Fixed-size response accumulator (slice-0222, storage class corrected in slice-0225):
    // stack-local, not static, so the 2 KB does not live permanently in .bss.
    constexpr size_t kResponseBufMax = 2048;
    char response[kResponseBufMax];
    size_t responseLen = 0;
    timeout = millis();
    while (client.connected() || client.available()) {
        if (client.available()) {
            int c = client.read();
            if (c < 0) continue;
            if (responseLen < kResponseBufMax - 1) {
                response[responseLen++] = static_cast<char>(c);
            }
            timeout = millis();
        } else if (millis() - timeout > 5000) {
            break;
        } else {
            delay(10);
        }
    }
    response[responseLen] = '\0';
    client.stop();

    // Parse HTTP status line: "HTTP/1.1 <code> ..."
    int httpCode = 0;
    const char* sp = std::strchr(response, ' ');
    if (sp != nullptr && responseLen >= static_cast<size_t>((sp - response) + 4)) {
        httpCode = std::atoi(sp + 1);
    }

    LOG_D("PWNCRACK", "upload response: %s", response);

    // Classify against the measured JSON contract, fail-closed (ADR-0148): accepted only on HTTP 200
    // with a JSON {"success": true}. Body is everything past the header terminator; absent terminator
    // leaves body empty, which the classifier rejects. Full response is logged above, so an
    // unrecognised reply keeps the capture at NOT_UPLOADED to retry.
    const char* bodySep = std::strstr(response, "\r\n\r\n");
    const char* body = bodySep ? bodySep + 4 : "";
    const size_t bodyLen = bodySep
        ? responseLen - static_cast<size_t>((bodySep - response) + 4)
        : 0;

    if (pwncrackUploadAccepted(httpCode, body, bodyLen)) {
        CaptureRegistry::getInstance().setPwncrackStatus(ssid.c_str(), WpaSecStatus::UPLOADED);
        if (!quiet) showSuccessToast("Sent to pwncrack!");
        return UploadResult::sent();
    }

    char msg[40];
    std::snprintf(msg, sizeof(msg), "pwncrack err %d", httpCode);
    LOG_W("PWNCRACK", "upload rejected (HTTP %d) for %s", httpCode, filepath);
    showErrorToast(msg);
    return UploadResult::failed("server rejected");
#else
    (void)filepath;
    (void)ssidArg;
    (void)quiet;
    return UploadResult::failed("not supported");
#endif
}

int PwncrackService::fetchCrackedResults(bool quiet) {
#ifdef ESP32
    if (!hasApiKey()) {
        if (!quiet) showErrorToast("No pwncrack key");
        return 0;
    }

    const char* apiKey = SettingsManager::getInstance().getPwncrackKey();

    if (!tls_upload::timeSyncedForTls()) {
        if (!quiet) showErrorToast("Time not synced");
        LOG_W("PWNCRACK", "Clock not NTP/GPS-synced — skipping results fetch");
        return 0;
    }

    tls_upload::assertHeapPurgedForTls("pwncrack-fetch");

    WiFiClientSecure client;
    tls_upload::applyCaBundle(client);
    client.setTimeout(30000);

    HTTPClient http;
    String url = "https://";
    url += PWNCRACK_HOST;
    url += "/download_potfile_script?key=";
    url += apiKey;

    http.setTimeout(30000);
    http.setReuse(false);
    if (!http.begin(client, url)) {
        if (!quiet) showErrorToast("HTTP begin failed");
        return 0;
    }

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        // errorToString() only maps NEGATIVE HTTPClient codes; for a positive
        // HTTP status (404/403/...) it returns "" so we print the code too.
        // Cloudflare's 5xx family are server-side transients, not device bugs;
        // name them so the operator knows a retry later is the right move
        // rather than hunting a local fault. 522 = CF origin timeout, 520 =
        // CF unknown-origin-error, 523 = CF origin unreachable (slice-0218).
        if (httpCode < 0) {
            LOG_E("PWNCRACK", "results fetch failed: HTTP %d (%s)",
                  httpCode, http.errorToString(httpCode).c_str());
        } else if (httpCode == 520 || httpCode == 522 || httpCode == 523) {
            LOG_E("PWNCRACK", "results fetch failed: HTTP %d "
                  "(pwncrack.org unavailable, Cloudflare %d - retry later)",
                  httpCode, httpCode);
        } else {
            LOG_E("PWNCRACK", "results fetch failed: HTTP %d (server status)",
                  httpCode);
        }
        http.end();
        // 404 = no potfile for this key yet (nothing cracked). Benign, not an
        // error — don't shout, matching the "no results" wording used below.
        if (httpCode == HTTP_CODE_NOT_FOUND) {
            if (!quiet) showToast("No pwncrack results yet");
            return 0;
        }
        if (!quiet) {
            if (httpCode < 0) {
                showErrorToast("Connection failed");
            } else {
                char msg[32];
                snprintf(msg, sizeof(msg), "pwncrack HTTP %d", httpCode);
                showErrorToast(msg);
            }
        }
        return 0;
    }

    WiFiClient* stream = http.getStreamPtr();
    if (!stream) {
        http.end();
        if (!quiet) showErrorToast("No response stream");
        return 0;
    }

    // Match every potfile row against resident captures during the drain (pure RAM, no SD), buffering
    // only the matched rows, then apply them after http.end(). No SD write happens while the TLS socket
    // is open, which is the no-PSRAM fragmentation discipline the deferral protects (ADR-0149). The
    // buffer is bounded by the number of distinct local captures: the device can never apply more cracks
    // than it has captures, and an unmatched row is discarded here as it was before. No fixed cap.
    auto& registry = CaptureRegistry::getInstance();
    struct PendingCrack { int summaryIndex; char password[65]; uint8_t bssid[6]; bool bssidValid; };
    std::vector<PendingCrack> pending;
    pending.reserve(registry.getHandshakeSummaries().size());

    // nextLine pulls one line from the TLS stream, applying the same idle timeout as before. It returns
    // a trailing line that lacks a terminator once, then -1 when the stream is exhausted.
    unsigned long idle = millis();
    auto nextLine = [&](char* buf, size_t cap) -> int {
        int n = 0;
        for (;;) {
            if (stream->available()) {
                const char c = stream->read();
                idle = millis();
                if (c == '\n') { buf[n] = '\0'; return n; }
                if (c != '\r' && n < static_cast<int>(cap) - 1) buf[n++] = c;
            } else if (stream->connected() && millis() - idle <= POTFILE_IDLE_TIMEOUT_MS) {
                delay(10);
            } else {
                if (n > 0) { buf[n] = '\0'; return n; }  // final line without a newline.
                return -1;  // stream exhausted.
            }
        }
    };

    auto onResult = [&](const PotfileResult& r) {
        const int idx = registry.findSummaryIndexByBssidOrSsid(r.bssidValid ? r.bssid : nullptr, r.ssid);
        if (idx < 0) {
            LOG_W("PWNCRACK", "result unmatched: %s", r.ssid);
            return;
        }
        LOG_D("PWNCRACK", "Cracked: %s / %s", r.ssid, r.password);
        // De-dup by capture so the buffer stays bounded by the local capture count; a later row for the
        // same capture (e.g. matched once by BSSID, once by SSID) just refreshes the password.
        for (auto& p : pending) {
            if (p.summaryIndex == idx) {
                strncpy(p.password, r.password, sizeof(p.password) - 1);
                p.password[sizeof(p.password) - 1] = '\0';
                p.bssidValid = r.bssidValid;
                if (r.bssidValid) memcpy(p.bssid, r.bssid, 6);
                return;
            }
        }
        PendingCrack pc{};
        pc.summaryIndex = idx;
        strncpy(pc.password, r.password, sizeof(pc.password) - 1);
        pc.password[sizeof(pc.password) - 1] = '\0';
        pc.bssidValid = r.bssidValid;
        if (r.bssidValid) memcpy(pc.bssid, r.bssid, 6);
        pending.push_back(pc);
    };

    const int downloadedCount = collectPotfileResults(nextLine, onResult);

    http.end();  // heap available again

    int appliedCount = 0;
    for (auto& p : pending) {
        if (registry.applyCrackedAt(p.summaryIndex, p.bssidValid ? p.bssid : nullptr, p.password)) {
            appliedCount++;
        }
    }

    if (appliedCount > 0) {
        char msg[48];
        snprintf(msg, sizeof(msg), "%d cracked (pwncrack)!", appliedCount);
        showSuccessToast(msg);  // good news always shown
    } else if (!quiet && downloadedCount > 0) {
        char msg[48];
        snprintf(msg, sizeof(msg), "%d results, none here", downloadedCount);
        showToast(msg);
    } else if (!quiet) {
        showToast("No pwncrack results yet");
    }

    return appliedCount;
#else
    return 0;
#endif
}

} // namespace adversary
