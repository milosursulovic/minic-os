// RegExp (ECMA-262 22.2.4 - 22.2.9 and Annex B's compile) over js_re.c's
// matcher, String.prototype.match / matchAll / search, and GetSubstitution,
// which String.prototype.replace shares.

#include "js_lib.h"

enum {
    R_CTOR = NF_REGEXP, R_EXEC, R_TEST, R_TO_STRING, R_COMPILE, R_FLAGS, R_SOURCE,
    R_FLAG_GETTER,  // magic: the flag's bit
    R_MATCH, R_MATCH_ALL, R_REPLACE, R_SEARCH, R_SPLIT, R_SPECIES, R_ESCAPE,
    R_STR_ITER_NEXT,
    R_S_MATCH, R_S_MATCH_ALL, R_S_SEARCH,
};

static inline js_string* sp(jsv v) {
    return (js_string*) jsv_ptr(v);
}

static inline jsv mk_str(js_string* s) {
    return JSV_MK(JSV_TAG_STR, (uintptr_t) s);
}

static bool is_re(jsv v) {
    return jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_REGEXP;
}

static uint32_t re_bits(jsv r) {
    const uint32_t* p = (const uint32_t*) ((js_regexp_obj*) OBJ(r))->prog;
    return p ? p[0] & 0xFF : 0;
}

// ---- UTF-16 builder on the JS heap ----
typedef struct {
    uint16_t* p;
    uint32_t n, cap;
    bool fail;
} ubuf;

