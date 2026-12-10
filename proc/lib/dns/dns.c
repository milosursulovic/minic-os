#include "dns.h"

#define DNS_CLASS_IN 1
#define DNS_TYPE_CNAME 5
#define MAX_IGNORED_PER_ATTEMPT 16  // a flood of junk can't keep us waiting forever

static uint16_t read16(const uint8_t* p) {
    return (uint16_t) ((p[0] << 8) | p[1]);
}

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + 32) : c;
}

static bool hostname_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

size_t dns_build_query(const char* name, uint16_t type, uint16_t id, uint8_t* out) {
    out[0] = (uint8_t) (id >> 8);
    out[1] = (uint8_t) id;
    out[2] = 0x01;  // RD: recursion desired
    out[3] = 0x00;
    out[4] = 0;
    out[5] = 1;  // QDCOUNT = 1
    for (int k = 6; k < 12; k++) {
        out[k] = 0;  // ANCOUNT/NSCOUNT/ARCOUNT
    }
    size_t at = 12;
    size_t i = 0;
    size_t total = 0;
    for (;;) {
        size_t len_at = at++;
        size_t label_len = 0;
        while (name[i] != '\0' && name[i] != '.') {
            if (!hostname_char(name[i]) || label_len == 63) {
                return 0;
            }
            out[at++] = (uint8_t) name[i++];
            label_len++;
        }
        if (label_len == 0) {
            // Only a single trailing dot ("example.com.") may end empty.
            if (name[i] == '\0' && i > 0 && name[i - 1] == '.' && len_at > 12) {
                at--;
                break;
            }
            return 0;
        }
        out[len_at] = (uint8_t) label_len;
        total += label_len + 1;
        if (total > DNS_NAME_MAX + 1) {
            return 0;
        }
        if (name[i] == '\0') {
            break;
        }
        i++;  // the '.'
    }
    out[at++] = 0;  // root label
    out[at++] = (uint8_t) (type >> 8);
    out[at++] = (uint8_t) type;
    out[at++] = 0;
    out[at++] = DNS_CLASS_IN;
    return at;
}

// Offset just past the name at `at` (labels, maybe ending in a
// compression pointer), or 0 if it runs off the packet.
static size_t skip_name(const uint8_t* p, size_t len, size_t at) {
    while (at < len) {
        uint8_t b = p[at];
        if (b == 0) {
            return at + 1;
        }
        if ((b & 0xC0) == 0xC0) {
            return at + 2 <= len ? at + 2 : 0;  // a pointer always ends the name
        }
        if ((b & 0xC0) != 0) {
            return 0;  // reserved label types
        }
        at += 1 + (size_t) b;
    }
    return 0;
}

