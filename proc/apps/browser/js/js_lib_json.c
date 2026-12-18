// JSON.parse (an iterative parser - hostile nesting can't overflow the C
// stack - plus the reviver walk) and JSON.stringify (replacer function or
// property list, gap, toJSON, cycle detection, well-formed escaping).

#include "js_lib.h"

enum { J_PARSE = NF_JSON, J_STRINGIFY, J_RAW_JSON, J_IS_RAW_JSON };

#define JSON_DEPTH 2000  // reviver / stringify recursion

static inline js_string* sp(jsv v) {
    return (js_string*) jsv_ptr(v);
}

static int syntax(js_vm* vm, const char* m) {
    return js_throw_error(vm, JS_ERR_SYNTAX, m);
}

static bool json_ws(uint16_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// ---- parse ----

static int parse_string(js_vm* vm, jsv text, uint32_t* pos, jsv* out) {
    js_string* s = sp(text);
    uint32_t i = *pos + 1, n = 0;
    // measure
    for (uint32_t j = i;; j++) {
        if (j >= s->len) return syntax(vm, "Unterminated string in JSON");
        uint16_t c = s->u[j];
        if (c == '"') break;
        if (c < 0x20) return syntax(vm, "Bad control character in string literal in JSON");
        if (c == '\\') {
            if (++j >= s->len) return syntax(vm, "Bad escaped character in JSON");
            uint16_t e = s->u[j];
            if (e == 'u') {
                for (int k = 0; k < 4; k++) {
                    if (++j >= s->len) return syntax(vm, "Bad Unicode escape in JSON");
                    uint16_t h = s->u[j];
                    if (!((h >= '0' && h <= '9') || ((h | 32) >= 'a' && (h | 32) <= 'f'))) return syntax(vm, "Bad Unicode escape in JSON");
                }
            } else if (e != '"' && e != '\\' && e != '/' && e != 'b' && e != 'f' && e != 'n' && e != 'r' && e != 't') {
                return syntax(vm, "Bad escaped character in JSON");
            }
        }
        n++;
    }
    js_string* r = js_str_new(vm, n);
    if (!r) return lib_oom(vm);
    s = sp(text);
    uint32_t k = 0;
    for (;; i++) {
        uint16_t c = s->u[i];
        if (c == '"') break;
        if (c == '\\') {
            uint16_t e = s->u[++i];
            switch (e) {
            case 'b': c = 8; break;
            case 'f': c = 12; break;
            case 'n': c = 10; break;
            case 'r': c = 13; break;
            case 't': c = 9; break;
            case 'u': {
                c = 0;
                for (int q = 0; q < 4; q++) {
                    uint16_t h = s->u[++i];
                    c = (uint16_t) (c * 16 + (h <= '9' ? h - '0' : (h | 32) - 'a' + 10));
                }
                break;
            }
            default: c = e;
            }
        }
        r->u[k++] = c;
    }
    *pos = i + 1;
    *out = JSV_MK(JSV_TAG_STR, (uintptr_t) r);
    return 0;
}

static int parse_number(js_vm* vm, js_string* s, uint32_t* pos, jsv* out) {
    uint32_t i = *pos, st = i;
    if (i < s->len && s->u[i] == '-') i++;
    if (i >= s->len) return syntax(vm, "No number after minus sign in JSON");
    if (s->u[i] == '0') {
        i++;
    } else if (s->u[i] >= '1' && s->u[i] <= '9') {
        while (i < s->len && s->u[i] >= '0' && s->u[i] <= '9') i++;
    } else {
        return syntax(vm, "Unexpected token in JSON");
    }
    if (i < s->len && s->u[i] == '.') {
        i++;
        if (i >= s->len || s->u[i] < '0' || s->u[i] > '9') return syntax(vm, "Unterminated fractional number in JSON");
        while (i < s->len && s->u[i] >= '0' && s->u[i] <= '9') i++;
    }
    if (i < s->len && (s->u[i] == 'e' || s->u[i] == 'E')) {
        i++;
        if (i < s->len && (s->u[i] == '+' || s->u[i] == '-')) i++;
        if (i >= s->len || s->u[i] < '0' || s->u[i] > '9') return syntax(vm, "Exponent part is missing a number in JSON");
        while (i < s->len && s->u[i] >= '0' && s->u[i] <= '9') i++;
    }
    *out = jsv_from_num(js_str_to_num(s->u + st, i - st));
    *pos = i;
    return 0;
}

static bool lit(js_string* s, uint32_t* i, const char* w) {
    uint32_t n = 0;
    while (w[n]) {
        if (*i + n >= s->len || s->u[*i + n] != (uint8_t) w[n]) return false;
        n++;
    }
    *i += n;
    return true;
}

// A JSON Parse Record (with a reviver: the source text of primitives) is
// an array: [value, source] for a primitive, [value, element records] for
// an array, [value, null-prototype object of entry records] for an object.
static jsv parse_record(js_vm* vm, jsv value, jsv second) {
    jsv r = js_array_new(vm, 0);
    if (r == JSV_UNDEF || !js_array_push(vm, OBJ(r), value) || !js_array_push(vm, OBJ(r), second)) return JSV_UNDEF;
    return r;
}

// recs: the value's parse record too (NULL: none)
static int json_parse(js_vm* vm, jsv text, jsv* out, jsv* recs) {
    jsv stack = js_array_new(vm, 0), keys = js_array_new(vm, 0), rstack = JSV_UNDEF;
    if (stack == JSV_UNDEF || keys == JSV_UNDEF) return lib_oom(vm);
    if (recs && (rstack = js_array_new(vm, 0)) == JSV_UNDEF) return lib_oom(vm);
    uint32_t i = 0;
    jsv value = JSV_UNDEF, rec = JSV_UNDEF;
    for (;;) {
        js_string* s = sp(text);
        while (i < s->len && json_ws(s->u[i])) i++;
        if (i >= s->len) return syntax(vm, "Unexpected end of JSON input");
        uint16_t c = s->u[i];
        uint32_t start = i;
        bool open = false;
        if (c == '{' || c == '[') {
            jsv cont = c == '{' ? js_obj_plain(vm) : js_array_new(vm, 0);
            if (cont == JSV_UNDEF) return lib_oom(vm);
            if (recs) {
                jsv sub = JSV_UNDEF;
                if (c == '[') sub = js_array_new(vm, 0);
                else {
                    js_object* e = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
                    if (e) sub = mk_obj(e);
                }
                if (sub == JSV_UNDEF || (rec = parse_record(vm, cont, sub)) == JSV_UNDEF) return lib_oom(vm);
            }
            i++;
            s = sp(text);
            while (i < s->len && json_ws(s->u[i])) i++;
            if (i < s->len && s->u[i] == (c == '{' ? '}' : ']')) {
                i++;
                value = cont;
            } else {
                if (recs && !js_array_push(vm, OBJ(rstack), rec)) return lib_oom(vm);
                jsv key = JSV_UNDEF;
                if (c == '{') {
                    if (i >= s->len || s->u[i] != '"') return syntax(vm, "Expected property name in JSON");
                    if (parse_string(vm, text, &i, &key) < 0) return -1;
                    s = sp(text);
                    while (i < s->len && json_ws(s->u[i])) i++;
                    if (i >= s->len || s->u[i] != ':') return syntax(vm, "Expected ':' after property name in JSON");
                    i++;
                }
                if (!js_array_push(vm, OBJ(stack), cont) || !js_array_push(vm, OBJ(keys), key)) return lib_oom(vm);
                open = true;
            }
        } else if (c == '"') {
            if (parse_string(vm, text, &i, &value) < 0) return -1;
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            if (parse_number(vm, s, &i, &value) < 0) return -1;
        } else if (lit(s, &i, "true")) {
            value = JSV_TRUE;
        } else if (lit(s, &i, "false")) {
            value = JSV_FALSE;
        } else if (lit(s, &i, "null")) {
            value = JSV_NULL;
        } else {
            return syntax(vm, "Unexpected token in JSON");
        }
        if (open) continue;
        if (recs && !jsv_is_obj(value)) {
            jsv src = js_str_sub(vm, text, start, i);
            if (src == JSV_UNDEF || (rec = parse_record(vm, value, src)) == JSV_UNDEF) return lib_oom(vm);
        }
        // a complete value: store it in the open container, then , or a close
        for (;;) {
            js_object* st = OBJ(stack);
            if (st->elen == 0) {
                s = sp(text);
                while (i < s->len && json_ws(s->u[i])) i++;
                if (i < s->len) return syntax(vm, "Unexpected non-whitespace character after JSON");
                *out = value;
                if (recs) *recs = rec;
                return 0;
            }
            jsv top = st->elems[st->elen - 1];
            jsv key = OBJ(keys)->elems[st->elen - 1];
            bool is_obj = key != JSV_UNDEF;
            jsv k = JSV_UNDEF;
            if (is_obj) {
                if (js_to_key(vm, key, &k) < 0 || lib_create_data(vm, top, k, value) < 0) return -1;
            } else if (!js_array_push(vm, OBJ(top), value)) {
                return lib_oom(vm);
            }
            if (recs) {
                js_object* rs = OBJ(rstack);
                jsv sub = OBJ(rs->elems[rs->elen - 1])->elems[1];
                if (is_obj ? !js_define_value(vm, OBJ(sub), k, rec, JS_P_DEFAULT) : !js_array_push(vm, OBJ(sub), rec))
                    return lib_oom(vm);
            }
            s = sp(text);
            while (i < s->len && json_ws(s->u[i])) i++;
            if (i >= s->len) return syntax(vm, "Unexpected end of JSON input");
            if (s->u[i] == ',') {
                i++;
                if (is_obj) {
                    while (i < s->len && json_ws(s->u[i])) i++;
                    if (i >= s->len || s->u[i] != '"') return syntax(vm, "Expected double-quoted property name in JSON");
                    jsv nk;
                    if (parse_string(vm, text, &i, &nk) < 0) return -1;
                    s = sp(text);
                    while (i < s->len && json_ws(s->u[i])) i++;
                    if (i >= s->len || s->u[i] != ':') return syntax(vm, "Expected ':' after property name in JSON");
                    i++;
                    OBJ(keys)->elems[OBJ(stack)->elen - 1] = nk;
                }
                break;
            }
            if (s->u[i] != (is_obj ? '}' : ']')) return syntax(vm, "Expected ',' or close bracket in JSON");
            i++;
            value = top;
            OBJ(stack)->elen--;
            OBJ(stack)->length--;
            OBJ(keys)->elen--;
            OBJ(keys)->length--;
            if (recs) {
                js_object* rs = OBJ(rstack);
                rec = rs->elems[rs->elen - 1];
                rs->elen--;
                rs->length--;
            }
        }
    }
}

// InternalizeJSONProperty; rec: the value's parse record (JSV_UNDEF: none)
static int internalize(js_vm* vm, jsv holder, jsv name, jsv reviver, uint32_t depth, jsv rec, jsv* out) {
    if (depth > JSON_DEPTH) return js_throw_error(vm, JS_ERR_RANGE, "Maximum call stack size exceeded");
    jsv val;
    if (js_get(vm, holder, name, holder, &val) < 0) return -1;
    // the record only counts while the value is still the parsed one
    if (rec != JSV_UNDEF && !js_same_value(OBJ(rec)->elems[0], val)) rec = JSV_UNDEF;
    if (jsv_is_obj(val)) {
        int isa = js_is_array(vm, val);
        if (isa < 0) return -1;
        jsv sub = rec != JSV_UNDEF ? OBJ(rec)->elems[1] : JSV_UNDEF;
        if (isa) {
            double len;
            if (lib_length(vm, val, &len) < 0) return -1;
            for (double i = 0; i < len; i++) {
                jsv k, nv, er = JSV_UNDEF;
                if (sub != JSV_UNDEF && i < OBJ(sub)->elen) er = OBJ(sub)->elems[(uint32_t) i];
                if (lib_index_key(vm, i, &k) < 0 || internalize(vm, val, k, reviver, depth + 1, er, &nv) < 0) return -1;
                if (nv == JSV_UNDEF) {
                    if (js_delete(vm, OBJ(val), k, false) < 0) return -1;
                } else if (js_define(vm, OBJ(val), k, &(js_desc) {.value = nv, .attrs = JS_P_DEFAULT,
                                     .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE}, false) < 0) {
                    return -1;
                }
            }
        } else {
            jsv keys;
            if (js_own_keys(vm, OBJ(val), &keys, JS_KEYS_STRINGS | JS_KEYS_ENUM_ONLY) < 0) return -1;
            js_object* ka = OBJ(keys);
            for (uint32_t i = 0; i < ka->elen; i++) {
                jsv k = ka->elems[i], nv, er = JSV_UNDEF;
                jsv ck;
                if (sub != JSV_UNDEF && js_to_key(vm, k, &ck) == 0) {  // a string or symbol: no code runs
                    js_desc d;  // an ordinary object: elements and properties
                    int r = js_get_own(vm, OBJ(sub), ck, &d);
                    if (r < 0) return -1;
                    if (r) er = d.value;
                }
                if (internalize(vm, val, k, reviver, depth + 1, er, &nv) < 0) return -1;
                if (nv == JSV_UNDEF) {
                    if (js_delete(vm, OBJ(val), k, false) < 0) return -1;
                } else if (js_define(vm, OBJ(val), k, &(js_desc) {.value = nv, .attrs = JS_P_DEFAULT,
                                     .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE}, false) < 0) {
                    return -1;
                }
            }
        }
    }
    jsv ns = name;
    if (jsv_is_num(name)) {
        ns = js_num_to_str(vm, jsv_num(name));
        if (ns == JSV_UNDEF) return lib_oom(vm);
    }
    jsv context = js_obj_plain(vm);
    if (context == JSV_UNDEF) return lib_oom(vm);
    if (rec != JSV_UNDEF && !jsv_is_obj(val) && lib_create_data(vm, context, lib_atom(vm, "source"), OBJ(rec)->elems[1]) < 0)
        return -1;
    jsv args[3] = {ns, val, context};
    return js_call(vm, reviver, holder, 3, args, out);
}

// ---- stringify ----

typedef struct {
    uint16_t* p;
    uint32_t len, cap;
    bool fail;
} ubuf;

static void ub_put(js_vm* vm, ubuf* b, uint16_t c) {
    if (b->fail) return;
    if (b->len == b->cap) {
        uint32_t cap = b->cap ? b->cap * 2 : 256;
        if (cap > (1u << 30)) {
            b->fail = true;
            return;
        }
        uint16_t* n = (uint16_t*) js_buf_realloc(vm, b->p, (uint64_t) cap * 2);
        if (!n) {
            b->fail = true;
            return;
        }
        b->p = n;
        b->cap = cap;
    }
    b->p[b->len++] = c;
}

static void ub_ascii(js_vm* vm, ubuf* b, const char* s) {
    while (*s) ub_put(vm, b, (uint8_t) *s++);
}

static void ub_str(js_vm* vm, ubuf* b, jsv s) {
    js_string* t = sp(s);
    for (uint32_t i = 0; i < t->len; i++) ub_put(vm, b, sp(s)->u[i]);
}

static void quote(js_vm* vm, ubuf* b, jsv s) {
    static const char hex[] = "0123456789abcdef";
    ub_put(vm, b, '"');
    uint32_t n = sp(s)->len;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t c = sp(s)->u[i];
        switch (c) {
        case '"': ub_ascii(vm, b, "\\\""); continue;
        case '\\': ub_ascii(vm, b, "\\\\"); continue;
        case 8: ub_ascii(vm, b, "\\b"); continue;
        case 12: ub_ascii(vm, b, "\\f"); continue;
        case 10: ub_ascii(vm, b, "\\n"); continue;
        case 13: ub_ascii(vm, b, "\\r"); continue;
        case 9: ub_ascii(vm, b, "\\t"); continue;
        }
        bool lone = false;
        if (c >= 0xD800 && c < 0xDC00) {
            if (i + 1 < n && sp(s)->u[i + 1] >= 0xDC00 && sp(s)->u[i + 1] < 0xE000) {
                ub_put(vm, b, c);
                ub_put(vm, b, sp(s)->u[++i]);
                continue;
            }
            lone = true;
        } else if (c >= 0xDC00 && c < 0xE000) {
            lone = true;
        }
        if (c < 0x20 || lone) {
            ub_ascii(vm, b, "\\u");
            for (int k = 12; k >= 0; k -= 4) ub_put(vm, b, (uint8_t) hex[(c >> k) & 15]);
            continue;
        }
        ub_put(vm, b, c);
    }
    ub_put(vm, b, '"');
}

