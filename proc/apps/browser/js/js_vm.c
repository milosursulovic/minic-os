// The interpreter (a stack machine over js_compile.c's bytecode) and the
// abstract operations everything else uses: type conversions, equality,
// errors, function objects, [[Call]] / [[Construct]], name lookup through
// environments, eval.
//
// Calls between bytecode functions don't recurse in C: a call pushes a
// frame and the same loop continues. Native code calling into JavaScript
// (js_call) starts a nested loop on a frame marked native_boundary; such
// nesting is limited (JS_MAX_NATIVE_DEPTH), as are frames (JS_MAX_FRAMES)
// and the value stack (JS_STACK_SLOTS) - past them a RangeError. try
// blocks are records on vm->tries naming their frame; a throw unwinds to
// the newest one of the current frame, else pops the frame.

#include "js_op.h"
#include "js_rt.h"

#define OBJ(v) ((js_object*) jsv_ptr(v))

static inline jsv mk_obj(void* o) {
    return JSV_MK(JSV_TAG_OBJ, (uintptr_t) o);
}

static uint32_t cstr_len(const char* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}
static inline uint32_t rd16(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8);
}

// ================= errors =================

static const uint8_t g_err_proto[] = {
    JS_PROTO_ERROR, JS_PROTO_EVAL_ERROR, JS_PROTO_RANGE_ERROR, JS_PROTO_REFERENCE_ERROR,
    JS_PROTO_SYNTAX_ERROR, JS_PROTO_TYPE_ERROR, JS_PROTO_URI_ERROR,
};

jsv js_make_error(js_vm* vm, int kind, jsv msg) {
    js_object* o = js_obj_new(vm, vm->proto[g_err_proto[kind]], JS_CLASS_ERROR, sizeof(js_object));
    if (!o) return JSV_UNDEF;
    if (jsv_is_str(msg)) js_define_value(vm, o, JS_A(vm, JS_ATOM_MESSAGE), msg, JS_P_WRITABLE | JS_P_CONFIGURABLE);
    return mk_obj(o);
}

int js_throw(js_vm* vm, jsv v) {
    vm->exc = v;
    vm->has_exc = true;
    return -1;
}

int js_throw_error_v(js_vm* vm, int kind, const char* msg, jsv name) {
    jsv m = js_str_from_utf8(vm, msg, cstr_len(msg));
    if (m != JSV_UNDEF && jsv_is_str(name)) {
        jsv c = js_str_concat(vm, m, name);
        if (c != JSV_UNDEF) m = c;
    }
    jsv e = m == JSV_UNDEF ? JSV_UNDEF : js_make_error(vm, kind, m);
    return js_throw(vm, e == JSV_UNDEF ? JSV_NULL : e);
}

int js_throw_error(js_vm* vm, int kind, const char* msg) {
    return js_throw_error_v(vm, kind, msg, JSV_UNDEF);
}

// "<name><suffix>"
static int throw_named(js_vm* vm, int kind, jsv name, const char* suffix) {
    jsv s = js_str_from_utf8(vm, suffix, cstr_len(suffix));
    jsv m = s;
    if (s != JSV_UNDEF && jsv_is_str(name)) m = js_str_concat(vm, name, s);
    jsv e = m == JSV_UNDEF ? JSV_UNDEF : js_make_error(vm, kind, m);
    return js_throw(vm, e == JSV_UNDEF ? JSV_NULL : e);
}

static int oom(js_vm* vm) {
    return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
}

static int stack_overflow(js_vm* vm) {
    return js_throw_error(vm, JS_ERR_RANGE, "Maximum call stack size exceeded");
}

// ================= conversions =================

bool js_to_bool(jsv v) {
    if (jsv_is_num(v)) {
        double d = jsv_num(v);
        return d == d && d != 0;
    }
    if (jsv_is_str(v)) return ((js_string*) jsv_ptr(v))->len != 0;
    if (jsv_is_obj(v) || jsv_is_sym(v)) return true;
    if (jsv_is_big(v)) return !js_big_is_zero(v);
    return v == JSV_TRUE;
}

bool js_is_callable(jsv v) {
    return jsv_is_obj(v) && (OBJ(v)->h.aux & JS_O_CALLABLE);
}

bool js_is_constructor(jsv v) {
    return jsv_is_obj(v) && (OBJ(v)->h.aux & JS_O_CONSTRUCTOR);
}

int js_ordinary_to_primitive(js_vm* vm, jsv o, bool string_first, jsv* out) {
    for (int i = 0; i < 2; i++) {
        jsv key = (i == 0) == string_first ? JS_A(vm, JS_ATOM_TO_STRING) : JS_A(vm, JS_ATOM_VALUE_OF);
        jsv f;
        if (js_get(vm, o, key, o, &f) < 0) return -1;
        if (js_is_callable(f)) {
            jsv r;
            if (js_call(vm, f, o, 0, 0, &r) < 0) return -1;
            if (!jsv_is_obj(r)) {
                *out = r;
                return 0;
            }
        }
    }
    return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert object to primitive value");
}

int js_to_primitive(js_vm* vm, jsv v, int hint, jsv* out) {
    if (!jsv_is_obj(v)) {
        *out = v;
        return 0;
    }
    jsv ex;
    if (js_get(vm, v, vm->sym[JS_SYM_TO_PRIMITIVE], v, &ex) < 0) return -1;
    if (!jsv_is_nullish(ex)) {
        if (!js_is_callable(ex)) return js_throw_error(vm, JS_ERR_TYPE, "Symbol.toPrimitive is not a function");
        jsv h = hint == 1 ? JS_A(vm, JS_ATOM_NUMBER) : hint == 2 ? JS_A(vm, JS_ATOM_STRING) : js_intern_ascii(vm, "default");
        jsv r;
        if (js_call(vm, ex, v, 1, &h, &r) < 0) return -1;
        if (jsv_is_obj(r)) return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert object to primitive value");
        *out = r;
        return 0;
    }
    return js_ordinary_to_primitive(vm, v, hint == 2, out);
}

int js_to_number(js_vm* vm, jsv v, double* out) {
    for (;;) {
        if (jsv_is_num(v)) {
            *out = jsv_num(v);
            return 0;
        }
        if (jsv_is_str(v)) {
            js_string* s = (js_string*) jsv_ptr(v);
            *out = js_str_to_num(s->u, s->len);
            return 0;
        }
        if (v == JSV_UNDEF) {
            *out = jsv_num(JSV_NAN);
            return 0;
        }
        if (v == JSV_NULL || v == JSV_FALSE) {
            *out = 0;
            return 0;
        }
        if (v == JSV_TRUE) {
            *out = 1;
            return 0;
        }
        if (jsv_is_sym(v)) return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert a Symbol value to a number");
        if (jsv_is_big(v)) return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert a BigInt value to a number");
        if (!jsv_is_obj(v)) {
            *out = jsv_num(JSV_NAN);
            return 0;
        }
        if (js_to_primitive(vm, v, 1, &v) < 0) return -1;
    }
}

int js_to_numeric(js_vm* vm, jsv v, jsv* out) {
    if (jsv_is_num(v) || jsv_is_big(v)) {
        *out = v;
        return 0;
    }
    if (jsv_is_obj(v)) {
        if (js_to_primitive(vm, v, 1, &v) < 0) return -1;
        if (jsv_is_big(v)) {
            *out = v;
            return 0;
        }
    }
    double d;
    if (js_to_number(vm, v, &d) < 0) return -1;
    *out = jsv_from_num(d);
    return 0;
}

int js_to_string(js_vm* vm, jsv v, jsv* out) {
    for (;;) {
        if (jsv_is_str(v)) {
            *out = v;
            return 0;
        }
        if (jsv_is_num(v)) {
            jsv s = js_num_to_str(vm, jsv_num(v));
            if (s == JSV_UNDEF) return oom(vm);
            *out = s;
            return 0;
        }
        if (jsv_is_big(v)) {
            jsv s = js_big_to_string(vm, v, 10);
            if (s == JSV_UNDEF) return -1;
            *out = s;
            return 0;
        }
        if (v == JSV_NULL) {
            *out = JS_A(vm, JS_ATOM_NULL);
            return 0;
        }
        if (v == JSV_TRUE) {
            *out = JS_A(vm, JS_ATOM_TRUE);
            return 0;
        }
        if (v == JSV_FALSE) {
            *out = JS_A(vm, JS_ATOM_FALSE);
            return 0;
        }
        if (jsv_is_sym(v)) return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert a Symbol value to a string");
        if (!jsv_is_obj(v)) {
            *out = JS_A(vm, JS_ATOM_UNDEFINED);
            return 0;
        }
        if (js_to_primitive(vm, v, 2, &v) < 0) return -1;
    }
}

static jsv wrap(js_vm* vm, int proto, uint32_t cls, jsv value) {
    js_wrapper* w = (js_wrapper*) js_obj_new(vm, vm->proto[proto], cls, sizeof(js_wrapper));
    if (!w) return JSV_UNDEF;
    w->value = value;
    return mk_obj(w);
}

int js_to_object(js_vm* vm, jsv v, jsv* out) {
    jsv r;
    if (jsv_is_obj(v)) {
        *out = v;
        return 0;
    }
    if (jsv_is_nullish(v)) return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert undefined or null to object");
    if (jsv_is_num(v)) r = wrap(vm, JS_PROTO_NUMBER, JS_CLASS_NUMBER, v);
    else if (jsv_is_str(v)) r = wrap(vm, JS_PROTO_STRING, JS_CLASS_STRING, v);
    else if (jsv_is_sym(v)) r = wrap(vm, JS_PROTO_SYMBOL, JS_CLASS_SYMBOL, v);
    else if (jsv_is_bool(v)) r = wrap(vm, JS_PROTO_BOOLEAN, JS_CLASS_BOOLEAN, v);
    else if (jsv_is_big(v)) r = wrap(vm, JS_PROTO_BIGINT, JS_CLASS_BIGINT, v);
    else return js_throw_error(vm, JS_ERR_TYPE, "Cannot convert value to object");
    if (r == JSV_UNDEF) return oom(vm);
    *out = r;
    return 0;
}

int js_to_key(js_vm* vm, jsv v, jsv* out) {
    for (;;) {
        if (jsv_is_num(v)) {
            double d = jsv_num(v);
            if (d >= 0 && d < 4294967295.0 && (double) (uint32_t) d == d) {
                *out = jsv_from_num((uint32_t) d);
                return 0;
            }
            v = js_num_to_str(vm, d);
            if (v == JSV_UNDEF) return oom(vm);
        }
        if (jsv_is_str(v)) {
            jsv a = js_intern(vm, v);
            if (a == JSV_UNDEF) return oom(vm);
            js_string* s = (js_string*) jsv_ptr(a);
            *out = (s->h.cls & JS_STR_INDEX) ? jsv_from_num(s->h.aux) : a;
            return 0;
        }
        if (jsv_is_sym(v)) {
            *out = v;
            return 0;
        }
        if (jsv_is_obj(v)) {
            if (js_to_primitive(vm, v, 2, &v) < 0) return -1;
            continue;
        }
        if (js_to_string(vm, v, &v) < 0) return -1;
    }
}

// The key as a string (index numbers printed).
static int key_string(js_vm* vm, jsv key, jsv* out) {
    if (jsv_is_num(key)) {
        jsv s = js_num_to_str(vm, jsv_num(key));
        if (s == JSV_UNDEF) return oom(vm);
        *out = s;
        return 0;
    }
    *out = key;
    return 0;
}

static uint32_t d2u32(double d) {
    if (d >= -2147483648.0 && d < 4294967296.0) return (uint32_t) (int64_t) d;
    union { double d; uint64_t u; } x = {d};
    int e = (int) ((x.u >> 52) & 0x7FF);
    if (e == 0x7FF) return 0;  // NaN, infinities
    uint64_t m = (x.u & ((1ull << 52) - 1)) | (1ull << 52);
    int sh = e - 1075;
    uint32_t r;
    if (sh >= 64) r = 0;
    else if (sh >= 0) r = (uint32_t) (m << sh);
    else if (sh > -64) r = (uint32_t) (m >> -sh);
    else r = 0;
    return (x.u >> 63) ? (uint32_t) -r : r;
}

int js_to_int32(js_vm* vm, jsv v, int32_t* out) {
    double d;
    if (jsv_is_num(v)) d = jsv_num(v);
    else if (js_to_number(vm, v, &d) < 0) return -1;
    *out = (int32_t) d2u32(d);
    return 0;
}

int js_to_uint32(js_vm* vm, jsv v, uint32_t* out) {
    double d;
    if (jsv_is_num(v)) d = jsv_num(v);
    else if (js_to_number(vm, v, &d) < 0) return -1;
    *out = d2u32(d);
    return 0;
}

int js_to_integer(js_vm* vm, jsv v, double* out) {
    double d;
    if (js_to_number(vm, v, &d) < 0) return -1;
    if (d != d) d = 0;
    d = js_trunc(d);
    *out = d == 0 ? 0 : d;
    return 0;
}

int js_to_length(js_vm* vm, jsv v, double* out) {
    double d;
    if (js_to_integer(vm, v, &d) < 0) return -1;
    if (d <= 0) d = 0;
    if (d > 9007199254740991.0) d = 9007199254740991.0;
    *out = d;
    return 0;
}

jsv js_typeof(js_vm* vm, jsv v) {
    if (jsv_is_num(v)) return JS_A(vm, JS_ATOM_NUMBER);
    if (jsv_is_str(v)) return JS_A(vm, JS_ATOM_STRING);
    if (jsv_is_sym(v)) return JS_A(vm, JS_ATOM_SYMBOL);
    if (jsv_is_big(v)) return JS_A(vm, JS_ATOM_BIGINT);
    if (jsv_is_bool(v)) return JS_A(vm, JS_ATOM_BOOLEAN);
    if (v == JSV_NULL) return JS_A(vm, JS_ATOM_OBJECT);
    if (jsv_is_obj(v)) return js_is_callable(v) ? JS_A(vm, JS_ATOM_FUNCTION) : JS_A(vm, JS_ATOM_OBJECT);
    return JS_A(vm, JS_ATOM_UNDEFINED);
}

bool js_strict_eq(jsv a, jsv b) {
    if (jsv_is_num(a) && jsv_is_num(b)) return jsv_num(a) == jsv_num(b);
    if (jsv_is_str(a) && jsv_is_str(b)) return a == b || js_str_eq(a, b);
    if (jsv_is_big(a) && jsv_is_big(b)) return js_big_eq(a, b);
    return a == b;
}

bool js_same_value(jsv a, jsv b) {
    if (jsv_is_num(a) && jsv_is_num(b)) {
        double x = jsv_num(a), y = jsv_num(b);
        if (x != x) return y != y;
        return a == b;  // bit equality separates +0 and -0
    }
    return js_strict_eq(a, b);
}

bool js_same_value_zero(jsv a, jsv b) {
    if (jsv_is_num(a) && jsv_is_num(b)) {
        double x = jsv_num(a), y = jsv_num(b);
        if (x != x) return y != y;
        return x == y;
    }
    return js_strict_eq(a, b);
}

// 0 undefined, 1 null, 2 boolean, 3 number, 4 string, 5 symbol, 6 bigint, 7 object
static int vtype(jsv v) {
    if (jsv_is_num(v)) return 3;
    if (jsv_is_str(v)) return 4;
    if (jsv_is_obj(v)) return 7;
    if (jsv_is_sym(v)) return 5;
    if (jsv_is_big(v)) return 6;
    if (jsv_is_bool(v)) return 2;
    if (v == JSV_NULL) return 1;
    return 0;
}

int js_loose_eq(js_vm* vm, jsv a, jsv b) {
    for (;;) {
        int ta = vtype(a), tb = vtype(b);
        if (ta == tb) return js_strict_eq(a, b);
        if (ta <= 1 && tb <= 1) return 1;
        if (ta <= 1 || tb <= 1) return 0;
        if (ta == 3 && tb == 4) {
            double d;
            js_to_number(vm, b, &d);
            return jsv_num(a) == d;
        }
        if (ta == 4 && tb == 3) {
            double d;
            js_to_number(vm, a, &d);
            return d == jsv_num(b);
        }
        if (ta == 6 && (tb == 3 || tb == 4)) {  // a BigInt and a number or a string
            if (tb == 3) return js_big_cmp_num(vm, a, jsv_num(b)) == 0;
            jsv n;
            int r = js_big_from_string(vm, b, &n);
            if (r <= 0) return r;
            return js_big_eq(a, n);
        }
        if (tb == 6 && (ta == 3 || ta == 4)) {
            jsv t = a;
            a = b;
            b = t;
            continue;
        }
        if (ta == 2) {
            a = jsv_from_num(a == JSV_TRUE ? 1 : 0);
            continue;
        }
        if (tb == 2) {
            b = jsv_from_num(b == JSV_TRUE ? 1 : 0);
            continue;
        }
        if (ta == 7 && tb != 7) {
            if (js_to_primitive(vm, a, 0, &a) < 0) return -1;
            continue;
        }
        if (tb == 7 && ta != 7) {
            if (js_to_primitive(vm, b, 0, &b) < 0) return -1;
            continue;
        }
        return 0;
    }
}

// ================= function objects =================

static bool define_name_length(js_vm* vm, js_object* f, jsv name, double length) {
    return js_define_value(vm, f, JS_A(vm, JS_ATOM_LENGTH), jsv_from_num(length), JS_P_CONFIGURABLE) &&
           js_define_value(vm, f, JS_A(vm, JS_ATOM_NAME), name, JS_P_CONFIGURABLE);
}

jsv js_function_new(js_vm* vm, js_code* code, js_env* env) {
    js_function* f = (js_function*) js_obj_new(vm, vm->proto[JS_PROTO_FUNCTION], JS_CLASS_FUNCTION, sizeof(js_function));
    if (!f) return JSV_UNDEF;
    f->code = code;
    f->env = env;
    f->this_val = f->home = f->new_target = f->fields = JSV_UNDEF;
    f->o.h.aux |= JS_O_CALLABLE;
    if (code->flags & JS_CODE_CTOR) f->o.h.aux |= JS_O_CONSTRUCTOR;
    if (!define_name_length(vm, &f->o, code->name, code->nparams)) return JSV_UNDEF;
    if (code->flags & JS_CODE_ASYNC) f->o.proto = vm->proto[JS_PROTO_ASYNC_FUNCTION];
    if (code->flags & JS_CODE_GENERATOR) {
        // its prototype property: the generator objects' prototype
        bool ag = (code->flags & JS_CODE_ASYNC) != 0;
        f->o.proto = vm->proto[ag ? JS_PROTO_ASYNC_GENERATOR_FUNCTION : JS_PROTO_GENERATOR_FUNCTION];
        js_object* p = js_obj_new(vm, vm->proto[ag ? JS_PROTO_ASYNC_GENERATOR : JS_PROTO_GENERATOR], JS_CLASS_OBJECT,
                                  sizeof(js_object));
        if (!p || !js_define_value(vm, &f->o, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(p), JS_P_WRITABLE)) return JSV_UNDEF;
    }
    if ((code->flags & JS_CODE_CTOR) && !(code->flags & JS_CODE_CLASS)) {  // OP_CLASS makes a class's
        jsv p = js_obj_plain(vm);
        if (p == JSV_UNDEF) return JSV_UNDEF;
        if (!js_define_value(vm, OBJ(p), JS_A(vm, JS_ATOM_CONSTRUCTOR), mk_obj(f), JS_P_WRITABLE | JS_P_CONFIGURABLE) ||
            !js_define_value(vm, &f->o, JS_A(vm, JS_ATOM_PROTOTYPE), p, JS_P_WRITABLE))
            return JSV_UNDEF;
    }
    return mk_obj(f);
}

