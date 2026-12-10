/**
 * @file lan_sniffer_parsers.cpp
 * @brief Implementation of per-protocol parsers for LanSniffer (slice-0234).
 */

#include "lan_sniffer_parsers.h"

#include <cctype>
#include <cstring>

#include "modules/network/lan_recon/lan_host.h"  // slice-0240: srvPortToBit

namespace adversary {

namespace {

/// Case-insensitive memcmp of `n` bytes.
inline int ci_memcmp(const uint8_t* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        int x = std::tolower(a[i]);
        int y = std::tolower(static_cast<unsigned char>(b[i]));
        if (x != y) return x - y;
    }
    return 0;
}

/// Copy a buffer into a null-terminated char array, truncating to cap-1.
void bounded_copy(char* dst, size_t cap, const uint8_t* src, size_t n) {
    if (cap == 0) return;
    size_t k = n < cap - 1 ? n : cap - 1;
    std::memcpy(dst, src, k);
    dst[k] = '\0';
}

} // namespace

// ================================================================
// DHCP
// ================================================================

// DHCP (RFC 2131) BOOTP header layout. Options start at offset 240 with the
// 4-byte magic cookie 0x63 0x82 0x53 0x63. Option format is TLV: tag (1B),
// length (1B), value (length B). Tag 0xFF terminates.
bool parseDhcp(const uint8_t* payload, size_t len, DhcpParseResult* out) {
    if (payload == nullptr || out == nullptr) return false;
    if (len < 240 + 4) return false;

    *out = {};

    // Magic cookie.
    if (payload[236] != 0x63 || payload[237] != 0x82 ||
        payload[238] != 0x53 || payload[239] != 0x63) {
        return false;
    }

    // BOOTP fixed-header binding (slice-0236). Trust CHADDR only when the
    // link type is Ethernet (htype=1) with hlen=6; other hardware types pad
    // CHADDR differently and relayed responses can carry htype=0 with sentinel
    // bytes we must not read as a MAC. yiaddr is populated by the server on
    // OFFER/ACK and zero on client-sent messages, so has_yiaddr gates the
    // engine from writing a (real-MAC, 0.0.0.0) row.
    if (payload[1] == 0x01 && payload[2] == 0x06) {
        std::memcpy(out->chaddr, payload + 28, 6);
        bool chaddr_zero = (out->chaddr[0] | out->chaddr[1] | out->chaddr[2] |
                            out->chaddr[3] | out->chaddr[4] | out->chaddr[5]) == 0;
        if (!chaddr_zero) out->has_chaddr = true;
    }
    std::memcpy(&out->yiaddr_be, payload + 16, 4);
    if (out->yiaddr_be != 0) out->has_yiaddr = true;

    size_t i = 240;
    bool parsed_any = out->has_chaddr || out->has_yiaddr;
    while (i < len) {
        uint8_t tag = payload[i++];
        if (tag == 0x00) continue;           // pad option
        if (tag == 0xFF) break;              // end option
        if (i >= len) return parsed_any;
        uint8_t olen = payload[i++];
        if (i + olen > len) return parsed_any;

        switch (tag) {
            case 12: // host name
                bounded_copy(out->host_name, sizeof(out->host_name), payload + i, olen);
                out->has_hostname = true;
                parsed_any = true;
                break;
            case 53: // DHCP message type
                if (olen >= 1) {
                    out->message_type = payload[i];
                    parsed_any = true;
                }
                break;
            case 54: // Server Identifier
                if (olen >= 4) {
                    std::memcpy(&out->server_ip_be, payload + i, 4);
                    out->has_server_ip = true;
                    parsed_any = true;
                }
                break;
            case 60: // Vendor Class Identifier
                bounded_copy(out->vendor_class, sizeof(out->vendor_class), payload + i, olen);
                out->has_vendor_class = true;
                parsed_any = true;
                break;
            default:
                break;
        }
        i += olen;
    }
    return parsed_any;
}

// ================================================================
// DNS wire (mDNS / LLMNR)
// ================================================================