typedef struct {
    ubuf out;
    jsv replacer;   // function or undefined
    jsv plist;      // array of keys or undefined
    jsv gap;        // string
    jsv stack;      // array of open objects
    jsv indent;     // current indent string
} jctx;

static int serialize(js_vm* vm, jctx* x, jsv holder, jsv key, uint32_t depth, bool* wrote);

static void newline_indent(js_vm* vm, jctx* x) {
    ub_put(vm, &x->out, '\n');
    ub_str(vm, &x->out, x->indent);
}

static int enter(js_vm* vm, jctx* x, jsv v, uint32_t depth) {
    if (depth > JSON_DEPTH) return js_throw_error(vm, JS_ERR_RANGE, "Maximum call stack size exceeded");
    js_object* st = OBJ(x->stack);
    for (uint32_t i = 0; i < st->elen; i++)
        if (st->elems[i] == v) return lib_type_error(vm, "Converting circular structure to JSON");
    if (!js_array_push(vm, st, v)) return lib_oom(vm);
    return 0;
}

static void leave(jctx* x) {
    OBJ(x->stack)->elen--;
    OBJ(x->stack)->length--;
}

static int serialize_object(js_vm* vm, jctx* x, jsv v, uint32_t depth) {
    if (enter(vm, x, v, depth) < 0) return -1;
    jsv stepback = x->indent;
    jsv ni = js_str_concat(vm, x->indent, x->gap);
    if (ni == JSV_UNDEF) return lib_oom(vm);
    x->indent = ni;
    jsv keys = x->plist;
    if (keys == JSV_UNDEF && js_own_keys(vm, OBJ(v), &keys, JS_KEYS_STRINGS | JS_KEYS_ENUM_ONLY) < 0) return -1;
    bool gap = sp(x->gap)->len != 0;
    ub_put(vm, &x->out, '{');
    bool any = false;
    for (uint32_t i = 0; i < OBJ(keys)->elen; i++) {
        jsv k = OBJ(keys)->elems[i];
        uint32_t mark = x->out.len;
        if (any) ub_put(vm, &x->out, ',');
        if (gap) newline_indent(vm, x);
        jsv ks = k;
        if (jsv_is_num(k)) {
            ks = js_num_to_str(vm, jsv_num(k));
            if (ks == JSV_UNDEF) return lib_oom(vm);
        }
        quote(vm, &x->out, ks);
        ub_put(vm, &x->out, ':');
        if (gap) ub_put(vm, &x->out, ' ');
        bool wrote;
        if (serialize(vm, x, v, k, depth + 1, &wrote) < 0) return -1;
        if (!wrote) x->out.len = mark;  // undefined: the member is left out
        else any = true;
    }
    if (any && gap) {
        x->indent = stepback;
        newline_indent(vm, x);
    }
    ub_put(vm, &x->out, '}');
    x->indent = stepback;
    leave(x);
    return 0;
}