// ---- realms ----

void js_realm_enter(js_vm* vm, js_object* realm) {
    if (!realm || realm == vm->realm) return;
    js_realm* r = (js_realm*) realm;
    vm->realm = realm;
    vm->global = r->global;
    vm->global_env = r->global_env;
    for (int i = 0; i < 64; i++) {
        vm->proto[i] = r->proto[i];
        vm->ctor[i] = r->ctor[i];
    }
    vm->eval_fn = r->eval_fn;
    vm->throw_type_error = r->throw_type_error;
}

// the current fields into the realm record
static void realm_capture(js_vm* vm, js_realm* r) {
    r->global = vm->global;
    r->global_env = vm->global_env;
    for (int i = 0; i < 64; i++) {
        r->proto[i] = vm->proto[i];
        r->ctor[i] = vm->ctor[i];
    }
    r->eval_fn = vm->eval_fn;
    r->throw_type_error = vm->throw_type_error;
}

// CreateRealm + SetRealmGlobalObject + SetDefaultGlobalBindings: fresh
// intrinsics, global object and global environment; the current realm stays
// current. NULL: out of memory.
static js_object* realm_setup(js_vm* vm) {
    js_realm* r = (js_realm*) js_obj_new(vm, 0, JS_CLASS_REALM, sizeof(js_realm));
    if (!r) return 0;
    r->o.h.aux &= ~(uint32_t) JS_O_EXTENSIBLE;
    r->eval_fn = r->throw_type_error = JSV_UNDEF;
    js_object* saved = vm->realm;
    vm->realm = &r->o;  // natives and code made now belong to it
    vm->global = 0;
    for (int i = 0; i < 64; i++) vm->proto[i] = vm->ctor[i] = 0;
    vm->eval_fn = vm->throw_type_error = JSV_UNDEF;
    js_env* ge = js_env_new(vm, JS_ENV_GLOBAL, 0, 0, 0);
    js_object* lex = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
    bool ok = ge && lex;
    if (ok) {
        ge->obj = mk_obj(lex);
        vm->global_env = ge;
        ok = js_lib_init(vm);
    }
    realm_capture(vm, r);
    vm->realm = 0;
    js_realm_enter(vm, saved);  // NULL (the first realm): stays
    return ok ? &r->o : 0;
}

js_object* js_realm_new(js_vm* vm) {
    vm->no_gc++;  // the half-made realm's intrinsics are only in vm's fields
    js_object* r = realm_setup(vm);
    vm->no_gc--;
    return r;
}

static void pop_frame(js_vm* vm) {
    js_frame* f = &vm->frames[--vm->nframes];
    js_realm_enter(vm, f->caller_realm);
}

jsv js_native_new(js_vm* vm, uint32_t id, uint32_t magic, const char* name, uint32_t length) {
    js_native* f = (js_native*) js_obj_new(vm, vm->proto[JS_PROTO_FUNCTION], JS_CLASS_NATIVE, sizeof(js_native));
    if (!f) return JSV_UNDEF;
    f->id = (uint16_t) id;
    f->magic = (uint16_t) magic;
    for (int i = 0; i < 4; i++) f->slots[i] = JSV_UNDEF;
    f->o.h.aux |= JS_O_CALLABLE;
    jsv n = js_str_from_utf8(vm, name, cstr_len(name));
    if (n == JSV_UNDEF || !define_name_length(vm, &f->o, n, length)) return JSV_UNDEF;
    return mk_obj(f);
}

// SetFunctionName with a property key; prefix "get"/"set" or NULL.
static int set_fn_name(js_vm* vm, jsv f, jsv key, const char* prefix) {
    jsv name;
    if (jsv_is_sym(key) && ((js_symbol*) jsv_ptr(key))->h.aux == JS_SYM_PRIVATE) {
        name = ((js_symbol*) jsv_ptr(key))->desc;  // "#x"
    } else if (jsv_is_sym(key)) {
        jsv d = ((js_symbol*) jsv_ptr(key))->desc;
        if (d == JSV_UNDEF) {
            name = JS_A(vm, JS_ATOM_EMPTY);
        } else {
            jsv l = js_str_from_ascii(vm, "["), r = js_str_from_ascii(vm, "]");
            if (l == JSV_UNDEF || r == JSV_UNDEF) return oom(vm);
            name = js_str_concat(vm, l, d);
            if (name != JSV_UNDEF) name = js_str_concat(vm, name, r);
        }
    } else if (key_string(vm, key, &name) < 0) {
        return -1;
    }
    if (name != JSV_UNDEF && prefix) {
        jsv p = js_str_from_ascii(vm, prefix);
        name = p == JSV_UNDEF ? p : js_str_concat(vm, p, name);
    }
    if (name == JSV_UNDEF) return oom(vm);
    if (!js_define_value(vm, OBJ(f), JS_A(vm, JS_ATOM_NAME), name, JS_P_CONFIGURABLE)) return oom(vm);
    return 0;
}

// GetFunctionRealm: the js_realm of a function object (a bound function's
// or a proxy's from its target; a revoked proxy throws); the current one
// for anything else. 0 / -1.
int js_function_realm(js_vm* vm, jsv f, js_object** out) {
    *out = vm->realm;
    for (jsv c = f; jsv_is_obj(c);) {
        js_object* o = OBJ(c);
        switch (o->h.cls) {
        case JS_CLASS_FUNCTION: *out = ((js_function*) o)->code->realm; return 0;
        case JS_CLASS_NATIVE:
            if (((js_native*) o)->realm) *out = ((js_native*) o)->realm;
            return 0;
        case JS_CLASS_BOUND: c = ((js_bound*) o)->target; break;
        case JS_CLASS_PROXY:
            if (((js_proxy*) o)->handler == JSV_NULL) return js_throw_error(vm, JS_ERR_TYPE, "constructor is a revoked proxy");
            c = ((js_proxy*) o)->target;
            break;
        default: return 0;
        }
    }
    return 0;
}

// GetPrototypeFromConstructor: ctor.prototype, or the intrinsic def of ctor's realm
int js_get_prototype_from_ctor(js_vm* vm, jsv ctor, int def, js_object** out) {
    *out = vm->proto[def];
    if (!jsv_is_obj(ctor)) return 0;
    jsv p;
    if (js_get(vm, ctor, JS_A(vm, JS_ATOM_PROTOTYPE), ctor, &p) < 0) return -1;
    if (jsv_is_obj(p)) {
        *out = OBJ(p);
        return 0;
    }
    js_object* realm;
    if (js_function_realm(vm, ctor, &realm) < 0) return -1;
    if (realm) *out = ((js_realm*) realm)->proto[def];
    return 0;
}

int js_ordinary_has_instance(js_vm* vm, jsv c, jsv v) {
    if (!js_is_callable(c)) return 0;
    if (OBJ(c)->h.cls == JS_CLASS_BOUND) return js_instance_of(vm, v, ((js_bound*) OBJ(c))->target);
    if (!jsv_is_obj(v)) return 0;
    jsv p;
    if (js_get(vm, c, JS_A(vm, JS_ATOM_PROTOTYPE), c, &p) < 0) return -1;
    if (!jsv_is_obj(p)) return js_throw_error(vm, JS_ERR_TYPE, "Function has non-object prototype in instanceof check");
    js_object* o = OBJ(v);
    for (;;) {
        if (js_get_proto(vm, o, &o) < 0) return -1;
        if (!o) return 0;
        if (o == OBJ(p)) return 1;
    }
}

int js_instance_of(js_vm* vm, jsv v, jsv target) {
    if (!jsv_is_obj(target)) return js_throw_error(vm, JS_ERR_TYPE, "Right-hand side of 'instanceof' is not an object");
    jsv h;
    if (js_get(vm, target, vm->sym[JS_SYM_HAS_INSTANCE], target, &h) < 0) return -1;
    if (!jsv_is_nullish(h)) {
        if (!js_is_callable(h)) return js_throw_error(vm, JS_ERR_TYPE, "Symbol.hasInstance is not a function");
        jsv r;
        if (js_call(vm, h, target, 1, &v, &r) < 0) return -1;
        return js_to_bool(r);
    }
    if (!js_is_callable(target)) return js_throw_error(vm, JS_ERR_TYPE, "Right-hand side of 'instanceof' is not callable");
    return js_ordinary_has_instance(vm, target, v);
}

// ================= environments and names =================

#define new_env js_env_new
js_env* js_env_new(js_vm* vm, uint32_t kind, uint32_t size, js_scope_names* names, js_env* parent) {
    js_env* e = (js_env*) js_cell_alloc(vm, JS_CELL_ENV, sizeof(js_env) + (uint64_t) size * 8);
    if (!e) return 0;
    e->h.cls = (uint16_t) kind;
    e->h.aux = size;
    e->names = names;
    e->parent = parent;
    e->obj = JSV_UNDEF;
    for (uint32_t i = 0; i < size; i++) e->slots[i] = JSV_UNDEF;
    return e;
}

enum { NR_NONE, NR_SLOT, NR_OBJ, NR_GLEX };
typedef struct {
    int kind;
    js_env* env;
    uint32_t slot;
    uint32_t flags;  // slots: 1 const, 2 the callee of a named function expression
    jsv obj;
    bool with;       // the object of a with statement (the call's this)
} nref;

// ResolveBinding: 1 found, 0 not, -1 exception.
static int lookup(js_vm* vm, js_env* e, jsv name, nref* r) {
    r->kind = NR_NONE;
    r->with = false;
    r->flags = 0;
    r->obj = JSV_UNDEF;
    for (; e; e = e->parent) {
        uint32_t kind = e->h.cls;
        if (kind == JS_ENV_WITH) {
            int h = js_has(vm, OBJ(e->obj), name);
            if (h < 0) return -1;
            if (!h) continue;
            jsv u;
            if (js_get(vm, e->obj, vm->sym[JS_SYM_UNSCOPABLES], e->obj, &u) < 0) return -1;
            if (jsv_is_obj(u)) {
                jsv b;
                if (js_get(vm, u, name, u, &b) < 0) return -1;
                if (js_to_bool(b)) continue;
            }
            r->kind = NR_OBJ;
            r->obj = e->obj;
            r->with = true;
            return 1;
        }
        if (kind == JS_ENV_GLOBAL) {
            if (js_own_prop(OBJ(e->obj), name)) {
                r->kind = NR_GLEX;
                r->obj = e->obj;
                return 1;
            }
            int h = js_has(vm, vm->global, name);
            if (h < 0) return -1;
            if (h) {
                r->kind = NR_OBJ;
                r->obj = mk_obj(vm->global);
                r->with = false;
                return 1;
            }
            continue;
        }
        if (e->names) {
            uint32_t n = e->names->h.aux;
            for (uint32_t i = 0; i < n; i++) {
                if (e->names->names[i] == name) {
                    r->kind = NR_SLOT;
                    r->env = e;
                    r->slot = i;
                    r->flags = (uint32_t) jsv_num(e->names->names[n + i]);
                    return 1;
                }
            }
        }
        if (kind == JS_ENV_FUNC && jsv_is_obj(e->obj) && js_own_prop(OBJ(e->obj), name)) {
            r->kind = NR_OBJ;
            r->obj = e->obj;
            r->with = false;
            return 1;
        }
    }
    return 0;
}

static int tdz_error(js_vm* vm, jsv name) {
    return js_throw_error_v(vm, JS_ERR_REFERENCE, "Cannot access before initialization: ", name);
}

// A resolved reference kept on the operand stack (OP_REF_NAME): base is the
// binding's environment (a slot), object or global lexical holder; aux
// packs kind, with, flags and slot.
static void ref_pack(nref* r, jsv* base, jsv* aux) {
    *base = r->kind == NR_SLOT ? mk_obj(r->env) : r->kind == NR_NONE ? JSV_UNDEF : r->obj;
    *aux = jsv_from_num((double) r->kind + (r->with ? 4 : 0) + 8.0 * (r->flags & 7) +
                        (r->kind == NR_SLOT ? 64.0 * r->slot : 0));
}

static void ref_unpack(jsv base, jsv aux, nref* r) {
    uint64_t a = (uint64_t) jsv_num(aux);
    r->kind = (int) (a & 3);
    r->with = (a & 4) != 0;
    r->flags = (uint32_t) ((a >> 3) & 7);
    r->slot = (uint32_t) (a >> 6);
    r->env = r->kind == NR_SLOT ? (js_env*) jsv_ptr(base) : 0;
    r->obj = base;
}

static int ref_get(js_vm* vm, nref* r, jsv name, jsv* out, bool strict) {
    switch (r->kind) {
    case NR_SLOT: {
        jsv v = r->env->slots[r->slot];
        if (v == JSV_UNINIT) return tdz_error(vm, name);
        *out = v;
        return 0;
    }
    case NR_GLEX: {
        js_prop* p = js_own_prop(OBJ(r->obj), name);
        if (!p || p->value == JSV_UNINIT) return tdz_error(vm, name);
        *out = p->value;
        return 0;
    }
    case NR_OBJ:
        if (r->with) {
            // GetBindingValue of an object environment: the binding may be gone
            int h = js_has(vm, OBJ(r->obj), name);
            if (h < 0) return -1;
            if (!h) {
                if (strict) return throw_named(vm, JS_ERR_REFERENCE, name, " is not defined");
                *out = JSV_UNDEF;
                return 0;
            }
        }
        return js_get(vm, r->obj, name, r->obj, out);
    }
    return throw_named(vm, JS_ERR_REFERENCE, name, " is not defined");
}

static int ref_set(js_vm* vm, nref* r, jsv name, jsv v, bool strict) {
    switch (r->kind) {
    case NR_SLOT:
        if (r->env->slots[r->slot] == JSV_UNINIT) return tdz_error(vm, name);
        if (r->flags == 1) return js_throw_error(vm, JS_ERR_TYPE, "Assignment to constant variable.");
        if (r->flags == 2) return strict ? js_throw_error(vm, JS_ERR_TYPE, "Assignment to constant variable.") : 0;
        r->env->slots[r->slot] = v;
        return 0;
    case NR_GLEX: {
        js_prop* p = js_own_prop(OBJ(r->obj), name);
        if (!p || p->value == JSV_UNINIT) return tdz_error(vm, name);
        if (!(p->attrs & JS_P_WRITABLE)) return js_throw_error(vm, JS_ERR_TYPE, "Assignment to constant variable.");
        p->value = v;
        return 0;
    }
    case NR_OBJ: {
        if (strict || r->with) {
            // SetMutableBinding of an object environment: the binding may be gone
            int h = js_has(vm, OBJ(r->obj), name);
            if (h < 0) return -1;
            if (!h && strict) return throw_named(vm, JS_ERR_REFERENCE, name, " is not defined");
        }
        return js_set(vm, r->obj, name, v, r->obj, strict) < 0 ? -1 : 0;
    }
    }
    if (strict) return throw_named(vm, JS_ERR_REFERENCE, name, " is not defined");
    return js_set(vm, mk_obj(vm->global), name, v, mk_obj(vm->global), false) < 0 ? -1 : 0;
}

// The variable environment of eval / script var declarations.
static js_env* var_env(js_env* e) {
    while (e && e->h.cls != JS_ENV_FUNC && e->h.cls != JS_ENV_GLOBAL) e = e->parent;
    return e;
}

static bool names_have(js_env* e, jsv name, uint32_t* slot) {
    if (!e->names) return false;
    uint32_t n = e->names->h.aux;
    for (uint32_t i = 0; i < n; i++) {
        if (e->names->names[i] == name) {
            *slot = i;
            return true;
        }
    }
    return false;
}

// the kind flag scope_names() gave a slot's binding: 1 const, 3 other
// lexical, 4 a catch parameter; -1 when e has no such name
static int name_kind(js_env* e, jsv name) {
    uint32_t slot;
    if (!names_have(e, name, &slot)) return -1;
    return (int) jsv_num(e->names->names[e->names->h.aux + slot]);
}

// Sloppy eval code's var (or Annex B function) name meets a binding of
// the caller: in a block between it and the variable environment (a catch
// parameter doesn't count, B.3.4), or a lexical one of the variable
// environment itself (a function's top-level let / const / class).
// Called from parameter expressions, the parameters (and the arguments
// object) are an environment of their own between the eval and its
// variable environment: their names conflict too.
static bool eval_var_conflict(js_vm* vm, js_env* env, js_env* ve, jsv name, int params) {
    if (params == 2 && name == JS_A(vm, JS_ATOM_ARGUMENTS)) return true;
    for (js_env* e = env; e; e = e->parent) {
        if (e->h.cls == JS_ENV_WITH) continue;
        int k = name_kind(e, name);
        if (e == ve) return k == 1 || k == 3 || (params && k == 5);
        if (k >= 0 && k != 4) return true;
    }
    return false;
}

static int env_obj(js_vm* vm, js_env* e) {
    if (jsv_is_obj(e->obj)) return 0;
    js_object* o = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
    if (!o) return oom(vm);
    e->obj = mk_obj(o);
    return 0;
}

static int redeclared(js_vm* vm, jsv name) {
    return js_throw_error_v(vm, JS_ERR_SYNTAX, "Identifier has already been declared: ", name);
}

