// String: the constructor, String.fromCharCode/fromCodePoint/raw,
// String.prototype and the string iterator. Strings are UTF-16 code units;
// case mapping is Unicode's full, locale-independent one: simple mappings,
// SpecialCasing.txt plus Final_Sigma, from js_unicode.h.

#include "js_lib.h"

enum {
    S_STRING = NF_STRING, S_FROM_CHAR_CODE, S_FROM_CODE_POINT, S_RAW,
    S_AT, S_CHAR_AT, S_CHAR_CODE_AT, S_CODE_POINT_AT, S_CONCAT, S_ENDS_WITH, S_INCLUDES, S_INDEX_OF,
    S_LAST_INDEX_OF, S_PAD_END, S_PAD_START, S_REPEAT, S_SLICE, S_STARTS_WITH, S_SUBSTRING, S_SUBSTR,
    S_TO_LOWER, S_TO_UPPER, S_TRIM, S_TRIM_START, S_TRIM_END, S_SPLIT, S_REPLACE, S_REPLACE_ALL,
    S_LOCALE_COMPARE, S_NORMALIZE, S_TO_STRING, S_VALUE_OF, S_ITERATOR, S_IS_WELL_FORMED, S_TO_WELL_FORMED,
    S_ITER_NEXT, S_ENCODE_URI, S_ENCODE_URI_COMPONENT, S_DECODE_URI, S_DECODE_URI_COMPONENT, S_ESCAPE, S_UNESCAPE,
    S_HTML,  // + 0..12: anchor .. sup
    S_HTML_END = S_HTML + 13,
};

static inline js_string* sp(jsv v) {
    return (js_string*) jsv_ptr(v);
}

static jsv mk_str(js_string* s) {
    return JSV_MK(JSV_TAG_STR, (uintptr_t) s);
}

static bool is_ws(uint32_t c) {
    return c == 0x0A || c == 0x0D || c == 0x2028 || c == 0x2029 || c == 0xFEFF || js_is_space(c);
}

static int64_t find(js_string* s, js_string* t, int64_t from) {
    if (t->len == 0) return from <= s->len ? from : -1;
    for (int64_t i = from; i + t->len <= s->len; i++) {
        uint32_t j = 0;
        while (j < t->len && s->u[i + j] == t->u[j]) j++;
        if (j == t->len) return i;
    }
    return -1;
}

static int64_t rfind(js_string* s, js_string* t, int64_t from) {
    if (from + t->len > s->len) from = (int64_t) s->len - t->len;
    for (int64_t i = from; i >= 0; i--) {
        uint32_t j = 0;
        while (j < t->len && s->u[i + j] == t->u[j]) j++;
        if (j == t->len) return i;
    }
    return -1;
}

static int clamp_pos(js_vm* vm, jsv v, double len, double* out) {
    double d;
    if (js_to_integer(vm, v, &d) < 0) return -1;
    *out = d < 0 ? 0 : d > len ? len : d;
    return 0;
}

static int rel_pos(js_vm* vm, jsv v, double len, double def, double* out) {
    if (v == JSV_UNDEF) {
        *out = def;
        return 0;
    }
    double d;
    if (js_to_integer(vm, v, &d) < 0) return -1;
    if (d < 0) d = d + len < 0 ? 0 : d + len;
    else if (d > len) d = len;
    *out = d;
    return 0;
}

static int sub(js_vm* vm, jsv s, double a, double b, jsv* out) {
    jsv r = js_str_sub(vm, s, (uint32_t) a, (uint32_t) b);
    if (r == JSV_UNDEF) return lib_oom(vm);
    *out = r;
    return 0;
}

static bool in_prop(const char* name, uint32_t c) {
    uint32_t len = 0;
    while (name[len]) len++;
    int idx = js_uprop_index(name, len);
    if (idx < 0) return false;
    js_uset_iter it;
    js_uprop_open(idx, false, &it);
    uint32_t lo, hi;
    while (js_uset_next(&it, &lo, &hi)) {
        if (c < lo) return false;
        if (c <= hi) return true;
    }
    return false;
}

static uint32_t cp_at(js_string* s, uint32_t i, uint32_t* n) {
    uint32_t c = s->u[i];
    *n = 1;
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < s->len && s->u[i + 1] >= 0xDC00 && s->u[i + 1] < 0xE000) {
        *n = 2;
        return 0x10000 + ((c - 0xD800) << 10) + (s->u[i + 1] - 0xDC00);
    }
    return c;
}

static uint32_t cp_before(js_string* s, uint32_t i, uint32_t* n) {  // the code point ending at i
    uint32_t c = s->u[i - 1];
    *n = 1;
    if (c >= 0xDC00 && c < 0xE000 && i >= 2 && s->u[i - 2] >= 0xD800 && s->u[i - 2] < 0xDC00) {
        *n = 2;
        return 0x10000 + ((s->u[i - 2] - 0xD800) << 10) + (c - 0xDC00);
    }
    return c;
}

// Final_Sigma (Unicode 3.13): a cased letter, then case-ignorables, before
// it; no case-ignorables then a cased letter after it.
static bool final_sigma(js_string* s, uint32_t i) {
    uint32_t n, c;
    bool before = false;
    for (uint32_t j = i; j > 0; j -= n) {
        c = cp_before(s, j, &n);
        if (in_prop("Case_Ignorable", c)) continue;
        before = in_prop("Cased", c);
        break;
    }
    if (!before) return false;
    for (uint32_t j = i + 1; j < s->len; j += n) {
        c = cp_at(s, j, &n);
        if (in_prop("Case_Ignorable", c)) continue;
        return !in_prop("Cased", c);
    }
    return true;
}

// the full case mapping of s[i..]: up to 3 code points
static uint32_t map_case(js_string* s, uint32_t i, bool upper, uint32_t out[3], uint32_t* used) {
    uint32_t c = cp_at(s, i, used);
    if (!upper && c == 0x3A3) {
        out[0] = final_sigma(s, i) ? 0x3C2 : 0x3C3;
        return 1;
    }
    uint32_t k = js_uc_special(upper, c, out);
    if (k) return k;
    out[0] = js_uc_map(upper ? JS_UC_UPPER : JS_UC_LOWER, c);
    return 1;
}

