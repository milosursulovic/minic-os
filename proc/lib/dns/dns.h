#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// DNS stub resolver (RFC 1035, AAAA per RFC 3596): one question per
// query, A or AAAA, over a transport the caller provides - the net
// service's UDP socket in ring3, crafted replies in the host test. Portable
// C like proc/lib/crypto/: no libc, the same sources build both places.
//
// A reply counts only if it carries our random ID, has QR set, and echoes
// our one question (names compared case-insensitively); anything else is
// ignored while waiting goes on, so a blind spoofer has to guess the ID
// (and, with the source port the socket picked at random, 32 bits).

#pragma GCC visibility push(hidden)

#define DNS_TYPE_A 1
#define DNS_TYPE_AAAA 28
#define DNS_MAX_PACKET 512
#define DNS_NAME_MAX 253

typedef enum {
    DNS_OK = 0,
    DNS_BAD_NAME,     // not a valid hostname
    DNS_IO,           // the transport failed
    DNS_TIMEOUT,      // no reply that was ours
    DNS_NXDOMAIN,     // the name doesn't exist
    DNS_NO_ADDRESS,   // it exists, without a record of that type
    DNS_SERVER_ERROR, // SERVFAIL/REFUSED/...
    DNS_TRUNCATED,    // TC set: the answer needs TCP, unsupported
    DNS_MALFORMED,    // ours, but the answer section doesn't parse
} dns_result;

// How one received datagram relates to our query.
typedef enum {
    DNS_REPLY_NOT_OURS = 0,  // wrong ID, not a response, other question, or too short
    DNS_REPLY_ANSWER,        // address in addr_out
    DNS_REPLY_NXDOMAIN,
    DNS_REPLY_NO_ADDRESS,
    DNS_REPLY_SERVER_ERROR,
    DNS_REPLY_TRUNCATED,
    DNS_REPLY_MALFORMED,
} dns_reply_kind;

typedef struct {
    // send returns the bytes sent (< 0 on error); recv waits a bounded
    // time and returns > 0 bytes, or <= 0 on timeout/error.
    int (*send)(void* ctx, const uint8_t* data, size_t len);
    int (*recv)(void* ctx, uint8_t* buf, size_t len);
    void* ctx;
    bool (*random)(uint8_t* buf, size_t len);
    int attempts;  // queries sent before giving up (each waits for one recv timeout)
} dns_transport;

// The query for name/type with transaction ID id, into out (at least
// DNS_MAX_PACKET bytes). Its length, or 0 if name is not a hostname.
size_t dns_build_query(const char* name, uint16_t type, uint16_t id, uint8_t* out);

// Classifies reply against query. On DNS_REPLY_ANSWER, addr_out gets 4
// (A) or 16 (AAAA) bytes and ttl_out the record's TTL.
dns_reply_kind dns_parse_reply(const uint8_t* query, size_t query_len, const uint8_t* reply, size_t reply_len,
                               uint16_t type, uint8_t* addr_out, uint32_t* ttl_out);

// Full lookup. ignored_out (may be NULL) counts replies thrown away as
// not ours.
dns_result dns_resolve(const dns_transport* t, const char* name, uint16_t type, uint8_t* addr_out, uint32_t* ttl_out,
                       uint32_t* ignored_out);

const char* dns_result_string(dns_result r);

#pragma GCC visibility pop
