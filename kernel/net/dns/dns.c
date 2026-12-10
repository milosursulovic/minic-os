// Minimal DNS client: single question, A records only, no compression on
// encode. Queries kernel/net/ip/ip.h's g_dns_server_ip - real DHCP now
// (kernel/net/dhcp/), QEMU SLIRP's built-in DNS proxy at 10.0.2.3 only as
// ensure_ip_configured()'s static fallback.
//
// Every query gets a fresh random transaction ID and source port (RFC 5452)
// and a reply is accepted only from the server's port 53, to that port,
// with that ID, echoing our question - an off-path attacker has to guess
// 32 bits instead of injecting one packet with a fixed ID.

#include "dns.h"
#include "../udp/udp.h"
#include "../ip/ip.h"
#include "../../isr/isr.h"
#include "../../lib/rand.h"
#include "../../../proc/ipc/socket/socket.h"

#define DNS_PORT 53
#define DNS_EPHEMERAL_FIRST 49152
#define DNS_EPHEMERAL_COUNT 16384
#define DNS_NAME_MAX 255        // encoded QNAME, RFC 1035 2.3.4
#define DNS_LABEL_MAX 63
#define DNS_QUERY_MAX (12 + DNS_NAME_MAX + 4)
#define DNS_REPLY_MAX 512       // classic UDP DNS message limit
#define DNS_TIMEOUT_TICKS 2000

// "example.com" -> "\7example\3com\0" (length-prefixed labels). 0 if the
// name isn't a valid hostname: empty, an empty label ("a..b", ".x"), a
// label over 63 bytes, or over 255 bytes encoded. One trailing dot is fine.
static uint16_t dns_encode_name(uint8_t* out, const char* hostname) {
    uint16_t pos = 1;
    uint16_t len_pos = 0;
    uint16_t label_len = 0;
    for (int i = 0;; i++) {
        char c = hostname[i];
        if (c == '\0' || c == '.') {
            if (label_len == 0) {
                // Only a trailing dot after at least one label may be empty.
                if (!(c == '\0' && i > 0 && hostname[i - 1] == '.' && len_pos > 0)) {
                    return 0;
                }
                out[len_pos] = 0;
                return pos;
            }
            out[len_pos] = (uint8_t) label_len;
            if (c == '\0') {
                if (pos + 1 > DNS_NAME_MAX) {
                    return 0;
                }
                out[pos] = 0;
                return (uint16_t) (pos + 1);
            }
            len_pos = pos;
            pos = (uint16_t) (pos + 1);
            label_len = 0;
        } else {
            if (label_len == DNS_LABEL_MAX || pos + 1 >= DNS_NAME_MAX) {
                return 0;
            }
            out[pos] = (uint8_t) c;
            pos = (uint16_t) (pos + 1);
            label_len = (uint16_t) (label_len + 1);
        }
    }
}

// 12-byte header (one question) followed by QNAME, QTYPE=A, QCLASS=IN.
// 0 for an invalid hostname.
static uint16_t dns_build_query(uint8_t* out, uint16_t transaction_id, const char* hostname) {
    out[0] = (uint8_t) (transaction_id >> 8);
    out[1] = (uint8_t) (transaction_id & 0xFF);
    out[2] = 0x01;   // flags: standard query, recursion desired
    out[3] = 0x00;
    out[4] = 0x00;   // QDCOUNT = 1
    out[5] = 0x01;
    out[6] = 0x00;   // ANCOUNT = 0
    out[7] = 0x00;
    out[8] = 0x00;   // NSCOUNT = 0
    out[9] = 0x00;
    out[10] = 0x00;  // ARCOUNT = 0
    out[11] = 0x00;
    uint16_t name_len = dns_encode_name(&out[12], hostname);
    if (name_len == 0) {
        return 0;
    }
    uint16_t pos = (uint16_t) (12 + name_len);
    out[pos] = 0x00;       // QTYPE = 1 (A)
    out[pos + 1] = 0x01;
    out[pos + 2] = 0x00;   // QCLASS = 1 (IN)
    out[pos + 3] = 0x01;
    return (uint16_t) (pos + 4);
}

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + 32) : c;
}