// toUpperCase / toLowerCase: Unicode's full, locale-independent mappings
// (SpecialCasing.txt's unconditional ones plus Final_Sigma)
static int change_case(js_vm* vm, jsv s, bool upper, jsv* out) {
    js_string* in = sp(s);
    uint32_t len = 0, cps[3], used;
    for (uint32_t i = 0; i < in->len; i += used) {
        uint32_t k = map_case(in, i, upper, cps, &used);
        for (uint32_t j = 0; j < k; j++) len += cps[j] > 0xFFFF ? 2 : 1;
    }
    if (len == in->len) {  // often nothing changes
        bool same = true;
        for (uint32_t i = 0; i < in->len && same; i += used) {
            uint32_t k = map_case(in, i, upper, cps, &used);
            same = k == 1 && cps[0] == cp_at(in, i, &used);
        }
        if (same) {
            *out = s;
            return 0;
        }
    }
    js_string* r = js_str_new(vm, len);
    if (!r) return lib_oom(vm);
    in = sp(s);
    uint32_t at = 0;
    for (uint32_t i = 0; i < in->len; i += used) {
        uint32_t k = map_case(in, i, upper, cps, &used);
        for (uint32_t j = 0; j < k; j++) {
            uint32_t c = cps[j];
            if (c > 0xFFFF) {
                r->u[at++] = (uint16_t) (0xD800 + ((c - 0x10000) >> 10));
                r->u[at++] = (uint16_t) (0xDC00 + ((c - 0x10000) & 0x3FF));
            } else {
                r->u[at++] = (uint16_t) c;
            }
        }
    }
    *out = mk_str(r);
    return 0;
}

static int trim(js_vm* vm, jsv s, bool start, bool end, jsv* out) {
    js_string* t = sp(s);
    uint32_t a = 0, b = t->len;
    if (start)
        while (a < b && is_ws(t->u[a])) a++;
    if (end)
        while (b > a && is_ws(t->u[b - 1])) b--;
    return sub(vm, s, a, b, out);
}

// GetSubstitution with string matches only (no captures)
static int substitution(js_vm* vm, jsv matched, jsv str, uint32_t pos, jsv repl, jsv* out) {
    js_string* r = sp(repl);
    js_string* s = sp(str);
    uint32_t mlen = sp(matched)->len;
    uint64_t n = 0;
    // two passes: size, then copy
    for (int pass = 0; pass < 2; pass++) {
        js_string* res = 0;
        if (pass == 1) {
            if (n > (1u << 30)) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
            res = js_str_new(vm, (uint32_t) n);
            if (!res) return lib_oom(vm);
            r = sp(repl);
            s = sp(str);
        }
        uint64_t at = 0;
#define PUT(c)                                    \
    do {                                          \
        if (res) res->u[at] = (uint16_t) (c);     \
        at++;                                     \
    } while (0)
        for (uint32_t i = 0; i < r->len; i++) {
            uint16_t c = r->u[i];
            if (c == '$' && i + 1 < r->len) {
                uint16_t d = r->u[i + 1];
                if (d == '$') {
                    PUT('$');
                    i++;
                    continue;
                }
                if (d == '&') {
                    for (uint32_t j = 0; j < mlen; j++) PUT(s->u[pos + j]);
                    i++;
                    continue;
                }
                if (d == '`') {
                    for (uint32_t j = 0; j < pos; j++) PUT(s->u[j]);
                    i++;
                    continue;
                }
                if (d == '\'') {
                    for (uint32_t j = pos + mlen; j < s->len; j++) PUT(s->u[j]);
                    i++;
                    continue;
                }
            }
            PUT(c);
        }
#undef PUT
        if (pass == 0) n = at;
        else *out = mk_str(res);
    }
    return 0;
}

// s in a normalization form (js_normalize); s itself when nothing changed
static int normalize(js_vm* vm, jsv s, bool compat, bool compose, jsv* out) {
    js_string* str = sp(s);
    bool plain = true;  // below U+00A0 nothing decomposes, combines or composes
    for (uint32_t k = 0; k < str->len && plain; k++) plain = str->u[k] < 0xA0;
    if (plain) {
        *out = s;
        return 0;
    }
    uint64_t m = js_norm_decomposed_len(str->u, str->len, compat);
    if (m > (1u << 30)) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
    uint32_t* buf = (uint32_t*) js_buf_alloc(vm, m * 8 + 8);
    if (!buf) return lib_oom(vm);
    str = sp(s);
    uint32_t n = js_normalize(str->u, str->len, compat, compose, buf, buf + m), units = 0;
    for (uint32_t k = 0; k < n; k++) units += buf[k] >= 0x10000 ? 2 : 1;
    js_string* r = js_str_new(vm, units);
    if (!r) {
        js_buf_free(vm, buf);
        return lib_oom(vm);
    }
    uint32_t o = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t c = buf[k];
        if (c >= 0x10000) {
            r->u[o++] = (uint16_t) (0xD800 + ((c - 0x10000) >> 10));
            r->u[o++] = (uint16_t) (0xDC00 + (c & 0x3FF));
        } else {
            r->u[o++] = (uint16_t) c;
        }
    }
    js_buf_free(vm, buf);
    *out = JSV_MK(JSV_TAG_STR, (uintptr_t) r);
    return 0;
}

static int string_iter_result(js_vm* vm, jsv v, bool done, jsv* out) {
    jsv r = js_obj_plain(vm);
    if (r == JSV_UNDEF || !js_define_value(vm, OBJ(r), JS_A(vm, JS_ATOM_VALUE), v, JS_P_DEFAULT) ||
        !js_define_value(vm, OBJ(r), JS_A(vm, JS_ATOM_DONE), jsv_bool(done), JS_P_DEFAULT))
        return lib_oom(vm);
    *out = r;
    return 0;
}

static int this_string_value(js_vm* vm, jsv t, jsv* out) {
    if (jsv_is_str(t)) {
        *out = t;
        return 0;
    }
    if (jsv_is_obj(t) && OBJ(t)->h.cls == JS_CLASS_STRING) {
        *out = ((js_wrapper*) OBJ(t))->value;
        return 0;
    }
    return lib_type_error(vm, "this is not a String");
}

