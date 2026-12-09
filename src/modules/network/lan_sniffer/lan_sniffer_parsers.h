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
    /// BOOTP CHADDR (slice-0236): client hardware address from the fixed
    /// header at offset 28. Populated only when `htype == 1` (Ethernet) and
    /// `hlen == 6`, so other link types and malformed headers do not land
    /// garbage MACs on the table. The authoritative client MAC on
    /// server-sent OFFER/ACK where sender_ip is the gateway's.
    uint8_t  chaddr[6];
    /// BOOTP yiaddr (slice-0236): the IP the server is assigning to the
    /// client in an OFFER/ACK. Zero in DISCOVER/REQUEST/DECLINE/RELEASE.
    uint32_t yiaddr_be;
    bool     has_hostname;
    bool     has_vendor_class;
    bool     has_server_ip;
    bool     has_chaddr;
    bool     has_yiaddr;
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
    /// slice-0239: TXT key harvest. `txt_model` holds the highest-priority of
    /// `md` > `model` > `am` > `product` seen in any TXT rdata in this datagram
    /// (hardware model identifier: `md=Chromecast Ultra`, `model=AppleTV6,2`,
    /// `am=Airport4,117`, `product=HP LaserJet Pro M454dn`). `txt_friendly`
    /// holds the highest-priority of `fn` > `ty` (human-set device label).
    char txt_model[32];
    char txt_friendly[32];
    /// slice-0240: bitmask of `LanProbedPort` bits inferred from SRV (rtype 33)
    /// records in the datagram. The engine ORs this into the host's `ports_mask`.
    /// Zero if no SRV record advertised a port we recognise.
    uint32_t srv_ports_mask;
    bool has_host_name;
    bool has_service_type;
    bool has_txt_model;
    bool has_txt_friendly;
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

/// slice-0240: NetBIOS suffix byte → short role tag the engine appends to the
/// host name in brackets (`"SERGIO-PC [SRV]"`). Returns an empty string for
/// suffixes that are either group-only (filtered elsewhere) or not worth
/// surfacing. Covers the three useful unique suffixes:
///   0x00 → "WS"  (workstation / plain host)
///   0x03 → "USR" (messenger-service user name)
///   0x20 → "SRV" (file-server service)
/// The return is a pointer to a static string literal; never nullptr.
const char* nbnsSuffixTag(uint8_t suffix);

} // namespace adversary