// var x (script or sloppy eval code)
static int decl_var(js_vm* vm, js_env* env, jsv name, bool eval, int params) {
    js_env* e = var_env(env);
    uint32_t slot;
    if (!e) return 0;
    if (eval && eval_var_conflict(vm, env, e, name, params)) return redeclared(vm, name);
    if (e->h.cls == JS_ENV_FUNC) {
        if (names_have(e, name, &slot)) return 0;
        if (env_obj(vm, e) < 0) return -1;
        if (js_own_prop(OBJ(e->obj), name)) return 0;
        return js_define_value(vm, OBJ(e->obj), name, JSV_UNDEF, JS_P_DEFAULT) ? 0 : oom(vm);
    }
    if (js_own_prop(OBJ(e->obj), name)) return redeclared(vm, name);
    js_desc d;
    int r = js_get_own(vm, vm->global, name, &d);
    if (r < 0) return -1;
    if (r) return 0;
    if (!(vm->global->h.aux & JS_O_EXTENSIBLE)) return js_throw_error(vm, JS_ERR_TYPE, "global object is not extensible");
    uint32_t attrs = JS_P_WRITABLE | JS_P_ENUMERABLE | (eval ? JS_P_CONFIGURABLE : 0);
    return js_define_value(vm, vm->global, name, JSV_UNDEF, attrs) ? 0 : oom(vm);
}

// function f() {} (script or sloppy eval code)
static int decl_func(js_vm* vm, js_env* env, jsv name, jsv f, bool eval) {
    js_env* e = var_env(env);
    uint32_t slot;
    if (!e) return 0;
    if (e->h.cls == JS_ENV_FUNC) {
        if (names_have(e, name, &slot)) {
            e->slots[slot] = f;
            return 0;
        }
        if (env_obj(vm, e) < 0) return -1;
        return js_define_value(vm, OBJ(e->obj), name, f, JS_P_DEFAULT) ? 0 : oom(vm);
    }
    if (js_own_prop(OBJ(e->obj), name)) return redeclared(vm, name);
    js_desc d;
    int r = js_get_own(vm, vm->global, name, &d);
    if (r < 0) return -1;
    if (!r || (d.attrs & JS_P_CONFIGURABLE)) {
        if (!r && !(vm->global->h.aux & JS_O_EXTENSIBLE))
            return js_throw_error(vm, JS_ERR_TYPE, "global object is not extensible");
        js_desc nd = {.value = f, .attrs = JS_P_WRITABLE | JS_P_ENUMERABLE | (eval ? JS_P_CONFIGURABLE : 0),
                      .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
        return js_define(vm, vm->global, name, &nd, true) < 0 ? -1 : 0;
    }
    if ((d.has & JS_D_GET) || (d.attrs & (JS_P_WRITABLE | JS_P_ENUMERABLE)) != (JS_P_WRITABLE | JS_P_ENUMERABLE))
        return js_throw_error_v(vm, JS_ERR_TYPE, "Cannot redefine global function: ", name);
    return js_set(vm, mk_obj(vm->global), name, f, mk_obj(vm->global), true) < 0 ? -1 : 0;
}

// Annex B (B.3.2.2, B.3.2.3): a sloppy script's or eval's block function
// also gets a var binding - unless a lexical declaration of the global
// scope, or (eval) a binding between the eval and its variable environment,
// has the name, or the global object can't take it. *ok: it got one.
static int decl_annexb(js_vm* vm, js_env* env, jsv name, bool eval, bool* ok) {
    js_env* ve = var_env(env);
    *ok = false;
    if (!ve || (eval && eval_var_conflict(vm, env, ve, name, 0))) return 0;
    if (ve->h.cls == JS_ENV_FUNC) {
        *ok = true;
        return decl_var(vm, env, name, eval, 0);
    }
    if (js_own_prop(OBJ(ve->obj), name)) return 0;
    js_desc d;
    int r = js_get_own(vm, vm->global, name, &d);
    if (r < 0) return -1;
    if (!r) {
        if (!(vm->global->h.aux & JS_O_EXTENSIBLE)) return 0;
        uint32_t attrs = JS_P_WRITABLE | JS_P_ENUMERABLE | (eval ? JS_P_CONFIGURABLE : 0);
        if (!js_define_value(vm, vm->global, name, JSV_UNDEF, attrs)) return oom(vm);
    }
    *ok = true;
    return 0;
}

// the variable environment's binding of name = v
static int set_var(js_vm* vm, js_env* env, jsv name, jsv v) {
    js_env* e = var_env(env);
    uint32_t slot;
    if (!e) return 0;
    if (e->h.cls == JS_ENV_FUNC) {
        if (names_have(e, name, &slot)) {
            e->slots[slot] = v;
            return 0;
        }
        if (env_obj(vm, e) < 0) return -1;
        return js_set(vm, e->obj, name, v, e->obj, false) < 0 ? -1 : 0;
    }
    jsv g = mk_obj(vm->global);
    return js_set(vm, g, name, v, g, false) < 0 ? -1 : 0;
}

// let / const / class at the top of a script
static int decl_lex(js_vm* vm, jsv name, bool is_const) {
    js_object* lex = OBJ(vm->global_env->obj);
    if (js_own_prop(lex, name)) return redeclared(vm, name);
    js_desc d;
    int r = js_get_own(vm, vm->global, name, &d);
    if (r < 0) return -1;
    if (r && !(d.attrs & JS_P_CONFIGURABLE)) return redeclared(vm, name);
    return js_define_value(vm, lex, name, JSV_UNINIT, is_const ? 0 : JS_P_WRITABLE) ? 0 : oom(vm);
}

// ================= calls =================

static int run(js_vm* vm, jsv* out);

// A frame for fn; its actual arguments are vm->stack[args .. args + argc)
// and vm->sp == args + argc.
static int push_frame(js_vm* vm, js_function* fn, jsv this_val, uint32_t argc, uint32_t args, jsv new_target,
                      bool construct, bool boundary, uint32_t ret_sp) {
    js_code* k = fn->code;
    if (vm->nframes >= JS_MAX_FRAMES) return stack_overflow(vm);
    uint32_t base = args + argc;
    if ((uint64_t) base + k->nlocals + k->maxstack + 16 > JS_STACK_SLOTS) return stack_overflow(vm);
    jsv* S = vm->stack;
    for (uint32_t i = 0; i < k->nlocals; i++) S[base + i] = i < k->nargs && i < argc ? S[args + i] : JSV_UNDEF;
    js_object* caller_realm = vm->realm;
    js_realm_enter(vm, k->realm);  // OrdinaryCallBindThis uses the callee's realm
    if (k->flags & JS_CODE_ARROW) {
        this_val = fn->this_val;
        new_target = fn->new_target;
    } else if (!(k->flags & JS_CODE_STRICT)) {
        if (jsv_is_nullish(this_val)) this_val = mk_obj(vm->global);
        else if (!jsv_is_obj(this_val) && js_to_object(vm, this_val, &this_val) < 0) {
            js_realm_enter(vm, caller_realm);
            return -1;
        }
    }
    js_frame* f = &vm->frames[vm->nframes++];
    *f = (js_frame) {0};
    f->caller_realm = caller_realm;
    f->code = k;
    f->func = fn;
    f->base = base;
    f->sp_base = base + k->nlocals;
    f->argc = argc;
    f->args = args;
    f->env = fn->env;
    f->this_val = this_val;
    f->new_target = construct ? new_target : (k->flags & JS_CODE_ARROW) ? new_target : JSV_UNDEF;
    f->construct = construct;
    f->native_boundary = boundary;
    f->ret_sp = ret_sp;
    vm->sp = base + k->nlocals;
    return 0;
}

// [[Call]] / [[Construct]] of any function object, from native code.
static int call_value(js_vm* vm, jsv f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, bool construct,
                      jsv* out) {
    js_object* o = OBJ(f);
    if (vm->native_depth >= JS_MAX_NATIVE_DEPTH) return stack_overflow(vm);
    switch (o->h.cls) {
    case JS_CLASS_PROXY: {
        vm->native_depth++;
        int r = construct ? js_proxy_construct(vm, o, argc, argv, new_target, out) : js_proxy_call(vm, o, this_val, argc, argv, out);
        vm->native_depth--;
        return r;
    }
    case JS_CLASS_NATIVE: {
        vm->native_depth++;
        js_object* caller_realm = vm->realm;
        js_realm_enter(vm, ((js_native*) o)->realm);
        int r = js_native_call(vm, (js_native*) o, this_val, argc, argv, construct ? new_target : JSV_UNDEF, out);
        js_realm_enter(vm, caller_realm);
        vm->native_depth--;
        return r;
    }
    case JS_CLASS_BOUND: {
        js_bound* b = (js_bound*) o;
        uint32_t n = b->argc + argc, at = vm->sp;
        if ((uint64_t) at + n + 16 > JS_STACK_SLOTS) return stack_overflow(vm);
        for (uint32_t i = 0; i < b->argc; i++) vm->stack[at + i] = b->argv[i];
        for (uint32_t i = 0; i < argc; i++) vm->stack[at + b->argc + i] = argv[i];
        vm->sp = at + n;
        int r;
        vm->native_depth++;
        if (construct) r = js_construct(vm, b->target, n, &vm->stack[at], new_target == f ? b->target : new_target, out);
        else r = call_value(vm, b->target, b->this_val, n, &vm->stack[at], JSV_UNDEF, false, out);
        vm->native_depth--;
        vm->sp = at;
        return r;
    }
    case JS_CLASS_FUNCTION: {
        js_function* fn = (js_function*) o;
        if (!construct && (o->h.aux & JS_O_CLASS_CTOR)) {
            // [[Call]] step 2: the TypeError comes from the callee's realm
            js_object* caller_realm = vm->realm;
            js_realm_enter(vm, fn->code->realm);
            js_throw_error(vm, JS_ERR_TYPE, "Class constructor cannot be invoked without 'new'");
            js_realm_enter(vm, caller_realm);
            return -1;
        }
        uint32_t at = vm->sp;
        if ((uint64_t) at + argc + 16 > JS_STACK_SLOTS) return stack_overflow(vm);
        for (uint32_t i = 0; i < argc; i++) vm->stack[at + i] = argv[i];
        vm->sp = at + argc;
        if (push_frame(vm, fn, this_val, argc, at, new_target, construct, true, at) < 0) {
            vm->sp = at;
            return -1;
        }
        vm->native_depth++;
        int r = run(vm, out);
        vm->native_depth--;
        return r;
    }
    }
    return js_throw_error(vm, JS_ERR_TYPE, "not a function");
}

int js_call(js_vm* vm, jsv f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    if (!js_is_callable(f)) return js_throw_error(vm, JS_ERR_TYPE, "not a function");
    *out = JSV_UNDEF;
    return call_value(vm, f, this_val, argc, argv, JSV_UNDEF, false, out);
}

int js_construct(js_vm* vm, jsv f, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    if (!js_is_constructor(f)) return js_throw_error(vm, JS_ERR_TYPE, "not a constructor");
    *out = JSV_UNDEF;
    jsv this_val = JSV_UNDEF;
    if (OBJ(f)->h.cls == JS_CLASS_FUNCTION && !(((js_function*) OBJ(f))->code->flags & JS_CODE_DERIVED)) {
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_OBJECT, &proto) < 0) return -1;
        js_object* o = js_obj_new(vm, proto, JS_CLASS_OBJECT, sizeof(js_object));
        if (!o) return oom(vm);
        this_val = mk_obj(o);
    }
    return call_value(vm, f, this_val, argc, argv, new_target, true, out);
}

static int run_code(js_vm* vm, js_code* code, js_env* env, jsv this_val, js_function* fn, jsv new_target, jsv* out);

int js_run_module_code(js_vm* vm, js_code* code, js_env* env, jsv* out) {
    return run_code(vm, code, env, JSV_UNDEF, 0, JSV_UNDEF, out);
}

// Runs script or eval code in env with this; direct eval code also gets its caller's function (for
// super) and new.target.
static int run_code(js_vm* vm, js_code* code, js_env* env, jsv this_val, js_function* fn, jsv new_target, jsv* out) {
    if (vm->nframes >= JS_MAX_FRAMES || vm->native_depth >= JS_MAX_NATIVE_DEPTH) return stack_overflow(vm);
    uint32_t base = vm->sp;
    if ((uint64_t) base + code->nlocals + code->maxstack + 16 > JS_STACK_SLOTS) return stack_overflow(vm);
    for (uint32_t i = 0; i < code->nlocals; i++) vm->stack[base + i] = JSV_UNDEF;
    js_frame* f = &vm->frames[vm->nframes++];
    *f = (js_frame) {0};
    f->caller_realm = vm->realm;
    js_realm_enter(vm, code->realm);
    f->code = code;
    f->base = base;
    f->sp_base = base + code->nlocals;
    f->args = base;
    f->env = env;
    f->this_val = this_val;
    f->func = fn;
    f->new_target = new_target;
    f->native_boundary = true;
    f->ret_sp = base;
    vm->sp = base + code->nlocals;
    vm->native_depth++;
    int r = run(vm, out);
    vm->native_depth--;
    return r;
}

// ================= the arguments object =================