// replace / replaceAll with a string pattern
static int replace_string(js_vm* vm, jsv s, jsv search, jsv repl, bool all, jsv* out) {
    bool fn = js_is_callable(repl);
    if (!fn && js_to_string(vm, repl, &repl) < 0) return -1;
    js_string* str = sp(s);
    js_string* pat = sp(search);
    uint32_t adv = pat->len ? pat->len : 1;
    jsv positions = js_array_new(vm, 0);
    if (positions == JSV_UNDEF) return lib_oom(vm);
    int64_t p = find(str, pat, 0);
    while (p >= 0) {
        if (!js_array_push(vm, OBJ(positions), jsv_from_num((double) p))) return lib_oom(vm);
        if (!all) break;
        p = find(sp(s), sp(search), p + adv);
    }
    jsv res = JS_A(vm, JS_ATOM_EMPTY);
    uint32_t end = 0;
    js_object* pa = OBJ(positions);
    for (uint32_t i = 0; i < pa->elen; i++) {
        uint32_t pos = (uint32_t) jsv_num(pa->elems[i]);
        jsv rep;
        if (fn) {
            jsv args[3] = {search, jsv_from_num(pos), s};
            jsv r;
            if (js_call(vm, repl, JSV_UNDEF, 3, args, &r) < 0 || js_to_string(vm, r, &rep) < 0) return -1;
        } else if (substitution(vm, search, s, pos, repl, &rep) < 0) {
            return -1;
        }
        jsv pre = js_str_sub(vm, s, end, pos);
        if (pre == JSV_UNDEF) return lib_oom(vm);
        res = js_str_concat(vm, res, pre);
        if (res != JSV_UNDEF) res = js_str_concat(vm, res, rep);
        if (res == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
        end = pos + sp(search)->len;
    }
    jsv rest = js_str_sub(vm, s, end, sp(s)->len);
    if (rest == JSV_UNDEF) return lib_oom(vm);
    res = js_str_concat(vm, res, rest);
    if (res == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
    *out = res;
    return 0;
}

// a method on the argument (Symbol.replace / split / ...) that takes over
static int delegate(js_vm* vm, jsv o, int sym, jsv* method) {
    *method = JSV_UNDEF;
    if (jsv_is_nullish(o) || (!jsv_is_obj(o))) return 0;
    if (js_get(vm, o, vm->sym[sym], o, method) < 0) return -1;
    if (jsv_is_nullish(*method)) *method = JSV_UNDEF;
    else if (!js_is_callable(*method)) return lib_type_error(vm, "Symbol method is not a function");
    return 0;
}

// ---- encodeURI / decodeURI (19.2.6) and Annex B escape / unescape ----

static const char g_hex[] = "0123456789ABCDEF";

static bool in_set(uint32_t c, const char* set) {
    for (; *set; set++)
        if ((uint32_t) (uint8_t) *set == c) return true;
    return false;
}

static bool uri_unreserved(uint32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || in_set(c, "-.!~*'()_");
}

static int hexval(uint32_t c) {
    if (c >= '0' && c <= '9') return (int) c - '0';
    c |= 0x20;
    if (c >= 'a' && c <= 'f') return (int) c - 'a' + 10;
    return -1;
}

static int hex2(js_string* s, uint32_t i) {  // the byte of "%XX" at i, or -1
    if (i + 2 >= s->len || s->u[i] != '%') return -1;
    int a = hexval(s->u[i + 1]), b = hexval(s->u[i + 2]);
    return a < 0 || b < 0 ? -1 : a * 16 + b;
}

static int finish_u16(js_vm* vm, uint16_t* b, uint32_t n, jsv* out) {
    *out = js_str_from_u16(vm, b, n);
    js_buf_free(vm, b);
    return *out == JSV_UNDEF ? lib_oom(vm) : 0;
}

static int uri_encode(js_vm* vm, jsv str, bool component, jsv* out) {
    js_string* s = sp(str);
    uint16_t* b = (uint16_t*) js_buf_alloc(vm, (uint64_t) s->len * 18 + 2);
    if (!b) return lib_oom(vm);
    s = sp(str);
    uint32_t n = 0, used;
    for (uint32_t i = 0; i < s->len; i += used) {
        uint32_t c = cp_at(s, i, &used);
        if (uri_unreserved(c) || (!component && in_set(c, ";/?:@&=+$,#"))) {
            b[n++] = (uint16_t) c;
            continue;
        }
        if (c >= 0xD800 && c < 0xE000) {
            js_buf_free(vm, b);
            return js_throw_error(vm, JS_ERR_URI, "URI malformed");
        }
        uint8_t o[4];
        uint32_t k;
        if (c < 0x80) {
            o[0] = (uint8_t) c;
            k = 1;
        } else if (c < 0x800) {
            o[0] = (uint8_t) (0xC0 | c >> 6);
            o[1] = (uint8_t) (0x80 | (c & 0x3F));
            k = 2;
        } else if (c < 0x10000) {
            o[0] = (uint8_t) (0xE0 | c >> 12);
            o[1] = (uint8_t) (0x80 | (c >> 6 & 0x3F));
            o[2] = (uint8_t) (0x80 | (c & 0x3F));
            k = 3;
        } else {
            o[0] = (uint8_t) (0xF0 | c >> 18);
            o[1] = (uint8_t) (0x80 | (c >> 12 & 0x3F));
            o[2] = (uint8_t) (0x80 | (c >> 6 & 0x3F));
            o[3] = (uint8_t) (0x80 | (c & 0x3F));
            k = 4;
        }
        for (uint32_t j = 0; j < k; j++) {
            b[n++] = '%';
            b[n++] = (uint16_t) g_hex[o[j] >> 4];
            b[n++] = (uint16_t) g_hex[o[j] & 15];
        }
    }
    return finish_u16(vm, b, n, out);
}

static int uri_decode(js_vm* vm, jsv str, bool component, jsv* out) {
    js_string* s = sp(str);
    uint16_t* b = (uint16_t*) js_buf_alloc(vm, (uint64_t) s->len * 2 + 2);
    if (!b) return lib_oom(vm);
    s = sp(str);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->len;) {
        if (s->u[i] != '%') {
            b[n++] = s->u[i++];
            continue;
        }
        int x = hex2(s, i);
        if (x < 0) goto bad;
        if (x < 0x80) {
            if (!component && in_set((uint32_t) x, ";/?:@&=+$,#")) {
                for (int j = 0; j < 3; j++) b[n++] = s->u[i + j];
            } else {
                b[n++] = (uint16_t) x;
            }
            i += 3;
            continue;
        }
        uint32_t k = x >= 0xF0 ? 4 : x >= 0xE0 ? 3 : x >= 0xC0 ? 2 : 0;
        if (!k || x >= 0xF8) goto bad;
        uint32_t c = (uint32_t) x & (0x7F >> k);
        for (uint32_t j = 1; j < k; j++) {
            int y = hex2(s, i + 3 * j);
            if (y < 0 || (y & 0xC0) != 0x80) goto bad;
            c = c << 6 | (uint32_t) (y & 0x3F);
        }
        static const uint32_t min[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (c < min[k] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) goto bad;
        if (c > 0xFFFF) {
            b[n++] = (uint16_t) (0xD800 + ((c - 0x10000) >> 10));
            b[n++] = (uint16_t) (0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            b[n++] = (uint16_t) c;
        }
        i += 3 * k;
    }
    return finish_u16(vm, b, n, out);
bad:
    js_buf_free(vm, b);
    return js_throw_error(vm, JS_ERR_URI, "URI malformed");
}

static int escape(js_vm* vm, jsv str, jsv* out) {
    js_string* s = sp(str);
    uint16_t* b = (uint16_t*) js_buf_alloc(vm, (uint64_t) s->len * 12 + 2);
    if (!b) return lib_oom(vm);
    s = sp(str);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t c = s->u[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || in_set(c, "@*_+-./")) {
            b[n++] = (uint16_t) c;
        } else if (c < 256) {
            b[n++] = '%';
            b[n++] = (uint16_t) g_hex[c >> 4];
            b[n++] = (uint16_t) g_hex[c & 15];
        } else {
            b[n++] = '%';
            b[n++] = 'u';
            for (int sh = 12; sh >= 0; sh -= 4) b[n++] = (uint16_t) g_hex[c >> sh & 15];
        }
    }
    return finish_u16(vm, b, n, out);
}

static int unescape(js_vm* vm, jsv str, jsv* out) {
    js_string* s = sp(str);
    uint16_t* b = (uint16_t*) js_buf_alloc(vm, (uint64_t) s->len * 2 + 2);
    if (!b) return lib_oom(vm);
    s = sp(str);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t c = s->u[i];
        if (c == '%' && i + 5 < s->len && s->u[i + 1] == 'u') {
            int v = 0, j;
            for (j = 2; j < 6; j++) {
                int h = hexval(s->u[i + j]);
                if (h < 0) break;
                v = v * 16 + h;
            }
            if (j == 6) {
                b[n++] = (uint16_t) v;
                i += 5;
                continue;
            }
        }
        int x = c == '%' ? hex2(s, i) : -1;
        if (x >= 0) {
            b[n++] = (uint16_t) x;
            i += 2;
            continue;
        }
        b[n++] = (uint16_t) c;
    }
    return finish_u16(vm, b, n, out);
}

// Annex B String.prototype.anchor .. sup: name, tag, attribute per method
static const char g_html[] = "anchor\0a\0name\0big\0big\0\0blink\0blink\0\0bold\0b\0\0fixed\0tt\0\0fontcolor\0font\0color\0"
                             "fontsize\0font\0size\0italics\0i\0\0link\0a\0href\0small\0small\0\0strike\0strike\0\0"
                             "sub\0sub\0\0sup\0sup\0";

static const char* html_entry(uint32_t k, const char** tag, const char** attr) {
    const char* p = g_html;
    for (;;) {
        const char* name = p;
        while (*p) p++;
        *tag = ++p;
        while (*p) p++;
        *attr = ++p;
        while (*p) p++;
        p++;
        if (!k--) return name;
    }
}

static int append_ascii(js_vm* vm, jsv* acc, const char* s) {
    jsv t = lib_str(vm, s);
    if (t == JSV_UNDEF || (*acc = js_str_concat(vm, *acc, t)) == JSV_UNDEF) return lib_oom(vm);
    return 0;
}

// CreateHTML (B.2.2.2.1)
static int create_html(js_vm* vm, jsv s, uint32_t k, jsv value, jsv* out) {
    const char *tag, *attr;
    html_entry(k, &tag, &attr);
    jsv acc = lib_str(vm, "<");
    if (acc == JSV_UNDEF || append_ascii(vm, &acc, tag) < 0) return lib_oom(vm);
    if (*attr) {
        jsv v;
        if (js_to_string(vm, value, &v) < 0) return -1;
        js_string* vs = sp(v);
        uint32_t q = 0;
        for (uint32_t i = 0; i < vs->len; i++) q += vs->u[i] == '"';
        js_string* e = js_str_new(vm, vs->len + 5 * q);
        if (!e) return lib_oom(vm);
        vs = sp(v);
        uint32_t at = 0;
        for (uint32_t i = 0; i < vs->len; i++) {
            if (vs->u[i] == '"') {
                const char* qe = "&quot;";
                while (*qe) e->u[at++] = (uint16_t) *qe++;
            } else {
                e->u[at++] = vs->u[i];
            }
        }
        if (append_ascii(vm, &acc, " ") < 0 || append_ascii(vm, &acc, attr) < 0 || append_ascii(vm, &acc, "=\"") < 0)
            return -1;
        if ((acc = js_str_concat(vm, acc, mk_str(e))) == JSV_UNDEF) return lib_oom(vm);
        if (append_ascii(vm, &acc, "\"") < 0) return -1;
    }
    if (append_ascii(vm, &acc, ">") < 0 || (acc = js_str_concat(vm, acc, s)) == JSV_UNDEF ||
        append_ascii(vm, &acc, "</") < 0 || append_ascii(vm, &acc, tag) < 0 || append_ascii(vm, &acc, ">") < 0)
        return lib_oom(vm);
    *out = acc;
    return 0;
}

int js_lib_string_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    uint32_t id = f->id;
    jsv s = JSV_UNDEF;
    // most prototype methods: RequireObjectCoercible(this), ToString
    if (id >= S_AT && id <= S_TO_WELL_FORMED && id != S_TO_STRING && id != S_VALUE_OF && id != S_SPLIT &&
        id != S_REPLACE && id != S_REPLACE_ALL) {
        if (lib_this_string(vm, this_val, &s) < 0) return -1;
    }
    double len = jsv_is_str(s) ? sp(s)->len : 0;
    switch (id) {
    case S_ENCODE_URI: case S_ENCODE_URI_COMPONENT: case S_DECODE_URI: case S_DECODE_URI_COMPONENT:
    case S_ESCAPE: case S_UNESCAPE:
        if (js_to_string(vm, a0, &s) < 0) return -1;
        if (id == S_ESCAPE) return escape(vm, s, out);
        if (id == S_UNESCAPE) return unescape(vm, s, out);
        if (id <= S_ENCODE_URI_COMPONENT) return uri_encode(vm, s, id == S_ENCODE_URI_COMPONENT, out);
        return uri_decode(vm, s, id == S_DECODE_URI_COMPONENT, out);
    default:
        if (id >= S_HTML && id < S_HTML_END) {
            if (lib_this_string(vm, this_val, &s) < 0) return -1;
            return create_html(vm, s, id - S_HTML, a0, out);
        }
        break;
    case S_STRING: {
        jsv v = JS_A(vm, JS_ATOM_EMPTY);
        if (argc) {
            if (new_target == JSV_UNDEF && jsv_is_sym(a0)) {
                jsv d = ((js_symbol*) jsv_ptr(a0))->desc;
                jsv a = lib_str(vm, "Symbol("), b = lib_str(vm, ")");
                if (a == JSV_UNDEF || b == JSV_UNDEF) return lib_oom(vm);
                v = jsv_is_str(d) ? js_str_concat(vm, a, d) : a;
                if (v != JSV_UNDEF) v = js_str_concat(vm, v, b);
                if (v == JSV_UNDEF) return lib_oom(vm);
                *out = v;
                return 0;
            }
            if (js_to_string(vm, a0, &v) < 0) return -1;
        }
        if (new_target == JSV_UNDEF) {
            *out = v;
            return 0;
        }
        js_object* p;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_STRING, &p) < 0) return -1;
        js_wrapper* w = (js_wrapper*) js_obj_new(vm, p, JS_CLASS_STRING, sizeof(js_wrapper));
        if (!w) return lib_oom(vm);
        w->value = v;
        *out = mk_obj(w);
        return 0;
    }
    case S_FROM_CHAR_CODE: {
        js_string* r = js_str_new(vm, argc);
        if (!r) return lib_oom(vm);
        jsv keep = mk_str(r);
        for (uint32_t i = 0; i < argc; i++) {
            uint32_t c;
            if (js_to_uint32(vm, argv[i], &c) < 0) return -1;
            sp(keep)->u[i] = (uint16_t) c;
        }
        *out = keep;
        return 0;
    }
    case S_FROM_CODE_POINT: {
        jsv units = js_array_new(vm, 0);
        if (units == JSV_UNDEF) return lib_oom(vm);
        for (uint32_t i = 0; i < argc; i++) {
            double d;
            if (js_to_number(vm, argv[i], &d) < 0) return -1;
            if (d != js_trunc(d) || d < 0 || d > 0x10FFFF) return js_throw_error(vm, JS_ERR_RANGE, "Invalid code point");
            uint32_t c = (uint32_t) d;
            if (c >= 0x10000) {
                c -= 0x10000;
                if (!js_array_push(vm, OBJ(units), jsv_from_num(0xD800 + (c >> 10))) ||
                    !js_array_push(vm, OBJ(units), jsv_from_num(0xDC00 + (c & 0x3FF))))
                    return lib_oom(vm);
            } else if (!js_array_push(vm, OBJ(units), jsv_from_num(c))) {
                return lib_oom(vm);
            }
        }
        js_object* ua = OBJ(units);
        js_string* r = js_str_new(vm, ua->elen);
        if (!r) return lib_oom(vm);
        for (uint32_t i = 0; i < ua->elen; i++) r->u[i] = (uint16_t) jsv_num(ua->elems[i]);
        *out = mk_str(r);
        return 0;
    }
    case S_RAW: {
        jsv cooked, raw;
        if (js_to_object(vm, a0, &cooked) < 0) return -1;
        if (js_get(vm, cooked, lib_atom(vm, "raw"), cooked, &raw) < 0 || js_to_object(vm, raw, &raw) < 0) return -1;
        double n;
        if (lib_length(vm, raw, &n) < 0) return -1;
        jsv r = JS_A(vm, JS_ATOM_EMPTY);
        for (double i = 0; i < n; i++) {
            jsv seg;
            if (lib_get_index(vm, raw, i, &seg) < 0 || js_to_string(vm, seg, &seg) < 0) return -1;
            r = js_str_concat(vm, r, seg);
            if (r == JSV_UNDEF) return lib_oom(vm);
            if (i + 1 < n && i + 1 < argc) {
                jsv sv;
                if (js_to_string(vm, argv[(uint32_t) i + 1], &sv) < 0) return -1;
                r = js_str_concat(vm, r, sv);
                if (r == JSV_UNDEF) return lib_oom(vm);
            }
        }
        *out = r;
        return 0;
    }
    case S_AT: case S_CHAR_AT: case S_CHAR_CODE_AT: case S_CODE_POINT_AT: {
        double k;
        if (js_to_integer(vm, a0, &k) < 0) return -1;
        if (id == S_AT && k < 0) k += len;
        if (k < 0 || k >= len) {
            if (id == S_CHAR_AT) *out = JS_A(vm, JS_ATOM_EMPTY);
            else if (id == S_CHAR_CODE_AT) *out = JSV_NAN;
            return 0;
        }
        uint32_t i = (uint32_t) k;
        uint32_t c = sp(s)->u[i];
        if (id == S_CHAR_CODE_AT) {
            *out = jsv_from_num(c);
            return 0;
        }
        if (id == S_CODE_POINT_AT) {
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && sp(s)->u[i + 1] >= 0xDC00 && sp(s)->u[i + 1] < 0xE000)
                c = 0x10000 + ((c - 0xD800) << 10) + (sp(s)->u[i + 1] - 0xDC00);
            *out = jsv_from_num(c);
            return 0;
        }
        return sub(vm, s, i, i + 1, out);
    }
    case S_CONCAT: {
        jsv r = s;
        for (uint32_t i = 0; i < argc; i++) {
            jsv t;
            if (js_to_string(vm, argv[i], &t) < 0) return -1;
            r = js_str_concat(vm, r, t);
            if (r == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
        }
        *out = r;
        return 0;
    }
    case S_ENDS_WITH: case S_INCLUDES: case S_STARTS_WITH: {
        if (jsv_is_obj(a0)) {
            jsv m;
            if (js_get(vm, a0, vm->sym[JS_SYM_MATCH], a0, &m) < 0) return -1;
            bool re = m != JSV_UNDEF ? js_to_bool(m) : OBJ(a0)->h.cls == JS_CLASS_REGEXP;
            if (re) return lib_type_error(vm, "First argument must not be a regular expression");
        }
        jsv t;
        if (js_to_string(vm, a0, &t) < 0) return -1;
        double pos;
        uint32_t tl = sp(t)->len;
        if (id == S_ENDS_WITH) {
            double e = len;
            if (a1 != JSV_UNDEF && clamp_pos(vm, a1, len, &e) < 0) return -1;
            if (e < tl) {
                *out = JSV_FALSE;
                return 0;
            }
            pos = e - tl;
        } else if (clamp_pos(vm, a1, len, &pos) < 0) {
            return -1;
        }
        if (id == S_INCLUDES) {
            *out = jsv_bool(find(sp(s), sp(t), (int64_t) pos) >= 0);
            return 0;
        }
        if (pos + tl > len) {
            *out = JSV_FALSE;
            return 0;
        }
        bool eq = true;
        for (uint32_t j = 0; j < tl && eq; j++) eq = sp(s)->u[(uint32_t) pos + j] == sp(t)->u[j];
        *out = jsv_bool(eq);
        return 0;
    }
    case S_INDEX_OF: {
        jsv t;
        double pos;
        if (js_to_string(vm, a0, &t) < 0 || clamp_pos(vm, a1, len, &pos) < 0) return -1;
        *out = jsv_from_num((double) find(sp(s), sp(t), (int64_t) pos));
        return 0;
    }
    case S_LAST_INDEX_OF: {
        jsv t;
        double n;
        if (js_to_string(vm, a0, &t) < 0 || js_to_number(vm, a1, &n) < 0) return -1;
        double pos = n != n ? 1.0 / 0.0 : js_trunc(n);
        if (pos < 0) pos = 0;
        if (pos > len) pos = len;
        *out = jsv_from_num((double) rfind(sp(s), sp(t), (int64_t) pos));
        return 0;
    }
    case S_PAD_END: case S_PAD_START: {
        double max;
        if (js_to_length(vm, a0, &max) < 0) return -1;
        if (max <= len) {
            *out = s;
            return 0;
        }
        jsv filler = lib_str(vm, " ");
        if (a1 != JSV_UNDEF && js_to_string(vm, a1, &filler) < 0) return -1;
        if (filler == JSV_UNDEF) return lib_oom(vm);
        uint32_t fl = sp(filler)->len;
        if (fl == 0) {
            *out = s;
            return 0;
        }
        if (max > (1u << 30)) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
        js_string* r = js_str_new(vm, (uint32_t) max);
        if (!r) return lib_oom(vm);
        uint32_t fill = (uint32_t) max - (uint32_t) len;
        js_string* src = sp(s);
        js_string* fs = sp(filler);
        uint32_t off = id == S_PAD_START ? 0 : (uint32_t) len;
        for (uint32_t i = 0; i < fill; i++) r->u[off + i] = fs->u[i % fl];
        uint32_t so = id == S_PAD_START ? fill : 0;
        for (uint32_t i = 0; i < len; i++) r->u[so + i] = src->u[i];
        *out = mk_str(r);
        return 0;
    }
    case S_REPEAT: {
        double n;
        if (js_to_integer(vm, a0, &n) < 0) return -1;
        if (n < 0 || n == 1.0 / 0.0) return js_throw_error(vm, JS_ERR_RANGE, "Invalid count value");
        if (len == 0 || n == 0) {
            *out = JS_A(vm, JS_ATOM_EMPTY);
            return 0;
        }
        if (n * len > (1u << 30)) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
        uint32_t total = (uint32_t) (n * len);
        js_string* r = js_str_new(vm, total);
        if (!r) return lib_oom(vm);
        js_string* src = sp(s);
        for (uint32_t i = 0; i < total; i++) r->u[i] = src->u[i % (uint32_t) len];
        *out = mk_str(r);
        return 0;
    }
    case S_SLICE: {
        double a, b;
        if (rel_pos(vm, a0, len, 0, &a) < 0 || rel_pos(vm, a1, len, len, &b) < 0) return -1;
        return sub(vm, s, a, b > a ? b : a, out);
    }
    case S_SUBSTRING: {
        double a, b = len;
        if (clamp_pos(vm, a0, len, &a) < 0) return -1;
        if (a1 != JSV_UNDEF && clamp_pos(vm, a1, len, &b) < 0) return -1;
        return a < b ? sub(vm, s, a, b, out) : sub(vm, s, b, a, out);
    }
    case S_SUBSTR: {
        double a, l = len;
        if (rel_pos(vm, a0, len, 0, &a) < 0) return -1;
        if (a1 != JSV_UNDEF && js_to_integer(vm, a1, &l) < 0) return -1;
        double e = a + (l < 0 ? 0 : l);
        if (e > len) e = len;
        return sub(vm, s, a, e > a ? e : a, out);
    }
    case S_TO_LOWER: case S_TO_UPPER: return change_case(vm, s, id == S_TO_UPPER, out);
    case S_TRIM: return trim(vm, s, true, true, out);
    case S_TRIM_START: return trim(vm, s, true, false, out);
    case S_TRIM_END: return trim(vm, s, false, true, out);
    case S_SPLIT: {
        if (jsv_is_nullish(this_val)) return lib_type_error(vm, "String.prototype.split called on null or undefined");
        jsv m;
        if (delegate(vm, a0, JS_SYM_SPLIT, &m) < 0) return -1;
        if (m != JSV_UNDEF) {
            jsv args[2] = {this_val, a1};
            return js_call(vm, m, a0, 2, args, out);
        }
        if (js_to_string(vm, this_val, &s) < 0) return -1;
        double lim = 4294967295.0;
        if (a1 != JSV_UNDEF) {
            uint32_t l;
            if (js_to_uint32(vm, a1, &l) < 0) return -1;
            lim = l;
        }
        jsv sep;
        if (js_to_string(vm, a0, &sep) < 0) return -1;
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) return lib_oom(vm);
        *out = a;
        if (lim == 0) return 0;
        if (a0 == JSV_UNDEF) return js_array_push(vm, OBJ(a), s) ? 0 : lib_oom(vm);
        uint32_t sl = sp(s)->len, tl = sp(sep)->len;
        if (sl == 0) {
            if (tl == 0) return 0;
            return js_array_push(vm, OBJ(a), s) ? 0 : lib_oom(vm);
        }
        if (tl == 0) {
            for (uint32_t i = 0; i < sl && OBJ(a)->length < lim; i++) {
                jsv c = js_str_sub(vm, s, i, i + 1);
                if (c == JSV_UNDEF || !js_array_push(vm, OBJ(a), c)) return lib_oom(vm);
            }
            return 0;
        }
        int64_t p = 0, q;
        while ((q = find(sp(s), sp(sep), p)) >= 0) {
            jsv c = js_str_sub(vm, s, (uint32_t) p, (uint32_t) q);
            if (c == JSV_UNDEF || !js_array_push(vm, OBJ(a), c)) return lib_oom(vm);
            if (OBJ(a)->length >= lim) return 0;
            p = q + tl;
        }
        jsv c = js_str_sub(vm, s, (uint32_t) p, sl);
        if (c == JSV_UNDEF || !js_array_push(vm, OBJ(a), c)) return lib_oom(vm);
        return 0;
    }
    case S_REPLACE: case S_REPLACE_ALL: {
        if (jsv_is_nullish(this_val)) return lib_type_error(vm, "String.prototype.replace called on null or undefined");
        bool isre = false;
        if (id == S_REPLACE_ALL && jsv_is_obj(a0)) {  // IsRegExp
            jsv m;
            if (js_get(vm, a0, vm->sym[JS_SYM_MATCH], a0, &m) < 0) return -1;
            isre = m != JSV_UNDEF ? js_to_bool(m) : OBJ(a0)->h.cls == JS_CLASS_REGEXP;
        }
        if (isre) {
            jsv fl;
            if (js_get(vm, a0, JS_A(vm, JS_ATOM_FLAGS), a0, &fl) < 0) return -1;
            if (jsv_is_nullish(fl)) return lib_type_error(vm, "flags is null or undefined");
            if (js_to_string(vm, fl, &fl) < 0) return -1;
            bool g = false;
            for (uint32_t i = 0; i < sp(fl)->len; i++) g = g || sp(fl)->u[i] == 'g';
            if (!g) return lib_type_error(vm, "replaceAll must be called with a global RegExp");
        }
        jsv m;
        if (delegate(vm, a0, JS_SYM_REPLACE, &m) < 0) return -1;
        if (m != JSV_UNDEF) {
            jsv args[2] = {this_val, a1};
            return js_call(vm, m, a0, 2, args, out);
        }
        jsv t;
        if (js_to_string(vm, this_val, &s) < 0 || js_to_string(vm, a0, &t) < 0) return -1;
        return replace_string(vm, s, t, a1, id == S_REPLACE_ALL, out);
    }
    case S_LOCALE_COMPARE: {
        // code unit order of the NFD forms: canonically equivalent strings are equal
        jsv t;
        if (js_to_string(vm, a0, &t) < 0 || normalize(vm, s, false, false, &s) < 0 || normalize(vm, t, false, false, &t) < 0)
            return -1;
        int c = js_str_cmp(s, t);
        *out = jsv_from_num(c < 0 ? -1 : c > 0 ? 1 : 0);
        return 0;
    }
    case S_NORMALIZE: {
        int nf = 0;  // NFC, NFD, NFKC, NFKD
        if (a0 != JSV_UNDEF) {
            jsv name;
            if (js_to_string(vm, a0, &name) < 0) return -1;
            static const char forms[] = "NFC\0NFD\0NFKC\0NFKD";
            bool ok = false;
            int form_i = 0;
            const char* fp = forms;
            for (int i = 0; i < 4 && !ok; i++) {
                uint32_t n = 0;
                while (fp[n]) n++;
                if (sp(name)->len == n) {
                    ok = true;
                    for (uint32_t j = 0; j < n; j++) ok = ok && sp(name)->u[j] == (uint8_t) fp[j];
                    if (ok) form_i = i;
                }
                fp += n + 1;
            }
            if (!ok) return js_throw_error(vm, JS_ERR_RANGE, "The normalization form should be one of NFC, NFD, NFKC, NFKD");
            nf = form_i;
        }
        return normalize(vm, s, nf >= 2, !(nf & 1), out);
    }
    case S_TO_STRING: case S_VALUE_OF: return this_string_value(vm, this_val, out);
    case S_ITERATOR: {
        // slots[0]: %StringIteratorPrototype%
        js_for_in* it = (js_for_in*) js_obj_new(vm, (js_object*) jsv_ptr(f->slots[0]), JS_CLASS_STRING_ITERATOR,
                                                sizeof(js_for_in));
        if (!it) return lib_oom(vm);
        it->obj = s;
        it->keys = it->visited = JSV_UNDEF;
        *out = mk_obj(it);
        return 0;
    }
    case S_IS_WELL_FORMED: case S_TO_WELL_FORMED: {
        js_string* t = sp(s);
        bool ok = true;
        jsv r = s;
        js_string* w = 0;
        for (uint32_t i = 0; i < t->len; i++) {
            uint32_t c = t->u[i];
            bool lone = false;
            if (c >= 0xD800 && c < 0xDC00) {
                if (i + 1 < t->len && t->u[i + 1] >= 0xDC00 && t->u[i + 1] < 0xE000) i++;
                else lone = true;
            } else if (c >= 0xDC00 && c < 0xE000) {
                lone = true;
            }
            if (lone) {
                ok = false;
                if (id == S_IS_WELL_FORMED) break;
                if (!w) {
                    w = js_str_new(vm, t->len);
                    if (!w) return lib_oom(vm);
                    t = sp(s);
                    for (uint32_t j = 0; j < t->len; j++) w->u[j] = t->u[j];
                    r = mk_str(w);
                }
                w->u[i] = 0xFFFD;
            }
        }
        *out = id == S_IS_WELL_FORMED ? jsv_bool(ok) : r;
        return 0;
    }
    case S_ITER_NEXT: {
        if (!jsv_is_obj(this_val) || OBJ(this_val)->h.cls != JS_CLASS_STRING_ITERATOR)
            return lib_type_error(vm, "next called on incompatible receiver");
        js_for_in* it = (js_for_in*) OBJ(this_val);
        if (it->obj == JSV_UNDEF || it->pos >= sp(it->obj)->len) {
            it->obj = JSV_UNDEF;
            return string_iter_result(vm, JSV_UNDEF, true, out);
        }
        js_string* t = sp(it->obj);
        uint32_t i = it->pos, e = i + 1;
        if (t->u[i] >= 0xD800 && t->u[i] < 0xDC00 && e < t->len && t->u[e] >= 0xDC00 && t->u[e] < 0xE000) e++;
        it->pos = e;
        jsv c = js_str_sub(vm, it->obj, i, e);
        if (c == JSV_UNDEF) return lib_oom(vm);
        return string_iter_result(vm, c, false, out);
    }
    }
    return lib_type_error(vm, "unknown string function");
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