namespace {

/// Read a DNS-encoded name into `out`, null-terminated. Returns the number of
/// bytes consumed in the source buffer on success, or 0 on malformed input.
/// `*consumed` is set to the number of bytes read starting at `src`, which
/// differs from the name length when compression pointers are followed.
/// Pointer-chase depth capped at 8. The decoded name uses `.` between labels.
size_t decodeDnsName(const uint8_t* base, size_t base_len, size_t start,
                     char* out, size_t out_cap, size_t* consumed) {
    if (out_cap == 0 || consumed == nullptr) return 0;
    // slice-0241 fix: zero the consumed sentinel on entry so every failure
    // path naturally leaves it at 0. `parseDnsWire`'s question and RR loops
    // share one `consumed` local via lambda capture; a prior successful
    // decode would otherwise leave a non-zero value that masks a later
    // malformed decode (`if (n == 0 && consumed == 0)` would miss), letting
    // attacker-chosen bytes drive the parser past a reserved length byte.
    *consumed = 0;
    size_t pos = start;
    size_t out_pos = 0;
    int    jumps = 0;
    bool   jumped = false;
    size_t first_consumed = 0;

    while (pos < base_len) {
        uint8_t lenb = base[pos];
        if (lenb == 0) {
            if (!jumped) first_consumed = (pos + 1) - start;
            *consumed = jumped ? first_consumed : (pos + 1) - start;
            if (out_pos < out_cap) out[out_pos] = '\0';
            else out[out_cap - 1] = '\0';
            return out_pos;
        }
        if ((lenb & 0xC0) == 0xC0) {
            if (pos + 1 >= base_len) return 0;
            if (++jumps > 8) return 0;
            if (!jumped) {
                first_consumed = (pos + 2) - start;
                jumped = true;
            }
            pos = ((static_cast<size_t>(lenb) & 0x3F) << 8) | base[pos + 1];
            continue;
        }
        if ((lenb & 0xC0) != 0) return 0;  // reserved
        if (pos + 1 + lenb > base_len) return 0;
        if (out_pos > 0 && out_pos + 1 < out_cap) out[out_pos++] = '.';
        for (uint8_t k = 0; k < lenb; ++k) {
            if (out_pos + 1 < out_cap) out[out_pos++] = base[pos + 1 + k];
        }
        pos += 1 + lenb;
    }
    return 0;
}

/// Check whether a decoded DNS name looks like a `_service._proto.local`
/// service type (starts with an underscore label).
bool isServiceType(const char* name) {
    return name != nullptr && name[0] == '_';
}

/// slice-0242: the DNS-SD meta-query owner `_services._dns-sd._udp.local` is
/// a lookup key, not a service a host provides. Reject it so it never lands
/// in `out->service_type` (nor in `out->host_name`).
bool isServicesMetaQuery(const char* name) {
    return name != nullptr && std::strncmp(name, "_services.", 10) == 0;
}

/// Case-insensitive suffix match for null-terminated strings.
bool endsWithCi(const char* s, const char* suffix) {
    if (s == nullptr || suffix == nullptr) return false;
    size_t sl = std::strlen(s);
    size_t xl = std::strlen(suffix);
    if (xl > sl) return false;
    for (size_t i = 0; i < xl; ++i) {
        int a = std::tolower(static_cast<unsigned char>(s[sl - xl + i]));
        int b = std::tolower(static_cast<unsigned char>(suffix[i]));
        if (a != b) return false;
    }
    return true;
}

/// A reverse-DNS PTR name ("5.1.168.192.in-addr.arpa" or "...ip6.arpa").
/// These are lookup keys, not host names: the owning host's hostname is not
/// encoded in them. Reject so they never land in h.name.
bool isReverseDnsName(const char* name) {
    return endsWithCi(name, ".in-addr.arpa") || endsWithCi(name, ".ip6.arpa");
}

/// slice-0239: priority rank for TXT model-identifier keys. Lower number =
/// stronger. -1 = not a model key. Matched case-insensitively.
int txtModelRank(const uint8_t* key, size_t key_len) {
    struct Entry { const char* k; size_t n; int rank; };
    static const Entry kEntries[] = {
        {"md",      2, 0},
        {"model",   5, 1},
        {"am",      2, 2},
        {"product", 7, 3},
    };
    for (const auto& e : kEntries) {
        if (key_len == e.n && ci_memcmp(key, e.k, e.n) == 0) return e.rank;
    }
    return -1;
}

/// slice-0239: priority rank for TXT friendly-name keys. Lower number =
/// stronger. -1 = not a friendly-name key.
int txtFriendlyRank(const uint8_t* key, size_t key_len) {
    struct Entry { const char* k; size_t n; int rank; };
    static const Entry kEntries[] = {
        {"fn", 2, 0},
        {"ty", 2, 1},
    };
    for (const auto& e : kEntries) {
        if (key_len == e.n && ci_memcmp(key, e.k, e.n) == 0) return e.rank;
    }
    return -1;
}

/// slice-0239: fold one `key=value` TXT substring into `out`, respecting the
/// key precedence tables above. `chunk`/`chunk_len` points at the raw TXT
/// substring (no length prefix, no nul). Writes into whichever output slot
/// the key resolves to, if its rank is stronger than what is already there.
/// We stash the best-seen rank in the low bits of the respective flag byte by
/// repurposing the bool as a small tag during parse: we cannot without
/// growing the struct, so we instead keep per-call state in a pair of
/// stack-locals and have the caller pass them.
void harvestTxtPair(const uint8_t* chunk, size_t chunk_len,
                    DnsWireParseResult* out,
                    int* best_model_rank, int* best_friendly_rank) {
    // Find '='.
    size_t eq = 0;
    for (; eq < chunk_len; ++eq) {
        if (chunk[eq] == '=') break;
    }
    if (eq == 0 || eq == chunk_len) return;  // boolean attribute, no value
    const uint8_t* key = chunk;
    const uint8_t* val = chunk + eq + 1;
    size_t val_len = chunk_len - eq - 1;

    int mr = txtModelRank(key, eq);
    if (mr >= 0 && (*best_model_rank < 0 || mr < *best_model_rank)) {
        bounded_copy(out->txt_model, sizeof(out->txt_model), val, val_len);
        out->has_txt_model = true;
        *best_model_rank = mr;
        return;
    }
    int fr = txtFriendlyRank(key, eq);
    if (fr >= 0 && (*best_friendly_rank < 0 || fr < *best_friendly_rank)) {
        bounded_copy(out->txt_friendly, sizeof(out->txt_friendly), val, val_len);
        out->has_txt_friendly = true;
        *best_friendly_rank = fr;
    }
}

/// Locate the instance/service boundary in a decoded DNS name.
/// For an mDNS service instance "<instance>._service._proto.local", the
/// instance is the first label and the service begins at the first "._"
/// segment after it. Returns a pointer to the leading '.' of that segment,
/// or nullptr if `name` has no such boundary (e.g. a plain host name like
/// "host.local", or a bare service type like "_nfs._tcp.local" which starts
/// with '_' and has no instance).
const char* findServiceSplit(const char* name) {
    if (name == nullptr || name[0] == '_') return nullptr;
    for (const char* p = name; *p != '\0' && *(p + 1) != '\0'; ++p) {
        if (*p == '.' && *(p + 1) == '_') return p;
    }
    return nullptr;
}

} // namespace

