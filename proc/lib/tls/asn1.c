#include "asn1.h"

bool der_next(der_reader* r, der_item* out) {
    if (r->len < 2) {
        return false;
    }
    const uint8_t* start = r->p;
    uint8_t tag = start[0];
    if ((tag & 0x1f) == 0x1f) {
        return false;  // multi-byte tag: never used by X.509
    }
    size_t header = 2;
    size_t len = start[1];
    if (len & 0x80) {
        size_t count = len & 0x7f;
        if (count == 0 || count > 4 || r->len < 2 + count) {
            return false;  // indefinite or absurd length
        }
        if (start[2] == 0) {
            return false;  // leading zero: not the shortest form
        }
        len = 0;
        for (size_t i = 0; i < count; i++) {
            len = (len << 8) | start[2 + i];
        }
        if (len < 0x80) {
            return false;  // fits the short form
        }
        header += count;
    }
    if (len > r->len - header) {
        return false;
    }
    out->tag = tag;
    out->body = start + header;
    out->len = len;
    out->raw = start;
    out->raw_len = header + len;
    r->p += header + len;
    r->len -= header + len;
    return true;
}

bool der_expect(der_reader* r, uint8_t tag, der_item* out) {
    return der_next(r, out) && out->tag == tag;
}

bool der_optional(der_reader* r, uint8_t tag, der_item* out, bool* present) {
    *present = false;
    if (r->len == 0 || r->p[0] != tag) {
        return true;
    }
    *present = true;
    return der_next(r, out);
}

bool der_oid_is(const der_item* oid, const uint8_t* expected, size_t len) {
    if (oid->tag != ASN1_OID || oid->len != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (oid->body[i] != expected[i]) {
            return false;
        }
    }
    return true;
}

bool der_unsigned(const der_item* integer, const uint8_t** value, size_t* len) {
    if (integer->tag != ASN1_INTEGER || integer->len == 0 || (integer->body[0] & 0x80)) {
        return false;
    }
    const uint8_t* v = integer->body;
    size_t n = integer->len;
    if (v[0] == 0 && n > 1) {
        if (!(v[1] & 0x80)) {
            return false;
        }
        v++;
        n--;
    }
    *value = v;
    *len = n;
    return true;
}

static bool digits(const uint8_t* p, int count, int* out) {
    int v = 0;
    for (int i = 0; i < count; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return false;
        }
        v = v * 10 + (p[i] - '0');
    }
    *out = v;
    return true;
}

// Days since 1970-01-01 (proleptic Gregorian, era-based conversion).
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int days_in_month(int y, int m) {
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : days[m - 1];
}

bool der_time(const der_item* t, int64_t* unix_seconds) {
    const uint8_t* p = t->body;
    int year, month, day, hour, minute, second;
    if (t->tag == ASN1_UTC_TIME) {
        if (t->len != 13 || p[12] != 'Z' || !digits(p, 2, &year)) {
            return false;
        }
        year += year < 50 ? 2000 : 1900;  // RFC 5280 4.1.2.5.1
        p += 2;
    } else if (t->tag == ASN1_GENERALIZED_TIME) {
        if (t->len != 15 || p[14] != 'Z' || !digits(p, 4, &year)) {
            return false;
        }
        p += 4;
    } else {
        return false;
    }
    if (!digits(p, 2, &month) || !digits(p + 2, 2, &day) || !digits(p + 4, 2, &hour) || !digits(p + 6, 2, &minute) ||
        !digits(p + 8, 2, &second)) {
        return false;
    }
    if (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month) || hour > 23 || minute > 59 ||
        second > 59) {
        return false;
    }
    *unix_seconds = days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
    return true;
}