static void ub_put(js_vm* vm, ubuf* b, uint16_t c) {
    if (b->fail) return;
    if (b->n == b->cap) {
        uint32_t cap = b->cap ? b->cap * 2 : 64;
        if (cap > (1u << 30)) {
            b->fail = true;
            return;
        }
        uint16_t* p = (uint16_t*) js_buf_realloc(vm, b->p, (uint64_t) cap * 2);
        if (!p) {
            b->fail = true;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    b->p[b->n++] = c;
}

static void ub_range(js_vm* vm, ubuf* b, jsv s, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to; i++) ub_put(vm, b, sp(s)->u[i]);
}

static int ub_done(js_vm* vm, ubuf* b, jsv* out) {
    jsv r = b->fail ? JSV_UNDEF : js_str_from_u16(vm, b->p, b->n);
    js_buf_free(vm, b->p);
    b->p = 0;
    if (r == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
    *out = r;
    return 0;
}

// ---- GetSubstitution (22.1.3.19.1) ----
int lib_get_substitution(js_vm* vm, jsv matched, jsv str, uint32_t pos, jsv captures, jsv named, jsv tmpl, jsv* out) {
    ubuf b = {0};
    uint32_t mlen = sp(matched)->len, slen = sp(str)->len;
    uint32_t ncap = captures == JSV_UNDEF ? 0 : OBJ(captures)->elen;
    uint32_t tl = sp(tmpl)->len;
    for (uint32_t i = 0; i < tl;) {
        uint16_t c = sp(tmpl)->u[i];
        if (c != '$' || i + 1 >= tl) {
            ub_put(vm, &b, c);
            i++;
            continue;
        }
        uint16_t d = sp(tmpl)->u[i + 1];
        if (d == '$') {
            ub_put(vm, &b, '$');
            i += 2;
        } else if (d == '`') {
            ub_range(vm, &b, str, 0, pos);
            i += 2;
        } else if (d == '&') {
            ub_range(vm, &b, matched, 0, mlen);
            i += 2;
        } else if (d == '\'') {
            uint32_t tail = pos + mlen;
            if (tail < slen) ub_range(vm, &b, str, tail, slen);
            i += 2;
        } else if (d >= '0' && d <= '9') {
            uint32_t digits = 1, index = d - '0';
            if (i + 2 < tl && sp(tmpl)->u[i + 2] >= '0' && sp(tmpl)->u[i + 2] <= '9') {
                uint32_t two = index * 10 + (sp(tmpl)->u[i + 2] - '0');
                if (two >= 1 && two <= ncap) {
                    digits = 2;
                    index = two;
                }
            }
            if (index >= 1 && index <= ncap) {
                jsv cap = OBJ(captures)->elems[index - 1];
                if (cap != JSV_UNDEF) ub_range(vm, &b, cap, 0, sp(cap)->len);
            } else {
                for (uint32_t k = 0; k <= digits; k++) ub_put(vm, &b, sp(tmpl)->u[i + k]);
            }
            i += 1 + digits;
        } else if (d == '<') {
            uint32_t gt = i + 2;
            while (gt < tl && sp(tmpl)->u[gt] != '>') gt++;
            if (gt >= tl || named == JSV_UNDEF) {
                ub_put(vm, &b, '$');
                ub_put(vm, &b, '<');
                i += 2;
                continue;
            }
            jsv name = js_str_sub(vm, tmpl, i + 2, gt), key, cap;
            if (name == JSV_UNDEF) {
                js_buf_free(vm, b.p);
                return lib_oom(vm);
            }
            if (js_to_key(vm, name, &key) < 0 || js_get(vm, named, key, named, &cap) < 0 ||
                (cap != JSV_UNDEF && js_to_string(vm, cap, &cap) < 0)) {
                js_buf_free(vm, b.p);
                return -1;
            }
            if (cap != JSV_UNDEF) ub_range(vm, &b, cap, 0, sp(cap)->len);
            i = gt + 1;
        } else {
            ub_put(vm, &b, '$');
            i++;
        }
    }
    return ub_done(vm, &b, out);
}

// ---- creation ----

// RegExpInitialize: pattern and flags (undefined: empty) into a fresh object.
static int re_initialize(js_vm* vm, js_object* o, jsv pattern, jsv flags) {
    jsv p = JS_A(vm, JS_ATOM_EMPTY), f = JS_A(vm, JS_ATOM_EMPTY);
    if (pattern != JSV_UNDEF && js_to_string(vm, pattern, &p) < 0) return -1;
    if (flags != JSV_UNDEF && js_to_string(vm, flags, &f) < 0) return -1;
    const char* err = js_regexp_check(sp(p)->u, sp(p)->len, sp(f)->u, sp(f)->len);
    if (err) return js_throw_error(vm, JS_ERR_SYNTAX, err);
    uint32_t* prog = js_re_compile(vm, sp(p)->u, sp(p)->len, js_re_flags(sp(f)->u, sp(f)->len), &err);
    if (!prog) return js_throw_error(vm, JS_ERR_SYNTAX, err);
    js_regexp_obj* r = (js_regexp_obj*) o;
    if (r->prog) js_buf_free(vm, r->prog);
    r->prog = prog;
    r->source = p;
    r->flags = f;
    return js_set(vm, mk_obj(o), JS_A(vm, JS_ATOM_LAST_INDEX), jsv_from_num(0), mk_obj(o), true) < 0 ? -1 : 0;
}

static int re_alloc(js_vm* vm, js_object* proto, js_object** out) {
    js_regexp_obj* r = (js_regexp_obj*) js_obj_new(vm, proto, JS_CLASS_REGEXP, sizeof(js_regexp_obj));
    if (!r) return lib_oom(vm);
    r->source = r->flags = JS_A(vm, JS_ATOM_EMPTY);
    if (!js_define_value(vm, &r->o, JS_A(vm, JS_ATOM_LAST_INDEX), jsv_from_num(0), JS_P_WRITABLE)) return lib_oom(vm);
    *out = &r->o;
    return 0;
}

int js_regexp_new(js_vm* vm, jsv pattern, jsv flags, jsv* out) {
    js_object* o;
    if (re_alloc(vm, vm->proto[JS_PROTO_REGEXP], &o) < 0 || re_initialize(vm, o, pattern, flags) < 0) return -1;
    *out = mk_obj(o);
    return 0;
}

static int is_regexp(js_vm* vm, jsv v, bool* out) {
    *out = false;
    if (!jsv_is_obj(v)) return 0;
    jsv m;
    if (js_get(vm, v, vm->sym[JS_SYM_MATCH], v, &m) < 0) return -1;
    *out = m != JSV_UNDEF ? js_to_bool(m) : is_re(v);
    return 0;
}

static int species_constructor(js_vm* vm, jsv o, jsv def, jsv* out) {
    jsv c;
    if (js_get(vm, o, JS_A(vm, JS_ATOM_CONSTRUCTOR), o, &c) < 0) return -1;
    if (c == JSV_UNDEF) {
        *out = def;
        return 0;
    }
    if (!jsv_is_obj(c)) return lib_type_error(vm, "constructor is not an object");
    jsv s;
    if (js_get(vm, c, vm->sym[JS_SYM_SPECIES], c, &s) < 0) return -1;
    if (jsv_is_nullish(s)) {
        *out = def;
        return 0;
    }
    if (!js_is_constructor(s)) return lib_type_error(vm, "object.constructor[Symbol.species] is not a constructor");
    *out = s;
    return 0;
}

// ---- exec ----

static int get_last_index(js_vm* vm, jsv r, double* out) {
    jsv li;
    if (js_get(vm, r, JS_A(vm, JS_ATOM_LAST_INDEX), r, &li) < 0) return -1;
    return js_to_length(vm, li, out);
}

static int set_last_index(js_vm* vm, jsv r, double v) {
    return js_set(vm, r, JS_A(vm, JS_ATOM_LAST_INDEX), jsv_from_num(v), r, true) < 0 ? -1 : 0;
}

static uint32_t advance(jsv s, uint32_t i, bool unicode) {
    js_string* t = sp(s);
    if (unicode && i + 1 < t->len && t->u[i] >= 0xD800 && t->u[i] <= 0xDBFF && t->u[i + 1] >= 0xDC00 && t->u[i + 1] <= 0xDFFF)
        return i + 2;
    return i + 1;
}

static jsv name_string(js_vm* vm, const uint32_t* cps, uint32_t n) {
    uint16_t buf[256];
    uint32_t k = 0;
    for (uint32_t i = 0; i < n && k + 2 <= 256; i++) {
        uint32_t c = cps[i];
        if (c >= 0x10000) {
            buf[k++] = (uint16_t) (0xD800 + ((c - 0x10000) >> 10));
            buf[k++] = (uint16_t) (0xDC00 + (c & 0x3FF));
        } else {
            buf[k++] = (uint16_t) c;
        }
    }
    return js_str_from_u16(vm, buf, k);
}

// RegExpBuiltinExec (22.2.7.2)
static int builtin_exec(js_vm* vm, jsv r, jsv s, jsv* out) {
    double li;
    if (get_last_index(vm, r, &li) < 0) return -1;
    uint32_t bits = re_bits(r);
    bool global = bits & JS_RE_G, sticky = bits & JS_RE_Y, indices = bits & JS_RE_D;
    if (!global && !sticky) li = 0;
    uint32_t len = sp(s)->len;
    if (li > len) {
        if ((global || sticky) && set_last_index(vm, r, 0) < 0) return -1;
        *out = JSV_NULL;
        return 0;
    }
    const uint32_t* prog = (const uint32_t*) ((js_regexp_obj*) OBJ(r))->prog;
    uint32_t ncaps = js_re_ncaps(prog);
    int32_t stack_caps[32];
    int32_t* caps = ncaps * 2 <= 32 ? stack_caps : (int32_t*) js_buf_alloc(vm, (uint64_t) ncaps * 8);
    if (!caps) return lib_oom(vm);
    int m = js_re_exec(vm, prog, sp(s)->u, len, (uint32_t) li, sticky, caps);
    int rc = 0;
    if (m <= 0) {
        if (m == 0) {
            if ((global || sticky) && set_last_index(vm, r, 0) < 0) rc = -1;
            *out = JSV_NULL;
        } else {
            rc = -1;
        }
        goto done;
    }
    if ((global || sticky) && set_last_index(vm, r, caps[1]) < 0) {
        rc = -1;
        goto done;
    }
    {
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) {
            rc = lib_oom(vm);
            goto done;
        }
        jsv groups = JSV_UNDEF, ig = JSV_UNDEF;
        bool named = js_re_has_names(prog);
        if (named) {
            js_object* g = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
            if (!g) {
                rc = lib_oom(vm);
                goto done;
            }
            groups = mk_obj(g);
        }
        jsv ind = JSV_UNDEF;
        if (indices) {
            ind = js_array_new(vm, 0);
            if (named) {
                js_object* g = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
                if (!g) {
                    rc = lib_oom(vm);
                    goto done;
                }
                ig = mk_obj(g);
            }
        }
        for (uint32_t i = 0; i < ncaps; i++) {
            jsv v = JSV_UNDEF, pair = JSV_UNDEF;
            if (caps[2 * i] >= 0 && caps[2 * i + 1] >= 0) {
                v = js_str_sub(vm, s, (uint32_t) caps[2 * i], (uint32_t) caps[2 * i + 1]);
                if (v == JSV_UNDEF) {
                    rc = lib_oom(vm);
                    goto done;
                }
                if (indices) {
                    jsv pv[2] = {jsv_from_num(caps[2 * i]), jsv_from_num(caps[2 * i + 1])};
                    pair = lib_array_from_list(vm, pv, 2);
                }
            }
            if (!js_array_push(vm, OBJ(a), v) || (indices && !js_array_push(vm, OBJ(ind), pair))) {
                rc = lib_oom(vm);
                goto done;
            }
            uint32_t nl;
            const uint32_t* nm = i ? js_re_group_name(prog, i, &nl) : 0;
            if (nm) {
                jsv key = name_string(vm, nm, nl), k2;
                if (key == JSV_UNDEF || js_to_key(vm, key, &k2) < 0) {
                    rc = -1;
                    goto done;
                }
                // duplicate names: the one that matched wins (created at its first appearance)
                js_desc d;
                int had = js_get_own(vm, OBJ(groups), k2, &d);
                if (had < 0) {
                    rc = -1;
                    goto done;
                }
                if (!had || v != JSV_UNDEF) {
                    if (!js_define_value(vm, OBJ(groups), k2, v, JS_P_DEFAULT) ||
                        (indices && !js_define_value(vm, OBJ(ig), k2, pair, JS_P_DEFAULT))) {
                        rc = lib_oom(vm);
                        goto done;
                    }
                }
            }
        }
        if (!js_define_value(vm, OBJ(a), JS_A(vm, JS_ATOM_INDEX), jsv_from_num(caps[0]), JS_P_DEFAULT) ||
            !js_define_value(vm, OBJ(a), JS_A(vm, JS_ATOM_INPUT), s, JS_P_DEFAULT) ||
            !js_define_value(vm, OBJ(a), JS_A(vm, JS_ATOM_GROUPS), groups, JS_P_DEFAULT)) {
            rc = lib_oom(vm);
            goto done;
        }
        if (indices) {
            if (!js_define_value(vm, OBJ(ind), JS_A(vm, JS_ATOM_GROUPS), ig, JS_P_DEFAULT) ||
                !js_define_value(vm, OBJ(a), lib_atom(vm, "indices"), ind, JS_P_DEFAULT)) {
                rc = lib_oom(vm);
                goto done;
            }
        }
        *out = a;
    }
done:
    if (caps != stack_caps) js_buf_free(vm, caps);
    return rc;
}

// RegExpExec (22.2.7.1)
static int re_exec(js_vm* vm, jsv r, jsv s, jsv* out) {
    jsv exec;
    if (js_get(vm, r, lib_atom(vm, "exec"), r, &exec) < 0) return -1;
    if (js_is_callable(exec)) {
        if (js_call(vm, exec, r, 1, &s, out) < 0) return -1;
        if (!jsv_is_obj(*out) && *out != JSV_NULL) return lib_type_error(vm, "exec result must be an object or null");
        return 0;
    }
    if (!is_re(r)) return lib_type_error(vm, "RegExp exec method called on incompatible receiver");
    return builtin_exec(vm, r, s, out);
}

static int flags_string(js_vm* vm, jsv r, jsv* out) {
    jsv f;
    if (js_get(vm, r, JS_A(vm, JS_ATOM_FLAGS), r, &f) < 0) return -1;
    return js_to_string(vm, f, out);
}

static bool has_flag(jsv f, uint16_t c) {
    for (uint32_t i = 0; i < sp(f)->len; i++)
        if (sp(f)->u[i] == c) return true;
    return false;
}

static int match_string(js_vm* vm, jsv result, jsv* out) {
    jsv v;
    if (js_get(vm, result, jsv_from_num(0), result, &v) < 0) return -1;
    return js_to_string(vm, v, out);
}

// lastIndex = AdvanceStringIndex(S, ToLength(lastIndex)) after an empty match
static int bump(js_vm* vm, jsv r, jsv s, bool unicode) {
    double li;
    if (get_last_index(vm, r, &li) < 0) return -1;
    double n = li + 1;
    if (li < sp(s)->len) n = advance(s, (uint32_t) li, unicode);
    return set_last_index(vm, r, n);
}

// EscapeRegExpPattern for `source`
static int escape_source(js_vm* vm, jsv src, jsv* out) {
    js_string* t = sp(src);
    if (!t->len) {
        *out = lib_str(vm, "(?:)");
        return 0;
    }
    ubuf b = {0};
    bool in_class = false;
    for (uint32_t i = 0; i < sp(src)->len; i++) {
        uint16_t c = sp(src)->u[i];
        if (c == '\\' && i + 1 < sp(src)->len) {
            ub_put(vm, &b, c);
            uint16_t d = sp(src)->u[++i];
            if (d == '\n') ub_put(vm, &b, 'n');
            else if (d == '\r') ub_put(vm, &b, 'r');
            else if (d == 0x2028 || d == 0x2029) {
                ub_put(vm, &b, 'u');
                ub_put(vm, &b, '2');
                ub_put(vm, &b, '0');
                ub_put(vm, &b, '2');
                ub_put(vm, &b, d == 0x2028 ? '8' : '9');
            } else ub_put(vm, &b, d);
            continue;
        }
        if (c == '[') in_class = true;
        else if (c == ']') in_class = false;
        if (c == '/' && !in_class) {
            ub_put(vm, &b, '\\');
            ub_put(vm, &b, '/');
        } else if (c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029) {
            ub_put(vm, &b, '\\');
            if (c == '\n') ub_put(vm, &b, 'n');
            else if (c == '\r') ub_put(vm, &b, 'r');
            else {
                ub_put(vm, &b, 'u');
                ub_put(vm, &b, '2');
                ub_put(vm, &b, '0');
                ub_put(vm, &b, '2');
                ub_put(vm, &b, c == 0x2028 ? '8' : '9');
            }
        } else {
            ub_put(vm, &b, c);
        }
    }
    return ub_done(vm, &b, out);
}

static int iter_result(js_vm* vm, jsv v, bool done, jsv* out) {
    jsv r = js_obj_plain(vm);
    if (r == JSV_UNDEF || !js_define_value(vm, OBJ(r), JS_A(vm, JS_ATOM_VALUE), v, JS_P_DEFAULT) ||
        !js_define_value(vm, OBJ(r), JS_A(vm, JS_ATOM_DONE), jsv_bool(done), JS_P_DEFAULT))
        return lib_oom(vm);
    *out = r;
    return 0;
}

static const char hexd[] = "0123456789abcdef";

static int re_escape(js_vm* vm, jsv s, jsv* out) {
    ubuf b = {0};
    js_string* t = sp(s);
    for (uint32_t i = 0; i < t->len; i++) {
        t = sp(s);
        uint32_t c = t->u[i];
        bool pair = c >= 0xD800 && c <= 0xDBFF && i + 1 < t->len && t->u[i + 1] >= 0xDC00 && t->u[i + 1] <= 0xDFFF;
        if (i == 0 && ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z'))) {
            ub_put(vm, &b, '\\');
            ub_put(vm, &b, 'x');
            ub_put(vm, &b, (uint16_t) hexd[c >> 4]);
            ub_put(vm, &b, (uint16_t) hexd[c & 15]);
            continue;
        }
        if (pair) {
            ub_put(vm, &b, (uint16_t) c);
            ub_put(vm, &b, t->u[++i]);
            continue;
        }
        switch (c) {
        case '^': case '$': case '\\': case '.': case '*': case '+': case '?': case '(': case ')':
        case '[': case ']': case '{': case '}': case '|': case '/':
            ub_put(vm, &b, '\\');
            ub_put(vm, &b, (uint16_t) c);
            continue;
        case 9: case 10: case 11: case 12: case 13:
            ub_put(vm, &b, '\\');
            ub_put(vm, &b, (uint16_t) "tnvfr"[c - 9]);
            continue;
        }
        bool esc = false;
        for (const char* q = ",-=<>#&!%:;@~'`\""; *q; q++)
            if (c == (uint8_t) *q) esc = true;
        if (js_is_space(c) || c == 10 || c == 13 || c == 0x2028 || c == 0x2029 || (c >= 0xD800 && c <= 0xDFFF)) esc = true;
        if (!esc) {
            ub_put(vm, &b, (uint16_t) c);
        } else if (c <= 0xFF) {
            ub_put(vm, &b, '\\');
            ub_put(vm, &b, 'x');
            ub_put(vm, &b, (uint16_t) hexd[c >> 4]);
            ub_put(vm, &b, (uint16_t) hexd[c & 15]);
        } else {
            ub_put(vm, &b, '\\');
            ub_put(vm, &b, 'u');
            for (int k = 12; k >= 0; k -= 4) ub_put(vm, &b, (uint16_t) hexd[(c >> k) & 15]);
        }
    }
    return ub_done(vm, &b, out);
}

// String.prototype.match / matchAll / search
static int string_method(js_vm* vm, int id, jsv this_val, jsv regexp, jsv* out) {
    if (jsv_is_nullish(this_val)) return lib_type_error(vm, "String.prototype method called on null or undefined");
    int sym = id == R_S_MATCH ? JS_SYM_MATCH : id == R_S_MATCH_ALL ? JS_SYM_MATCH_ALL : JS_SYM_SEARCH;
    if (!jsv_is_nullish(regexp)) {
        if (id == R_S_MATCH_ALL) {
            bool isre;
            if (is_regexp(vm, regexp, &isre) < 0) return -1;
            if (isre) {
                jsv f;
                if (js_get(vm, regexp, JS_A(vm, JS_ATOM_FLAGS), regexp, &f) < 0) return -1;
                if (jsv_is_nullish(f)) return lib_type_error(vm, "flags is null or undefined");
                if (js_to_string(vm, f, &f) < 0) return -1;
                if (!has_flag(f, 'g')) return lib_type_error(vm, "matchAll must be called with a global RegExp");
            }
        }
        jsv m = JSV_UNDEF, ro = regexp;
        if (!jsv_is_obj(ro) && js_to_object(vm, regexp, &ro) < 0) return -1;
        if (js_get(vm, ro, vm->sym[sym], regexp, &m) < 0) return -1;
        if (!jsv_is_nullish(m)) {
            if (!js_is_callable(m)) return lib_type_error(vm, "Symbol method is not a function");
            return js_call(vm, m, regexp, 1, &this_val, out);
        }
    }
    jsv s, rx;
    if (js_to_string(vm, this_val, &s) < 0) return -1;
    jsv fl = id == R_S_MATCH_ALL ? lib_str(vm, "g") : JSV_UNDEF;
    if (js_regexp_new(vm, regexp, fl, &rx) < 0) return -1;
    jsv m;
    if (js_get(vm, rx, vm->sym[sym], rx, &m) < 0) return -1;
    return js_call(vm, m, rx, 1, &s, out);
}

int js_lib_regexp_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    uint32_t id = f->id;
    switch (id) {
    case R_CTOR: {
        bool pre;
        if (is_regexp(vm, a0, &pre) < 0) return -1;
        jsv nt = new_target;
        if (nt == JSV_UNDEF) {
            nt = mk_obj(vm->ctor[JS_PROTO_REGEXP]);
            if (pre && a1 == JSV_UNDEF) {
                jsv c;
                if (js_get(vm, a0, JS_A(vm, JS_ATOM_CONSTRUCTOR), a0, &c) < 0) return -1;
                if (js_same_value(nt, c)) {
                    *out = a0;
                    return 0;
                }
            }
        }
        jsv p = a0, fl = a1;
        if (is_re(a0)) {
            p = ((js_regexp_obj*) OBJ(a0))->source;
            if (a1 == JSV_UNDEF) fl = ((js_regexp_obj*) OBJ(a0))->flags;
        } else if (pre) {
            if (js_get(vm, a0, JS_A(vm, JS_ATOM_SOURCE), a0, &p) < 0) return -1;
            if (a1 == JSV_UNDEF && js_get(vm, a0, JS_A(vm, JS_ATOM_FLAGS), a0, &fl) < 0) return -1;
        }
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, nt, JS_PROTO_REGEXP, &proto) < 0) return -1;
        js_object* o;
        if (re_alloc(vm, proto, &o) < 0 || re_initialize(vm, o, p, fl) < 0) return -1;
        *out = mk_obj(o);
        return 0;
    }
    case R_COMPILE: {
        if (!is_re(this_val)) return lib_type_error(vm, "RegExp.prototype.compile called on incompatible receiver");
        jsv p = a0, fl = a1;
        if (is_re(a0)) {
            if (a1 != JSV_UNDEF) return lib_type_error(vm, "Cannot supply flags when constructing one RegExp from another");
            p = ((js_regexp_obj*) OBJ(a0))->source;
            fl = ((js_regexp_obj*) OBJ(a0))->flags;
        }
        if (re_initialize(vm, OBJ(this_val), p, fl) < 0) return -1;
        *out = this_val;
        return 0;
    }
    case R_EXEC: {
        if (!is_re(this_val)) return lib_type_error(vm, "RegExp.prototype.exec called on incompatible receiver");
        jsv s;
        if (js_to_string(vm, a0, &s) < 0) return -1;
        return builtin_exec(vm, this_val, s, out);
    }
    case R_TEST: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype.test called on non-object");
        jsv s, r;
        if (js_to_string(vm, a0, &s) < 0 || re_exec(vm, this_val, s, &r) < 0) return -1;
        *out = jsv_bool(r != JSV_NULL);
        return 0;
    }
    case R_TO_STRING: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype.toString called on non-object");
        jsv src, fl;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_SOURCE), this_val, &src) < 0 || js_to_string(vm, src, &src) < 0) return -1;
        if (flags_string(vm, this_val, &fl) < 0) return -1;
        ubuf b = {0};
        ub_put(vm, &b, '/');
        ub_range(vm, &b, src, 0, sp(src)->len);
        ub_put(vm, &b, '/');
        ub_range(vm, &b, fl, 0, sp(fl)->len);
        return ub_done(vm, &b, out);
    }
    case R_FLAGS: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype.flags getter called on non-object");
        static const char names[] = "hasIndices\0global\0ignoreCase\0multiline\0dotAll\0unicode\0unicodeSets\0sticky";
        static const char letters[] = "dgimsuvy";
        char buf[8];
        uint32_t n = 0;
        const char* p = names;
        for (int k = 0; k < 8; k++) {
            jsv v;
            if (js_get(vm, this_val, lib_atom(vm, p), this_val, &v) < 0) return -1;
            if (js_to_bool(v)) buf[n++] = letters[k];
            while (*p) p++;
            p++;
        }
        *out = js_str_from_utf8(vm, buf, n);
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    }
    case R_FLAG_GETTER: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp flag getter called on non-object");
        if (!is_re(this_val)) {
            if (OBJ(this_val) == vm->proto[JS_PROTO_REGEXP]) {
                *out = JSV_UNDEF;
                return 0;
            }
            return lib_type_error(vm, "RegExp flag getter called on incompatible receiver");
        }
        *out = jsv_bool((re_bits(this_val) & f->magic) != 0);
        return 0;
    }
    case R_SOURCE:
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype.source getter called on non-object");
        if (!is_re(this_val)) {
            if (OBJ(this_val) == vm->proto[JS_PROTO_REGEXP]) {
                *out = lib_str(vm, "(?:)");
                return 0;
            }
            return lib_type_error(vm, "RegExp.prototype.source getter called on incompatible receiver");
        }
        return escape_source(vm, ((js_regexp_obj*) OBJ(this_val))->source, out);
    case R_MATCH: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype[@@match] called on non-object");
        jsv s, fl;
        if (js_to_string(vm, a0, &s) < 0 || flags_string(vm, this_val, &fl) < 0) return -1;
        if (!has_flag(fl, 'g')) return re_exec(vm, this_val, s, out);
        bool unicode = has_flag(fl, 'u') || has_flag(fl, 'v');
        if (set_last_index(vm, this_val, 0) < 0) return -1;
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) return lib_oom(vm);
        for (;;) {
            jsv r, ms;
            if (re_exec(vm, this_val, s, &r) < 0) return -1;
            if (r == JSV_NULL) {
                *out = OBJ(a)->elen ? a : JSV_NULL;
                return 0;
            }
            if (match_string(vm, r, &ms) < 0) return -1;
            if (!js_array_push(vm, OBJ(a), ms)) return lib_oom(vm);
            if (!sp(ms)->len && bump(vm, this_val, s, unicode) < 0) return -1;
        }
    }
    case R_MATCH_ALL: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype[@@matchAll] called on non-object");
        jsv s, c, fl, matcher;
        if (js_to_string(vm, a0, &s) < 0) return -1;
        if (species_constructor(vm, this_val, mk_obj(vm->ctor[JS_PROTO_REGEXP]), &c) < 0) return -1;
        if (flags_string(vm, this_val, &fl) < 0) return -1;
        jsv args[2] = {this_val, fl};
        if (js_construct(vm, c, 2, args, c, &matcher) < 0) return -1;
        double li;
        if (get_last_index(vm, this_val, &li) < 0 || set_last_index(vm, matcher, li) < 0) return -1;
        js_for_in* it = (js_for_in*) js_obj_new(vm, (js_object*) jsv_ptr(f->slots[0]), JS_CLASS_REGEXP_STRING_ITERATOR,
                                                sizeof(js_for_in));
        if (!it) return lib_oom(vm);
        it->obj = matcher;
        it->keys = s;
        it->visited = JSV_UNDEF;
        it->pos = (has_flag(fl, 'g') ? 1 : 0) | (has_flag(fl, 'u') || has_flag(fl, 'v') ? 2 : 0);
        *out = mk_obj(it);
        return 0;
    }
    case R_STR_ITER_NEXT: {
        if (!jsv_is_obj(this_val) || OBJ(this_val)->h.cls != JS_CLASS_REGEXP_STRING_ITERATOR)
            return lib_type_error(vm, "next called on incompatible receiver");
        js_for_in* it = (js_for_in*) OBJ(this_val);
        if (it->pos & 4) return iter_result(vm, JSV_UNDEF, true, out);
        jsv r;
        if (re_exec(vm, it->obj, it->keys, &r) < 0) return -1;
        if (r == JSV_NULL) {
            it->pos |= 4;
            return iter_result(vm, JSV_UNDEF, true, out);
        }
        if (!(it->pos & 1)) {
            it->pos |= 4;
            return iter_result(vm, r, false, out);
        }
        jsv ms;
        if (match_string(vm, r, &ms) < 0) return -1;
        if (!sp(ms)->len && bump(vm, it->obj, it->keys, (it->pos & 2) != 0) < 0) return -1;
        return iter_result(vm, r, false, out);
    }
    case R_REPLACE: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype[@@replace] called on non-object");
        jsv rx = this_val, s, repl = a1, fl;
        if (js_to_string(vm, a0, &s) < 0) return -1;
        bool fn = js_is_callable(repl);
        if (!fn && js_to_string(vm, repl, &repl) < 0) return -1;
        if (flags_string(vm, rx, &fl) < 0) return -1;
        bool global = has_flag(fl, 'g'), unicode = has_flag(fl, 'u') || has_flag(fl, 'v');
        if (global && set_last_index(vm, rx, 0) < 0) return -1;
        jsv results = js_array_new(vm, 0);
        if (results == JSV_UNDEF) return lib_oom(vm);
        for (;;) {
            jsv r;
            if (re_exec(vm, rx, s, &r) < 0) return -1;
            if (r == JSV_NULL) break;
            if (!js_array_push(vm, OBJ(results), r)) return lib_oom(vm);
            if (!global) break;
            jsv ms;
            if (match_string(vm, r, &ms) < 0) return -1;
            if (!sp(ms)->len && bump(vm, rx, s, unicode) < 0) return -1;
        }
        ubuf b = {0};
        uint32_t next = 0, slen = sp(s)->len;
        for (uint32_t k = 0; k < OBJ(results)->elen; k++) {
            jsv r = OBJ(results)->elems[k], matched, idx, named, repl_str;
            double n, pos;
            if (lib_length(vm, r, &n) < 0 || match_string(vm, r, &matched) < 0) goto fail;
            if (js_get(vm, r, JS_A(vm, JS_ATOM_INDEX), r, &idx) < 0 || js_to_integer(vm, idx, &pos) < 0) goto fail;
            if (pos < 0) pos = 0;
            if (pos > slen) pos = slen;
            uint32_t ncap = n > 1 ? (uint32_t) (n - 1 > 1e9 ? 1e9 : n - 1) : 0;
            jsv caps = js_array_new(vm, 0);
            if (caps == JSV_UNDEF) {
                lib_oom(vm);
                goto fail;
            }
            for (uint32_t i = 1; i <= ncap; i++) {
                jsv cv;
                if (lib_get_index(vm, r, i, &cv) < 0) goto fail;
                if (cv != JSV_UNDEF && js_to_string(vm, cv, &cv) < 0) goto fail;
                if (!js_array_push(vm, OBJ(caps), cv)) {
                    lib_oom(vm);
                    goto fail;
                }
            }
            if (js_get(vm, r, JS_A(vm, JS_ATOM_GROUPS), r, &named) < 0) goto fail;
            if (fn) {
                uint32_t na = 3 + ncap + (named != JSV_UNDEF);
                jsv list = js_array_new(vm, 0);
                if (list == JSV_UNDEF || !js_array_push(vm, OBJ(list), matched)) {
                    lib_oom(vm);
                    goto fail;
                }
                for (uint32_t i = 0; i < ncap; i++)
                    if (!js_array_push(vm, OBJ(list), OBJ(caps)->elems[i])) {
                        lib_oom(vm);
                        goto fail;
                    }
                if (!js_array_push(vm, OBJ(list), jsv_from_num(pos)) || !js_array_push(vm, OBJ(list), s) ||
                    (named != JSV_UNDEF && !js_array_push(vm, OBJ(list), named))) {
                    lib_oom(vm);
                    goto fail;
                }
                jsv rv;
                if (js_call(vm, repl, JSV_UNDEF, na, OBJ(list)->elems, &rv) < 0 || js_to_string(vm, rv, &repl_str) < 0)
                    goto fail;
            } else {
                if (named != JSV_UNDEF && js_to_object(vm, named, &named) < 0) goto fail;
                if (lib_get_substitution(vm, matched, s, (uint32_t) pos, caps, named, repl, &repl_str) < 0) goto fail;
            }
            if (pos >= next) {
                ub_range(vm, &b, s, next, (uint32_t) pos);
                ub_range(vm, &b, repl_str, 0, sp(repl_str)->len);
                next = (uint32_t) pos + sp(matched)->len;
            }
        }
        if (next < slen) ub_range(vm, &b, s, next, slen);
        return ub_done(vm, &b, out);
    fail:
        js_buf_free(vm, b.p);
        return -1;
    }
    case R_SEARCH: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype[@@search] called on non-object");
        jsv s, prev, cur, r;
        if (js_to_string(vm, a0, &s) < 0) return -1;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_LAST_INDEX), this_val, &prev) < 0) return -1;
        if (!js_same_value(prev, jsv_from_num(0)) && set_last_index(vm, this_val, 0) < 0) return -1;
        if (re_exec(vm, this_val, s, &r) < 0) return -1;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_LAST_INDEX), this_val, &cur) < 0) return -1;
        if (!js_same_value(cur, prev) &&
            js_set(vm, this_val, JS_A(vm, JS_ATOM_LAST_INDEX), prev, this_val, true) < 0)
            return -1;
        if (r == JSV_NULL) {
            *out = jsv_from_num(-1);
            return 0;
        }
        return js_get(vm, r, JS_A(vm, JS_ATOM_INDEX), r, out) < 0 ? -1 : 0;
    }
    case R_SPLIT: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "RegExp.prototype[@@split] called on non-object");
        jsv s, c, fl, splitter;
        if (js_to_string(vm, a0, &s) < 0) return -1;
        if (species_constructor(vm, this_val, mk_obj(vm->ctor[JS_PROTO_REGEXP]), &c) < 0) return -1;
        if (flags_string(vm, this_val, &fl) < 0) return -1;
        bool unicode = has_flag(fl, 'u') || has_flag(fl, 'v');
        jsv nf = fl;
        if (!has_flag(fl, 'y')) {
            jsv y = lib_str(vm, "y");
            nf = y == JSV_UNDEF ? y : js_str_concat(vm, fl, y);
            if (nf == JSV_UNDEF) return lib_oom(vm);
        }
        jsv args[2] = {this_val, nf};
        if (js_construct(vm, c, 2, args, c, &splitter) < 0) return -1;
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) return lib_oom(vm);
        uint32_t lim = 0xFFFFFFFFu;
        if (a1 != JSV_UNDEF && js_to_uint32(vm, a1, &lim) < 0) return -1;
        *out = a;
        if (lim == 0) return 0;
        uint32_t size = sp(s)->len;
        if (size == 0) {
            jsv z;
            if (re_exec(vm, splitter, s, &z) < 0) return -1;
            if (z != JSV_NULL) return 0;
            return js_array_push(vm, OBJ(a), s) ? 0 : lib_oom(vm);
        }
        uint32_t p = 0, q = 0;
        while (q < size) {
            jsv z;
            if (set_last_index(vm, splitter, q) < 0 || re_exec(vm, splitter, s, &z) < 0) return -1;
            if (z == JSV_NULL) {
                q = advance(s, q, unicode);
                continue;
            }
            double e;
            if (get_last_index(vm, splitter, &e) < 0) return -1;
            if (e > size) e = size;
            if ((uint32_t) e == p) {
                q = advance(s, q, unicode);
                continue;
            }
            jsv t = js_str_sub(vm, s, p, q);
            if (t == JSV_UNDEF || !js_array_push(vm, OBJ(a), t)) return lib_oom(vm);
            if (OBJ(a)->elen == lim) return 0;
            p = (uint32_t) e;
            double n;
            if (lib_length(vm, z, &n) < 0) return -1;
            for (double i = 1; i < n; i++) {
                jsv cv;
                if (lib_get_index(vm, z, i, &cv) < 0) return -1;
                if (!js_array_push(vm, OBJ(a), cv)) return lib_oom(vm);
                if (OBJ(a)->elen == lim) return 0;
            }
            q = p;
        }
        jsv t = js_str_sub(vm, s, p, size);
        if (t == JSV_UNDEF || !js_array_push(vm, OBJ(a), t)) return lib_oom(vm);
        return 0;
    }
    case R_SPECIES: *out = this_val; return 0;
    case R_ESCAPE:
        if (!jsv_is_str(a0)) return lib_type_error(vm, "RegExp.escape requires a string");
        return re_escape(vm, a0, out);
    case R_S_MATCH: case R_S_MATCH_ALL: case R_S_SEARCH:
        return string_method(vm, (int) id, this_val, a0, out);
    }
    return lib_type_error(vm, "unknown RegExp function");
}