bool parseDnsWire(const uint8_t* payload, size_t len, DnsWireParseResult* out) {
    if (payload == nullptr || out == nullptr) return false;
    if (len < 12) return false;

    *out = {};

    uint16_t qdcount = (static_cast<uint16_t>(payload[4]) << 8) | payload[5];
    uint16_t ancount = (static_cast<uint16_t>(payload[6]) << 8) | payload[7];
    uint16_t nscount = (static_cast<uint16_t>(payload[8]) << 8) | payload[9];
    uint16_t arcount = (static_cast<uint16_t>(payload[10]) << 8) | payload[11];

    size_t pos = 12;
    char   namebuf[64];
    size_t consumed = 0;
    // slice-0239: TXT-key precedence across every TXT RR in the datagram. The
    // rank lives here (not on the struct) so the result struct stays pure POD
    // output; parser-local state belongs on the parser stack.
    int best_model_rank    = -1;
    int best_friendly_rank = -1;

    // Skip questions.
    for (uint16_t q = 0; q < qdcount && pos < len; ++q) {
        size_t n = decodeDnsName(payload, len, pos, namebuf, sizeof(namebuf), &consumed);
        if (n == 0 && consumed == 0) return false;
        pos += consumed;
        if (pos + 4 > len) return false;
        pos += 4;  // qtype + qclass
    }

    auto walk_rrs = [&](uint16_t count) -> bool {
        for (uint16_t r = 0; r < count && pos < len; ++r) {
            size_t n = decodeDnsName(payload, len, pos, namebuf, sizeof(namebuf), &consumed);
            if (n == 0 && consumed == 0) return false;
            pos += consumed;
            if (pos + 10 > len) return false;
            uint16_t rtype   = (static_cast<uint16_t>(payload[pos]) << 8) | payload[pos + 1];
            uint16_t rdlen   = (static_cast<uint16_t>(payload[pos + 8]) << 8) | payload[pos + 9];
            pos += 10;
            if (pos + rdlen > len) return false;

            // Reverse-DNS PTR (`5.1.168.192.in-addr.arpa`) is a lookup key for
            // address→name, not a hostname. Skip the owner entirely for those.
            // slice-0242: same for `_services._dns-sd._udp.local` (DNS-SD
            // meta-query) — the owner is a lookup key, not a host-provided
            // service.
            bool owner_is_reverse = isReverseDnsName(namebuf);
            bool owner_is_services_meta = isServicesMetaQuery(namebuf);
            if (!owner_is_reverse && !owner_is_services_meta) {
                if (!out->has_service_type && isServiceType(namebuf)) {
                    bounded_copy(out->service_type, sizeof(out->service_type),
                                 reinterpret_cast<const uint8_t*>(namebuf),
                                 std::strlen(namebuf));
                    out->has_service_type = true;
                }
                if (!out->has_host_name && !isServiceType(namebuf) &&
                    namebuf[0] != '\0') {
                    bounded_copy(out->host_name, sizeof(out->host_name),
                                 reinterpret_cast<const uint8_t*>(namebuf),
                                 std::strlen(namebuf));
                    out->has_host_name = true;
                }
            }
            // slice-0240: SRV (33) rdata is `prio(2) weight(2) port(2) target(...)`.
            // Read the port and set the matching LanProbedPort bit on the mask.
            // The target name is intentionally not decoded: the port is the
            // signal for probe-free port discovery; who the device *is* comes
            // from PTR/A/TXT in the same datagram.
            if (rtype == 33 && rdlen >= 6) {
                uint16_t port = (static_cast<uint16_t>(payload[pos + 4]) << 8) |
                                 static_cast<uint16_t>(payload[pos + 5]);
                LanProbedPort bit;
                if (srvPortToBit(port, &bit)) {
                    out->srv_ports_mask |= (1u << static_cast<uint32_t>(bit));
                }
            }
            // slice-0239: TXT (16) rdata is a sequence of length-prefixed
            // key=value substrings. Walk them bounded by rdlen; harvest the
            // model and friendly-name slots by fixed precedence.
            if (rtype == 16 && rdlen > 0) {
                size_t p   = pos;
                size_t end = pos + rdlen;
                while (p < end) {
                    uint8_t slen = payload[p++];
                    if (slen == 0) continue;
                    if (p + slen > end) break;
                    harvestTxtPair(payload + p, slen, out,
                                   &best_model_rank, &best_friendly_rank);
                    p += slen;
                }
            }
            // For A (1), AAAA (28): owner is the hostname (already captured above).
            // For PTR (12): decode the rdata target. If the target is a service
            // instance (`bender._nfs._tcp.local`) split it: instance label → host_name,
            // service suffix → service_type.
            if (rtype == 12 && rdlen > 0) {
                char rbuf[64];
                size_t rconsumed = 0;
                size_t rn = decodeDnsName(payload, len, pos, rbuf, sizeof(rbuf), &rconsumed);
                if (rn > 0 && rbuf[0] != '\0' && !isReverseDnsName(rbuf)) {
                    const char* split = findServiceSplit(rbuf);
                    if (split != nullptr) {
                        if (!out->has_host_name && split != rbuf) {
                            size_t instance_len = static_cast<size_t>(split - rbuf);
                            bounded_copy(out->host_name, sizeof(out->host_name),
                                         reinterpret_cast<const uint8_t*>(rbuf),
                                         instance_len);
                            out->has_host_name = true;
                        }
                        if (!out->has_service_type) {
                            const char* svc = split + 1;  // skip the leading '.'
                            bounded_copy(out->service_type, sizeof(out->service_type),
                                         reinterpret_cast<const uint8_t*>(svc),
                                         std::strlen(svc));
                            out->has_service_type = true;
                        }
                    } else if (!out->has_host_name) {
                        bounded_copy(out->host_name, sizeof(out->host_name),
                                     reinterpret_cast<const uint8_t*>(rbuf),
                                     std::strlen(rbuf));
                        out->has_host_name = true;
                    }
                }
            }
            pos += rdlen;
        }
        return true;
    };

    if (!walk_rrs(ancount)) return false;
    if (!walk_rrs(nscount)) return false;
    // slice-0242: the Additional section (OPT pseudo-RRs, DNSSEC glue) is the
    // tail; a malformed RR here must not discard legitimate Answer-section
    // fields already in `*out`. Treat failure as "stop walking", not "discard
    // everything."
    (void)walk_rrs(arcount);

    return out->has_host_name   || out->has_service_type ||
           out->has_txt_model   || out->has_txt_friendly ||
           out->srv_ports_mask != 0;
}

