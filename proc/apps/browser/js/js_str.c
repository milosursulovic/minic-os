// Strings (UTF-16 cells) and atoms: interned strings used as property
// keys, held weakly by the atom table (the collector clears dead ones).

#include "js_rt.h"

js_string* js_str_new(js_vm* vm, uint32_t len) {
    js_string* s = (js_string*) js_cell_alloc(vm, JS_CELL_STRING, sizeof(js_string) + (uint64_t) len * 2);
    if (!s) return 0;
    s->len = len;
    return s;
}

static inline jsv mk_str(js_string* s) {
    return JSV_MK(JSV_TAG_STR, (uintptr_t) s);
}

jsv js_str_from_u16(js_vm* vm, const uint16_t* u, uint32_t len) {
    js_string* s = js_str_new(vm, len);
    if (!s) return JSV_UNDEF;
    for (uint32_t i = 0; i < len; i++) s->u[i] = u[i];
    return mk_str(s);
}

jsv js_str_from_ascii(js_vm* vm, const char* a) {
    uint32_t n = 0;
    while (a[n]) n++;
    return js_str_from_utf8(vm, a, n);
}

jsv js_str_from_utf8(js_vm* vm, const char* p, uint32_t len) {
    const uint8_t* s = (const uint8_t*) p;
    // count code units first
    uint32_t n = 0;
    for (uint32_t i = 0; i < len;) {
        uint8_t c = s[i];
        uint32_t k = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        n += k == 4 ? 2 : 1;
        i += k;
    }
    js_string* r = js_str_new(vm, n);
    if (!r) return JSV_UNDEF;
    uint32_t o = 0;
    for (uint32_t i = 0; i < len && o < n;) {
        uint8_t c = s[i];
        uint32_t cp;
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if (c < 0xE0) {
            cp = ((uint32_t) (c & 0x1F) << 6) | (i + 1 < len ? s[i + 1] & 0x3F : 0);
            i += 2;
        } else if (c < 0xF0) {
            cp = ((uint32_t) (c & 0x0F) << 12) | ((uint32_t) (i + 1 < len ? s[i + 1] & 0x3F : 0) << 6) |
                 (i + 2 < len ? s[i + 2] & 0x3F : 0);
            i += 3;
        } else {
            cp = ((uint32_t) (c & 0x07) << 18) | ((uint32_t) (i + 1 < len ? s[i + 1] & 0x3F : 0) << 12) |
                 ((uint32_t) (i + 2 < len ? s[i + 2] & 0x3F : 0) << 6) | (i + 3 < len ? s[i + 3] & 0x3F : 0);
            i += 4;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            r->u[o++] = (uint16_t) (0xD800 + (cp >> 10));
            if (o < n) r->u[o++] = (uint16_t) (0xDC00 + (cp & 0x3FF));
        } else {
            r->u[o++] = (uint16_t) cp;
        }
    }
    return mk_str(r);
}

static uint32_t to_utf8(jsv v, char* out, uint32_t cap, bool wtf8) {
    js_string* s = (js_string*) jsv_ptr(v);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t c = s->u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s->len && s->u[i + 1] >= 0xDC00 && s->u[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s->u[i + 1] - 0xDC00);
            i++;
        } else if (c >= 0xD800 && c < 0xE000 && !wtf8) {
            c = 0xFFFD;
        }
        uint8_t b[4];
        uint32_t k;
        if (c < 0x80) {
            b[0] = (uint8_t) c;
            k = 1;
        } else if (c < 0x800) {
            b[0] = (uint8_t) (0xC0 | (c >> 6));
            b[1] = (uint8_t) (0x80 | (c & 0x3F));
            k = 2;
        } else if (c < 0x10000) {
            b[0] = (uint8_t) (0xE0 | (c >> 12));
            b[1] = (uint8_t) (0x80 | ((c >> 6) & 0x3F));
            b[2] = (uint8_t) (0x80 | (c & 0x3F));
            k = 3;
        } else {
            b[0] = (uint8_t) (0xF0 | (c >> 18));
            b[1] = (uint8_t) (0x80 | ((c >> 12) & 0x3F));
            b[2] = (uint8_t) (0x80 | ((c >> 6) & 0x3F));
            b[3] = (uint8_t) (0x80 | (c & 0x3F));
            k = 4;
        }
        if (n + k > cap) break;
        for (uint32_t j = 0; j < k; j++) out[n++] = (char) b[j];
    }
    return n;
}

uint32_t js_str_to_utf8(jsv v, char* out, uint32_t cap) {
    return to_utf8(v, out, cap, false);
}

uint32_t js_str_to_wtf8(jsv v, char* out, uint32_t cap) {
    return to_utf8(v, out, cap, true);
}

jsv js_str_concat(js_vm* vm, jsv a, jsv b) {
    js_string* x = (js_string*) jsv_ptr(a);
    js_string* y = (js_string*) jsv_ptr(b);
    if (x->len == 0) return b;
    if (y->len == 0) return a;
    uint64_t len = (uint64_t) x->len + y->len;
    if (len > (1u << 30)) return JSV_UNDEF;  // caller throws RangeError
    js_string* r = js_str_new(vm, (uint32_t) len);
    if (!r) return JSV_UNDEF;
    x = (js_string*) jsv_ptr(a);
    y = (js_string*) jsv_ptr(b);
    for (uint32_t i = 0; i < x->len; i++) r->u[i] = x->u[i];
    for (uint32_t i = 0; i < y->len; i++) r->u[x->len + i] = y->u[i];
    return mk_str(r);
}

