/**
 * @file lan_sniffer_parsers.h
 * @brief Per-protocol parsers for LanSniffer's dispatched frames (slice-0234).
 *
 * One free function per protocol. Each reads a raw UDP payload buffer and
 * fills a small POD result struct with the identifying fields the engine
 * folds into its LanHost record. All parsers are zero-heap, bounded, and
 * fail-closed: a malformed frame returns false without touching the output.
 *
 * Shared design notes (ADR-0233):
 * - Parsers never call back into the sniffer or the ring.
 * - All string outputs are fixed-size char arrays null-terminated by the
 *   parser; truncation is silent (sized to cover the typical header).
 * - DNS-wire parsing (mDNS / LLMNR / NBNS) caps pointer-chase depth at 8.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace adversary {

/// DHCP parse result. Populated fields are null-terminated.
struct DhcpParseResult {
    char     host_name[64];       ///< Option 12 (DHCP client hostname). Empty if not present.
    char     vendor_class[64];    ///< Option 60 (Vendor Class Identifier). Empty if not present.
    uint32_t server_ip_be;        ///< Option 54 (Server Identifier). 0 if not present.
    uint8_t  message_type;        ///< Option 53 value (1=DISCOVER, 2=OFFER, 3=REQUEST, 5=ACK, ...). 0 if not present.
    bool     has_hostname;
    bool     has_vendor_class;
    bool     has_server_ip;
};

/// Decode a DHCP packet (BOOTP header + options). `payload` is the raw UDP
/// payload (DHCP messages start with `op` at offset 0). Returns true if the
/// magic cookie is valid and at least one option was parsed; false on any
/// malformed or truncated input.
bool parseDhcp(const uint8_t* payload, size_t len, DhcpParseResult* out);

/// mDNS / LLMNR parse result. Both protocols use the same DNS wire format;
/// one decoder is shared. Populates the first host-name-like label and the
/// first service-type (`_foo._tcp.local`) found in the answer section.
struct DnsWireParseResult {
    char host_name[64];     ///< First `A` or `PTR`-target hostname. Empty if none.
    char service_type[64];  ///< First `_svc._tcp.local`-style service type. Empty if none.
    bool has_host_name;
    bool has_service_type;
};

/// Decode a DNS-wire (mDNS or LLMNR) datagram. Returns true if the header
/// parses and at least one answer or additional-record is decoded; false on
/// malformed input. Pointer-chase bounded at 8 hops.
bool parseDnsWire(const uint8_t* payload, size_t len, DnsWireParseResult* out);

/// SSDP parse result. SSDP is HTTP-over-UDP; we grep the headers.
struct SsdpParseResult {
    char user_agent[80];    ///< USER-AGENT header value. Empty if missing.
    char server[80];        ///< SERVER header value. Empty if missing.
    char location[128];     ///< LOCATION header value. Empty if missing.
    bool has_user_agent;
    bool has_server;
    bool has_location;
};

/// Decode an SSDP NOTIFY / M-SEARCH response datagram. Returns true if at
/// least one recognised header was captured; false if the payload does not
/// look like HTTP-over-UDP (no HTTP/1.1 token in the first 32 bytes).
bool parseSsdp(const uint8_t* payload, size_t len, SsdpParseResult* out);

/// NBNS parse result.
struct NbnsParseResult {
    char    netbios_name[17];  ///< Decoded 15-char name + suffix byte, null-terminated.
    uint8_t suffix;            ///< NetBIOS suffix (<00>=workstation, <20>=server, ...).
    bool    has_name;
    /// True if any NB resource record in the datagram has the G (group) bit set
    /// in NB_FLAGS. Group names (workgroup/domain registrations like WORKGROUP<00>)
    /// must not be surfaced as host names. Suffix alone is ambiguous for <00>.
    bool    is_group;
};

/// Decode an NBNS name-service query/response. Reads the first question's
/// 32-byte first-level-encoded name. Returns false if truncated or
/// malformed.
bool parseNbns(const uint8_t* payload, size_t len, NbnsParseResult* out);

} // namespace adversary