// Sends one query for hostname and waits for its answer: right server,
// right ports, our ID, QR set, RCODE 0, not truncated, and the question
// echoed back (names compared case-insensitively). Replies that don't
// match are skipped until the deadline. Returns the reply's length (0 on
// failure) and the query's length - where the answer section starts.
static uint16_t dns_exchange(const char* hostname, uint8_t* reply, uint16_t* query_len_out) {
    ensure_ip_configured();  // real DHCP now - must run before reading g_dns_server_ip below

    uint8_t query[DNS_QUERY_MAX];
    uint16_t id = (uint16_t) rand_next();
    uint16_t src_port;
    do {
        src_port = (uint16_t) (DNS_EPHEMERAL_FIRST + rand_next() % DNS_EPHEMERAL_COUNT);
    } while (socket_udp_port_bound(src_port));  // a socket's port would get our reply
    uint16_t query_len = dns_build_query(&query[0], id, hostname);
    if (query_len == 0) {
        return 0;
    }
    if (!udp_send(&g_dns_server_ip[0], DNS_PORT, src_port, &query[0], query_len)) {
        return 0;
    }
    uint64_t start = g_tick_count;
    while (g_tick_count - start < DNS_TIMEOUT_TICKS) {
        uint16_t len = udp_receive_from(src_port, &g_dns_server_ip[0], DNS_PORT, reply, DNS_REPLY_MAX,
                                        DNS_TIMEOUT_TICKS - (g_tick_count - start), NULL, NULL);
        if (len < query_len) {
            continue;  // nothing (timeout ends the loop) or too short to be ours
        }
        uint16_t reply_id = (uint16_t) ((reply[0] << 8) | reply[1]);
        bool is_response = (reply[2] & 0x80) != 0;
        bool truncated = (reply[2] & 0x02) != 0;
        uint8_t rcode = reply[3] & 0x0F;
        uint16_t question_count = (uint16_t) ((reply[4] << 8) | reply[5]);
        if (reply_id != id || !is_response || question_count != 1) {
            continue;
        }
        bool same_question = true;
        for (uint16_t i = 12; i < query_len; i++) {
            if (lower(reply[i]) != lower(query[i])) {
                same_question = false;
                break;
            }
        }
        if (!same_question) {
            continue;
        }
        if (truncated || rcode != 0) {
            return 0;  // our answer, but no usable address in it
        }
        *query_len_out = query_len;
        return len;
    }
    return 0;
}

// True if the server answered hostname with at least one record.
bool dns_query(char* hostname) {
    uint8_t reply[DNS_REPLY_MAX];
    uint16_t query_len;
    uint16_t reply_len = dns_exchange(hostname, &reply[0], &query_len);
    return reply_len != 0 && ((reply[6] << 8) | reply[7]) > 0;
}

// Offset just past the NAME at offset (labels, optionally ending in a
// compression pointer), or 0 if it runs past the reply.
static uint16_t dns_skip_name(const uint8_t* buf, uint16_t len, uint16_t offset) {
    uint16_t pos = offset;
    while (pos < len) {
        uint8_t label_len = buf[pos];
        if ((label_len & 0xC0) == 0xC0) {
            return pos + 2 <= len ? (uint16_t) (pos + 2) : 0;
        }
        if (label_len == 0) {
            return (uint16_t) (pos + 1);
        }
        pos = (uint16_t) (pos + 1 + label_len);
    }
    return 0;
}

// Parses the answer section and returns the first TYPE=1 (A) record's address -
// skips non-A records since a real resolver may lead with a CNAME.
bool dns_resolve_a(char* hostname, uint8_t* ip_out) {
    uint8_t reply[DNS_REPLY_MAX];
    uint16_t query_len;
    uint16_t reply_len = dns_exchange(hostname, &reply[0], &query_len);
    if (reply_len == 0) {
        return false;
    }
    uint16_t answer_count = (uint16_t) ((reply[6] << 8) | reply[7]);
    uint16_t pos = query_len;  // the echoed question ends where ours did
    for (uint16_t record = 0; record < answer_count; record++) {
        pos = dns_skip_name(&reply[0], reply_len, pos);
        if (pos == 0 || pos + 10 > reply_len) {
            return false;
        }
        uint16_t rtype = (uint16_t) ((reply[pos] << 8) | reply[pos + 1]);
        uint16_t rclass = (uint16_t) ((reply[pos + 2] << 8) | reply[pos + 3]);
        uint16_t rdlength = (uint16_t) ((reply[pos + 8] << 8) | reply[pos + 9]);
        pos = (uint16_t) (pos + 10);
        if (pos + rdlength > reply_len) {
            return false;
        }
        if (rtype == 1 && rclass == 1 && rdlength == 4) {
            ip_out[0] = reply[pos];
            ip_out[1] = reply[pos + 1];
            ip_out[2] = reply[pos + 2];
            ip_out[3] = reply[pos + 3];
            return true;
        }
        pos = (uint16_t) (pos + rdlength);
    }
    return false;
}