jsv js_str_sub(js_vm* vm, jsv v, uint32_t start, uint32_t end) {
    js_string* s = (js_string*) jsv_ptr(v);
    if (start == 0 && end == s->len) return v;
    if (end <= start) return JS_A(vm, JS_ATOM_EMPTY);
    return js_str_from_u16(vm, s->u + start, end - start);
}

bool js_str_eq(jsv a, jsv b) {
    if (a == b) return true;
    js_string* x = (js_string*) jsv_ptr(a);
    js_string* y = (js_string*) jsv_ptr(b);
    if (x->len != y->len) return false;
    if ((x->h.cls & JS_STR_ATOM) && (y->h.cls & JS_STR_ATOM)) return false;
    for (uint32_t i = 0; i < x->len; i++)
        if (x->u[i] != y->u[i]) return false;
    return true;
}

int js_str_cmp(jsv a, jsv b) {
    js_string* x = (js_string*) jsv_ptr(a);
    js_string* y = (js_string*) jsv_ptr(b);
    uint32_t n = x->len < y->len ? x->len : y->len;
    for (uint32_t i = 0; i < n; i++)
        if (x->u[i] != y->u[i]) return x->u[i] < y->u[i] ? -1 : 1;
    return x->len < y->len ? -1 : x->len > y->len;
}

uint32_t js_str_hash(const uint16_t* u, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h ^= u[i];
        h *= 16777619u;
    }
    return h ? h : 1;
}

bool js_str_is_index(const uint16_t* u, uint32_t len, uint32_t* out) {
    if (len == 0 || len > 10) return false;
    if (u[0] == '0') {
        if (len != 1) return false;
        *out = 0;
        return true;
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < len; i++) {
        if (u[i] < '0' || u[i] > '9') return false;
        v = v * 10 + (u[i] - '0');
    }
    if (v >= 0xFFFFFFFFull) return false;  // 2^32 - 1 is not an index
    *out = (uint32_t) v;
    return true;
}

// ---- atoms ----

static bool atoms_grow(js_vm* vm) {
    uint32_t cap = 1024;
    while (cap < vm->atom_count * 4) cap *= 2;
    js_string** n = (js_string**) html_pages_alloc((uint64_t) cap * sizeof(js_string*));
    if (!n) return false;
    for (uint32_t i = 0; i < vm->atom_cap; i++) {
        js_string* s = vm->atoms[i];
        if (!s || s == (js_string*) 1) continue;
        uint32_t j = s->hash & (cap - 1);
        while (n[j]) j = (j + 1) & (cap - 1);
        n[j] = s;
    }
    if (vm->atoms) html_pages_free(vm->atoms, (uint64_t) vm->atom_cap * sizeof(js_string*));
    vm->atoms = n;
    vm->atom_cap = cap;
    vm->atom_used = vm->atom_count;
    return true;
}

static jsv find_or_add(js_vm* vm, const uint16_t* u, uint32_t len, jsv existing) {
    if ((vm->atom_used + 1) * 2 > vm->atom_cap && !atoms_grow(vm)) return JSV_UNDEF;
    uint32_t h = js_str_hash(u, len);
    uint32_t j = h & (vm->atom_cap - 1);
    int64_t tomb = -1;
    for (;;) {
        js_string* s = vm->atoms[j];
        if (!s) break;
        if (s == (js_string*) 1) {
            if (tomb < 0) tomb = j;
        } else if (s->hash == h && s->len == len) {
            uint32_t i = 0;
            while (i < len && s->u[i] == u[i]) i++;
            if (i == len) return mk_str(s);
        }
        j = (j + 1) & (vm->atom_cap - 1);
    }
    js_string* s;
    if (existing != JSV_UNDEF && !(((js_string*) jsv_ptr(existing))->h.cls & JS_STR_ATOM)) {
        s = (js_string*) jsv_ptr(existing);
    } else {
        s = js_str_new(vm, len);
        if (!s) return JSV_UNDEF;
        for (uint32_t i = 0; i < len; i++) s->u[i] = u[i];
        // the table may have been swept / grown meanwhile: find the slot again
        j = h & (vm->atom_cap - 1);
        tomb = -1;
        while (vm->atoms[j]) {
            if (vm->atoms[j] == (js_string*) 1 && tomb < 0) tomb = j;
            j = (j + 1) & (vm->atom_cap - 1);
        }
    }
    s->hash = h;
    s->h.cls |= JS_STR_ATOM;
    uint32_t idx;
    if (js_str_is_index(u, len, &idx)) {
        s->h.cls |= JS_STR_INDEX;
        s->h.aux = idx;
    }
    if (tomb < 0) vm->atom_used++;
    vm->atoms[tomb >= 0 ? (uint32_t) tomb : j] = s;
    vm->atom_count++;
    return mk_str(s);
}

jsv js_intern(js_vm* vm, jsv v) {
    js_string* s = (js_string*) jsv_ptr(v);
    if (s->h.cls & JS_STR_ATOM) return v;
    return find_or_add(vm, s->u, s->len, v);
}

jsv js_intern_u16(js_vm* vm, const uint16_t* u, uint32_t len) {
    return find_or_add(vm, u, len, JSV_UNDEF);
}

jsv js_intern_ascii(js_vm* vm, const char* a) {
    uint16_t buf[64];
    uint32_t n = 0;
    while (a[n] && n < 64) {
        buf[n] = (uint8_t) a[n];
        n++;
    }
    return find_or_add(vm, buf, n, JSV_UNDEF);
}

void js_intern_sweep(js_vm* vm) {
    for (uint32_t i = 0; i < vm->atom_cap; i++) {
        js_string* s = vm->atoms[i];
        if (s && s != (js_string*) 1 && !s->h.mark) {
            vm->atoms[i] = (js_string*) 1;  // tombstone
            vm->atom_count--;
        }
    }
}