static int serialize_array(js_vm* vm, jctx* x, jsv v, uint32_t depth) {
    if (enter(vm, x, v, depth) < 0) return -1;
    jsv stepback = x->indent;
    jsv ni = js_str_concat(vm, x->indent, x->gap);
    if (ni == JSV_UNDEF) return lib_oom(vm);
    x->indent = ni;
    double len;
    if (lib_length(vm, v, &len) < 0) return -1;
    bool gap = sp(x->gap)->len != 0;
    ub_put(vm, &x->out, '[');
    for (double i = 0; i < len; i++) {
        if (i > 0) ub_put(vm, &x->out, ',');
        if (gap) newline_indent(vm, x);
        jsv k;
        bool wrote;
        if (lib_index_key(vm, i, &k) < 0 || serialize(vm, x, v, k, depth + 1, &wrote) < 0) return -1;
        if (!wrote) ub_ascii(vm, &x->out, "null");
        if (x->out.fail) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
    }
    if (len > 0 && gap) {
        x->indent = stepback;
        newline_indent(vm, x);
    }
    ub_put(vm, &x->out, ']');
    x->indent = stepback;
    leave(x);
    return 0;
}

static int serialize(js_vm* vm, jctx* x, jsv holder, jsv key, uint32_t depth, bool* wrote) {
    jsv v;
    *wrote = true;
    if (js_get(vm, holder, key, holder, &v) < 0) return -1;
    if (jsv_is_obj(v) || jsv_is_big(v)) {
        jsv tj;
        if (js_get(vm, v, JS_A(vm, JS_ATOM_TO_JSON), v, &tj) < 0) return -1;
        if (js_is_callable(tj)) {
            jsv ks = key;
            if (jsv_is_num(key) && (ks = js_num_to_str(vm, jsv_num(key))) == JSV_UNDEF) return lib_oom(vm);
            if (js_call(vm, tj, v, 1, &ks, &v) < 0) return -1;
        }
    }
    if (x->replacer != JSV_UNDEF) {
        jsv ks = key;
        if (jsv_is_num(key) && (ks = js_num_to_str(vm, jsv_num(key))) == JSV_UNDEF) return lib_oom(vm);
        jsv args[2] = {ks, v};
        if (js_call(vm, x->replacer, holder, 2, args, &v) < 0) return -1;
    }
    if (jsv_is_obj(v)) {
        switch (OBJ(v)->h.cls) {
        case JS_CLASS_NUMBER: {
            double d;
            if (js_to_number(vm, v, &d) < 0) return -1;
            v = jsv_from_num(d);
            break;
        }
        case JS_CLASS_STRING:
            if (js_to_string(vm, v, &v) < 0) return -1;
            break;
        case JS_CLASS_BOOLEAN: case JS_CLASS_BIGINT: v = ((js_wrapper*) OBJ(v))->value; break;
        case JS_CLASS_RAW_JSON: {
            jsv raw;
            if (js_get(vm, v, lib_atom(vm, "rawJSON"), v, &raw) < 0) return -1;
            if (jsv_is_str(raw)) ub_str(vm, &x->out, raw);
            return 0;
        }
        }
    }
    if (v == JSV_NULL) {
        ub_ascii(vm, &x->out, "null");
        return 0;
    }
    if (v == JSV_TRUE || v == JSV_FALSE) {
        ub_ascii(vm, &x->out, v == JSV_TRUE ? "true" : "false");
        return 0;
    }
    if (jsv_is_str(v)) {
        quote(vm, &x->out, v);
        return 0;
    }
    if (jsv_is_num(v)) {
        double d = jsv_num(v);
        if (d == d && d - d == 0) {
            jsv s = js_num_to_str(vm, d);
            if (s == JSV_UNDEF) return lib_oom(vm);
            ub_str(vm, &x->out, s);
        } else {
            ub_ascii(vm, &x->out, "null");
        }
        return 0;
    }
    if (jsv_is_big(v)) return lib_type_error(vm, "Do not know how to serialize a BigInt");
    if (jsv_is_obj(v) && !js_is_callable(v)) {
        int isa = js_is_array(vm, v);
        if (isa < 0) return -1;
        int r = isa ? serialize_array(vm, x, v, depth) : serialize_object(vm, x, v, depth);
        if (r < 0) return -1;
        if (x->out.fail) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
        return 0;
    }
    *wrote = false;
    return 0;
}