bool js_lib_string_init(js_vm* vm) {
    js_wrapper* p = (js_wrapper*) js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_STRING, sizeof(js_wrapper));
    if (!p) return false;
    p->value = JS_A(vm, JS_ATOM_EMPTY);
    vm->proto[JS_PROTO_STRING] = &p->o;
    js_object* sp_ = &p->o;
    js_object* c = lib_ctor(vm, "String", S_STRING, 1, JS_PROTO_STRING);
    if (!c) return false;
    FN(c, "fromCharCode", S_FROM_CHAR_CODE, 1);
    FN(c, "fromCodePoint", S_FROM_CODE_POINT, 1);
    FN(c, "raw", S_RAW, 1);
    FN(sp_, "at", S_AT, 1);
    FN(sp_, "charAt", S_CHAR_AT, 1);
    FN(sp_, "charCodeAt", S_CHAR_CODE_AT, 1);
    FN(sp_, "codePointAt", S_CODE_POINT_AT, 1);
    FN(sp_, "concat", S_CONCAT, 1);
    FN(sp_, "endsWith", S_ENDS_WITH, 1);
    FN(sp_, "includes", S_INCLUDES, 1);
    FN(sp_, "indexOf", S_INDEX_OF, 1);
    FN(sp_, "lastIndexOf", S_LAST_INDEX_OF, 1);
    FN(sp_, "padEnd", S_PAD_END, 1);
    FN(sp_, "padStart", S_PAD_START, 1);
    FN(sp_, "repeat", S_REPEAT, 1);
    FN(sp_, "slice", S_SLICE, 2);
    FN(sp_, "startsWith", S_STARTS_WITH, 1);
    FN(sp_, "substring", S_SUBSTRING, 2);
    FN(sp_, "substr", S_SUBSTR, 2);
    FN(sp_, "toLowerCase", S_TO_LOWER, 0);
    FN(sp_, "toUpperCase", S_TO_UPPER, 0);
    FN(sp_, "toLocaleLowerCase", S_TO_LOWER, 0);
    FN(sp_, "toLocaleUpperCase", S_TO_UPPER, 0);
    FN(sp_, "trim", S_TRIM, 0);
    FN(sp_, "split", S_SPLIT, 2);
    FN(sp_, "replace", S_REPLACE, 2);
    FN(sp_, "replaceAll", S_REPLACE_ALL, 2);
    FN(sp_, "localeCompare", S_LOCALE_COMPARE, 1);
    FN(sp_, "normalize", S_NORMALIZE, 0);
    FN(sp_, "toString", S_TO_STRING, 0);
    FN(sp_, "valueOf", S_VALUE_OF, 0);
    FN(sp_, "isWellFormed", S_IS_WELL_FORMED, 0);
    FN(sp_, "toWellFormed", S_TO_WELL_FORMED, 0);
    FN(vm->global, "encodeURI", S_ENCODE_URI, 1);
    FN(vm->global, "encodeURIComponent", S_ENCODE_URI_COMPONENT, 1);
    FN(vm->global, "decodeURI", S_DECODE_URI, 1);
    FN(vm->global, "decodeURIComponent", S_DECODE_URI_COMPONENT, 1);
    FN(vm->global, "escape", S_ESCAPE, 1);
    FN(vm->global, "unescape", S_UNESCAPE, 1);
    for (uint32_t k = 0; k < 13; k++) {
        const char *tag, *attr;
        const char* name = html_entry(k, &tag, &attr);
        FN(sp_, name, S_HTML + k, *attr ? 1 : 0);
    }
    jsv ts = lib_fn(vm, sp_, "trimStart", S_TRIM_START, 0);
    jsv te = lib_fn(vm, sp_, "trimEnd", S_TRIM_END, 0);
    if (ts == JSV_UNDEF || te == JSV_UNDEF || !lib_val(vm, sp_, "trimLeft", ts, JS_P_WRITABLE | JS_P_CONFIGURABLE) ||
        !lib_val(vm, sp_, "trimRight", te, JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return false;
    // %StringIteratorPrototype%: kept in the iterator function's slot
    js_object* sip = js_obj_new(vm, vm->proto[JS_PROTO_ITERATOR], JS_CLASS_OBJECT, sizeof(js_object));
    if (!sip) return false;
    FN(sip, "next", S_ITER_NEXT, 0);
    jsv tag = lib_str(vm, "String Iterator");
    if (tag == JSV_UNDEF || !js_define_value(vm, sip, vm->sym[JS_SYM_TO_STRING_TAG], tag, JS_P_CONFIGURABLE)) return false;
    jsv it = lib_fn_key(vm, sp_, vm->sym[JS_SYM_ITERATOR], "[Symbol.iterator]", S_ITERATOR, 0, JS_P_WRITABLE | JS_P_CONFIGURABLE);
    if (it == JSV_UNDEF) return false;
    ((js_native*) OBJ(it))->slots[0] = mk_obj(sip);
    return true;
}