bool js_lib_regexp_init(js_vm* vm) {
    js_object* rp = vm->proto[JS_PROTO_REGEXP];
    js_object* ctor = lib_ctor(vm, "RegExp", R_CTOR, 2, JS_PROTO_REGEXP);
    if (!rp || !ctor) return false;
    if (!lib_getter(vm, ctor, vm->sym[JS_SYM_SPECIES], "get [Symbol.species]", R_SPECIES) ||
        lib_fn(vm, ctor, "escape", R_ESCAPE, 1) == JSV_UNDEF)
        return false;
    if (lib_fn(vm, rp, "exec", R_EXEC, 1) == JSV_UNDEF || lib_fn(vm, rp, "test", R_TEST, 1) == JSV_UNDEF ||
        lib_fn(vm, rp, "toString", R_TO_STRING, 0) == JSV_UNDEF || lib_fn(vm, rp, "compile", R_COMPILE, 2) == JSV_UNDEF)
        return false;
    if (!lib_getter(vm, rp, JS_A(vm, JS_ATOM_FLAGS), "get flags", R_FLAGS) ||
        !lib_getter(vm, rp, JS_A(vm, JS_ATOM_SOURCE), "get source", R_SOURCE))
        return false;
    static const char names[] = "hasIndices\0global\0ignoreCase\0multiline\0dotAll\0unicode\0unicodeSets\0sticky";
    static const uint8_t bits[] = {JS_RE_D, JS_RE_G, JS_RE_I, JS_RE_M, JS_RE_S, JS_RE_U, JS_RE_V, JS_RE_Y};
    const char* p = names;
    for (int k = 0; k < 8; k++) {
        char gname[24] = "get ";
        uint32_t n = 4;
        for (const char* q = p; *q; q++) gname[n++] = *q;
        gname[n] = 0;
        jsv g = js_native_new(vm, R_FLAG_GETTER, bits[k], gname, 0);
        if (g == JSV_UNDEF) return false;
        js_desc d = {.get = g, .set = JSV_UNDEF, .attrs = JS_P_CONFIGURABLE,
                     .has = JS_D_GET | JS_D_SET | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
        if (js_define(vm, rp, lib_atom(vm, p), &d, false) < 0) return false;
        while (*p) p++;
        p++;
    }
    if (lib_fn_key(vm, rp, vm->sym[JS_SYM_MATCH], "[Symbol.match]", R_MATCH, 1, JS_P_WRITABLE | JS_P_CONFIGURABLE) == JSV_UNDEF ||
        lib_fn_key(vm, rp, vm->sym[JS_SYM_REPLACE], "[Symbol.replace]", R_REPLACE, 2, JS_P_WRITABLE | JS_P_CONFIGURABLE) == JSV_UNDEF ||
        lib_fn_key(vm, rp, vm->sym[JS_SYM_SEARCH], "[Symbol.search]", R_SEARCH, 1, JS_P_WRITABLE | JS_P_CONFIGURABLE) == JSV_UNDEF ||
        lib_fn_key(vm, rp, vm->sym[JS_SYM_SPLIT], "[Symbol.split]", R_SPLIT, 2, JS_P_WRITABLE | JS_P_CONFIGURABLE) == JSV_UNDEF)
        return false;
    // %RegExpStringIteratorPrototype%
    js_object* ip = js_obj_new(vm, vm->proto[JS_PROTO_ITERATOR], JS_CLASS_OBJECT, sizeof(js_object));
    if (!ip || lib_fn(vm, ip, "next", R_STR_ITER_NEXT, 0) == JSV_UNDEF) return false;
    jsv tag = lib_str(vm, "RegExp String Iterator");
    if (tag == JSV_UNDEF || !js_define_value(vm, ip, vm->sym[JS_SYM_TO_STRING_TAG], tag, JS_P_CONFIGURABLE)) return false;
    jsv ma = lib_fn_key(vm, rp, vm->sym[JS_SYM_MATCH_ALL], "[Symbol.matchAll]", R_MATCH_ALL, 1, JS_P_WRITABLE | JS_P_CONFIGURABLE);
    if (ma == JSV_UNDEF) return false;
    ((js_native*) OBJ(ma))->slots[0] = mk_obj(ip);
    js_object* sp_ = vm->proto[JS_PROTO_STRING];
    return lib_fn(vm, sp_, "match", R_S_MATCH, 1) != JSV_UNDEF && lib_fn(vm, sp_, "matchAll", R_S_MATCH_ALL, 1) != JSV_UNDEF &&
           lib_fn(vm, sp_, "search", R_S_SEARCH, 1) != JSV_UNDEF;
}
