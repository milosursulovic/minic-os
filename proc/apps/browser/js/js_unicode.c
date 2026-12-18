// Unicode lookups for the lexer and the RegExp checker, over the tables
// tools/js_test/mkunicode.py generates into js_unicode.h.

#include "js.h"
#include "js_unicode.h"

static bool in_ranges(const uint32_t* r, uint32_t n, uint32_t c) {
    uint32_t lo = 0, hi = n / 2;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (c < r[2 * mid]) hi = mid;
        else if (c > r[2 * mid + 1]) lo = mid + 1;
        else return true;
    }
    return false;
}

bool js_id_start(uint32_t c) {
    if (c < 128) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    return in_ranges(js_id_start_tab, sizeof js_id_start_tab / 4, c);
}

bool js_id_continue(uint32_t c) {
    if (c < 128) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    return in_ranges(js_id_continue_tab, sizeof js_id_continue_tab / 4, c);
}

bool js_is_space(uint32_t c) {
    if (c == 9 || c == 11 || c == 12 || c == 32 || c == 0xA0 || c == 0xFEFF) return true;
    return c >= 128 && in_ranges(js_space_zs, sizeof js_space_zs / 4, c);
}

static int cmp_name(const char* a, const char* b, uint32_t blen) {
    for (uint32_t i = 0; i < blen; i++) {
        uint8_t x = (uint8_t) a[i], y = (uint8_t) b[i];
        if (x != y) return x < y ? -1 : 1;
    }
    return a[blen] ? 1 : 0;
}

int js_uprop_index(const char* name, uint32_t len) {
    uint32_t lo = 0, hi = JS_UPROP_COUNT;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        int c = cmp_name(js_uprop_blob + js_uprop_off[mid], name, len);
        if (c == 0) return (int) mid;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}

int js_uprop_kind(const char* name, uint32_t len) {
    int i = js_uprop_index(name, len);
    return i < 0 ? 0 : js_uprop_kind_tab[i];
}

static uint32_t varint(const uint8_t** p) {
    uint32_t v = 0, sh = 0;
    for (;;) {
        uint8_t b = *(*p)++;
        v |= (uint32_t) (b & 0x7F) << sh;
        if (!(b & 0x80)) return v;
        sh += 7;
    }
}

void js_uprop_open(int index, bool scx, js_uset_iter* it) {
    uint32_t off = 0;
    if (index >= 0 && index < JS_UPROP_COUNT) {
        off = scx && js_uprop_scx[index] ? js_uprop_scx[index] : js_uprop_set[index];
    }
    it->p = js_uset_blob + off;
    it->left = varint(&it->p);
    it->next = 0;
}

bool js_uset_next(js_uset_iter* it, uint32_t* lo, uint32_t* hi) {
    if (!it->left) return false;
    it->left--;
    *lo = it->next + varint(&it->p);
    *hi = *lo + varint(&it->p);
    it->next = *hi + 1;
    return true;
}

_Static_assert(JS_USTR_MAX == sizeof ((js_ustr_iter*) 0)->s / 4, "js_ustr_iter.s");

void js_ustr_open(int index, js_ustr_iter* it) {
    uint32_t off = index >= 0 && index < JS_UPROP_COUNT ? js_uprop_str[index] : 0;
    it->p = js_ustr_blob + off;
    it->left = varint(&it->p);
    it->len = 0;
}

bool js_ustr_next(js_ustr_iter* it) {
    if (!it->left) return false;
    it->left--;
    uint32_t keep = varint(&it->p), rest = varint(&it->p);
    for (uint32_t k = 0; k < rest; k++) it->s[keep + k] = varint(&it->p);
    it->len = keep + rest;
    return true;
}

static const int32_t* case_table(int table, uint32_t* n) {
    switch (table) {
    case JS_UC_UPPER: *n = sizeof js_case_upper / 12; return js_case_upper;
    case JS_UC_LOWER: *n = sizeof js_case_lower / 12; return js_case_lower;
    case JS_UC_FOLD: *n = sizeof js_case_fold / 12; return js_case_fold;
    default: *n = sizeof js_re_canon / 12; return js_re_canon;
    }
}

uint32_t js_uc_map(int table, uint32_t c) {
    uint32_t n;
    const int32_t* t = case_table(table, &n);
    // the last run starting at or before c
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if ((uint32_t) t[3 * mid] <= c) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return c;
    const int32_t* r = t + 3 * (lo - 1);
    uint32_t start = (uint32_t) r[0], count = (uint32_t) r[1] >> 8, stride = (uint32_t) r[1] & 0xFF;
    uint32_t d = c - start;
    if (d % stride || d / stride >= count) return c;
    return (uint32_t) ((int32_t) c + r[2]);
}

bool js_uc_run(int table, uint32_t i, uint32_t* start, uint32_t* count, uint32_t* stride, int32_t* delta) {
    uint32_t n;
    const int32_t* t = case_table(table, &n);
    if (i >= n) return false;
    *start = (uint32_t) t[3 * i];
    *count = (uint32_t) t[3 * i + 1] >> 8;
    *stride = (uint32_t) t[3 * i + 1] & 0xFF;
    *delta = t[3 * i + 2];
    return true;
}

uint32_t js_uc_special(bool upper, uint32_t c, uint32_t out[3]) {
    const uint32_t* t = upper ? js_special_upper : js_special_lower;
    uint32_t n = (upper ? sizeof js_special_upper : sizeof js_special_lower) / 20;
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (t[5 * mid] < c) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= n || t[5 * lo] != c) return 0;
    const uint32_t* e = t + 5 * lo;
    for (uint32_t k = 0; k < e[1]; k++) out[k] = e[2 + k];
    return e[1];
}