dns_reply_kind dns_parse_reply(const uint8_t* query, size_t query_len, const uint8_t* reply, size_t reply_len,
                               uint16_t type, uint8_t* addr_out, uint32_t* ttl_out) {
    if (reply_len < query_len || query_len < 12 || read16(reply) != read16(query) || (reply[2] & 0x80) == 0 ||
        (reply[2] & 0x78) != 0 || read16(reply + 4) != 1) {
        return DNS_REPLY_NOT_OURS;  // too short, other ID, not a response, other opcode, not one question
    }
    for (size_t i = 12; i < query_len; i++) {
        if (lower(reply[i]) != lower(query[i])) {
            return DNS_REPLY_NOT_OURS;  // an answer to a different question
        }
    }
    if (reply[2] & 0x02) {
        return DNS_REPLY_TRUNCATED;
    }
    uint8_t rcode = reply[3] & 0x0F;
    if (rcode == 3) {
        return DNS_REPLY_NXDOMAIN;
    }
    if (rcode != 0) {
        return DNS_REPLY_SERVER_ERROR;
    }
    uint16_t answers = read16(reply + 6);
    size_t at = query_len;  // the echoed question ends where ours did
    size_t want_len = type == DNS_TYPE_AAAA ? 16 : 4;
    for (uint16_t a = 0; a < answers; a++) {
        at = skip_name(reply, reply_len, at);
        if (at == 0 || at + 10 > reply_len) {
            return DNS_REPLY_MALFORMED;
        }
        uint16_t rtype = read16(reply + at);
        uint16_t rclass = read16(reply + at + 2);
        uint32_t ttl = ((uint32_t) reply[at + 4] << 24) | ((uint32_t) reply[at + 5] << 16) |
                       ((uint32_t) reply[at + 6] << 8) | reply[at + 7];
        size_t rdlength = read16(reply + at + 8);
        at += 10;
        if (at + rdlength > reply_len) {
            return DNS_REPLY_MALFORMED;
        }
        if (rtype == type && rclass == DNS_CLASS_IN) {
            if (rdlength != want_len) {
                return DNS_REPLY_MALFORMED;
            }
            for (size_t i = 0; i < want_len; i++) {
                addr_out[i] = reply[at + i];
            }
            *ttl_out = ttl > 0x7FFFFFFF ? 0 : ttl;  // RFC 2181 8: top bit set means 0
            return DNS_REPLY_ANSWER;
        }
        at += rdlength;  // CNAME and the like: keep looking
    }
    return DNS_REPLY_NO_ADDRESS;
}

dns_result dns_resolve(const dns_transport* t, const char* name, uint16_t type, uint8_t* addr_out, uint32_t* ttl_out,
                       uint32_t* ignored_out) {
    if (ignored_out != NULL) {
        *ignored_out = 0;
    }
    uint8_t id_bytes[2];
    if (!t->random(id_bytes, 2)) {
        return DNS_IO;
    }
    uint8_t query[DNS_MAX_PACKET];
    size_t query_len = dns_build_query(name, type, (uint16_t) ((id_bytes[0] << 8) | id_bytes[1]), query);
    if (query_len == 0) {
        return DNS_BAD_NAME;
    }
    uint8_t reply[DNS_MAX_PACKET];
    for (int attempt = 0; attempt < t->attempts; attempt++) {
        if (t->send(t->ctx, query, query_len) < 0) {
            return DNS_IO;
        }
        for (int ignored = 0; ignored < MAX_IGNORED_PER_ATTEMPT; ignored++) {
            int n = t->recv(t->ctx, reply, sizeof(reply));
            if (n <= 0) {
                break;  // timeout: send again
            }
            dns_reply_kind kind = dns_parse_reply(query, query_len, reply, (size_t) n, type, addr_out, ttl_out);
            switch (kind) {
                case DNS_REPLY_NOT_OURS:
                    if (ignored_out != NULL) {
                        (*ignored_out)++;
                    }
                    continue;
                case DNS_REPLY_ANSWER: return DNS_OK;
                case DNS_REPLY_NXDOMAIN: return DNS_NXDOMAIN;
                case DNS_REPLY_NO_ADDRESS: return DNS_NO_ADDRESS;
                case DNS_REPLY_SERVER_ERROR: return DNS_SERVER_ERROR;
                case DNS_REPLY_TRUNCATED: return DNS_TRUNCATED;
                case DNS_REPLY_MALFORMED: return DNS_MALFORMED;
            }
        }
    }
    return DNS_TIMEOUT;
}

const char* dns_result_string(dns_result r) {
    switch (r) {
        case DNS_OK: return "ok";
        case DNS_BAD_NAME: return "not a valid hostname";
        case DNS_IO: return "network error";
        case DNS_TIMEOUT: return "no reply";
        case DNS_NXDOMAIN: return "no such name";
        case DNS_NO_ADDRESS: return "no address of that type";
        case DNS_SERVER_ERROR: return "server error";
        case DNS_TRUNCATED: return "reply truncated";
        case DNS_MALFORMED: return "malformed reply";
    }
    return "?";
}
