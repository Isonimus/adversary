#pragma once

#include "../ap/ap_types.h"
#include "../ap/arduino_captive.h"
#include "deauth.h"
#include <cstdint>

namespace adversary::attack {

// Maximum clients the rogue SoftAP admits, and therefore the size of any buffer that reads
// them back. The SoftAP max_connection, the display's client array, and the getClients()
// request must all agree: a drift truncates the clients list (see slice-0076). The ESP32 SDK
// caps SoftAP at 10 regardless; 8 is our chosen ceiling. Distinct from config::MAX_CLIENTS
// (100), which bounds other modules' client tracking, not this AP.
constexpr uint8_t EVIL_TWIN_MAX_CLIENTS = 8;

/**
 * @brief Evil Twin attack state
 */
enum class EvilTwinState {
    IDLE,
    STARTING,
    RUNNING,
    STOPPING,
    ERROR
};

/**
 * @brief Evil Twin attack statistics
 */
struct EvilTwinStats {
    uint32_t clientsConnected = 0;      // Current connected clients
    uint32_t totalConnections = 0;      // Total connections since start
    uint32_t credentialsCaptured = 0;   // Credentials harvested
    uint32_t dnsQueries = 0;            // DNS queries answered
    uint32_t httpRequests = 0;          // HTTP requests served
    uint32_t deauthsSent = 0;           // Deauth frames sent to real AP
    uint32_t startTime = 0;             // Attack start timestamp
    
    uint32_t getDuration() const;
};

/**
 * @brief Evil Twin AP Attack
 * 
 * Creates a rogue access point that mimics a target network.
 * Combines SoftAP, DNS hijacking, and captive portal to
 * intercept credentials from unsuspecting clients.
 * 
 * Attack flow:
 * 1. Clone target network's SSID (optionally BSSID)
 * 2. Start soft AP with same name but no encryption
 * 3. Deauth clients from real AP to force reconnection
 * 4. Clients connect to our rogue AP (stronger signal / open)
 * 5. DNS hijacks all requests to our captive portal
 * 6. Portal captures credentials
 */
class EvilTwin {
public:
    EvilTwin();
    ~EvilTwin();
    
    // Prevent copying
    EvilTwin(const EvilTwin&) = delete;
    EvilTwin& operator=(const EvilTwin&) = delete;
    
    /**
     * @brief Configure Evil Twin for target network
     * @param ssid Target network SSID to clone
     * @param bssid Target BSSID (optional, for MAC cloning)
     * @param channel Target channel
     */
    void setTarget(const char* ssid, const uint8_t* bssid = nullptr, uint8_t channel = 1);
    
    /**
     * @brief Enable/disable deauth of real AP clients
     * @param enable If true, periodically deauth clients from real AP
     * @param intervalMs Interval between deauth bursts
     */
    void setDeauthEnabled(bool enable, uint32_t intervalMs = 5000);
    
    /**
     * @brief Configure captive portal
     * @param config Portal configuration
     */
    void setPortalConfig(const ap::CaptivePortalConfig& config);
    
    /**
     * @brief Force stop the captive portal (DNS + HTTP) regardless of state
     * Used to ensure DNS port 53 is released before other attacks start
     */
    void forceStopPortal() { arduinoPortal_.stop(); }
    
    /**
     * @brief Start Evil Twin attack
     * @return true if started successfully
     */
    bool start();
    
    /**
     * @brief Stop Evil Twin attack
     */
    void stop();
    
    /**
     * @brief Update attack (call in main loop)
     * Processes DNS, HTTP, deauth timing
     */
    void update();
    
    /**
     * @brief Get current attack state
     */
    EvilTwinState getState() const { return state_; }
    
    /**
     * @brief Check if attack is active
     */
    bool isRunning() const { return state_ == EvilTwinState::RUNNING; }
    
    /**
     * @brief Get attack statistics
     */
    const EvilTwinStats& getStats() const { return stats_; }
    