// ================================================================
// SSDP (HTTP-over-UDP header grep)
// ================================================================

namespace {

/// Find a header's value in an HTTP-style buffer. Case-insensitive on the
/// header name. Returns pointer to the first non-space byte of the value and
/// sets *vlen to the number of bytes until CR/LF, or nullptr if not found.
const uint8_t* findHeader(const uint8_t* buf, size_t len,
                          const char* name, size_t name_len, size_t* vlen) {
    size_t i = 0;
    // Advance to start of header line (skip the request/status line).
    while (i < len && buf[i] != '\n') ++i;
    if (i < len) ++i;
    while (i < len) {
        size_t line_start = i;
        while (i < len && buf[i] != '\n') ++i;
        size_t line_end = i;
        if (i < len) ++i;
        // Trim trailing \r.
        if (line_end > line_start && buf[line_end - 1] == '\r') --line_end;
        if (line_end == line_start) return nullptr;  // blank line = end of headers
        if (line_end - line_start > name_len + 1 &&
            ci_memcmp(buf + line_start, name, name_len) == 0 &&
            buf[line_start + name_len] == ':') {
            size_t v = line_start + name_len + 1;
            while (v < line_end && (buf[v] == ' ' || buf[v] == '\t')) ++v;
            *vlen = line_end - v;
            return buf + v;
        }
    }
    return nullptr;
}

} // namespace

