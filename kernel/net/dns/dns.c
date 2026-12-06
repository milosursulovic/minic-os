// Minimal DNS client: single question, A records only, no compression on
// encode. Queries kernel/net/ip/ip.h's g_dns_server_ip - real DHCP now
// (kernel/net/dhcp/), QEMU SLIRP's built-in DNS proxy at 10.0.2.3 only as
// ensure_ip_configured()'s static fallback.

#include "dns.h"
#include "../udp/udp.h"
#include "../ip/ip.h"
#include "../../isr/isr.h"

static const uint16_t DNS_PORT = 53;
static const uint16_t DNS_SRC_PORT = 12345;

// "example.com" -> "\7example\3com\0" (length-prefixed labels).
static uint16_t dns_encode_name(uint8_t* out, char* hostname) {
    uint16_t pos = 1;
    uint16_t len_pos = 0;
    uint8_t label_len = 0;
    int i = 0;
    while (i < 256) {
        char c = hostname[i];
        if (c == '\0') {
            out[len_pos] = label_len;
            out[pos] = 0;
            pos = pos + 1;
            return pos;
        }
        if (c == '.') {
            out[len_pos] = label_len;
            label_len = 0;
            len_pos = pos;
            pos = pos + 1;
        } else {
            out[pos] = (uint8_t) c;
            pos = pos + 1;
            label_len = label_len + 1;
        }
        i = i + 1;
    }
    return pos;
}

// 12-byte header (one question) followed by QNAME, QTYPE=A, QCLASS=IN.
static uint16_t dns_build_query(uint8_t* out, uint16_t transaction_id, char* hostname) {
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
    uint16_t pos = 12 + dns_encode_name(&out[12], hostname);
    out[pos] = 0x00;       // QTYPE = 1 (A)
    out[pos + 1] = 0x01;
    out[pos + 2] = 0x00;   // QCLASS = 1 (IN)
    out[pos + 3] = 0x01;
    return pos + 4;
}

// Verifies the reply's transaction ID matches, QR bit set, and answer_count > 0.
bool dns_query(char* hostname) {
    ensure_ip_configured();  // real DHCP now - must run before reading g_dns_server_ip below

    uint8_t query[96];
    uint16_t query_len = dns_build_query(&query[0], 0xABCD, hostname);

    if (!udp_send(&g_dns_server_ip[0], DNS_PORT, DNS_SRC_PORT, &query[0], query_len)) {
        return false;
    }

    uint8_t reply[160];
    uint16_t reply_len = udp_receive(&g_dns_server_ip[0], DNS_PORT, DNS_SRC_PORT, &reply[0], 160);
    if (reply_len < 12) {
        return false;
    }

    uint16_t reply_id = (((uint16_t) reply[0]) << 8) | ((uint16_t) reply[1]);
    bool is_response = (reply[2] & 0x80) != 0;
    uint16_t answer_count = (((uint16_t) reply[6]) << 8) | ((uint16_t) reply[7]);

    return reply_id == 0xABCD && is_response && answer_count > 0;
}

// Bytes occupied by the NAME field: 2 for a compression pointer (top two
// bits set), or a walked length-prefixed label sequence otherwise.
static uint16_t dns_skip_name(uint8_t* buf, uint16_t offset) {
    if ((buf[offset] & 0xC0) == 0xC0) {
        return 2;
    }
    uint16_t pos = offset;
    int i = 0;
    while (i < 256) {
        uint8_t label_len = buf[pos];
        if (label_len == 0) {
            return (uint16_t) (pos - offset + 1);
        }
        pos = (uint16_t) (pos + 1 + label_len);
        i = i + 1;
    }
    return (uint16_t) (pos - offset);
}

// Parses the answer section and returns the first TYPE=1 (A) record's address -
// skips non-A records since a real resolver may lead with a CNAME.
bool dns_resolve_a(char* hostname, uint8_t* ip_out) {
    ensure_ip_configured();  // real DHCP now - must run before reading g_dns_server_ip below

    uint8_t query[96];
    uint16_t query_len = dns_build_query(&query[0], 0xBEEF, hostname);

    if (!udp_send(&g_dns_server_ip[0], DNS_PORT, DNS_SRC_PORT, &query[0], query_len)) {
        return false;
    }

    uint8_t reply[256];
    uint16_t reply_len = udp_receive(&g_dns_server_ip[0], DNS_PORT, DNS_SRC_PORT, &reply[0], 256);
    if (reply_len < 12) {
        return false;
    }

    uint16_t reply_id = (((uint16_t) reply[0]) << 8) | ((uint16_t) reply[1]);
    bool is_response = (reply[2] & 0x80) != 0;
    uint16_t answer_count = (((uint16_t) reply[6]) << 8) | ((uint16_t) reply[7]);
    if (reply_id != 0xBEEF || !is_response || answer_count == 0) {
        return false;
    }

    // The server echoes the question unchanged, so query_len also marks its end.
    uint16_t pos = query_len;
    uint16_t record = 0;
    while (record < answer_count && pos < reply_len) {
        pos = (uint16_t) (pos + dns_skip_name(&reply[0], pos));
        if (pos + 10 > reply_len) {
            return false;
        }
        uint16_t rtype = (((uint16_t) reply[pos]) << 8) | ((uint16_t) reply[pos + 1]);
        uint16_t rdlength = (((uint16_t) reply[pos + 8]) << 8) | ((uint16_t) reply[pos + 9]);
        pos = (uint16_t) (pos + 10);
        if (rtype == 1 && rdlength == 4 && pos + 4 <= reply_len) {
            ip_out[0] = reply[pos];
            ip_out[1] = reply[pos + 1];
            ip_out[2] = reply[pos + 2];
            ip_out[3] = reply[pos + 3];
            return true;
        }
        pos = (uint16_t) (pos + rdlength);
        record = record + 1;
    }
    return false;
}