    /**
     * @brief Get captured credentials
     */
    const std::vector<ap::CapturedCredential>& getCredentials() const;
    
    /**
     * @brief Get connected clients
     * @param clients Output array
     * @param maxClients Size of output array
     * @return Number of clients
     */
    uint8_t getClients(ap::APClient* clients, uint8_t maxClients) const;

    // ===== Per-client actions (ADR-0132) =====
    // The connected clients are stations on our own rogue AP, so eviction is deauth-on-sight,
    // not a refused association (the Arduino softAP has no deny-list). "Deauth once" bounces a
    // client (re-triggers the captive portal); the blocklist keeps a client off for the session
    // by deauthing it every update() cycle it is still associated.

    /**
     * @brief Send a single targeted deauth burst at one connected client. No blocklist state;
     * the client will reconnect to our open AP within seconds (a nudge, not a kick).
     */
    void deauthClientOnce(const uint8_t* clientMac);

    /**
     * @brief Add a client MAC to the session blocklist. update() then deauths it on every cycle
     * it remains associated. Returns false if already blocked or the blocklist is full.
     */
    bool blockClient(const uint8_t* clientMac);

    /**
     * @brief Remove a client MAC from the blocklist. Returns false if it was not blocked.
     */
    bool unblockClient(const uint8_t* clientMac);

    /**
     * @brief Whether a client MAC is on the blocklist.
     */
    bool isClientBlocked(const uint8_t* clientMac) const;

    /**
     * @brief Number of MACs currently on the blocklist.
     */
    uint8_t getBlockedCount() const { return blockedCount_; }

    /**
     * @brief Get target SSID
     */
    const char* getTargetSSID() const { return targetSSID_; }
    
    /**
     * @brief Get target channel
     */
    uint8_t getTargetChannel() const { return targetChannel_; }

    /**
     * @brief Get target BSSID (6 bytes; zeroed when no BSSID was set).
     *
     * Added for the scope-override gate (ADR-0258, slice-0260) so the screen can
     * check scope against the configured twin target without reaching into
     * private state.
     */
    const uint8_t* getTargetBSSID() const { return targetBSSID_; }
    bool hasTargetBSSID() const { return hasTargetBSSID_; }

private:
    EvilTwinState state_ = EvilTwinState::IDLE;
    EvilTwinStats stats_;
    
    // Target network info
    char targetSSID_[33] = {0};
    uint8_t targetBSSID_[6] = {0};
    uint8_t targetChannel_ = 1;
    bool hasTargetBSSID_ = false;
    
    // Deauth settings
    bool deauthEnabled_ = false;  // Default OFF - user must enable explicitly
    uint32_t deauthIntervalMs_ = 5000;
    uint32_t lastDeauthTime_ = 0;
    
    // Components - use Arduino-based captive portal for reliability
    ap::ArduinoCaptivePortal arduinoPortal_;  // Combined DNS + HTTP using Arduino libs
    // Note: Uses DeauthAttack::getInstance() singleton
    
    // Portal config (still used for some settings)
    ap::CaptivePortalConfig portalConfig_;

    // Session blocklist of client MACs to keep off our rogue AP (ADR-0132). Fixed array over a
    // std::set to avoid heap churn on this chip; sized to the AP client ceiling, so it can hold
    // every admissible client. Cleared on stop() (so each attack starts fresh).
    uint8_t blocklist_[EVIL_TWIN_MAX_CLIENTS][6] = {};
    uint8_t blockedCount_ = 0;
    int findBlocked(const uint8_t* mac) const;  ///< index in blocklist_, or -1

    void sendDeauthBurst();
    void enforceBlocklist();  ///< deauth any blocklisted client still associated (per update cycle)
    void sendApDeauth(const uint8_t targets[][6], uint8_t count);  ///< burst sourced from our AP BSSID
    void updateStats();
};

} // namespace adversary::attack