static int json_stringify(js_vm* vm, uint32_t argc, const jsv* argv, jctx* x, jsv* out) {
    jsv value = ARG(0), replacer = ARG(1), space = ARG(2);
    x->replacer = x->plist = JSV_UNDEF;
    x->gap = x->indent = JS_A(vm, JS_ATOM_EMPTY);
    x->stack = js_array_new(vm, 0);
    if (x->stack == JSV_UNDEF) return lib_oom(vm);
    int risa = jsv_is_obj(replacer) && !js_is_callable(replacer) ? js_is_array(vm, replacer) : 0;
    if (risa < 0) return -1;
    if (js_is_callable(replacer)) {
        x->replacer = replacer;
    } else if (risa) {
        jsv list = js_array_new(vm, 0), seen = js_obj_plain(vm);
        if (list == JSV_UNDEF || seen == JSV_UNDEF) return lib_oom(vm);
        double len;
        if (lib_length(vm, replacer, &len) < 0) return -1;
        for (double i = 0; i < len; i++) {
            jsv e, item = JSV_UNDEF;
            if (lib_get_index(vm, replacer, i, &e) < 0) return -1;
            if (jsv_is_str(e)) item = e;
            else if (jsv_is_num(e)) {
                if (js_to_string(vm, e, &item) < 0) return -1;
            } else if (jsv_is_obj(e) && (OBJ(e)->h.cls == JS_CLASS_STRING || OBJ(e)->h.cls == JS_CLASS_NUMBER)) {
                if (js_to_string(vm, e, &item) < 0) return -1;
            }
            if (item == JSV_UNDEF) continue;
            jsv k;
            if (js_to_key(vm, item, &k) < 0) return -1;
            js_desc d;
            if (js_get_own(vm, OBJ(seen), k, &d) > 0) continue;
            if (!js_define_value(vm, OBJ(seen), k, JSV_TRUE, JS_P_DEFAULT) || !js_array_push(vm, OBJ(list), k)) return lib_oom(vm);
        }
        x->plist = list;
    }
    if (jsv_is_obj(space)) {
        if (OBJ(space)->h.cls == JS_CLASS_NUMBER) {
            double d;
            if (js_to_number(vm, space, &d) < 0) return -1;
            space = jsv_from_num(d);
        } else if (OBJ(space)->h.cls == JS_CLASS_STRING) {
            if (js_to_string(vm, space, &space) < 0) return -1;
        }
    }
    if (jsv_is_num(space)) {
        double d;
        if (js_to_integer(vm, space, &d) < 0) return -1;
        int n = d > 10 ? 10 : d < 1 ? 0 : (int) d;
        static const char ten[] = "          ";
        x->gap = js_str_from_utf8(vm, ten, (uint32_t) n);
    } else if (jsv_is_str(space)) {
        x->gap = sp(space)->len > 10 ? js_str_sub(vm, space, 0, 10) : space;
    }
    if (x->gap == JSV_UNDEF) return lib_oom(vm);
    jsv wrapper = js_obj_plain(vm);
    if (wrapper == JSV_UNDEF || lib_create_data(vm, wrapper, JS_A(vm, JS_ATOM_EMPTY), value) < 0) return lib_oom(vm);
    bool wrote;
    if (serialize(vm, x, wrapper, JS_A(vm, JS_ATOM_EMPTY), 0, &wrote) < 0) return -1;
    if (x->out.fail) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
    if (!wrote) {
        *out = JSV_UNDEF;
        return 0;
    }
    jsv r = js_str_from_u16(vm, x->out.p, x->out.len);
    if (r == JSV_UNDEF) return lib_oom(vm);
    *out = r;
    return 0;
}