bool parseSsdp(const uint8_t* payload, size_t len, SsdpParseResult* out) {
    if (payload == nullptr || out == nullptr) return false;
    if (len < 16) return false;

    *out = {};

    // slice-0242: sniff for the HTTP response/request line in the first 32
    // bytes. Insist on "HTTP/1." (response status line or the trailing
    // `HTTP/1.1` of a `NOTIFY * HTTP/1.1` / `M-SEARCH * HTTP/1.1` request)
    // so mDNS answers whose binary rdata incidentally spells "HTTP" do not
    // feed this parser.
    bool looks_http = false;
    size_t scan = len < 32 ? len : 32;
    for (size_t i = 0; i + 7 <= scan; ++i) {
        if (ci_memcmp(payload + i, "HTTP/1.", 7) == 0) { looks_http = true; break; }
    }
    if (!looks_http) return false;

    size_t vlen = 0;
    const uint8_t* v;
    v = findHeader(payload, len, "USER-AGENT", 10, &vlen);
    if (v != nullptr) {
        bounded_copy(out->user_agent, sizeof(out->user_agent), v, vlen);
        out->has_user_agent = true;
    }
    v = findHeader(payload, len, "SERVER", 6, &vlen);
    if (v != nullptr) {
        bounded_copy(out->server, sizeof(out->server), v, vlen);
        out->has_server = true;
    }
    v = findHeader(payload, len, "LOCATION", 8, &vlen);
    if (v != nullptr) {
        bounded_copy(out->location, sizeof(out->location), v, vlen);
        out->has_location = true;
    }
    return out->has_user_agent || out->has_server || out->has_location;
}

// ================================================================
// NBNS
// ================================================================

