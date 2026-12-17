/**
 * @file server_manager.h
 * @brief Manages AP, mDNS and WebServer for the Dashboard
 * 
 * Part of Phase 1B: Core Server implementation.
 */

#pragma once

#include <string>
#include <memory>

#include "dashboard_assets.h"
#include "session_store.h"

#ifdef ESP32
#include <WebServer.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#endif

namespace adversary {

/**
 * @brief Server Manager Singleton
 * 
 * Handles the lifecycle of the AP and the WebServer for the dashboard.
 */
class ServerManager {
public:
    static ServerManager& getInstance() {
        static ServerManager instance;
        return instance;
    }

    /**
     * @brief Start the server (AP + WebServer)
     * @return true if both started successfully
     */
    bool start();

    /**
     * @brief Stop the server and dismantle AP
     */
    void stop();

    // The dashboard AP always uses this fixed IP (softAPConfig). Exposed so the UI can
    // show the join URL before the AP is up — the server screen is rendered one last
    // time and pushed to the LCD before the canvas is purged for server mode.
    static constexpr const char* kDashboardIp = "192.168.4.1";

    /**
     * @brief Ensure the dashboard AP WPA2 key exists, generating and persisting a
     *        per-device key when the field is empty. Idempotent. Called before the
     *        pre-purge UI render so the key can be shown, and defensively by setupAP().
     * @return true if a valid key is present on return; false if generation failed.
     */
    bool ensureApKey();

    /**
     * @brief Check if server is running
     */
    bool isRunning() const { return running_; }

    /**
     * @brief Process web server requests
     */
    void update();

    /**
     * @brief Get count of connected stations
     */
    int getConnectedStations() const;

    /**
     * @brief Get server IP address (usually 192.168.4.1)
     */
    const char* getIPAddress() const;

    /**
     * @brief Get server uptime in seconds
     */
    uint32_t getUptime() const;

    /**
     * @brief Get total number of requests handled
     */
    uint32_t getRequestCount() const { return requestCount_; }

    /**
     * @brief Get time of the last request (millis)
     */
    uint32_t getLastRequestTime() const { return lastRequestTime_; }

private:
    ServerManager();
    ~ServerManager() = default;

    bool setupAP();
    bool setupMDNS();
    bool setupWebServer();

    // Route handlers
    void handleRoot();
    void handleNotFound();
    void handleLogin();
    void handleLogout();

    // API handlers
    void handleApiInfo();
    void handleApiSettings();
    void handleApiFilesCaptures();
    void handleApiFilesHandshakes();
    void handleApiFilesPackets();
    void handleApiFilesLogs();
    void handleApiFilesWardriving();
    void handleApiHandshakeDetail();
    void handleApiWardrivingDetail();

    // /api/sessions/* read-only browse surface (ADR-0270, slice-0271).
    // handleApiSessionsList serves /api/sessions directly; the three
    // positional routes (/<id>/meta, /<id>/days, /<id>/events) are
    // dispatched from handleNotFound() like the other detail endpoints.
    void handleApiSessionsList();
    void handleApiSessionMeta(const char* idStr);
    void handleApiSessionDays(const char* idStr);
    void handleApiSessionEvents(const char* idStr);
    
    // API Helpers
    void serveFiles(const char* path, const char* category, bool minimal = false, const char* extension = nullptr);
    String urlDecode(String str);
    bool checkAuth();

    // Send an embedded dashboard shell asset straight from flash (slice-0169).
    void sendDashboardAsset(const DashboardAsset& asset);

    // Form-based session auth (ADR-0170, slice-0171).
    // Four concurrent logins is enough for an operator and a spare browser
    // tab; the LRU evicts beyond that. Both TTLs apply: idle bounds a stale
    // open tab, absolute bounds a long-lived cookie.
    static constexpr size_t   kMaxSessions = 4;
    static constexpr uint32_t kIdleTtlMs   = 30u * 60u * 1000u;   // 30 minutes
    static constexpr uint32_t kAbsTtlMs    = 12u * 60u * 60u * 1000u;  // 12 hours
    Session sessions_[kMaxSessions] = {};

    // Generate a 32-hex-char token (128 bits from esp_random) into @p out
    // (NUL-terminated; out must be at least 33 bytes).
    void generateSessionToken(char* out);

    bool running_;
    uint32_t startTime_;
    uint32_t requestCount_;
    uint32_t lastRequestTime_;

#ifdef ESP32
    std::unique_ptr<WebServer> server_;
    std::unique_ptr<DNSServer> dnsServer_;
#endif

    // Static instance storage for IP/State to avoid allocations in update
    char ipAddress_[16];
};

} // namespace adversary