// ParseJSONModule's JSON.parse: the intrinsic, never what the global JSON holds now
int js_json_parse(js_vm* vm, jsv text, jsv* out) {
    return json_parse(vm, text, out, 0);
}

int js_lib_json_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    (void) this_val;
    (void) new_target;
    if (f->id == J_PARSE) {
        jsv text, v = JSV_UNDEF, rec = JSV_UNDEF;
        bool rev = js_is_callable(ARG(1));
        if (js_to_string(vm, ARG(0), &text) < 0 || json_parse(vm, text, &v, rev ? &rec : 0) < 0) return -1;
        if (!rev) {
            *out = v;
            return 0;
        }
        jsv root = js_obj_plain(vm);
        if (root == JSV_UNDEF || lib_create_data(vm, root, JS_A(vm, JS_ATOM_EMPTY), v) < 0) return lib_oom(vm);
        return internalize(vm, root, JS_A(vm, JS_ATOM_EMPTY), ARG(1), 0, rec, out);
    }
    if (f->id == J_RAW_JSON) {
        jsv text, v;
        if (js_to_string(vm, ARG(0), &text) < 0) return -1;
        js_string* s = sp(text);
        if (s->len == 0) return syntax(vm, "JSON.rawJSON text is empty");
        uint16_t a = s->u[0], b = s->u[s->len - 1];
        if (a == 9 || a == 10 || a == 13 || a == 32 || b == 9 || b == 10 || b == 13 || b == 32)
            return syntax(vm, "JSON.rawJSON text starts or ends with white space");
        if (a == '{' || a == '[') return syntax(vm, "JSON.rawJSON text must be a primitive");
        if (json_parse(vm, text, &v, 0) < 0) return -1;
        js_object* o = js_obj_new(vm, 0, JS_CLASS_RAW_JSON, sizeof(js_object));
        if (!o) return lib_oom(vm);
        if (lib_create_data(vm, mk_obj(o), lib_atom(vm, "rawJSON"), text) < 0 || js_set_integrity(vm, o, true) < 0) return -1;
        *out = mk_obj(o);
        return 0;
    }
    if (f->id == J_IS_RAW_JSON) {
        *out = jsv_bool(jsv_is_obj(ARG(0)) && OBJ(ARG(0))->h.cls == JS_CLASS_RAW_JSON);
        return 0;
    }
    if (f->id == J_STRINGIFY) {
        jctx x = {0};
        int r = json_stringify(vm, argc, argv, &x, out);
        js_buf_free(vm, x.out.p);
        return r;
    }
    return lib_type_error(vm, "unknown JSON function");
}

bool js_lib_json_init(js_vm* vm) {
    js_object* j = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!j || !lib_val(vm, vm->global, "JSON", mk_obj(j), JS_P_WRITABLE | JS_P_CONFIGURABLE)) return false;
    jsv tag = lib_str(vm, "JSON");
    return tag != JSV_UNDEF && js_define_value(vm, j, vm->sym[JS_SYM_TO_STRING_TAG], tag, JS_P_CONFIGURABLE) &&
           lib_fn(vm, j, "parse", J_PARSE, 2) != JSV_UNDEF && lib_fn(vm, j, "stringify", J_STRINGIFY, 3) != JSV_UNDEF &&
           lib_fn(vm, j, "rawJSON", J_RAW_JSON, 1) != JSV_UNDEF && lib_fn(vm, j, "isRawJSON", J_IS_RAW_JSON, 1) != JSV_UNDEF;
}