static jsv make_arguments(js_vm* vm, js_frame* fr, const uint8_t* ops, uint32_t n) {
    bool mapped = n != 0xFFFFFFFFu;
    js_arguments* a = (js_arguments*) js_obj_new(vm, vm->proto[JS_PROTO_OBJECT],
                                                 mapped ? JS_CLASS_MAPPED_ARGUMENTS : JS_CLASS_ARGUMENTS,
                                                 sizeof(js_arguments));
    if (!a) return JSV_UNDEF;
    uint32_t argc = fr->argc;
    for (uint32_t i = 0; i < argc; i++)
        if (!js_define_value(vm, &a->o, jsv_from_num(i), vm->stack[fr->args + i], JS_P_DEFAULT)) return JSV_UNDEF;
    if (!js_define_value(vm, &a->o, JS_A(vm, JS_ATOM_LENGTH), jsv_from_num(argc), JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return JSV_UNDEF;
    jsv values = vm->proto[JS_PROTO_ARRAY] ? js_get_simple(vm, mk_obj(vm->proto[JS_PROTO_ARRAY]), js_intern_ascii(vm, "values"))
                                          : JSV_UNDEF;
    if (js_is_callable(values) &&
        !js_define_value(vm, &a->o, vm->sym[JS_SYM_ITERATOR], values, JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return JSV_UNDEF;
    if (mapped) {
        if (!js_define_value(vm, &a->o, JS_A(vm, JS_ATOM_CALLEE), mk_obj(fr->func), JS_P_WRITABLE | JS_P_CONFIGURABLE))
            return JSV_UNDEF;
        uint32_t nm = n < argc ? n : argc;
        a->env = fr->env;
        a->nmapped = nm;
        if (nm) {
            a->map = (uint32_t*) js_buf_alloc(vm, (uint64_t) nm * 4);
            if (!a->map) return JSV_UNDEF;
            for (uint32_t i = 0; i < nm; i++) a->map[i] = rd32(ops + 4 * i);
        }
    } else {
        if (!js_define_accessor(vm, &a->o, JS_A(vm, JS_ATOM_CALLEE), vm->throw_type_error, vm->throw_type_error, 0))
            return JSV_UNDEF;
    }
    return mk_obj(a);
}

// ================= operators =================

static int op_add(js_vm* vm, jsv a, jsv b, jsv* out) {
    if (jsv_is_num(a) && jsv_is_num(b)) {
        *out = jsv_from_num(jsv_num(a) + jsv_num(b));
        return 0;
    }
    if (js_to_primitive(vm, a, 0, &a) < 0 || js_to_primitive(vm, b, 0, &b) < 0) return -1;
    if (jsv_is_str(a) || jsv_is_str(b)) {
        if (js_to_string(vm, a, &a) < 0 || js_to_string(vm, b, &b) < 0) return -1;
        jsv r = js_str_concat(vm, a, b);
        if (r == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
        *out = r;
        return 0;
    }
    if (js_to_numeric(vm, a, &a) < 0 || js_to_numeric(vm, b, &b) < 0) return -1;
    if (jsv_is_big(a) || jsv_is_big(b)) {
        if (!jsv_is_big(a) || !jsv_is_big(b))
            return js_throw_error(vm, JS_ERR_TYPE, "Cannot mix BigInt and other types, use explicit conversions");
        return js_big_binop(vm, JS_BIG_ADD, a, b, out);
    }
    *out = jsv_from_num(jsv_num(a) + jsv_num(b));
    return 0;
}

int js_to_bigint(js_vm* vm, jsv v, jsv* out) {
    if (js_to_primitive(vm, v, 1, &v) < 0) return -1;
    if (jsv_is_big(v)) {
        *out = v;
        return 0;
    }
    if (jsv_is_bool(v)) {
        *out = js_big_from_u64(vm, v == JSV_TRUE, false);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    if (jsv_is_str(v)) {
        int r = js_big_from_string(vm, v, out);
        if (r < 0) return -1;
        if (!r) return js_throw_error(vm, JS_ERR_SYNTAX, "Cannot convert string to a BigInt");
        return 0;
    }
    return js_throw_error_v(vm, JS_ERR_TYPE, "Cannot convert to a BigInt: ", js_typeof(vm, v));
}

static int op_arith(js_vm* vm, uint8_t op, jsv a, jsv b, jsv* out) {
    if (!jsv_is_num(a) || !jsv_is_num(b)) {
        if (js_to_numeric(vm, a, &a) < 0 || js_to_numeric(vm, b, &b) < 0) return -1;
        if (jsv_is_big(a) || jsv_is_big(b)) {
            if (!jsv_is_big(a) || !jsv_is_big(b))
                return js_throw_error(vm, JS_ERR_TYPE, "Cannot mix BigInt and other types, use explicit conversions");
            int bo = op == OP_SUB ? JS_BIG_SUB : op == OP_MUL ? JS_BIG_MUL : op == OP_DIV ? JS_BIG_DIV
                   : op == OP_MOD ? JS_BIG_MOD : op == OP_EXP ? JS_BIG_EXP : op == OP_SHL ? JS_BIG_SHL
                   : op == OP_SAR ? JS_BIG_SAR : op == OP_SHR ? JS_BIG_SHR : op == OP_BAND ? JS_BIG_AND
                   : op == OP_BOR ? JS_BIG_OR : JS_BIG_XOR;
            return js_big_binop(vm, bo, a, b, out);
        }
    }
    double x, y;
    if (jsv_is_num(a)) x = jsv_num(a);
    else if (js_to_number(vm, a, &x) < 0) return -1;
    if (jsv_is_num(b)) y = jsv_num(b);
    else if (js_to_number(vm, b, &y) < 0) return -1;
    double r = 0;
    switch (op) {
    case OP_SUB: r = x - y; break;
    case OP_MUL: r = x * y; break;
    case OP_DIV: r = x / y; break;
    case OP_MOD: r = js_fmod(x, y); break;
    case OP_EXP: r = js_pow(x, y); break;
    default: {
        int32_t i = (int32_t) d2u32(x);
        uint32_t u = d2u32(x), s = d2u32(y) & 31;
        int32_t j = (int32_t) d2u32(y);
        switch (op) {
        case OP_SHL: r = (int32_t) (u << s); break;
        case OP_SAR: r = i >> s; break;
        case OP_SHR: r = u >> s; break;
        case OP_BAND: r = i & j; break;
        case OP_BOR: r = i | j; break;
        case OP_BXOR: r = i ^ j; break;
        }
    }
    }
    *out = jsv_from_num(r);
    return 0;
}

// IsLessThan(a, b): 1 true, 0 false, 2 undefined (NaN), -1 exception
static int less_than(js_vm* vm, jsv a, jsv b, bool left_first) {
    if (jsv_is_num(a) && jsv_is_num(b)) {
        double x = jsv_num(a), y = jsv_num(b);
        if (x != x || y != y) return 2;
        return x < y;
    }
    if (left_first) {
        if (js_to_primitive(vm, a, 1, &a) < 0 || js_to_primitive(vm, b, 1, &b) < 0) return -1;
    } else {
        if (js_to_primitive(vm, b, 1, &b) < 0 || js_to_primitive(vm, a, 1, &a) < 0) return -1;
    }
    if (jsv_is_str(a) && jsv_is_str(b)) return js_str_cmp(a, b) < 0;
    if ((jsv_is_big(a) && jsv_is_str(b)) || (jsv_is_str(a) && jsv_is_big(b))) {
        jsv n;
        int r = js_big_from_string(vm, jsv_is_str(a) ? a : b, &n);
        if (r <= 0) return r < 0 ? -1 : 2;
        return jsv_is_str(a) ? js_big_cmp(n, b) < 0 : js_big_cmp(a, n) < 0;
    }
    if (js_to_numeric(vm, a, &a) < 0 || js_to_numeric(vm, b, &b) < 0) return -1;
    if (jsv_is_big(a) && jsv_is_big(b)) return js_big_cmp(a, b) < 0;
    if (jsv_is_big(a)) {
        int c = js_big_cmp_num(vm, a, jsv_num(b));
        return c == 2 ? 2 : c < 0;
    }
    if (jsv_is_big(b)) {
        int c = js_big_cmp_num(vm, b, jsv_num(a));
        return c == 2 ? 2 : c > 0;
    }
    double x = jsv_num(a), y = jsv_num(b);
    if (x != x || y != y) return 2;
    return x < y;
}

// ================= the interpreter =================

static int for_in_next(js_vm* vm, js_for_in* it, jsv* key) {
    for (;;) {
        if (it->obj == JSV_UNDEF) return 0;
        if (it->keys == JSV_UNDEF) {
            if (js_own_keys(vm, OBJ(it->obj), &it->keys, JS_KEYS_STRINGS) < 0) return -1;
            it->pos = 0;
        }
        js_object* ka = OBJ(it->keys);
        if (it->pos >= ka->length) {
            js_object* p;
            if (js_get_proto(vm, OBJ(it->obj), &p) < 0) return -1;
            it->obj = p ? mk_obj(p) : JSV_UNDEF;
            it->keys = JSV_UNDEF;
            continue;
        }
        jsv k = ka->elems[it->pos++];
        js_desc d;
        if (it->visited != JSV_UNDEF) {
            int seen = js_get_own(vm, OBJ(it->visited), k, &d);
            if (seen < 0) return -1;
            if (seen) continue;
        }
        int r = js_get_own(vm, OBJ(it->obj), k, &d);
        if (r < 0) return -1;
        if (!r) continue;  // deleted meanwhile
        if (OBJ(it->obj)->proto || OBJ(it->obj)->h.cls == JS_CLASS_PROXY) {
            if (it->visited == JSV_UNDEF) {
                js_object* v = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
                if (!v) return oom(vm);
                it->visited = mk_obj(v);
            }
            if (!js_define_value(vm, OBJ(it->visited), k, JSV_TRUE, JS_P_DEFAULT)) return oom(vm);
        }
        if (!(d.attrs & JS_P_ENUMERABLE)) continue;
        if (key_string(vm, k, key) < 0) return -1;
        return 1;
    }
}

static int step_limit(js_vm* vm) {
    vm->interrupted = true;
    return js_throw_error(vm, JS_ERR_RANGE, "step limit reached");
}

// ================= iteration =================

// GetIterator(v, sync)
int js_get_iterator(js_vm* vm, jsv v, jsv* iter, jsv* next) {
    jsv m;
    if (jsv_is_nullish(v)) return js_throw_error_v(vm, JS_ERR_TYPE, "not iterable: ", js_typeof(vm, v));
    if (js_get(vm, v, vm->sym[JS_SYM_ITERATOR], v, &m) < 0) return -1;
    if (!js_is_callable(m)) return js_throw_error_v(vm, JS_ERR_TYPE, "not iterable: ", js_typeof(vm, v));
    jsv it;
    if (js_call(vm, m, v, 0, 0, &it) < 0) return -1;
    if (!jsv_is_obj(it)) return js_throw_error(vm, JS_ERR_TYPE, "Result of the Symbol.iterator method is not an object");
    if (js_get(vm, it, JS_A(vm, JS_ATOM_NEXT), it, next) < 0) return -1;
    *iter = it;
    return 0;
}

// IteratorStep + IteratorValue: *done, else *value
int js_iter_step(js_vm* vm, jsv iter, jsv next, jsv* value, bool* done) {
    jsv r;
    if (js_call(vm, next, iter, 0, 0, &r) < 0) return -1;
    if (!jsv_is_obj(r)) return js_throw_error(vm, JS_ERR_TYPE, "Iterator result is not an object");
    jsv d;
    if (js_get(vm, r, JS_A(vm, JS_ATOM_DONE), r, &d) < 0) return -1;
    *done = js_to_bool(d);
    *value = JSV_UNDEF;
    if (*done) return 0;
    return js_get(vm, r, JS_A(vm, JS_ATOM_VALUE), r, value);
}

// IteratorClose: a normal completion calls return() and checks its
// result; a throw completion keeps the pending exception whatever happens.
int js_iter_close(js_vm* vm, jsv iter, bool throwing) {
    jsv exc = vm->exc;
    bool had = vm->has_exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    jsv m, r;
    int st = js_get(vm, iter, JS_A(vm, JS_ATOM_RETURN), iter, &m);
    if (st == 0 && !jsv_is_nullish(m)) {
        if (!js_is_callable(m)) st = js_throw_error(vm, JS_ERR_TYPE, "iterator return is not a function");
        else st = js_call(vm, m, iter, 0, 0, &r);
        if (st == 0 && !jsv_is_obj(r)) st = js_throw_error(vm, JS_ERR_TYPE, "Iterator result is not an object");
    }
    if (throwing) {
        vm->exc = exc;
        vm->has_exc = had;
        return 0;
    }
    return st;
}

// CopyDataProperties(target, src, excluded keys - an array's elements, or none)
int js_copy_data(js_vm* vm, js_object* target, jsv src, js_object* excluded) {
    if (jsv_is_nullish(src)) return 0;
    jsv o, keys;
    if (js_to_object(vm, src, &o) < 0) return -1;
    if (js_own_keys(vm, OBJ(o), &keys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
    js_object* ka = OBJ(keys);
    for (uint32_t i = 0; i < ka->elen; i++) {
        jsv key = ka->elems[i];
        bool skip = false;
        if (excluded)
            for (uint32_t j = 0; j < excluded->elen && !skip; j++) skip = excluded->elems[j] == key;
        if (skip) continue;
        js_desc d;
        int r = js_get_own(vm, OBJ(o), key, &d);
        if (r < 0) return -1;
        if (!r || !(d.attrs & JS_P_ENUMERABLE)) continue;
        jsv v;
        if (js_get(vm, o, key, o, &v) < 0) return -1;
        js_desc nd = {.value = v, .attrs = JS_P_WRITABLE | JS_P_ENUMERABLE | JS_P_CONFIGURABLE,
                      .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
        if (js_define(vm, target, key, &nd, true) < 0) return -1;
    }
    return 0;
}

// the values of an iterable appended to the array a
static int spread_into(js_vm* vm, js_object* a, jsv v) {
    jsv iter, next, x;
    bool done;
    if (js_get_iterator(vm, v, &iter, &next) < 0) return -1;
    for (;;) {
        if (js_iter_step(vm, iter, next, &x, &done) < 0) return -1;
        if (done) return 0;
        if (!js_array_push(vm, a, x)) return oom(vm);
    }
}

// an iteration record kept in two locals: the iterator (undefined once
// done, so nothing closes it) and its next method
static int iter_next_local(js_vm* vm, jsv* L, uint32_t it, uint32_t nx, jsv* value, bool* done) {
    if (L[it] == JSV_UNDEF) {
        *done = true;
        *value = JSV_UNDEF;
        return 0;
    }
    if (js_iter_step(vm, L[it], L[nx], value, done) < 0) {
        L[it] = JSV_UNDEF;
        return -1;
    }
    if (*done) L[it] = JSV_UNDEF;
    return 0;
}

// ================= classes =================

// class element records: (kind, key, function) triples in an array
enum { CE_FIELD, CE_PRIV_FIELD, CE_PRIV_METHOD, CE_PRIV_GET, CE_PRIV_SET, CE_BLOCK };

static int private_missing(js_vm* vm, jsv sym, const char* what) {
    return js_throw_error_v(vm, JS_ERR_TYPE, what, ((js_symbol*) jsv_ptr(sym))->desc);
}

// InitializeInstanceElements / the static elements: private methods and
// accessors first, then fields and static blocks in order.
static int init_elements(js_vm* vm, jsv target, jsv list) {
    if (!jsv_is_obj(list)) return 0;
    js_object* o = OBJ(target);
    // PrivateMethodOrAccessorAdd: none may be there yet (a constructor that
    // returned the same object twice)
    for (uint32_t i = 0; i + 2 < OBJ(list)->elen; i += 3) {
        int kind = (int) jsv_num(OBJ(list)->elems[i]);
        if ((kind == CE_PRIV_METHOD || kind == CE_PRIV_GET || kind == CE_PRIV_SET) && js_own_prop(o, OBJ(list)->elems[i + 1]))
            return private_missing(vm, OBJ(list)->elems[i + 1], "Cannot initialize private method twice on the same object: ");
    }
    for (int pass = 0; pass < 2; pass++) {
        js_object* l = OBJ(list);
        for (uint32_t i = 0; i + 2 < l->elen; i += 3) {
            int kind = (int) jsv_num(l->elems[i]);
            jsv key = l->elems[i + 1], fn = l->elems[i + 2];
            bool method = kind == CE_PRIV_METHOD || kind == CE_PRIV_GET || kind == CE_PRIV_SET;
            if (method != (pass == 0)) continue;
            // PrivateFieldAdd / PrivateMethodOrAccessorAdd: never on a non-extensible object
            if ((method || kind == CE_PRIV_FIELD) && !(o->h.aux & JS_O_EXTENSIBLE) && o->h.cls != JS_CLASS_PROXY &&
                !js_own_prop(o, key))
                return js_throw_error(vm, JS_ERR_TYPE, "Cannot add a private element to a non-extensible object");
            if (kind == CE_PRIV_METHOD) {
                if (js_own_prop(o, key)) return private_missing(vm, key, "Cannot initialize private method twice on the same object: ");
                if (!js_define_value(vm, o, key, fn, 0)) return oom(vm);
                continue;
            }
            if (kind == CE_PRIV_GET || kind == CE_PRIV_SET) {
                js_prop* p = js_own_prop(o, key);
                jsv get = kind == CE_PRIV_GET ? fn : JSV_UNDEF, set = kind == CE_PRIV_SET ? fn : JSV_UNDEF;
                if (p) {
                    // the other half of a getter / setter pair from this same pass
                    if (!(p->attrs & JS_P_ACCESSOR)) return private_missing(vm, key, "Cannot initialize private accessor twice: ");
                    if (kind == CE_PRIV_GET) set = p->set;
                    else get = p->value;
                }
                if (!js_define_accessor(vm, o, key, get, set, 0)) return oom(vm);
                continue;
            }
            jsv v = JSV_UNDEF;
            if (fn != JSV_UNDEF && js_call(vm, fn, target, 0, 0, &v) < 0) return -1;
            if (kind == CE_BLOCK) continue;
            if (fn != JSV_UNDEF && (((js_function*) OBJ(fn))->code->flags & JS_CODE_NAME_FIELD) && jsv_is_obj(v) &&
                set_fn_name(vm, v, key, 0) < 0)
                return -1;
            if (kind == CE_PRIV_FIELD) {
                if (!(o->h.aux & JS_O_EXTENSIBLE) && o->h.cls != JS_CLASS_PROXY)
                    return js_throw_error(vm, JS_ERR_TYPE, "Cannot add a private element to a non-extensible object");
                if (js_own_prop(o, key)) return private_missing(vm, key, "Cannot initialize private field twice on the same object: ");
                if (!js_define_value(vm, o, key, v, JS_P_WRITABLE)) return oom(vm);
                continue;
            }
            js_desc d = {.value = v, .attrs = JS_P_WRITABLE | JS_P_ENUMERABLE | JS_P_CONFIGURABLE,
                         .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
            if (js_define(vm, o, key, &d, true) < 0) return -1;
        }
    }
    return 0;
}

// o.#x: the private element, or a TypeError
static js_prop* private_elem(js_vm* vm, jsv o, jsv sym) {
    js_prop* p = jsv_is_obj(o) ? js_own_prop(OBJ(o), sym) : 0;
    if (!p) private_missing(vm, sym, "Cannot access a private member the object doesn't have: ");
    return p;
}

static int get_private(js_vm* vm, jsv o, jsv sym, jsv* out) {
    js_prop* p = private_elem(vm, o, sym);
    if (!p) return -1;
    if (!(p->attrs & JS_P_ACCESSOR)) {
        *out = p->value;
        return 0;
    }
    jsv g = p->value;
    if (g == JSV_UNDEF) return private_missing(vm, sym, "Private accessor has no getter: ");
    return js_call(vm, g, o, 0, 0, out);
}

static int set_private(js_vm* vm, jsv o, jsv sym, jsv v) {
    js_prop* p = private_elem(vm, o, sym);
    if (!p) return -1;
    if (p->attrs & JS_P_ACCESSOR) {
        jsv s = p->set, r;
        if (s == JSV_UNDEF) return private_missing(vm, sym, "Private accessor has no setter: ");
        return js_call(vm, s, o, 1, &v, &r);
    }
    if (!(p->attrs & JS_P_WRITABLE)) return private_missing(vm, sym, "Private method is not writable: ");
    p->value = v;
    return 0;
}

static int super_base(js_vm* vm, js_frame* fr, jsv* out) {
    jsv home = fr->func ? fr->func->home : JSV_UNDEF;
    if (!jsv_is_obj(home)) return js_throw_error(vm, JS_ERR_SYNTAX, "'super' keyword unexpected here");
    js_object* p = OBJ(home)->proto;
    *out = p ? mk_obj(p) : JSV_NULL;
    return 0;
}

// ================= generators =================

static bool grow_tries(js_vm* vm, uint32_t need) {
    if (need <= vm->try_cap) return true;
    uint32_t cap = vm->try_cap ? vm->try_cap : 256;
    while (cap < need) cap *= 2;
    js_try* t = (js_try*) html_pages_alloc((uint64_t) cap * sizeof(js_try));
    if (!t) return false;
    for (uint32_t i = 0; i < vm->ntries; i++) t[i] = vm->tries[i];
    if (vm->tries) html_pages_free(vm->tries, (uint64_t) vm->try_cap * sizeof(js_try));
    vm->tries = t;
    vm->try_cap = cap;
    return true;
}

// Moves the top frame's state (stack region from its arguments up to sp,
// its try records) into the generator; the frame itself is popped by the caller.
static int gen_save(js_vm* vm, js_generator* g) {
    uint32_t fi = vm->nframes - 1;
    js_frame* fr = &vm->frames[fi];
    uint32_t start = fr->args, n = vm->sp - start;
    if (n > g->stack_cap) {
        jsv* b = (jsv*) js_buf_realloc(vm, g->stack, (uint64_t) n * sizeof(jsv));
        if (!b) return oom(vm);
        g->stack = b;
        g->stack_cap = n;
    }
    for (uint32_t i = 0; i < n; i++) g->stack[i] = vm->stack[start + i];
    g->nstack = n;
    g->frame = *fr;
    g->frame.base -= start;
    g->frame.sp_base -= start;
    g->frame.args = 0;
    uint32_t nt = 0;
    while (nt < vm->ntries && vm->tries[vm->ntries - 1 - nt].frame == fi) nt++;
    js_try* t = nt ? (js_try*) js_buf_realloc(vm, g->tries, (uint64_t) nt * sizeof(js_try)) : g->tries;
    if (nt && !t) return oom(vm);
    g->tries = t;
    for (uint32_t i = 0; i < nt; i++) {
        g->tries[i] = vm->tries[vm->ntries - nt + i];
        g->tries[i].sp -= start;
    }
    g->ntries = nt;
    vm->ntries -= nt;
    return 0;
}

jsv js_iter_result(js_vm* vm, jsv v, bool done) {
    jsv o = js_obj_plain(vm);
    if (o == JSV_UNDEF) return o;
    if (!js_define_value(vm, OBJ(o), JS_A(vm, JS_ATOM_VALUE), v, JS_P_DEFAULT) ||
        !js_define_value(vm, OBJ(o), JS_A(vm, JS_ATOM_DONE), jsv_bool(done), JS_P_DEFAULT))
        return JSV_UNDEF;
    return o;
}

static int gen_enter(js_vm* vm, js_generator* g, jsv v, int mode);
#define iter_result js_iter_result

// ---- async generators: a queue of requests, each settled by the body ----

// AsyncGeneratorCompleteStep: the front request settled and removed
static int ag_complete(js_vm* vm, js_generator* g, bool reject, jsv v, bool done) {
    js_object* q = OBJ(g->queue);
    if (q->elen < 3) return 0;
    jsv p = q->elems[2];
    for (uint32_t i = 3; i < q->elen; i++) q->elems[i - 3] = q->elems[i];
    q->elen -= 3;
    q->length = q->elen;
    if (!reject) {
        v = iter_result(vm, v, done);
        if (v == JSV_UNDEF) return oom(vm);
    }
    return js_promise_settle(vm, p, reject, v);
}

// AsyncGeneratorResumeNext / AsyncGeneratorDrainQueue: runs requests while it may
static int ag_drain(js_vm* vm, js_generator* g) {
    for (;;) {
        if (g->state == JS_GEN_RUNNING || g->state == JS_GEN_AWAIT_RETURN) return 0;
        js_object* q = OBJ(g->queue);
        if (q->elen < 3) return 0;
        int mode = (int) jsv_num(q->elems[0]);
        jsv v = q->elems[1];
        if (mode != 0 && g->state == JS_GEN_START) g->state = JS_GEN_DONE;
        if (g->state == JS_GEN_DONE) {
            if (mode == 0) {
                if (ag_complete(vm, g, false, JSV_UNDEF, true) < 0) return -1;
            } else if (mode == 1) {
                if (ag_complete(vm, g, true, v, true) < 0) return -1;
            } else {
                // AsyncGeneratorAwaitReturn
                g->state = JS_GEN_AWAIT_RETURN;
                if (js_promise_await(vm, v, mk_obj(g)) < 0) {
                    if (vm->interrupted) return -1;
                    jsv e = vm->exc;
                    vm->exc = JSV_UNDEF;
                    vm->has_exc = false;
                    g->state = JS_GEN_DONE;
                    if (ag_complete(vm, g, true, e, true) < 0) return -1;
                    continue;
                }
                return 0;
            }
            continue;
        }
        if (gen_enter(vm, g, v, mode) < 0) return -1;
        vm->native_depth++;
        jsv r;
        int st = run(vm, &r);
        vm->native_depth--;
        if (st < 0) return -1;
    }
}

int js_async_gen_request(js_vm* vm, jsv gv, int mode, jsv v, jsv* out) {
    jsv p = js_promise_new(vm);
    if (p == JSV_UNDEF) return oom(vm);
    *out = p;
    if (!jsv_is_obj(gv) || OBJ(gv)->h.cls != JS_CLASS_GENERATOR || !((js_generator*) OBJ(gv))->async_gen) {
        jsv e = js_make_error(vm, JS_ERR_TYPE, js_str_from_ascii(vm, "not an async generator"));
        return js_promise_settle(vm, p, true, e);
    }
    js_generator* g = (js_generator*) OBJ(gv);
    js_object* q = OBJ(g->queue);
    if (!js_array_push(vm, q, jsv_from_num(mode)) || !js_array_push(vm, q, v) || !js_array_push(vm, q, p)) return oom(vm);
    return ag_drain(vm, g);
}

int js_async_gen_return_settled(js_vm* vm, jsv gv, bool reject, jsv v) {
    js_generator* g = (js_generator*) OBJ(gv);
    g->state = JS_GEN_DONE;
    if (ag_complete(vm, g, reject, v, true) < 0) return -1;
    return ag_drain(vm, g);
}

// GeneratorResume / GeneratorResumeAbrupt
int js_gen_resume(js_vm* vm, jsv gv, int mode, jsv v, jsv* out) {
    if (!jsv_is_obj(gv) || OBJ(gv)->h.cls != JS_CLASS_GENERATOR)
        return js_throw_error(vm, JS_ERR_TYPE, "not a generator object");
    js_generator* g = (js_generator*) OBJ(gv);
    if (g->state == JS_GEN_RUNNING) return js_throw_error(vm, JS_ERR_TYPE, "Generator is already running");
    if (g->state == JS_GEN_START && mode != 0) g->state = JS_GEN_DONE;
    if (g->state == JS_GEN_DONE) {
        if (mode == 1) return js_throw(vm, v);
        *out = iter_result(vm, mode == 2 ? v : JSV_UNDEF, true);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    if (gen_enter(vm, g, v, mode) < 0) return -1;
    vm->native_depth++;
    jsv r;
    int st = run(vm, &r);
    vm->native_depth--;
    if (st < 0) {
        g->state = JS_GEN_DONE;
        return -1;
    }
    if (g->state == JS_GEN_YIELD && g->raw) {
        *out = r;
        return 0;
    }
    *out = iter_result(vm, r, g->state != JS_GEN_YIELD);
    return *out == JSV_UNDEF ? oom(vm) : 0;
}

// an async function's frame after an await (it settles its promise itself)
int js_async_resume(js_vm* vm, jsv gv, int mode, jsv v) {
    js_generator* g = (js_generator*) OBJ(gv);
    if (g->state == JS_GEN_AWAIT_RETURN) return js_async_gen_return_settled(vm, gv, mode == 1, v);
    if (gen_enter(vm, g, v, mode) < 0) return -1;
    vm->native_depth++;
    jsv r;
    int st = run(vm, &r);
    vm->native_depth--;
    if (st == 0 && g->async_gen) st = ag_drain(vm, g);
    return st;
}

// GeneratorResume's half that puts the saved frame back on top of the stack
// with (v, mode) pushed for the instruction after the suspension
static int gen_enter(js_vm* vm, js_generator* g, jsv v, int mode) {
    if (vm->nframes >= JS_MAX_FRAMES || vm->native_depth >= JS_MAX_NATIVE_DEPTH) return stack_overflow(vm);
    uint32_t at = vm->sp;
    if ((uint64_t) at + g->nstack + g->frame.code->maxstack + 16 > JS_STACK_SLOTS) return stack_overflow(vm);
    if (!grow_tries(vm, vm->ntries + g->ntries)) return oom(vm);
    for (uint32_t i = 0; i < g->nstack; i++) vm->stack[at + i] = g->stack[i];
    js_frame* fr = &vm->frames[vm->nframes++];
    *fr = g->frame;
    fr->caller_realm = vm->realm;
    js_realm_enter(vm, fr->code->realm);
    fr->base += at;
    fr->sp_base += at;
    fr->args += at;
    fr->ret_sp = at;
    fr->native_boundary = true;
    fr->gen = &g->o;
    for (uint32_t i = 0; i < g->ntries; i++) {
        js_try* t = &vm->tries[vm->ntries++];
        *t = g->tries[i];
        t->sp += at;
        t->frame = vm->nframes - 1;
    }
    g->ntries = 0;
    vm->sp = at + g->nstack;
    vm->stack[vm->sp++] = v;
    vm->stack[vm->sp++] = jsv_from_num(mode);
    g->state = JS_GEN_RUNNING;
    return 0;
}

// GetMethod(v, key): undefined for null / undefined
static int get_method(js_vm* vm, jsv v, jsv key, jsv* out) {
    if (js_get(vm, v, key, v, out) < 0) return -1;
    if (jsv_is_nullish(*out)) {
        *out = JSV_UNDEF;
        return 0;
    }
    if (!js_is_callable(*out)) return js_throw_error(vm, JS_ERR_TYPE, "iterator method is not a function");
    return 0;
}

static int run(js_vm* vm, jsv* out) {
    jsv* const S = vm->stack;
    js_frame* fr;
    js_code* k;
    const uint8_t* bc;
    const jsv* consts;
    jsv* L;
    uint32_t pc;
    bool strict;
    uint32_t xargc = 0;  // a spread call's argument count
    uint8_t eval_flags = 0;  // a direct eval call's: 1 direct, 2 from parameter expressions
#define SP (vm->sp)
#define PUSH(v) (S[SP++] = (v))
#define POP() (S[--SP])
#define TOP (S[SP - 1])
#define LOAD_FRAME()                                   \
    do {                                               \
        fr = &vm->frames[vm->nframes - 1];             \
        k = fr->code;                                  \
        bc = k->bc;                                    \
        consts = k->consts;                            \
        L = S + fr->base;                              \
        pc = fr->pc;                                   \
        strict = (k->flags & JS_CODE_STRICT) != 0;     \
    } while (0)
#define U32() (pc += 4, rd32(bc + pc - 4))
#define U16() (pc += 2, rd16(bc + pc - 2))
#define CHECK(x)                    \
    do {                            \
        if ((x) < 0) goto except;   \
    } while (0)
#define STEP()                                                                   \
    do {                                                                         \
        if (vm->step_limit && ++vm->steps > vm->step_limit) {                    \
            step_limit(vm);                                                      \
            goto except;                                                         \
        }                                                                        \
    } while (0)
    LOAD_FRAME();
    for (;;) {
        uint8_t op = bc[pc++];
        switch (op) {
        case OP_NOP: case OP_DEBUGGER: break;
        case OP_UNDEF: PUSH(JSV_UNDEF); break;
        case OP_NULL: PUSH(JSV_NULL); break;
        case OP_TRUE: PUSH(JSV_TRUE); break;
        case OP_FALSE: PUSH(JSV_FALSE); break;
        case OP_HOLE: PUSH(JSV_HOLE); break;
        case OP_CONST: PUSH(consts[U32()]); break;
        case OP_INT: PUSH(jsv_from_num((int32_t) U32())); break;
        case OP_THIS: PUSH(fr->this_val); break;
        case OP_CALLEE: PUSH(fr->func ? mk_obj(fr->func) : JSV_UNDEF); break;
        case OP_NEW_TARGET: PUSH(fr->new_target); break;
        case OP_POP: SP--; break;
        case OP_DUP: S[SP] = S[SP - 1]; SP++; break;
        case OP_DUP2:
            S[SP] = S[SP - 2];
            S[SP + 1] = S[SP - 1];
            SP += 2;
            break;
        case OP_SWAP: {
            jsv t = S[SP - 1];
            S[SP - 1] = S[SP - 2];
            S[SP - 2] = t;
            break;
        }
        case OP_ROT3: {  // a b c -> c a b
            jsv c = S[SP - 1];
            S[SP - 1] = S[SP - 2];
            S[SP - 2] = S[SP - 3];
            S[SP - 3] = c;
            break;
        }
        case OP_ROT4: {  // a b c d -> d a b c
            jsv d = S[SP - 1];
            S[SP - 1] = S[SP - 2];
            S[SP - 2] = S[SP - 3];
            S[SP - 3] = S[SP - 4];
            S[SP - 4] = d;
            break;
        }
        case OP_ROT5: {  // a b c d e -> e a b c d
            jsv e = S[SP - 1];
            S[SP - 1] = S[SP - 2];
            S[SP - 2] = S[SP - 3];
            S[SP - 3] = S[SP - 4];
            S[SP - 4] = S[SP - 5];
            S[SP - 5] = e;
            break;
        }
        case OP_OVER: S[SP] = S[SP - 2]; SP++; break;
        // ---- locals ----
        case OP_GET_LOC: PUSH(L[U32()]); break;
        case OP_PUT_LOC: L[U32()] = POP(); break;
        case OP_SET_LOC: L[U32()] = TOP; break;
        case OP_THIS_RET: {
            uint32_t n = U32();
            if (TOP == JSV_UNINIT) {
                js_realm_enter(vm, fr->caller_realm);
                tdz_error(vm, consts[n]);
                js_realm_enter(vm, k->realm);
                goto except;
            }
            break;
        }
        case OP_GET_LOC_CHK: {
            uint32_t s = U32(), n = U32();
            if (L[s] == JSV_UNINIT) {
                tdz_error(vm, consts[n]);
                goto except;
            }
            PUSH(L[s]);
            break;
        }
        case OP_SET_LOC_CHK: {
            uint32_t s = U32(), n = U32();
            if (L[s] == JSV_UNINIT) {
                tdz_error(vm, consts[n]);
                goto except;
            }
            L[s] = TOP;
            break;
        }
        // ---- environments ----
        case OP_GET_ENV: case OP_PUT_ENV: case OP_SET_ENV: case OP_GET_ENV_CHK: case OP_SET_ENV_CHK: {
            uint32_t hops = U16(), s = U32();
            js_env* e = fr->env;
            while (hops--) e = e->parent;
            if (op == OP_GET_ENV_CHK || op == OP_SET_ENV_CHK) {
                uint32_t n = U32();
                if (e->slots[s] == JSV_UNINIT) {
                    tdz_error(vm, consts[n]);
                    goto except;
                }
            }
            if (op == OP_GET_ENV || op == OP_GET_ENV_CHK) PUSH(e->slots[s]);
            else if (op == OP_PUT_ENV) e->slots[s] = POP();
            else e->slots[s] = TOP;
            break;
        }
        // ---- names ----
        case OP_GET_NAME: case OP_GET_NAME_CALL: case OP_TYPEOF_NAME: {
            jsv name = consts[U32()];
            nref r;
            int f = lookup(vm, fr->env, name, &r);
            CHECK(f);
            jsv v;
            if (!f && op == OP_TYPEOF_NAME) {
                PUSH(JS_A(vm, JS_ATOM_UNDEFINED));
                break;
            }
            CHECK(ref_get(vm, &r, name, &v, strict));
            if (op == OP_TYPEOF_NAME) {
                PUSH(js_typeof(vm, v));
            } else {
                PUSH(v);
                if (op == OP_GET_NAME_CALL) PUSH(r.kind == NR_OBJ && r.with ? r.obj : JSV_UNDEF);
            }
            break;
        }
        case OP_SET_NAME: {
            jsv name = consts[U32()];
            nref r;
            CHECK(lookup(vm, fr->env, name, &r));
            CHECK(ref_set(vm, &r, name, TOP, strict));
            break;
        }
        case OP_REF_NAME: {
            jsv name = consts[U32()];
            nref r;
            CHECK(lookup(vm, fr->env, name, &r));
            jsv base, aux;
            ref_pack(&r, &base, &aux);
            PUSH(base);
            PUSH(aux);
            break;
        }
        case OP_GET_REF: {
            jsv name = consts[U32()];
            nref r;
            ref_unpack(S[SP - 2], S[SP - 1], &r);
            jsv v;
            CHECK(ref_get(vm, &r, name, &v, strict));
            PUSH(v);
            break;
        }
        case OP_PUT_REF: {
            jsv name = consts[U32()];
            nref r;
            ref_unpack(S[SP - 3], S[SP - 2], &r);
            CHECK(ref_set(vm, &r, name, TOP, strict));
            S[SP - 3] = TOP;
            SP -= 2;
            break;
        }
        case OP_INIT_NAME: {
            jsv name = consts[U32()];
            jsv v = POP();
            nref r;
            CHECK(lookup(vm, fr->env, name, &r));
            if (r.kind == NR_SLOT) {
                r.env->slots[r.slot] = v;
            } else if (r.kind == NR_GLEX) {
                js_prop* p = js_own_prop(OBJ(r.obj), name);
                if (p) p->value = v;
            } else {
                CHECK(ref_set(vm, &r, name, v, false));
            }
            break;
        }
        case OP_DELETE_NAME: {
            jsv name = consts[U32()];
            nref r;
            int f = lookup(vm, fr->env, name, &r);
            CHECK(f);
            if (!f) {
                PUSH(JSV_TRUE);
            } else if (r.kind == NR_OBJ) {
                int d = js_delete(vm, OBJ(r.obj), name, false);
                CHECK(d);
                PUSH(jsv_bool(d));
            } else {
                PUSH(JSV_FALSE);
            }
            break;
        }
        case OP_DECL_VAR:
            CHECK(decl_var(vm, fr->env, consts[U32()], (k->flags & JS_CODE_EVAL) != 0,
                           (k->flags & JS_CODE_EVAL_ARGS) ? 2 : (k->flags & JS_CODE_EVAL_PARAMS) ? 1 : 0));
            break;
        case OP_DECL_FUNC: {
            jsv name = consts[U32()];
            jsv f = POP();
            CHECK(decl_func(vm, fr->env, name, f, (k->flags & JS_CODE_EVAL) != 0));
            break;
        }
        case OP_DECL_ANNEXB: {
            bool ok;
            CHECK(decl_annexb(vm, fr->env, consts[U32()], (k->flags & JS_CODE_EVAL) != 0, &ok));
            PUSH(jsv_bool(ok));
            break;
        }
        case OP_SET_VAR: {
            jsv name = consts[U32()];
            jsv v = POP();
            CHECK(set_var(vm, fr->env, name, v));
            break;
        }
        case OP_GLOBAL_CHECK: {
            jsv name = consts[U32()];
            uint8_t kind = bc[pc++];
            js_desc d;
            if (kind <= 1) {
                // a lexical declaration of the name, or (lexical names) a var or
                // restricted (non-configurable) global property
                if (js_own_prop(OBJ(vm->global_env->obj), name)) {
                    redeclared(vm, name);
                    goto except;
                }
                if (kind == 1) break;
                int r = js_get_own(vm, vm->global, name, &d);
                CHECK(r);
                if (r && !(d.attrs & JS_P_CONFIGURABLE)) {
                    redeclared(vm, name);
                    goto except;
                }
                break;
            }
            js_env* ve = var_env(fr->env);
            if (!ve || ve->h.cls != JS_ENV_GLOBAL) break;  // eval in a function
            int r = js_get_own(vm, vm->global, name, &d);
            CHECK(r);
            bool ok = r ? true : (vm->global->h.aux & JS_O_EXTENSIBLE) != 0;  // CanDeclareGlobalVar
            if (kind == 2 && r)  // CanDeclareGlobalFunction
                ok = (d.attrs & JS_P_CONFIGURABLE) ||
                     (!(d.has & (JS_D_GET | JS_D_SET)) && (d.attrs & (JS_P_WRITABLE | JS_P_ENUMERABLE)) == (JS_P_WRITABLE | JS_P_ENUMERABLE));
            if (!ok) {
                js_throw_error_v(vm, JS_ERR_TYPE, kind == 2 ? "Cannot declare global function: " : "Cannot declare global variable: ", name);
                goto except;
            }
            break;
        }
        case OP_DECL_LEX: {
            jsv name = consts[U32()];
            bool c = bc[pc++] != 0;
            CHECK(decl_lex(vm, name, c));
            break;
        }
        // ---- properties ----
        case OP_GET_FIELD: {
            jsv key = consts[U32()];
            jsv o = TOP, v;
            CHECK(js_get(vm, o, key, o, &v));
            TOP = v;
            break;
        }
        case OP_GET_FIELD_KEEP: {
            jsv key = consts[U32()];
            jsv o = TOP, v;
            CHECK(js_get(vm, o, key, o, &v));
            PUSH(v);
            break;
        }
        case OP_SET_FIELD: {
            jsv key = consts[U32()];
            jsv v = S[SP - 1], o = S[SP - 2];
            CHECK(js_set(vm, o, key, v, o, strict));
            SP--;
            TOP = v;
            break;
        }
        case OP_GET_ELEM: case OP_GET_ELEM_KEEP: {
            jsv o = S[SP - 2], kv = S[SP - 1], v;
            if (jsv_is_obj(o) && jsv_is_num(kv)) {
                js_object* ob = OBJ(o);
                double d = jsv_num(kv);
                uint32_t i = (uint32_t) d;
                if ((double) i == d && i < ob->elen && ob->elems[i] != JSV_HOLE) {
                    v = ob->elems[i];
                    goto got_elem;
                }
            }
            if (jsv_is_nullish(o)) {
                jsv ks;
                if (js_to_string(vm, kv, &ks) < 0) ks = JSV_UNDEF;
                js_throw_error_v(vm, JS_ERR_TYPE, "Cannot read properties of null or undefined: ", ks);
                goto except;
            }
            CHECK(js_to_key(vm, kv, &kv));
            S[SP - 1] = kv;
            CHECK(js_get(vm, o, kv, o, &v));
        got_elem:
            if (op == OP_GET_ELEM) {
                SP--;
                TOP = v;
            } else {
                TOP = v;
            }
            break;
        }
        case OP_SET_ELEM: {
            jsv o = S[SP - 3], kv = S[SP - 2], v = S[SP - 1];
            if (jsv_is_nullish(o)) {
                jsv ks;
                if (js_to_string(vm, kv, &ks) < 0) ks = JSV_UNDEF;
                js_throw_error_v(vm, JS_ERR_TYPE, "Cannot set properties of null or undefined: ", ks);
                goto except;
            }
            CHECK(js_to_key(vm, kv, &kv));
            S[SP - 2] = kv;
            CHECK(js_set(vm, o, kv, v, o, strict));
            SP -= 2;
            TOP = v;
            break;
        }
        case OP_DELETE_FIELD: case OP_DELETE_ELEM: {
            jsv kv = op == OP_DELETE_FIELD ? consts[U32()] : POP();
            jsv o;
            CHECK(js_to_object(vm, TOP, &o));
            TOP = o;
            if (op == OP_DELETE_ELEM) CHECK(js_to_key(vm, kv, &kv));
            int d = js_delete(vm, OBJ(o), kv, strict);
            CHECK(d);
            TOP = jsv_bool(d);
            break;
        }
        case OP_TO_KEY: {
            if (jsv_is_nullish(S[SP - 2])) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot read properties of null or undefined");
                goto except;
            }
            jsv kv;
            CHECK(js_to_key(vm, TOP, &kv));
            TOP = kv;
            break;
        }
        case OP_TO_NUMERIC: {
            jsv v;
            CHECK(js_to_numeric(vm, TOP, &v));
            TOP = v;
            break;
        }
        case OP_TO_STRING: {
            jsv v;
            CHECK(js_to_string(vm, TOP, &v));
            TOP = v;
            break;
        }
        // ---- operators ----
        case OP_ADD: {
            jsv r;
            CHECK(op_add(vm, S[SP - 2], S[SP - 1], &r));
            SP--;
            TOP = r;
            break;
        }
        case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: case OP_EXP: case OP_SHL: case OP_SAR: case OP_SHR:
        case OP_BAND: case OP_BOR: case OP_BXOR: {
            jsv r;
            CHECK(op_arith(vm, op, S[SP - 2], S[SP - 1], &r));
            SP--;
            TOP = r;
            break;
        }
        case OP_EQ: case OP_NE: {
            int r = js_loose_eq(vm, S[SP - 2], S[SP - 1]);
            CHECK(r);
            SP--;
            TOP = jsv_bool(op == OP_EQ ? r : !r);
            break;
        }
        case OP_SEQ: case OP_SNE: {
            bool r = js_strict_eq(S[SP - 2], S[SP - 1]);
            SP--;
            TOP = jsv_bool(op == OP_SEQ ? r : !r);
            break;
        }
        case OP_LT: case OP_GT: case OP_LE: case OP_GE: {
            jsv a = S[SP - 2], b = S[SP - 1];
            int r;
            if (op == OP_LT) r = less_than(vm, a, b, true);
            else if (op == OP_GT) r = less_than(vm, b, a, false);
            else if (op == OP_LE) r = less_than(vm, b, a, false);
            else r = less_than(vm, a, b, true);
            CHECK(r);
            bool v;
            if (op == OP_LT || op == OP_GT) v = r == 1;
            else v = r == 0;
            SP--;
            TOP = jsv_bool(v);
            break;
        }
        case OP_IN: {
            jsv o = S[SP - 1], kv = S[SP - 2];
            if (!jsv_is_obj(o)) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot use 'in' operator to search for a key in a non-object");
                goto except;
            }
            CHECK(js_to_key(vm, kv, &kv));
            int r = js_has(vm, OBJ(o), kv);
            CHECK(r);
            SP--;
            TOP = jsv_bool(r);
            break;
        }
        case OP_INSTANCEOF: {
            int r = js_instance_of(vm, S[SP - 2], S[SP - 1]);
            CHECK(r);
            SP--;
            TOP = jsv_bool(r);
            break;
        }
        case OP_NEG: case OP_PLUS: case OP_INC: case OP_DEC: {
            double d;
            jsv v = TOP;
            if (op != OP_PLUS && !jsv_is_num(v)) {
                CHECK(js_to_numeric(vm, v, &v));
                if (jsv_is_big(v)) {
                    jsv r;
                    CHECK(js_big_unop(vm, op == OP_NEG ? JS_BIG_NEG : op == OP_INC ? JS_BIG_INC : JS_BIG_DEC, v, &r));
                    TOP = r;
                    break;
                }
            }
            if (jsv_is_num(v)) d = jsv_num(v);
            else CHECK(js_to_number(vm, v, &d));
            if (op == OP_NEG) d = -d;
            else if (op == OP_INC) d = d + 1;
            else if (op == OP_DEC) d = d - 1;
            TOP = jsv_from_num(d);
            break;
        }
        case OP_NOT: TOP = jsv_bool(!js_to_bool(TOP)); break;
        case OP_BNOT: {
            int32_t i;
            jsv v;
            CHECK(js_to_numeric(vm, TOP, &v));
            if (jsv_is_big(v)) {
                jsv r;
                CHECK(js_big_unop(vm, JS_BIG_NOT, v, &r));
                TOP = r;
                break;
            }
            CHECK(js_to_int32(vm, v, &i));
            TOP = jsv_from_num(~i);
            break;
        }
        case OP_TYPEOF: TOP = js_typeof(vm, TOP); break;
        // ---- control ----
        case OP_JMP: {
            uint32_t t = U32();
            if (t < pc) STEP();
            pc = t;
            break;
        }
        case OP_JF: case OP_JT: {
            uint32_t t = U32();
            bool b = js_to_bool(POP());
            if (b == (op == OP_JT)) {
                if (t < pc) STEP();
                pc = t;
            }
            break;
        }
        case OP_JF_KEEP: case OP_JT_KEEP: {
            uint32_t t = U32();
            bool b = js_to_bool(TOP);
            if (b == (op == OP_JT_KEEP)) pc = t;
            else SP--;
            break;
        }
        case OP_JNN_KEEP: {
            uint32_t t = U32();
            if (!jsv_is_nullish(TOP)) pc = t;
            else SP--;
            break;
        }
        case OP_JNULLISH_AT: {
            uint8_t kk = bc[pc++];
            uint32_t t = U32();
            if (jsv_is_nullish(S[SP - 1 - kk])) pc = t;
            break;
        }
        case OP_JNULLISH: {
            uint32_t t = U32();
            if (jsv_is_nullish(TOP)) pc = t;
            break;
        }
        case OP_CALL: xargc = U16(); goto do_call;
        case OP_CALL_EVAL: xargc = U16(); eval_flags = bc[pc++]; goto do_call;
        case OP_CALL_SPREAD: {
            eval_flags = bc[pc++];
            if (eval_flags) op = OP_CALL_EVAL;
            jsv arr = POP();
            js_object* a = OBJ(arr);
            if ((uint64_t) SP + a->elen + 64 > JS_STACK_SLOTS) {
                stack_overflow(vm);
                goto except;
            }
            for (uint32_t i = 0; i < a->elen; i++) PUSH(a->elems[i]);
            xargc = a->elen;
            goto do_call;
        }
        do_call: {
            uint32_t argc = xargc;
            uint32_t args = SP - argc;
            jsv f = S[args - 2], th = S[args - 1];
            STEP();
            if (op == OP_CALL_EVAL && f == vm->eval_fn && f != JSV_UNDEF) {
                jsv r = JSV_UNDEF;
                if (argc > 0) {
                    if (!jsv_is_str(S[args])) {
                        r = S[args];
                    } else {
                        fr->pc = pc;
                        CHECK(js_direct_eval(vm, S[args], strict, fr->env, fr->this_val, fr->func, fr->new_target, (eval_flags & 4) ? 2 : (eval_flags & 2) ? 1 : 0, &r));
                    }
                }
                SP = args - 2;
                PUSH(r);
                break;
            }
            if (!js_is_callable(f)) {
                js_throw_error_v(vm, JS_ERR_TYPE, "not a function: ", js_typeof(vm, f));
                goto except;
            }
            js_object* fo = OBJ(f);
            fr->pc = pc;
            if (fo->h.cls == JS_CLASS_FUNCTION && !(fo->h.aux & JS_O_CLASS_CTOR)) {
                // a tail call in strict code (ES2015 14.6, PrepareForTailCall): a
                // call whose result this frame returns as it is replaces the frame
                uint32_t after = pc;
                if (bc[after] == OP_JMP) after = rd32(bc + after + 1);
                if (strict && bc[after] == OP_RET && fr->func && !fr->construct && !fr->gen && !fr->native_boundary &&
                    !(vm->ntries && vm->tries[vm->ntries - 1].frame == vm->nframes - 1)) {
                    uint32_t dst = fr->ret_sp, n = argc + 2;
                    for (uint32_t i = 0; i < n; i++) S[dst + i] = S[args - 2 + i];
                    pop_frame(vm);
                    vm->sp = dst + n;
                    CHECK(push_frame(vm, (js_function*) fo, th, argc, dst + 2, JSV_UNDEF, false, false, dst));
                    LOAD_FRAME();
                    break;
                }
                CHECK(push_frame(vm, (js_function*) fo, th, argc, args, JSV_UNDEF, false, false, args - 2));
                LOAD_FRAME();
                break;
            }
            jsv r;
            CHECK(call_value(vm, f, th, argc, &S[args], JSV_UNDEF, false, &r));
            SP = args - 2;
            PUSH(r);
            break;
        }
        case OP_NEW: xargc = U16(); goto do_new;
        case OP_NEW_SPREAD: {
            jsv arr = POP();
            js_object* a = OBJ(arr);
            if ((uint64_t) SP + a->elen + 64 > JS_STACK_SLOTS) {
                stack_overflow(vm);
                goto except;
            }
            for (uint32_t i = 0; i < a->elen; i++) PUSH(a->elems[i]);
            xargc = a->elen;
            goto do_new;
        }
        do_new: {
            uint32_t argc = xargc;
            uint32_t args = SP - argc;
            jsv f = S[args - 1];
            STEP();
            if (!js_is_constructor(f)) {
                js_throw_error_v(vm, JS_ERR_TYPE, "not a constructor: ", js_typeof(vm, f));
                goto except;
            }
            js_object* fo = OBJ(f);
            fr->pc = pc;
            if (fo->h.cls == JS_CLASS_FUNCTION) {
                jsv th = JSV_UNDEF;  // a derived constructor's this comes from super()
                if (!(((js_function*) fo)->code->flags & JS_CODE_DERIVED)) {
                    js_object* proto;
                    CHECK(js_get_prototype_from_ctor(vm, f, JS_PROTO_OBJECT, &proto));
                    js_object* o = js_obj_new(vm, proto, JS_CLASS_OBJECT, sizeof(js_object));
                    if (!o) {
                        oom(vm);
                        goto except;
                    }
                    th = mk_obj(o);
                }
                CHECK(push_frame(vm, (js_function*) fo, th, argc, args, f, true, false, args - 1));
                LOAD_FRAME();
                break;
            }
            jsv r;
            CHECK(js_construct(vm, f, argc, &S[args], f, &r));
            SP = args - 1;
            PUSH(r);
            break;
        }
        case OP_RET: case OP_RET_UNDEF: {
            jsv v = op == OP_RET ? POP() : JSV_UNDEF;
            if (fr->construct && !jsv_is_obj(v)) {
                // a derived constructor's code returns its this for undefined itself
                if (k->flags & JS_CODE_DERIVED) {
                    // [[Construct]] step 13c: after the caller's context is back
                    js_realm_enter(vm, fr->caller_realm);
                    js_throw_error(vm, JS_ERR_TYPE, "Derived constructors may only return object or undefined");
                    js_realm_enter(vm, k->realm);
                    goto except;
                }
                v = fr->this_val;
            }
            if (fr->gen) {
                js_generator* g = (js_generator*) fr->gen;
                g->state = JS_GEN_DONE;
                if (g->async_fn) {
                    CHECK(js_promise_settle(vm, g->promise, false, v));
                    v = g->promise;
                }
                if (g->async_gen) CHECK(ag_complete(vm, g, false, v, true));
            }
            uint32_t fi = vm->nframes - 1;
            while (vm->ntries && vm->tries[vm->ntries - 1].frame >= fi) vm->ntries--;
            bool boundary = fr->native_boundary;
            SP = fr->ret_sp;
            pop_frame(vm);
            if (boundary) {
                *out = v;
                return 0;
            }
            LOAD_FRAME();
            PUSH(v);
            break;
        }
        case OP_THROW: js_throw(vm, POP()); goto except;
        case OP_THROW_REF: {
            jsv name = consts[U32()];
            if (jsv_is_num(name)) js_throw_error(vm, JS_ERR_REFERENCE, "Unsupported reference to 'super'");
            else if (name == JS_A(vm, JS_ATOM_EMPTY)) js_throw_error(vm, JS_ERR_REFERENCE, "Invalid assignment target");
            else throw_named(vm, JS_ERR_REFERENCE, name, " is not defined");
            goto except;
        }
        case OP_THROW_CONST: U32(); js_throw_error(vm, JS_ERR_TYPE, "Assignment to constant variable."); goto except;
        case OP_THROW_TYPE: {
            jsv m = consts[U32()];
            jsv e = js_make_error(vm, JS_ERR_TYPE, m);
            js_throw(vm, e == JSV_UNDEF ? JSV_NULL : e);
            goto except;
        }
        // ---- creating things ----
        case OP_CLOSURE: {
            js_code* code = (js_code*) jsv_ptr(consts[U32()]);
            jsv f = js_function_new(vm, code, fr->env);
            if (f == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            if (code->flags & JS_CODE_ARROW) {
                ((js_function*) OBJ(f))->this_val = fr->this_val;
                ((js_function*) OBJ(f))->new_target = fr->new_target;
                if (fr->func) ((js_function*) OBJ(f))->home = fr->func->home;  // super in arrows
            }
            PUSH(f);
            break;
        }
        case OP_OBJECT: {
            jsv o = js_obj_plain(vm);
            if (o == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            PUSH(o);
            break;
        }
        case OP_ARRAY: {
            jsv a = js_array_new(vm, 0);
            if (a == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            PUSH(a);
            break;
        }
        case OP_DEF_FIELD: {
            jsv key = consts[U32()];
            jsv v = POP();
            if (!js_define_value(vm, OBJ(TOP), key, v, JS_P_DEFAULT)) {
                oom(vm);
                goto except;
            }
            break;
        }
        case OP_DEF_ELEM: {
            jsv v = POP(), key = POP();
            js_desc d = {.value = v, .attrs = JS_P_DEFAULT,
                         .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
            CHECK(js_define(vm, OBJ(TOP), key, &d, true));
            break;
        }
        case OP_DEF_GETTER: case OP_DEF_SETTER: {
            jsv f = S[SP - 1], key = S[SP - 2];
            js_object* o = OBJ(S[SP - 3]);
            CHECK(set_fn_name(vm, f, key, op == OP_DEF_GETTER ? "get " : "set "));
            js_desc d = {.attrs = JS_P_ENUMERABLE | JS_P_CONFIGURABLE, .has = JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
            if (op == OP_DEF_GETTER) {
                d.get = f;
                d.has |= JS_D_GET;
            } else {
                d.set = f;
                d.has |= JS_D_SET;
            }
            CHECK(js_define(vm, o, key, &d, true));
            SP -= 2;
            break;
        }
        case OP_SET_PROTO: {
            jsv v = POP();
            if (jsv_is_obj(v)) OBJ(TOP)->proto = OBJ(v);
            else if (v == JSV_NULL) OBJ(TOP)->proto = 0;
            break;
        }
        case OP_APPEND: {
            jsv v = POP();
            if (!js_array_push(vm, OBJ(TOP), v)) {
                oom(vm);
                goto except;
            }
            break;
        }
        case OP_APPEND_HOLE: OBJ(TOP)->length++; break;
        case OP_SET_NAME_FN: {
            jsv name = consts[U32()];
            CHECK(set_fn_name(vm, TOP, name, 0));
            break;
        }
        case OP_SET_NAME_FN_KEY: CHECK(set_fn_name(vm, S[SP - 1], S[SP - 2], 0)); break;
        case OP_REGEXP: {
            jsv p = consts[U32()], f = consts[U32()], r;
            CHECK(js_regexp_new(vm, p, f, &r));
            PUSH(r);
            break;
        }
        case OP_ARGUMENTS: {
            uint32_t n = U32();
            jsv a = make_arguments(vm, fr, bc + pc, n);
            if (n != 0xFFFFFFFFu) pc += 4 * n;
            if (a == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            PUSH(a);
            break;
        }
        // ---- scopes ----
        case OP_PUSH_ENV: {
            js_scope_names* names = (js_scope_names*) jsv_ptr(consts[U32()]);
            uint32_t sk = U32();
            js_env* e = new_env(vm, sk >> 28, sk & 0x0FFFFFFF, names, fr->env);
            if (!e) {
                oom(vm);
                goto except;
            }
            fr->env = e;
            break;
        }
        case OP_POP_ENV: fr->env = fr->env->parent; break;
        case OP_COPY_ENV: {
            js_env* o = fr->env;
            js_env* e = new_env(vm, o->h.cls, o->h.aux, o->names, o->parent);
            if (!e) {
                oom(vm);
                goto except;
            }
            for (uint32_t i = 0; i < o->h.aux; i++) e->slots[i] = o->slots[i];
            fr->env = e;
            break;
        }
        case OP_WITH: {
            jsv o;
            CHECK(js_to_object(vm, TOP, &o));
            TOP = o;
            js_env* e = new_env(vm, JS_ENV_WITH, 0, 0, fr->env);
            if (!e) {
                oom(vm);
                goto except;
            }
            e->obj = o;
            fr->env = e;
            SP--;
            break;
        }
        case OP_TRY: {
            uint32_t h = U32();
            if (vm->ntries == vm->try_cap) {
                uint32_t cap = vm->try_cap ? vm->try_cap * 2 : 256;
                js_try* t = (js_try*) html_pages_alloc((uint64_t) cap * sizeof(js_try));
                if (!t) {
                    oom(vm);
                    goto except;
                }
                for (uint32_t i = 0; i < vm->ntries; i++) t[i] = vm->tries[i];
                if (vm->tries) html_pages_free(vm->tries, (uint64_t) vm->try_cap * sizeof(js_try));
                vm->tries = t;
                vm->try_cap = cap;
            }
            js_try* t = &vm->tries[vm->ntries++];
            t->pc = h;
            t->sp = SP;
            t->frame = vm->nframes - 1;
            t->env = fr->env;
            break;
        }
        case OP_TRY_END: vm->ntries--; break;
        case OP_END_FINALLY: {
            jsv kind = POP(), v = POP();
            double kd = jsv_num(kind);
            if (kd == 1) {
                js_throw(vm, v);
                goto except;
            }
            if (kd == 2) pc = (uint32_t) jsv_num(v);
            break;
        }
        case OP_FOR_IN: {
            js_for_in* it = (js_for_in*) js_obj_new(vm, 0, JS_CLASS_FOR_IN, sizeof(js_for_in));
            if (!it) {
                oom(vm);
                goto except;
            }
            it->obj = it->keys = it->visited = JSV_UNDEF;
            jsv o = TOP;
            TOP = mk_obj(it);
            if (!jsv_is_nullish(o)) {
                jsv w;
                CHECK(js_to_object(vm, o, &w));
                it->obj = w;
            }
            break;
        }
        case OP_FOR_IN_NEXT: {
            uint32_t s = U32(), exit = U32();
            jsv key;
            int r = for_in_next(vm, (js_for_in*) jsv_ptr(L[s]), &key);
            CHECK(r);
            STEP();
            if (r) PUSH(key);
            else pc = exit;
            break;
        }
        // ---- iteration, spread, destructuring ----
        case OP_GET_ITER: {
            jsv it, nx;
            CHECK(js_get_iterator(vm, TOP, &it, &nx));
            TOP = it;
            PUSH(nx);
            break;
        }
        case OP_ITER_STEP: {
            uint32_t it = U32(), nx = U32(), exit = U32();
            jsv v;
            bool done;
            STEP();
            CHECK(iter_next_local(vm, L, it, nx, &v, &done));
            if (done) pc = exit;
            else PUSH(v);
            break;
        }
        case OP_ITER_VALUE: {
            uint32_t it = U32(), nx = U32();
            jsv v;
            bool done;
            CHECK(iter_next_local(vm, L, it, nx, &v, &done));
            PUSH(v);
            break;
        }
        case OP_ITER_REST: {
            uint32_t it = U32(), nx = U32();
            jsv a = js_array_new(vm, 0);
            if (a == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            PUSH(a);
            for (;;) {
                jsv v;
                bool done;
                STEP();
                CHECK(iter_next_local(vm, L, it, nx, &v, &done));
                if (done) break;
                if (!js_array_push(vm, OBJ(TOP), v)) {
                    oom(vm);
                    goto except;
                }
            }
            break;
        }
        case OP_ITER_CLOSE: {
            uint32_t it = U32();
            jsv iter = L[it];
            L[it] = JSV_UNDEF;
            if (iter != JSV_UNDEF) CHECK(js_iter_close(vm, iter, false));
            break;
        }
        case OP_ITER_CLOSE_THROW: {
            uint32_t it = U32();
            jsv iter = L[it];
            L[it] = JSV_UNDEF;
            if (iter != JSV_UNDEF) {
                vm->exc = TOP;  // the exception rides on the stack; keep it pending across the call
                vm->has_exc = true;
                js_iter_close(vm, iter, true);
                vm->exc = JSV_UNDEF;
                vm->has_exc = false;
            }
            break;
        }
        case OP_SPREAD: {
            jsv v = POP();
            CHECK(spread_into(vm, OBJ(TOP), v));
            break;
        }
        case OP_JNUNDEF_KEEP: {
            uint32_t t = U32();
            if (TOP != JSV_UNDEF) pc = t;
            else SP--;
            break;
        }
        case OP_REQ_COERCIBLE:
            if (jsv_is_nullish(TOP)) {
                js_throw_error_v(vm, JS_ERR_TYPE, "Cannot destructure ", js_typeof(vm, TOP));
                goto except;
            }
            break;
        case OP_TO_PROPKEY: {
            jsv kv;
            CHECK(js_to_key(vm, TOP, &kv));
            TOP = kv;
            break;
        }
        case OP_OBJ_REST: {
            jsv ex = S[SP - 1], src = S[SP - 2];
            jsv o = js_obj_plain(vm);
            if (o == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            S[SP - 1] = o;  // keeps it reachable
            CHECK(js_copy_data(vm, OBJ(o), src, OBJ(ex)));
            SP -= 2;
            PUSH(o);
            break;
        }
        case OP_COPY_DATA: {
            jsv src = POP();
            CHECK(js_copy_data(vm, OBJ(TOP), src, 0));
            break;
        }
        case OP_REST: {
            uint32_t from = U32();
            jsv a = js_array_new(vm, 0);
            if (a == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            for (uint32_t i = from; i < fr->argc; i++)
                if (!js_array_push(vm, OBJ(a), S[fr->args + i])) {
                    oom(vm);
                    goto except;
                }
            PUSH(a);
            break;
        }
        // ---- classes ----
        case OP_CLASS: {
            js_code* code = (js_code*) jsv_ptr(consts[U32()]);
            bool heritage = bc[pc++] != 0;
            js_object* proto_parent = vm->proto[JS_PROTO_OBJECT];
            js_object* ctor_parent = vm->proto[JS_PROTO_FUNCTION];
            if (heritage) {
                jsv sup = TOP;
                if (sup == JSV_NULL) {
                    proto_parent = 0;
                } else {
                    if (!js_is_constructor(sup)) {
                        js_throw_error(vm, JS_ERR_TYPE, "Class extends value is not a constructor or null");
                        goto except;
                    }
                    jsv pp;
                    CHECK(js_get(vm, sup, JS_A(vm, JS_ATOM_PROTOTYPE), sup, &pp));
                    if (!jsv_is_obj(pp) && pp != JSV_NULL) {
                        js_throw_error(vm, JS_ERR_TYPE, "Class extends value does not have valid prototype property");
                        goto except;
                    }
                    proto_parent = pp == JSV_NULL ? 0 : OBJ(pp);
                    ctor_parent = OBJ(sup);
                }
                SP--;
            }
            js_object* proto = js_obj_new(vm, proto_parent, JS_CLASS_OBJECT, sizeof(js_object));
            if (!proto) {
                oom(vm);
                goto except;
            }
            PUSH(mk_obj(proto));  // reachable while the function is made
            jsv f = js_function_new(vm, code, fr->env);
            if (f == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            js_function* fo = (js_function*) OBJ(f);
            fo->o.proto = ctor_parent;
            fo->o.h.aux |= JS_O_CLASS_CTOR;
            fo->home = mk_obj(proto);
            if (!js_define_value(vm, &fo->o, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(proto), 0) ||
                !js_define_value(vm, proto, JS_A(vm, JS_ATOM_CONSTRUCTOR), f, JS_P_WRITABLE | JS_P_CONFIGURABLE)) {
                oom(vm);
                goto except;
            }
            TOP = f;
            PUSH(mk_obj(proto));
            break;
        }
        case OP_CLASS_METHOD: {  // u8 kind (0 method, 1 getter, 2 setter): home key fn ->
            uint8_t kind = bc[pc++];
            jsv fn = S[SP - 1], key = S[SP - 2], home = S[SP - 3];
            ((js_function*) OBJ(fn))->home = home;
            CHECK(set_fn_name(vm, fn, key, kind == 1 ? "get " : kind == 2 ? "set " : 0));
            js_desc d = {0};
            if (kind == 0) {
                d.value = fn;
                d.attrs = JS_P_WRITABLE | JS_P_CONFIGURABLE;
                d.has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE;
            } else {
                if (kind == 1) d.get = fn;
                else d.set = fn;
                d.attrs = JS_P_CONFIGURABLE;
                d.has = (kind == 1 ? JS_D_GET : JS_D_SET) | JS_D_ENUMERABLE | JS_D_CONFIGURABLE;
            }
            CHECK(js_define(vm, OBJ(home), key, &d, true));
            SP -= 3;
            break;
        }
        case OP_CLASS_ADD: {  // u8 kind (CE_*): list home key fn -> (an element record)
            uint8_t kind = bc[pc++];
            jsv fn = S[SP - 1], key = S[SP - 2], home = S[SP - 3], list = S[SP - 4];
            if (fn != JSV_UNDEF) {
                ((js_function*) OBJ(fn))->home = home;
                if (kind == CE_PRIV_METHOD || kind == CE_PRIV_GET || kind == CE_PRIV_SET)
                    CHECK(set_fn_name(vm, fn, key, kind == CE_PRIV_GET ? "get " : kind == CE_PRIV_SET ? "set " : 0));
            }
            if (!js_array_push(vm, OBJ(list), jsv_from_num(kind)) || !js_array_push(vm, OBJ(list), key) ||
                !js_array_push(vm, OBJ(list), fn)) {
                oom(vm);
                goto except;
            }
            SP -= 4;
            break;
        }
        case OP_CLASS_FIELDS: {  // F list -> F
            jsv list = POP();
            ((js_function*) OBJ(TOP))->fields = list;
            break;
        }
        case OP_INIT_ELEMENTS: {  // target list ->
            jsv list = S[SP - 1], target = S[SP - 2];
            CHECK(init_elements(vm, target, list));
            SP -= 2;
            break;
        }
        case OP_RUN_FIELDS: {  // F obj ->
            jsv o = S[SP - 1], f = S[SP - 2];
            CHECK(init_elements(vm, o, ((js_function*) OBJ(f))->fields));
            SP -= 2;
            break;
        }
        case OP_NEW_PRIVATE: {
            jsv desc = consts[U32()];
            js_symbol* sy = (js_symbol*) js_cell_alloc(vm, JS_CELL_SYMBOL, sizeof(js_symbol));
            if (!sy) {
                oom(vm);
                goto except;
            }
            sy->h.aux = JS_SYM_PRIVATE;
            sy->desc = desc;
            PUSH(JSV_MK(JSV_TAG_SYM, (uintptr_t) sy));
            break;
        }
        case OP_GET_PRIVATE: {
            jsv sym = POP(), v;
            CHECK(get_private(vm, TOP, sym, &v));
            TOP = v;
            break;
        }
        case OP_GET_PRIVATE_KEEP: {  // o sym -> o v
            jsv sym = POP(), v;
            CHECK(get_private(vm, TOP, sym, &v));
            PUSH(v);
            break;
        }
        case OP_SET_PRIVATE: {
            jsv v = S[SP - 1], sym = S[SP - 2], o = S[SP - 3];
            CHECK(set_private(vm, o, sym, v));
            SP -= 3;
            PUSH(v);
            break;
        }
        case OP_HAS_PRIVATE: {  // sym o -> bool
            jsv o = POP(), sym = TOP;
            if (!jsv_is_obj(o)) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot use 'in' operator to search for a private field in a non-object");
                goto except;
            }
            TOP = jsv_bool(js_own_prop(OBJ(o), sym) != 0);
            break;
        }
        case OP_GET_SUPER: {  // this k -> v
            jsv key = S[SP - 1], th = S[SP - 2], base, v;
            CHECK(super_base(vm, fr, &base));
            CHECK(js_to_key(vm, key, &key));  // after GetSuperBase
            if (base == JSV_NULL) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot read properties of null (super)");
                goto except;
            }
            CHECK(js_get(vm, base, key, th, &v));
            SP -= 2;
            PUSH(v);
            break;
        }
        case OP_GET_SUPER_KEEP: {  // this k -> this v
            jsv key = TOP, th = S[SP - 2], base, v;
            CHECK(super_base(vm, fr, &base));
            CHECK(js_to_key(vm, key, &key));
            SP--;
            if (base == JSV_NULL) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot read properties of null (super)");
                goto except;
            }
            CHECK(js_get(vm, base, key, th, &v));
            PUSH(v);
            break;
        }
        case OP_SET_SUPER: {  // this k v -> v
            jsv v = S[SP - 1], key = S[SP - 2], th = S[SP - 3], base;
            CHECK(super_base(vm, fr, &base));
            CHECK(js_to_key(vm, key, &key));
            if (base == JSV_NULL) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot set properties of null (super)");
                goto except;
            }
            CHECK(js_set(vm, base, key, v, th, strict));
            SP -= 3;
            PUSH(v);
            break;
        }
        case OP_SUPER_REF: {  // u8 convert: this k -> this k base
            uint8_t conv = bc[pc++];
            jsv base;
            CHECK(super_base(vm, fr, &base));
            PUSH(base);
            if (conv) CHECK(js_to_key(vm, S[SP - 2], &S[SP - 2]));
            break;
        }
        case OP_GET_SUPER_REF: {  // this key base -> this key base v
            jsv base = S[SP - 1], key = S[SP - 2], th = S[SP - 3], v;
            if (base == JSV_NULL) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot read properties of null (super)");
                goto except;
            }
            CHECK(js_get(vm, base, key, th, &v));
            PUSH(v);
            break;
        }
        case OP_SET_SUPER_REF: {  // this k base v -> v
            jsv v = S[SP - 1], base = S[SP - 2], key = S[SP - 3], th = S[SP - 4];
            CHECK(js_to_key(vm, key, &key));
            if (base == JSV_NULL) {
                js_throw_error(vm, JS_ERR_TYPE, "Cannot set properties of null (super)");
                goto except;
            }
            CHECK(js_set(vm, base, key, v, th, strict));
            SP -= 4;
            PUSH(v);
            break;
        }
        case OP_SUPER_CALL: xargc = U16(); goto do_super;
        case OP_SUPER_CALL_SPREAD: {
            jsv arr = POP();
            js_object* a = OBJ(arr);
            if ((uint64_t) SP + a->elen + 64 > JS_STACK_SLOTS) {
                stack_overflow(vm);
                goto except;
            }
            for (uint32_t i = 0; i < a->elen; i++) PUSH(a->elems[i]);
            xargc = a->elen;
            goto do_super;
        }
        do_super: {  // F new.target args... -> the new this
            uint32_t args = SP - xargc;
            jsv f = S[args - 2], nt = S[args - 1];
            js_object* parent = OBJ(f)->proto;
            STEP();
            if (!parent || !js_is_constructor(mk_obj(parent))) {
                js_throw_error(vm, JS_ERR_TYPE, "Super constructor is not a constructor");
                goto except;
            }
            jsv r;
            fr->pc = pc;
            CHECK(js_construct(vm, mk_obj(parent), xargc, &S[args], nt, &r));
            SP = args - 2;
            PUSH(r);
            break;
        }
        case OP_THROW_IF_INIT:
            if (POP() != JSV_UNINIT) {
                js_throw_error(vm, JS_ERR_REFERENCE, "Super constructor may only be called once");
                goto except;
            }
            break;
        case OP_SET_HOME: {  // u8 n: home (n values) f -> unchanged, f's home set
            uint8_t n = bc[pc++];
            ((js_function*) OBJ(TOP))->home = S[SP - 2 - n];
            break;
        }
        // ---- generators ----
        case OP_GEN_START: {  // the generator object made, the frame suspended before the body
            jsv pp;
            fr->pc = pc;
            CHECK(js_get(vm, mk_obj(fr->func), JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(fr->func), &pp));
            bool ag = (k->flags & JS_CODE_ASYNC) != 0;
            js_object* proto = jsv_is_obj(pp) ? OBJ(pp) : vm->proto[ag ? JS_PROTO_ASYNC_GENERATOR : JS_PROTO_GENERATOR];
            js_generator* g = (js_generator*) js_obj_new(vm, proto, JS_CLASS_GENERATOR, sizeof(js_generator));
            if (!g) {
                oom(vm);
                goto except;
            }
            g->promise = g->queue = JSV_UNDEF;
            if (ag) {
                g->async_gen = true;
                g->queue = js_array_new(vm, 0);
                if (g->queue == JSV_UNDEF) {
                    oom(vm);
                    goto except;
                }
            }
            g->state = JS_GEN_START;
            fr->gen = &g->o;
            CHECK(gen_save(vm, g));
            jsv v = mk_obj(g);
            bool boundary = fr->native_boundary;
            SP = fr->ret_sp;
            pop_frame(vm);
            if (boundary) {
                *out = v;
                return 0;
            }
            LOAD_FRAME();
            PUSH(v);
            break;
        }
        case OP_YIELD: case OP_YIELD_RAW: {  // v -> (suspends; resumed with: received mode)
            jsv v = POP();
            js_generator* g = (js_generator*) fr->gen;
            if (g->async_gen) CHECK(ag_complete(vm, g, false, v, false));  // the front request gets it
            fr->pc = pc;
            CHECK(gen_save(vm, g));
            g->state = JS_GEN_YIELD;
            g->raw = op == OP_YIELD_RAW;
            SP = fr->ret_sp;
            pop_frame(vm);
            *out = v;
            return 0;
        }
        case OP_USING_INIT: {
            uint32_t l = U32();
            L[l] = js_dispose_list(vm);
            if (L[l] == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            break;
        }
        case OP_USING_ADD: {
            uint32_t l = U32();
            int hint = bc[pc++];
            CHECK(js_dispose_add(vm, L[l], TOP, hint));
            break;
        }
        case OP_DISPOSE_BEGIN: {
            uint32_t e = U32();
            L[e] = jsv_num(TOP) == 1 ? S[SP - 2] : JSV_HOLE;
            break;
        }
        case OP_DISPOSE_STEP: {
            uint32_t l = U32(), e = U32(), done = U32();
            jsv aw;
            int r = js_dispose_step(vm, L[l], &L[e], &aw);
            CHECK(r);
            if (r) PUSH(aw);
            else pc = done;
            break;
        }
        case OP_DISPOSE_AWAITED: {
            uint32_t e = U32();
            double m = jsv_num(POP());
            jsv v = POP();
            if (m == 1) js_dispose_combine(vm, &L[e], v);
            break;
        }
        case OP_DISPOSE_FINISH: {
            uint32_t e = U32();
            if (L[e] != JSV_HOLE) {
                S[SP - 2] = L[e];
                S[SP - 1] = jsv_from_num(1);
            }
            break;
        }
        case OP_GET_IMPORT: {
            uint32_t hops = U16(), idx = U32();
            jsv name = consts[U32()], v;
            CHECK(js_get_import(vm, fr->env, hops, idx, name, &v));
            PUSH(v);
            break;
        }
        case OP_IMPORT_META: {
            uint32_t hops = U16();
            jsv v;
            CHECK(js_import_meta(vm, fr->env, hops, &v));
            PUSH(v);
            break;
        }
        case OP_IMPORT_CALL: {
            uint32_t hops = U16();
            jsv p;
            fr->pc = pc;
            jsv opts = POP();
            CHECK(js_import_call(vm, fr->env, hops, TOP, opts, &p));
            TOP = p;
            break;
        }
        case OP_ASYNC_START: {  // an async function's frame: its promise and its suspension record
            js_generator* g = (js_generator*) js_obj_new(vm, 0, JS_CLASS_GENERATOR, sizeof(js_generator));
            if (!g) {
                oom(vm);
                goto except;
            }
            g->promise = JSV_UNDEF;
            g->async_fn = true;
            g->state = JS_GEN_RUNNING;
            fr->gen = &g->o;
            g->promise = js_promise_new(vm);
            if (g->promise == JSV_UNDEF) {
                oom(vm);
                goto except;
            }
            break;
        }
        case OP_AWAIT: {  // v -> (suspends; resumed with: value mode)
            jsv v = POP();
            js_generator* g = (js_generator*) fr->gen;
            CHECK(js_promise_await(vm, v, mk_obj(g)));
            fr->pc = pc;
            CHECK(gen_save(vm, g));
            g->state = JS_GEN_RUNNING;  // still running: an async generator queues requests meanwhile
            jsv p = g->promise;
            bool boundary = fr->native_boundary;
            SP = fr->ret_sp;
            pop_frame(vm);
            if (boundary) {
                *out = p;
                return 0;
            }
            LOAD_FRAME();
            PUSH(p);
            break;
        }
        case OP_GET_ASYNC_ITER: {  // v -> iter next (GetIterator(v, async))
            jsv v = TOP, m, it, nx;
            if (jsv_is_nullish(v)) {
                js_throw_error_v(vm, JS_ERR_TYPE, "not async iterable: ", js_typeof(vm, v));
                goto except;
            }
            CHECK(js_get(vm, v, vm->sym[JS_SYM_ASYNC_ITERATOR], v, &m));
            if (jsv_is_nullish(m)) {
                jsv si, sn;
                CHECK(js_get_iterator(vm, v, &si, &sn));
                CHECK(js_async_from_sync(vm, si, sn, &it, &nx));
            } else {
                if (!js_is_callable(m)) {
                    js_throw_error(vm, JS_ERR_TYPE, "Symbol.asyncIterator is not a function");
                    goto except;
                }
                CHECK(js_call(vm, m, v, 0, 0, &it));
                if (!jsv_is_obj(it)) {
                    js_throw_error(vm, JS_ERR_TYPE, "Result of the Symbol.asyncIterator method is not an object");
                    goto except;
                }
                CHECK(js_get(vm, it, JS_A(vm, JS_ATOM_NEXT), it, &nx));
            }
            TOP = it;
            PUSH(nx);
            break;
        }
        case OP_ITER_RESULT: {  // u32 exit: r -> value | (jumps when done)
            uint32_t exit = U32();
            jsv r = TOP, d;
            if (!jsv_is_obj(r)) {
                js_throw_error(vm, JS_ERR_TYPE, "Iterator result is not an object");
                goto except;
            }
            CHECK(js_get(vm, r, JS_A(vm, JS_ATOM_DONE), r, &d));
            if (js_to_bool(d)) {
                SP--;
                pc = exit;
            } else {
                CHECK(js_get(vm, r, JS_A(vm, JS_ATOM_VALUE), r, &TOP));
            }
            break;
        }
        case OP_ITER_RETURN: {  // u32 it, u32 skip: -> the return() result | (jumps when there is none)
            uint32_t it = U32(), skip = U32();
            jsv iter = L[it], m, r;
            L[it] = JSV_UNDEF;
            if (iter == JSV_UNDEF) {
                pc = skip;
                break;
            }
            CHECK(get_method(vm, iter, JS_A(vm, JS_ATOM_RETURN), &m));
            if (m == JSV_UNDEF) {
                pc = skip;
                break;
            }
            CHECK(js_call(vm, m, iter, 0, 0, &r));
            PUSH(r);
            break;
        }
        case OP_ADELEGATE: {
            uint32_t it = U32(), nx = U32(), rv = U32(), rm = U32(), noret = U32(), nothrow = U32();
            jsv iter = L[it], recv = L[rv], f, r;
            double m = jsv_num(L[rm]);
            STEP();
            if (m == 0) {
                CHECK(js_call(vm, L[nx], iter, 1, &recv, &r));
            } else {
                CHECK(get_method(vm, iter, JS_A(vm, m == 1 ? JS_ATOM_THROW : JS_ATOM_RETURN), &f));
                if (f == JSV_UNDEF) {
                    pc = m == 2 ? noret : nothrow;
                    break;
                }
                CHECK(js_call(vm, f, iter, 1, &recv, &r));
            }
            PUSH(r);
            break;
        }
        case OP_ADELEGATE_RES: {
            uint32_t rm = U32(), dn = U32(), rt = U32();
            jsv r = TOP, d;
            if (!jsv_is_obj(r)) {
                js_throw_error(vm, JS_ERR_TYPE, "Iterator result is not an object");
                goto except;
            }
            CHECK(js_get(vm, r, JS_A(vm, JS_ATOM_DONE), r, &d));
            bool done = js_to_bool(d);
            CHECK(js_get(vm, r, JS_A(vm, JS_ATOM_VALUE), r, &TOP));
            if (done) pc = jsv_num(L[rm]) == 2 ? rt : dn;
            break;
        }
        case OP_JMODE: {
            uint32_t rm = U32(), t = U32();
            if (jsv_num(L[rm]) != 2) pc = t;
            break;
        }
        case OP_UNWRAP: {
            uint32_t rv = U32(), rm = U32();
            double m = jsv_num(POP());
            L[rv] = POP();
            L[rm] = jsv_from_num(m == 1 ? 1 : 2);
            break;
        }
        case OP_CHECK_OBJ:
            if (!jsv_is_obj(POP())) {
                js_throw_error(vm, JS_ERR_TYPE, "Iterator result is not an object");
                goto except;
            }
            break;
        case OP_GEN_RESUME: {  // u32 return path: received mode -> received
            uint32_t t = U32();
            double m = jsv_num(POP());
            if (m == 1) {
                js_throw(vm, POP());
                goto except;
            }
            if (m == 2) pc = t;
            break;
        }
        case OP_DELEGATE: {  // u32 it, nx, done, ret: received mode -> inner result | value
            uint32_t it = U32(), nx = U32(), dn = U32(), rt = U32();
            double m = jsv_num(POP());
            jsv recv = POP(), iter = L[it], r, f;
            STEP();
            if (m == 0) {
                CHECK(js_call(vm, L[nx], iter, 1, &recv, &r));
            } else {
                CHECK(get_method(vm, iter, m == 1 ? JS_A(vm, JS_ATOM_THROW) : JS_A(vm, JS_ATOM_RETURN), &f));
                if (f == JSV_UNDEF) {
                    if (m == 2) {
                        PUSH(recv);
                        pc = rt;
                        break;
                    }
                    CHECK(js_iter_close(vm, iter, false));
                    js_throw_error(vm, JS_ERR_TYPE, "The iterator does not provide a 'throw' method");
                    goto except;
                }
                CHECK(js_call(vm, f, iter, 1, &recv, &r));
            }
            if (!jsv_is_obj(r)) {
                js_throw_error(vm, JS_ERR_TYPE, "Iterator result is not an object");
                goto except;
            }
            jsv d;
            CHECK(js_get(vm, r, JS_A(vm, JS_ATOM_DONE), r, &d));
            if (js_to_bool(d)) {
                jsv v;
                CHECK(js_get(vm, r, JS_A(vm, JS_ATOM_VALUE), r, &v));
                PUSH(v);
                pc = m == 2 ? rt : dn;
            } else {
                PUSH(r);
            }
            break;
        }
        default:
            js_throw_error(vm, JS_ERR_SYNTAX, "internal: bad opcode");
            goto except;
        }
        continue;
    except:
        for (;;) {
            uint32_t fi = vm->nframes - 1;
            fr = &vm->frames[fi];
            if (!vm->interrupted && vm->ntries && vm->tries[vm->ntries - 1].frame == fi) {
                js_try* t = &vm->tries[--vm->ntries];
                SP = t->sp;
                fr->env = t->env;
                jsv e = vm->exc;
                vm->exc = JSV_UNDEF;
                vm->has_exc = false;
                LOAD_FRAME();
                pc = t->pc;
                PUSH(e);
                break;
            }
            while (vm->ntries && vm->tries[vm->ntries - 1].frame >= fi) vm->ntries--;
            if (fr->gen) ((js_generator*) fr->gen)->state = JS_GEN_DONE;
            if (fr->gen && (((js_generator*) fr->gen)->async_fn || ((js_generator*) fr->gen)->async_gen) &&
                !vm->interrupted) {
                // an async function's throw rejects its promise (the caller gets the promise), an
                // async generator's its front request
                js_generator* g = (js_generator*) fr->gen;
                jsv p = g->promise, e = vm->exc;
                vm->exc = JSV_UNDEF;
                vm->has_exc = false;
                bool boundary = fr->native_boundary;
                SP = fr->ret_sp;
                pop_frame(vm);
                int st = g->async_gen ? ag_complete(vm, g, true, e, true) : js_promise_settle(vm, p, true, e);
                if (st < 0) continue;  // out of memory: unwind on
                if (boundary) {
                    *out = p;
                    return 0;
                }
                LOAD_FRAME();
                PUSH(p);
                break;
            }
            bool boundary = fr->native_boundary;
            SP = fr->ret_sp;
            pop_frame(vm);
            if (boundary) return -1;
        }
    }
#undef SP
#undef PUSH
#undef POP
#undef TOP
}

// ================= eval and scripts =================

static int compile_and_run(js_vm* vm, jsv src, bool strict, bool eval, js_env* env, jsv this_val, js_function* fn,
                           jsv new_target, int in_params, jsv* out) {
    bool nt = fn && (fn->code->flags & JS_CODE_NEW_TARGET), sup = fn && jsv_is_obj(fn->home);
    js_string* s = (js_string*) jsv_ptr(src);
    uint64_t cap = (uint64_t) s->len * 3 + 1;
    char* u8 = (char*) html_pages_alloc(cap);
    if (!u8) return oom(vm);
    uint32_t n = js_str_to_wtf8(src, u8, (uint32_t) cap);
    // the private names visible at the eval (made-up bindings "#x" of the classes around it)
    char* privs = 0;
    uint32_t plen = 0, pcap = 0;
    for (js_env* e = env; eval && e; e = e->parent) {
        if (!e->names) continue;
        for (uint32_t i = 0; i < e->names->h.aux; i++) {
            jsv nm = e->names->names[i];
            if (!jsv_is_str(nm)) continue;
            js_string* ns = (js_string*) jsv_ptr(nm);
            if (ns->len < 2 || ns->u[0] != '#') continue;
            uint32_t need = plen + ns->len * 3 + 1;
            if (need > pcap) {
                uint32_t ncap = need * 2 + 64;
                char* np = (char*) html_pages_alloc(ncap);
                if (!np) {
                    if (privs) html_pages_free(privs, pcap);
                    html_pages_free(u8, cap);
                    return oom(vm);
                }
                for (uint32_t j = 0; j < plen; j++) np[j] = privs[j];
                if (privs) html_pages_free(privs, pcap);
                privs = np;
                pcap = ncap;
            }
            for (uint32_t j = 1; j < ns->len; j++) {
                uint32_t c = ns->u[j];
                if (c < 0x80) {
                    privs[plen++] = (char) c;
                } else if (c < 0x800) {
                    privs[plen++] = (char) (0xC0 | c >> 6);
                    privs[plen++] = (char) (0x80 | (c & 63));
                } else {  // surrogate halves pass as WTF-8, like the source
                    privs[plen++] = (char) (0xE0 | c >> 12);
                    privs[plen++] = (char) (0x80 | ((c >> 6) & 63));
                    privs[plen++] = (char) (0x80 | (c & 63));
                }
            }
            privs[plen++] = 0;
        }
    }
    js_program prog = {0};
    bool ok = js_parse_eval((const uint8_t*) u8, n, (strict ? JS_PARSE_STRICT : 0) | JS_PARSE_WTF8 | (nt ? JS_PARSE_NEW_TARGET : 0) |
                                                     (sup ? JS_PARSE_SUPER_PROP : 0) |
                                                     (fn && (fn->code->flags & JS_CODE_FIELD_INIT) ? JS_PARSE_NO_ARGUMENTS : 0),
                              privs, plen, &prog);
    if (privs) html_pages_free(privs, pcap);
    if (!ok) {
        jsv m = js_str_from_utf8(vm, prog.err, cstr_len(prog.err));
        js_program_free(&prog);
        html_pages_free(u8, cap);
        jsv e = m == JSV_UNDEF ? JSV_UNDEF : js_make_error(vm, JS_ERR_SYNTAX, m);
        return js_throw(vm, e == JSV_UNDEF ? JSV_NULL : e);
    }
    js_compile_opts o = {0};
    o.eval = eval;
    o.env = env;
    o.strict_caller = strict;
    o.in_function = nt;
    o.in_params = (uint8_t) in_params;
    const char* err = 0;
    js_code* code = js_compile(vm, &prog, (const uint8_t*) u8, n, src, eval ? &o : 0, &err);
    js_program_free(&prog);
    html_pages_free(u8, cap);
    if (!code) return js_throw_error(vm, JS_ERR_SYNTAX, err ? err : "compile error");
    return run_code(vm, code, env ? env : vm->global_env, this_val, fn, new_target, out);
}

int js_direct_eval(js_vm* vm, jsv src, bool strict, js_env* env, jsv this_val, js_function* fn, jsv new_target,
                   int in_params, jsv* out) {
    if (!env) this_val = mk_obj(vm->global);
    return compile_and_run(vm, src, strict, true, env, this_val, fn, new_target, in_params, out);
}

js_result js_eval_script(js_vm* vm, const uint8_t* src, uint32_t len, bool strict) {
    js_result res = {false, JSV_UNDEF};
    // the C stack is scanned from here down (a top-level entry; nested ones keep the outer mark)
    if (vm->nframes == 0) vm->stack_top = (uintptr_t) __builtin_frame_address(0);
    jsv s = js_str_from_utf8(vm, (const char*) src, len);
    if (s == JSV_UNDEF) {
        oom(vm);
    } else {
        jsv v;
        if (compile_and_run(vm, s, strict, false, 0, mk_obj(vm->global), 0, JSV_UNDEF, 0, &v) == 0) {
            res.ok = true;
            res.value = v;
            return res;
        }
    }
    res.value = vm->exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    return res;
}

jsv js_error_to_string_simple(js_vm* vm, jsv exc) {
    jsv s = JSV_UNDEF;
    if (jsv_is_obj(exc)) {
        jsv name = js_get_simple(vm, exc, JS_A(vm, JS_ATOM_NAME));
        jsv msg = js_get_simple(vm, exc, JS_A(vm, JS_ATOM_MESSAGE));
        if (!jsv_is_str(name)) name = js_str_from_ascii(vm, "Error");
        s = name;
        if (jsv_is_str(msg) && ((js_string*) jsv_ptr(msg))->len) {
            jsv sep = js_str_from_ascii(vm, ": ");
            if (sep != JSV_UNDEF && s != JSV_UNDEF) s = js_str_concat(vm, s, sep);
            if (s != JSV_UNDEF) s = js_str_concat(vm, s, msg);
        }
    } else if (js_to_string(vm, exc, &s) < 0) {
        vm->has_exc = false;
        vm->exc = JSV_UNDEF;
        s = js_str_from_ascii(vm, "<exception>");
    }
    return s == JSV_UNDEF ? JS_A(vm, JS_ATOM_EMPTY) : s;
}

// ================= setup =================

// JS_ATOM_* in order, NUL separated.
static const char g_atom_names[] =
    "\0length\0prototype\0constructor\0name\0message\0toString\0valueOf\0undefined\0null\0true\0false\0"
    "number\0string\0boolean\0object\0function\0symbol\0bigint\0callee\0caller\0arguments\0get\0set\0"
    "value\0writable\0enumerable\0configurable\0eval\0NaN\0Infinity\0-Infinity\0" "0\0index\0input\0"
    "lastIndex\0source\0flags\0global\0stack\0join\0toJSON\0done\0next\0cause\0toISOString\0groups\0return\0throw";

// JS_SYM_* descriptions, NUL separated.
static const char g_sym_names[] =
    "Symbol.iterator\0Symbol.hasInstance\0Symbol.toPrimitive\0Symbol.toStringTag\0Symbol.unscopables\0"
    "Symbol.species\0Symbol.isConcatSpreadable\0Symbol.asyncIterator\0Symbol.match\0Symbol.matchAll\0"
    "Symbol.replace\0Symbol.search\0Symbol.split\0Symbol.dispose\0Symbol.asyncDispose";

bool js_vm_init(js_vm* vm) {
    uint8_t* z = (uint8_t*) vm;
    for (uint64_t i = 0; i < sizeof(*vm); i++) z[i] = 0;
    if (!js_mem_init(vm)) return false;
    vm->stack = (jsv*) html_pages_alloc((uint64_t) JS_STACK_SLOTS * sizeof(jsv));
    vm->frames = (js_frame*) html_pages_alloc((uint64_t) JS_MAX_FRAMES * sizeof(js_frame));
    if (!vm->stack || !vm->frames) return false;
    vm->exc = vm->eval_fn = vm->throw_type_error = vm->host_roots = JSV_UNDEF;
    vm->no_gc++;
    const char* p = g_atom_names;
    for (uint32_t i = 0; i < JS_ATOM_COUNT; i++) {
        uint32_t n = cstr_len(p);
        jsv s = js_str_from_utf8(vm, p, n);
        if (s == JSV_UNDEF) return false;
        vm->atom_cache[i] = js_intern(vm, s);
        if (vm->atom_cache[i] == JSV_UNDEF) return false;
        p += n + 1;
    }
    p = g_sym_names;
    for (uint32_t i = 0; i < JS_SYM_COUNT; i++) {
        uint32_t n = cstr_len(p);
        js_symbol* sy = (js_symbol*) js_cell_alloc(vm, JS_CELL_SYMBOL, sizeof(js_symbol));
        if (!sy) return false;
        sy->desc = js_str_from_utf8(vm, p, n);
        vm->sym[i] = JSV_MK(JSV_TAG_SYM, (uintptr_t) sy);
        p += n + 1;
    }
    js_object* r = realm_setup(vm);
    js_realm_enter(vm, r);
    bool ok = r != 0;
    vm->no_gc--;
    vm->stack_top = 0;  // set by each top-level entry (js_eval_script), on whatever thread runs it
    return ok;
}

void js_vm_free(js_vm* vm) {
    js_mem_free(vm);
    if (vm->stack) html_pages_free(vm->stack, (uint64_t) JS_STACK_SLOTS * sizeof(jsv));
    if (vm->frames) html_pages_free(vm->frames, (uint64_t) JS_MAX_FRAMES * sizeof(js_frame));
    if (vm->tries) html_pages_free(vm->tries, (uint64_t) vm->try_cap * sizeof(js_try));
    if (vm->atoms) html_pages_free(vm->atoms, (uint64_t) vm->atom_cap * sizeof(js_string*));
    vm->stack = 0;
    vm->frames = 0;
    vm->tries = 0;
    vm->atoms = 0;
}
