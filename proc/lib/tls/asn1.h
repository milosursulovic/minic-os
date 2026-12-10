#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Strict DER reader (X.690 section 10): definite lengths in their
// shortest form, single-byte tags. Anything else is rejected - X.509
// signatures cover the exact bytes, so there is one valid encoding.

#pragma GCC visibility push(hidden)

#define ASN1_BOOLEAN 0x01
#define ASN1_INTEGER 0x02
#define ASN1_BIT_STRING 0x03
#define ASN1_OCTET_STRING 0x04
#define ASN1_NULL 0x05
#define ASN1_OID 0x06
#define ASN1_UTF8_STRING 0x0c
#define ASN1_PRINTABLE_STRING 0x13
#define ASN1_IA5_STRING 0x16
#define ASN1_UTC_TIME 0x17
#define ASN1_GENERALIZED_TIME 0x18
#define ASN1_SEQUENCE 0x30
#define ASN1_SET 0x31
#define ASN1_CONTEXT(n) (0xa0 | (n))           // constructed [n]
#define ASN1_CONTEXT_PRIMITIVE(n) (0x80 | (n)) // primitive [n]

// A run of bytes still to be read.
typedef struct {
    const uint8_t* p;
    size_t len;
} der_reader;

// One element: its tag, its contents, and the whole encoding (header
// included) for callers that hash or compare it.
typedef struct {
    uint8_t tag;
    const uint8_t* body;
    size_t len;
    const uint8_t* raw;
    size_t raw_len;
} der_item;

static inline der_reader der_init(const uint8_t* p, size_t len) {
    der_reader r = {p, len};
    return r;
}

static inline der_reader der_contents(const der_item* item) {
    return der_init(item->body, item->len);
}

static inline bool der_empty(const der_reader* r) {
    return r->len == 0;
}

// Reads the next element. false on malformed input or end of data.
bool der_next(der_reader* r, der_item* out);
// Reads the next element and checks its tag.
bool der_expect(der_reader* r, uint8_t tag, der_item* out);
// Reads the next element only if it has this tag; true and *present
// reports whether it was there. false only on malformed input.
bool der_optional(der_reader* r, uint8_t tag, der_item* out, bool* present);

// Byte-equal OID contents.
bool der_oid_is(const der_item* oid, const uint8_t* expected, size_t len);
#define DER_OID_IS(item, arr) der_oid_is((item), (arr), sizeof(arr))

// An INTEGER's magnitude without the sign-padding zero; false if negative
// or not minimal.
bool der_unsigned(const der_item* integer, const uint8_t** value, size_t* len);

// UTCTime / GeneralizedTime in the forms RFC 5280 4.1.2.5 allows
// (YYMMDDHHMMSSZ, YYYYMMDDHHMMSSZ) to Unix seconds.
bool der_time(const der_item* t, int64_t* unix_seconds);

#pragma GCC visibility pop
