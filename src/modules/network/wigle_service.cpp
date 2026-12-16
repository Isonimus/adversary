/**
 * @file wigle_service.cpp
 * @brief WiGLE.net upload service implementation
 * 
 * Memory-conscious upload flow:
 * 1. Open SD file briefly to get size, then close
 * 2. Allocate SSL, connect to WiGLE API
 * 3. Re-open file and stream in 512-byte chunks
 * 4. Parse response and create sidecar marker on success
 */

#include "wigle_service.h"
#include <cstdio>
#include <cstring>
#include "../storage/settings_manager.h"
#include "../../ui/components/toast_manager.h"
#include "../../config/config.h"
#include "tls_upload.h"
#include "utils/log.h"

#if defined(ESP32) || defined(ARDUINO)
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <SD.h>
#include "../wifi/wifi_connection.h"
#elif defined(UNIT_TEST)
#include "../../test/common/arduino_mocks.h"
#include "../../test/common/SD.h"
#endif

#include "../wardriving/wardriving_config.h"

namespace adversary {

bool WigleService::hasApiKey() const {
    return SettingsManager::getInstance().hasWigleKey();
}

void WigleService::getSidecarPath(const char* filename, char* outPath, size_t outSize) {
    // Build path: /adversary/captures/wardriving/filename.wigle
    // Strip .csv extension and append .wigle
    char baseName[64];
    strncpy(baseName, filename, sizeof(baseName) - 1);
    baseName[sizeof(baseName) - 1] = '\0';
    
    char* ext = strstr(baseName, ".csv");
    if (ext) *ext = '\0';
    
    snprintf(outPath, outSize, "%s/%s.wigle", wardriving::WARDRIVING_DIR, baseName);
}

bool WigleService::createSidecar(const char* filename) {
#if defined(ESP32) || defined(UNIT_TEST)
    char sidecarPath[128];
    getSidecarPath(filename, sidecarPath, sizeof(sidecarPath));
    
    File marker = SD.open(sidecarPath, FILE_WRITE);
    if (!marker) {
        LOG_E("WIGLE", "Failed to create sidecar: %s", sidecarPath);
        return false;
    }
    marker.println("uploaded");
    marker.close();
    LOG_D("WIGLE", "Created sidecar: %s", sidecarPath);
    return true;
#else
    (void)filename;
    return false;
#endif
}

void WigleService::rebuildCache() const {
#if defined(ESP32)
    m_uploadedCache.clear();
    File dir = SD.open(wardriving::WARDRIVING_DIR);
    if (!dir || !dir.isDirectory()) {
        m_cacheValid = true;  // empty cache is a valid state
        if (dir) dir.close();
        return;
    }
    m_uploadedCache.reserve(16);
    while (File entry = dir.openNextFile()) {
        if (!entry.isDirectory()) {
            const char* name = entry.name();
            // entry.name() may be a basename or full path depending on core
            // version; take the trailing component defensively.
            const char* slash = std::strrchr(name, '/');
            const char* base = slash ? slash + 1 : name;
            const size_t n = std::strlen(base);
            if (n > 6 && std::strcmp(base + n - 6, ".wigle") == 0) {
                m_uploadedCache.emplace_back(base, n - 6);
            }
        }
        entry.close();
    }
    dir.close();
    m_uploadedCache.shrink_to_fit();
    m_cacheValid = true;
#else
    m_cacheValid = true;  // native build: empty cache, matches legacy getStatus
#endif
}

void WigleService::invalidateCache() {
    m_cacheValid = false;
}

WigleStatus WigleService::getStatus(const char* filename) const {
    if (!filename) return WigleStatus::NOT_UPLOADED;
#if defined(ESP32)
    if (!m_cacheValid) rebuildCache();

    // The cache stores the CSV base-name without the .csv extension, matching
    // the sidecar naming the writer uses. Strip the caller's extension before
    // lookup so this is agnostic to how the display layer formats the row.
    const char* dot = std::strrchr(filename, '.');
    const size_t baseLen = dot ? static_cast<size_t>(dot - filename) : std::strlen(filename);

    for (const std::string& entry : m_uploadedCache) {
        if (entry.size() == baseLen && std::memcmp(entry.data(), filename, baseLen) == 0) {
            return WigleStatus::UPLOADED;
        }
    }
    return WigleStatus::NOT_UPLOADED;
#elif defined(UNIT_TEST)
    // The native mock SD lacks openNextFile; fall back to the pre-cache path
    // so the host-side test still exercises "sidecar present -> UPLOADED".
    char sidecarPath[128];
    getSidecarPath(filename, sidecarPath, sizeof(sidecarPath));
    return SD.exists(sidecarPath) ? WigleStatus::UPLOADED : WigleStatus::NOT_UPLOADED;
#else
    (void)filename;
    return WigleStatus::NOT_UPLOADED;
#endif
}

bool WigleService::uploadCSV(const char* filepath) {
#ifdef ESP32
    if (!hasApiKey()) {
        showErrorToast("No WiGLE key");
        return false;
    }
    
    // Get filename from path
    const char* filename = strrchr(filepath, '/');
    filename = filename ? filename + 1 : filepath;
    
    LOG_I("WIGLE", "Upload starting: %s", filename);
    
    // Check if already uploaded (sidecar exists)
    if (getStatus(filename) == WigleStatus::UPLOADED) {
        showToast("Already uploaded");
        return true;
    }
    
    // Open file briefly to get size, then close before SSL allocation
    File file = SD.open(filepath, FILE_READ);
    if (!file) {
        showErrorToast("Cannot open file");
        return false;
    }
    
    size_t fileSize = file.size();
    
    if (fileSize == 0 || fileSize > 10 * 1024 * 1024) {  // Max 10MB
        file.close();
        showErrorToast("Invalid file size");
        return false;
    }
    
    file.close();  // *** CRITICAL: Close before SSL allocation ***
    
    // Get API key
    const char* apiKey = SettingsManager::getInstance().getWigleKey();
    
    // Check WiFi
    if (!WiFi.isConnected()) {
        showErrorToast("WiFi required");
        return false;
    }

    // No RTC: refuse TLS on a stale clock so a legit cert's dates still validate.
    if (!tls_upload::timeSyncedForTls()) {
        showErrorToast("Time not synced");
        LOG_W("WIGLE", "Clock not NTP/GPS-synced — skipping (retry next sync)");
        return false;
    }

    tls_upload::assertHeapPurgedForTls("WiGLE");

    // Gate on contiguous heap before allocating TLS buffers (fail fast / retry).
    if (tls_upload::heapTooLowForTls()) {
        showErrorToast("Low heap, try again");
        LOG_W("WIGLE", "Heap too low for TLS — skipping (retry next sync)");
        return false;
    }

    // Create HTTPS client — validate against the embedded root-CA bundle so the
    // WiGLE Basic auth header can't be MITM'd.
    WiFiClientSecure client;
    tls_upload::applyCaBundle(client);
    client.setTimeout(15000);
    
    LOG_I("WIGLE", "Connecting to %s:%d (heap: %lu)",
          WIGLE_HOST, WIGLE_PORT, ESP.getFreeHeap());

    if (!tls_upload::connectWithRetry(client, WIGLE_HOST, WIGLE_PORT, "WiGLE")) {
        showErrorToast("Connection failed");
        LOG_E("WIGLE", "Connect failed (heap: %lu)", ESP.getFreeHeap());
        return false;
    }
    
    // Build multipart form data (slice-0222: stack bufs, no heap churn at TLS window).
    static constexpr const char* kBoundary = "----AdversaryWigleBoundary";
    static constexpr const char* kFooter = "\r\n----AdversaryWigleBoundary--\r\n";
    const size_t footerLen = std::strlen(kFooter);

    char header[256];
    const int headerLen = std::snprintf(header, sizeof(header),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
        "Content-Type: text/csv\r\n\r\n",
        kBoundary, filename);
    if (headerLen < 0 || static_cast<size_t>(headerLen) >= sizeof(header)) {
        client.stop();
        LOG_E("WIGLE", "multipart header overflow (filename too long?)");
        showErrorToast("Header overflow");
        return false;
    }

    const size_t contentLength = static_cast<size_t>(headerLen) + fileSize + footerLen;

    char request[384];
    const int requestLen = std::snprintf(request, sizeof(request),
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Authorization: Basic %s\r\n"
        "Content-Type: multipart/form-data; boundary=%s\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n\r\n",
        WIGLE_UPLOAD_PATH, WIGLE_HOST, apiKey, kBoundary,
        static_cast<unsigned>(contentLength));
    if (requestLen < 0 || static_cast<size_t>(requestLen) >= sizeof(request)) {
        client.stop();
        LOG_E("WIGLE", "HTTP request-line overflow");
        showErrorToast("Request overflow");
        return false;
    }
    client.print(request);
    client.print(header);
    
    // Re-open file for streaming
    file = SD.open(filepath, FILE_READ);
    if (!file) {
        client.stop();
        showErrorToast("Cannot reopen file");
        return false;
    }
    
    // Heap-paced upload. On failure the helper closes the file + client and we
    // return without creating the sidecar marker, so the file is retried later.
    char streamErr[48] = {0};
    if (!tls_upload::streamFile(client, file, fileSize, "WiGLE", streamErr, sizeof(streamErr))) {
        showErrorToast(streamErr[0] ? streamErr : "Upload failed");
        return false;
    }

    // Send footer
    client.print(kFooter);

    // Wait for response
    unsigned long timeout = millis();
    while (client.connected() && !client.available()) {
        if (millis() - timeout > 15000) {
            client.stop();
            showErrorToast("Upload timeout");
            return false;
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
            } else {
                break;  // response capped at 2 KB; header + JSON fits well under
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

    LOG_D("WIGLE", "Response received: %.500s", response);

    // WiGLE API v2 returns JSON: {"success": true, ...}
    const bool success =
        std::strstr(response, "\"success\":true") != nullptr ||
        std::strstr(response, "\"success\": true") != nullptr;

    const bool http200 =
        std::strncmp(response, "HTTP/1.1 200", 12) == 0 ||
        std::strncmp(response, "HTTP/1.0 200", 12) == 0;

    if (http200 && success) {
        createSidecar(filename);
        invalidateCache();  // next getStatus() will see the new sidecar
        WiFiConnection::getInstance().disconnect();
        showSuccessToast("Uploaded to WiGLE!");
        return true;
    }

    // Extract body for error message
    const char* bodySep = std::strstr(response, "\r\n\r\n");
    if (bodySep != nullptr) {
        const char* body = bodySep + 4;
        LOG_D("WIGLE", "Response body: %.500s", body);

        const char* msgKey = std::strstr(body, "\"message\":");
        if (msgKey != nullptr) {
            const char* q1 = std::strchr(msgKey + 10, '"');
            const char* q2 = q1 ? std::strchr(q1 + 1, '"') : nullptr;
            if (q1 != nullptr && q2 != nullptr && q2 > q1 + 1) {
                char errMsg[40];
                const size_t n = static_cast<size_t>(q2 - (q1 + 1));
                std::snprintf(errMsg, sizeof(errMsg), "%.*s%s",
                              static_cast<int>(n > 35 ? 32 : n), q1 + 1,
                              n > 35 ? "..." : "");
                showErrorToast(errMsg);
                return false;
            }
        }
    }

    if (std::strncmp(response, "HTTP/1.1 401", 12) == 0 ||
        std::strncmp(response, "HTTP/1.0 401", 12) == 0) {
        showErrorToast("Invalid WiGLE key");
        return false;
    }

    if (std::strncmp(response, "HTTP/1.1 429", 12) == 0 ||
        std::strncmp(response, "HTTP/1.0 429", 12) == 0) {
        showErrorToast("Rate limited");
        return false;
    }

    showErrorToast("Upload failed");
    return false;
#else
    (void)filepath;
    return false;
#endif
}

} // namespace adversary