// NetBIOS first-level encoding: each real byte is split into two nibbles, each
// of which is added to 'A' to produce a printable char. So a 16-byte NetBIOS
// name becomes 32 bytes on the wire, preceded by the length (0x20 = 32).
bool parseNbns(const uint8_t* payload, size_t len, NbnsParseResult* out) {
    if (payload == nullptr || out == nullptr) return false;
    if (len < 12 + 1 + 32 + 1 + 4) return false;  // header + length byte + 32-byte name + root + qtype+qclass

    *out = {};

    size_t pos = 12;
    if (payload[pos] != 0x20) return false;
    pos++;
    char decoded[17];
    for (int i = 0; i < 16; ++i) {
        uint8_t hi = payload[pos + i * 2];
        uint8_t lo = payload[pos + i * 2 + 1];
        if (hi < 'A' || hi > 'P' || lo < 'A' || lo > 'P') return false;
        decoded[i] = static_cast<char>(((hi - 'A') << 4) | (lo - 'A'));
    }
    decoded[16] = '\0';

    out->suffix = static_cast<uint8_t>(decoded[15]);
    // Trim trailing spaces from the 15-char name portion.
    int name_len = 15;
    while (name_len > 0 && decoded[name_len - 1] == ' ') --name_len;
    std::memcpy(out->netbios_name, decoded, name_len);
    out->netbios_name[name_len] = '\0';
    out->has_name = true;

    // Scan RRs (answer + authority + additional) for an NB (type 0x0020)
    // record and read the G bit from NB_FLAGS. Group registrations like
    // WORKGROUP<00> share the <00> suffix with workstation names; only the
    // NB_FLAGS G bit distinguishes them, so suffix filtering alone is not
    // enough. Owner-name parsing in RRs is compressed (one pointer back to
    // the question is the Windows norm): a length byte of 0x00 ends an inline
    // name, 0xC0..0xFF is a 2-byte pointer. Any malformed record aborts the
    // scan without touching out->is_group.
    uint16_t ancount = (static_cast<uint16_t>(payload[6]) << 8) | payload[7];
    uint16_t nscount = (static_cast<uint16_t>(payload[8]) << 8) | payload[9];
    uint16_t arcount = (static_cast<uint16_t>(payload[10]) << 8) | payload[11];
    size_t rpos = pos + 32 + 1 + 4;  // skip 32B name + root + qtype+qclass
    uint32_t total_rrs = static_cast<uint32_t>(ancount) + nscount + arcount;
    for (uint32_t r = 0; r < total_rrs && rpos < len; ++r) {
        // Walk the owner name. NBNS RR owner names are either a 0xC0 pointer
        // (2 bytes), a repeat of the 32B encoded form, or a sequence of
        // length-prefixed labels ending with 0x00.
        while (rpos < len) {
            uint8_t lb = payload[rpos];
            if (lb == 0x00) { ++rpos; break; }
            if ((lb & 0xC0) == 0xC0) { rpos += 2; break; }
            if ((lb & 0xC0) != 0) return true;  // malformed; keep what we have
            if (rpos + 1 + lb > len) return true;
            rpos += 1 + lb;
        }
        if (rpos + 10 > len) return true;
        uint16_t rtype = (static_cast<uint16_t>(payload[rpos]) << 8) | payload[rpos + 1];
        uint16_t rdlen = (static_cast<uint16_t>(payload[rpos + 8]) << 8) | payload[rpos + 9];
        rpos += 10;
        if (rpos + rdlen > len) return true;
        // Type NB = 0x0020; NB_FLAGS is first 2 bytes of RDATA, G bit = MSB.
        if (rtype == 0x0020 && rdlen >= 2) {
            if ((payload[rpos] & 0x80) != 0) {
                out->is_group = true;
                return true;
            }
        }
        rpos += rdlen;
    }
    return true;
}

// slice-0240: NetBIOS suffix → short role tag the engine appends to the host
// name in brackets. Returns a pointer to a static string literal; "" for
// suffixes that are either group-only (filtered elsewhere) or not worth
// surfacing. Three unique suffixes carry a useful role for the operator.
const char* nbnsSuffixTag(uint8_t suffix) {
    switch (suffix) {
        case 0x00: return "WS";   // workstation / plain unique host name
        case 0x03: return "USR";  // messenger-service user name
        case 0x20: return "SRV";  // file-server service
        default:   return "";
    }
}

} // namespace adversary
