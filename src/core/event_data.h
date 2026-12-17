/**
 * @file event_data.h
 * @brief Event payload definitions for the EventBus system
 * 
 * Contains the EventData struct with typed payloads for different event types.
 */

#pragma once

#include <cstdint>
#include <cstring>
#include "event_types.h"
#include "attack_type_id.h"

namespace adversary {

/**
 * @brief WiFi network event payload
 */
struct NetworkEventData {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t security;  // 0=Open, 1=WEP, 2=WPA, 3=WPA2, 4=WPA3
};

/**
 * @brief Scan completion event payload
 */
struct ScanEventData {
    uint32_t count;
    uint32_t duration;
};

/**
 * @brief Handshake event payload
 */
struct HandshakeEventData {
    char filename[64];
    char ssid[33];
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t type;  // 0=4WAY, 1=PMKID, 2=EAPOL
};

/**
 * @brief Credential capture event payload
 */
struct CredentialEventData {
    char ssid[33];
    char username[64];
    char password[64];
    uint8_t clientMac[6];
};

/**
 * @brief Attack-target selection payload
 *
 * Emitted when the operator picks an attack on a scanned network (ScannerScreen) or a
 * sniffed packet (SnifferScreen). Carries the attack screen to launch plus the victim's
 * identity, so the navigator can act without knowing which screen produced the event.
 * targetScreen holds a ScreenId value as int16_t to keep this core header free of any UI
 * dependency.
 */
struct AttackTargetEventData {
    int16_t targetScreen;  // ScreenId of the attack screen to launch
    uint8_t bssid[6];
    char ssid[33];
    uint8_t channel;
};

/**
 * @brief Attack state event payload
 */
struct AttackStateEventData {
    uint8_t attackType;  // Module-specific attack type enum
    int oldState;
    int newState;
    uint32_t packetCount;
};

/**
 * @brief Packet event payload (lightweight, for high-frequency events)
 */
struct PacketEventData {
    uint32_t count;
    uint32_t rate;  // Packets per second
    uint8_t type;   // Packet type filter
};

/**
 * @brief Progress event payload
 */
struct ProgressEventData {
    uint8_t percent;
    char status[32];
};

/**
 * @brief RFID tag event payload
 */
struct RFIDEventData {
    uint8_t uid[10];
    uint8_t uidLen;
    uint8_t tagType;
    uint8_t atqa[2];
    uint8_t sak;
};

/**
 * @brief BLE device event payload
 */
struct BLEEventData {
    char name[32];
    uint8_t address[6];
    int8_t rssi;
    uint8_t addressType;
};

/**
 * @brief GPS event payload
 */
struct GPSEventData {
    double latitude;
    double longitude;
    float altitude;
    float speed;
    uint8_t satellites;
    float hdop;
};

/**
 * @brief Client connection event payload
 */
struct ClientEventData {
    uint8_t mac[6];
    char hostname[32];
    uint32_t ip;
};

/**
 * @brief State change event payload
 */
struct StateEventData {
    int oldState;
    int newState;
    const char* reason;
};

/**
 * @brief Screen change event payload
 */
struct ScreenEventData {
    int fromScreen;
    int toScreen;
};

/**
 * @brief LAN host discovery / update payload (LAN recon Phase 1).
 */
struct LanHostEventData {
    char     ssid[33];
    uint8_t  mac[6];
    uint32_t ip;             // network-order IPv4 (matches LanHost::ip; UI reads bytes directly)
    uint32_t ports_mask;     // bit per LanProbedPort
    char     banner[48];     // latest banner snippet, may be empty
};

/**
 * @brief Passive-classifier badge-hit payload (ADR-0189).
 *
 * Emitted once per row whose classifier produced a non-NONE verdict. The
 * target identifier is the row's MAC: BSSID for WiFi, device address for
 * BLE. Subscribers filter by `target_kind` or `kind`. Label and reason are
 * copies of the verdict's strings, captured at publish time so a later
 * row mutation does not change what the event carries.
 */
struct BadgeHitEventData {
    uint8_t  kind;              // BadgeKind
    uint8_t  tier;              // BadgeTier
    uint8_t  target_kind;       // BadgeTargetKind (0=WiFi, 1=BLE)
    uint8_t  target_mac[6];
    char     label[16];
    char     reason[48];
};

/**
 * @brief SD-card status transition payload (slice-0194).
 *
 * Emitted on SD_READY/SD_ERROR at the SDManager::init() status transitions.
 * `status` is the terminal SDStatus enum cast to uint8_t; `freeBytes` is
 * meaningful on SD_READY and 0 on error paths where the card is unreadable.
 */
struct SDStatusEventData {
    uint8_t  status;
    uint64_t freeBytes;
};

/**
 * @brief Battery level crossing payload (slice-0194).
 *
 * Emitted by BatteryMonitor at the edge where the reading enters LOW (<=20)
 * or CRITICAL (<=5). `percent` is the reading at the crossing, not a later
 * sample, so the SessionRecorder logs the value that triggered the event.
 */
struct BatteryEventData {
    uint8_t percent;
};

/**
 * @brief Wardriving row-logged payload (slice-0196).
 *
 * Emitted once per unique entry when WardrivingManager appends its WiGLE
 * row to the session CSV. Carries the whole report line: identity (ssid
 * + bssid), radio (channel, rssi), security byte, observation type, GPS
 * fix at first sighting, and wall-clock `firstSeenEpoch` reconstructed
 * from device uptime (0 when TimeManager is unset).
 */
struct WardrivingLogEventData {
    char     ssid[33];
    uint8_t  bssid[6];
    int8_t   rssi;
    uint8_t  channel;        // WiFi channel (1..14); 0 for BLE
    uint8_t  security;       // raw encryptionType byte; unused for BLE
    uint8_t  obsType;        // ObservationType cast (0=WIFI, 1=BLE)
    double   latitude;
    double   longitude;
    float    altitude;
    uint8_t  satellites;
    bool     hasGPS;
    uint32_t firstSeenEpoch; // seconds since epoch; 0 if wall-clock unset
};

/**
 * @brief Scope-decision event payload (ADR-0246 decision 4)
 *
 * Carries the target that triggered the SCOPE_REJECTED or SCOPE_OVERRIDE
 * decision. `kind` matches scope::Target::Kind (0=Ssid, 1=Bssid, 2=Channel);
 * the field relevant to that kind is populated, the others carry zero/empty
 * so the payload's JSON encoding is deterministic. `reason` is a short tag
 * identifying the decision site (e.g. "autohunt_out_of_scope").
 */
struct ScopeDecisionEventData {
    uint8_t kind;
    char    ssid[33];
    uint8_t bssid[6];
    uint8_t channel;
    char    reason[32];
};

/**
 * @brief RFID audit sector-progress event payload (slice-0262, ADR-0246)
 *
 * Emitted on sector-boundary transitions during a MIFARE Classic dictionary
 * attack. Volume is bounded to one event per sector (16 for MIFARE Classic 1K),
 * not per key try (would be thousands) -- the SessionRecorder's NDJSON log is a
 * bookkeeping record, not a metrics stream.
 */
struct RFIDAuditProgressEventData {
    uint8_t sector;         // 0..15 (MIFARE Classic 1K)
    uint8_t keys_found;     // cumulative keys found so far in this audit
    uint32_t elapsed_ms;    // time since audit start
};

/**
 * @brief RFID key-found event payload (slice-0262, ADR-0246)
 *
 * Emitted each time a sector's Key A or Key B is cracked. `key_index` is the
 * matching entry in the RfidAudit DEFAULT_KEYS dictionary (255 would mean
 * "unknown" but is not emitted; a found key always has an index).
 */
struct RFIDKeyFoundEventData {
    uint8_t sector;
    uint8_t is_key_b;       // 0 = Key A, 1 = Key B
    uint8_t key[6];
    uint8_t key_index;
};

/**
 * @brief RFID audit completion event payload (slice-0262, ADR-0246)
 *
 * Emitted once at the end of a dictionary attack with the summary stats.
 */
struct RFIDAuditCompletedEventData {
    uint8_t  total_keys_found;
    uint8_t  sectors_fully_cracked;
    uint8_t  sectors_partially_cracked;
    uint8_t  sectors_uncracked;
    uint32_t duration_ms;
};


/**
 * @brief Event data container with typed payloads
 * 
 * Uses a union for memory efficiency. Access the appropriate payload
 * field based on the event type.
 */
struct EventData {
    EventType type;
    uint32_t timestamp;  // millis() when event was created
    
    union {
        NetworkEventData network;
        ScanEventData scan;
        HandshakeEventData handshake;
        CredentialEventData credential;
        AttackStateEventData attack;
        AttackTargetEventData attackTarget;
        PacketEventData packet;
        ProgressEventData progress;
        RFIDEventData rfid;
        BLEEventData ble;
        GPSEventData gps;
        ClientEventData client;
        StateEventData state;
        ScreenEventData screen;
        LanHostEventData lanHost;
        BadgeHitEventData badgeHit;
        SDStatusEventData sdStatus;
        BatteryEventData battery;
        WardrivingLogEventData wardrivingLog;
        ScopeDecisionEventData scope;
        RFIDAuditProgressEventData rfidAuditProgress;
        RFIDKeyFoundEventData rfidKeyFound;
        RFIDAuditCompletedEventData rfidAuditCompleted;

        void* custom;  // For extensibility
    } payload;
    
    /**
     * @brief Create an empty event
     */
    EventData() : type(EventType::STATE_CHANGED), timestamp(0) {
        memset(&payload, 0, sizeof(payload));
    }
    
    /**
     * @brief Create an event with type and auto-timestamp
     */
    explicit EventData(EventType t);
};

} // namespace adversary
