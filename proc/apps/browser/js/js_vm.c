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
    if (jsv_is_num(v)) {
        *out = v;
        return 0;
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
    if (code->flags & JS_CODE_CTOR) {
        jsv p = js_obj_plain(vm);
        if (p == JSV_UNDEF) return JSV_UNDEF;
        if (!js_define_value(vm, OBJ(p), JS_A(vm, JS_ATOM_CONSTRUCTOR), mk_obj(f), JS_P_WRITABLE | JS_P_CONFIGURABLE) ||
            !js_define_value(vm, &f->o, JS_A(vm, JS_ATOM_PROTOTYPE), p, JS_P_WRITABLE))
            return JSV_UNDEF;
    }
    return mk_obj(f);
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
    if (jsv_is_sym(key)) {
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

int js_get_prototype_from_ctor(js_vm* vm, jsv ctor, int def, js_object** out) {
    *out = vm->proto[def];
    if (!jsv_is_obj(ctor)) return 0;
    jsv p;
    if (js_get(vm, ctor, JS_A(vm, JS_ATOM_PROTOTYPE), ctor, &p) < 0) return -1;
    if (jsv_is_obj(p)) *out = OBJ(p);
    return 0;
}

int js_ordinary_has_instance(js_vm* vm, jsv c, jsv v) {
    if (!js_is_callable(c)) return 0;
    if (OBJ(c)->h.cls == JS_CLASS_BOUND) return js_instance_of(vm, v, ((js_bound*) OBJ(c))->target);
    if (!jsv_is_obj(v)) return 0;
    jsv p;
    if (js_get(vm, c, JS_A(vm, JS_ATOM_PROTOTYPE), c, &p) < 0) return -1;
    if (!jsv_is_obj(p)) return js_throw_error(vm, JS_ERR_TYPE, "Function has non-object prototype in instanceof check");
    for (js_object* o = OBJ(v)->proto; o; o = o->proto)
        if (o == OBJ(p)) return 1;
    return 0;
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

static js_env* new_env(js_vm* vm, uint32_t kind, uint32_t size, js_scope_names* names, js_env* parent) {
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

static int ref_get(js_vm* vm, nref* r, jsv name, jsv* out) {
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
    case NR_OBJ: return js_get(vm, r->obj, name, r->obj, out);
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
        if (strict && !r->with) {
            // a global var deleted meanwhile is an unresolvable reference again
            int h = js_has(vm, OBJ(r->obj), name);
            if (h < 0) return -1;
            if (!h) return throw_named(vm, JS_ERR_REFERENCE, name, " is not defined");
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
static bool eval_var_conflict(js_env* env, js_env* ve, jsv name) {
    for (js_env* e = env; e; e = e->parent) {
        if (e->h.cls == JS_ENV_WITH) continue;
        int k = name_kind(e, name);
        if (e == ve) return k == 1 || k == 3;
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
static int decl_var(js_vm* vm, js_env* env, jsv name, bool eval) {
    js_env* e = var_env(env);
    uint32_t slot;
    if (!e) return 0;
    if (eval && eval_var_conflict(env, e, name)) return redeclared(vm, name);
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
    if (!ve || (eval && eval_var_conflict(env, ve, name))) return 0;
    if (ve->h.cls == JS_ENV_FUNC) {
        *ok = true;
        return decl_var(vm, env, name, eval);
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
    if (k->flags & JS_CODE_ARROW) {
        this_val = fn->this_val;
        new_target = fn->new_target;
    } else if (!(k->flags & JS_CODE_STRICT)) {
        if (jsv_is_nullish(this_val)) this_val = mk_obj(vm->global);
        else if (!jsv_is_obj(this_val) && js_to_object(vm, this_val, &this_val) < 0) return -1;
    }
    js_frame* f = &vm->frames[vm->nframes++];
    *f = (js_frame) {0};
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
    case JS_CLASS_NATIVE: {
        vm->native_depth++;
        int r = js_native_call(vm, (js_native*) o, this_val, argc, argv, construct ? new_target : JSV_UNDEF, out);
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
        if (!construct && (o->h.aux & JS_O_CLASS_CTOR))
            return js_throw_error(vm, JS_ERR_TYPE, "Class constructor cannot be invoked without 'new'");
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
    if (OBJ(f)->h.cls == JS_CLASS_FUNCTION) {
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_OBJECT, &proto) < 0) return -1;
        js_object* o = js_obj_new(vm, proto, JS_CLASS_OBJECT, sizeof(js_object));
        if (!o) return oom(vm);
        this_val = mk_obj(o);
    }
    return call_value(vm, f, this_val, argc, argv, new_target, true, out);
}

// Runs script or eval code in env with this.
static int run_code(js_vm* vm, js_code* code, js_env* env, jsv this_val, jsv* out) {
    if (vm->nframes >= JS_MAX_FRAMES || vm->native_depth >= JS_MAX_NATIVE_DEPTH) return stack_overflow(vm);
    uint32_t base = vm->sp;
    if ((uint64_t) base + code->nlocals + code->maxstack + 16 > JS_STACK_SLOTS) return stack_overflow(vm);
    for (uint32_t i = 0; i < code->nlocals; i++) vm->stack[base + i] = JSV_UNDEF;
    js_frame* f = &vm->frames[vm->nframes++];
    *f = (js_frame) {0};
    f->code = code;
    f->base = base;
    f->sp_base = base + code->nlocals;
    f->args = base;
    f->env = env;
    f->this_val = this_val;
    f->new_target = JSV_UNDEF;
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
    double x, y;
    if (js_to_number(vm, a, &x) < 0 || js_to_number(vm, b, &y) < 0) return -1;
    *out = jsv_from_num(x + y);
    return 0;
}

static int op_arith(js_vm* vm, uint8_t op, jsv a, jsv b, jsv* out) {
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
    double x, y;
    if (js_to_number(vm, a, &x) < 0 || js_to_number(vm, b, &y) < 0) return -1;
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
            js_object* p = OBJ(it->obj)->proto;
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
        if (OBJ(it->obj)->proto) {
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

static int run(js_vm* vm, jsv* out) {
    jsv* const S = vm->stack;
    js_frame* fr;
    js_code* k;
    const uint8_t* bc;
    const jsv* consts;
    jsv* L;
    uint32_t pc;
    bool strict;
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
        case OP_OVER: S[SP] = S[SP - 2]; SP++; break;
        // ---- locals ----
        case OP_GET_LOC: PUSH(L[U32()]); break;
        case OP_PUT_LOC: L[U32()] = POP(); break;
        case OP_SET_LOC: L[U32()] = TOP; break;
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
            CHECK(ref_get(vm, &r, name, &v));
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
        case OP_DECL_VAR: CHECK(decl_var(vm, fr->env, consts[U32()], (k->flags & JS_CODE_EVAL) != 0)); break;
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
            CHECK(js_to_int32(vm, TOP, &i));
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
        case OP_JNULLISH: {
            uint32_t t = U32();
            if (jsv_is_nullish(TOP)) pc = t;
            break;
        }
        case OP_CALL: case OP_CALL_EVAL: {
            uint32_t argc = U16();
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
                        CHECK(js_direct_eval(vm, S[args], strict, fr->env, fr->this_val, fr->func, &r));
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
        case OP_NEW: {
            uint32_t argc = U16();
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
                js_object* proto;
                CHECK(js_get_prototype_from_ctor(vm, f, JS_PROTO_OBJECT, &proto));
                js_object* o = js_obj_new(vm, proto, JS_CLASS_OBJECT, sizeof(js_object));
                if (!o) {
                    oom(vm);
                    goto except;
                }
                CHECK(push_frame(vm, (js_function*) fo, mk_obj(o), argc, args, f, true, false, args - 1));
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
            if (fr->construct && !jsv_is_obj(v)) v = fr->this_val;
            uint32_t fi = vm->nframes - 1;
            while (vm->ntries && vm->tries[vm->ntries - 1].frame >= fi) vm->ntries--;
            bool boundary = fr->native_boundary;
            SP = fr->ret_sp;
            vm->nframes--;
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
            if (name == JS_A(vm, JS_ATOM_EMPTY)) js_throw_error(vm, JS_ERR_REFERENCE, "Invalid assignment target");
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
            bool boundary = fr->native_boundary;
            SP = fr->ret_sp;
            vm->nframes--;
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
                           jsv* out) {
    js_string* s = (js_string*) jsv_ptr(src);
    uint64_t cap = (uint64_t) s->len * 3 + 1;
    char* u8 = (char*) html_pages_alloc(cap);
    if (!u8) return oom(vm);
    uint32_t n = js_str_to_wtf8(src, u8, (uint32_t) cap);
    js_program prog = {0};
    bool ok = js_parse((const uint8_t*) u8, n, (strict ? JS_PARSE_STRICT : 0) | JS_PARSE_WTF8, &prog);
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
    o.in_function = fn != 0;
    const char* err = 0;
    js_code* code = js_compile(vm, &prog, (const uint8_t*) u8, n, src, eval ? &o : 0, &err);
    js_program_free(&prog);
    html_pages_free(u8, cap);
    if (!code) return js_throw_error(vm, JS_ERR_SYNTAX, err ? err : "compile error");
    return run_code(vm, code, env ? env : vm->global_env, this_val, out);
}

int js_direct_eval(js_vm* vm, jsv src, bool strict, js_env* env, jsv this_val, js_function* fn, jsv* out) {
    if (!env) this_val = mk_obj(vm->global);
    return compile_and_run(vm, src, strict, true, env, this_val, fn, out);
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
        if (compile_and_run(vm, s, strict, false, 0, mk_obj(vm->global), 0, &v) == 0) {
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
    "lastIndex\0source\0flags\0global\0stack\0join\0toJSON\0done\0next\0cause\0toISOString\0groups";

// JS_SYM_* descriptions, NUL separated.
static const char g_sym_names[] =
    "Symbol.iterator\0Symbol.hasInstance\0Symbol.toPrimitive\0Symbol.toStringTag\0Symbol.unscopables\0"
    "Symbol.species\0Symbol.isConcatSpreadable\0Symbol.asyncIterator\0Symbol.match\0Symbol.matchAll\0"
    "Symbol.replace\0Symbol.search\0Symbol.split";

bool js_vm_init(js_vm* vm) {
    uint8_t* z = (uint8_t*) vm;
    for (uint64_t i = 0; i < sizeof(*vm); i++) z[i] = 0;
    if (!js_mem_init(vm)) return false;
    vm->stack = (jsv*) html_pages_alloc((uint64_t) JS_STACK_SLOTS * sizeof(jsv));
    vm->frames = (js_frame*) html_pages_alloc((uint64_t) JS_MAX_FRAMES * sizeof(js_frame));
    if (!vm->stack || !vm->frames) return false;
    vm->exc = vm->eval_fn = vm->throw_type_error = JSV_UNDEF;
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
    js_env* ge = new_env(vm, JS_ENV_GLOBAL, 0, 0, 0);
    js_object* lex = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
    if (!ge || !lex) return false;
    ge->obj = mk_obj(lex);
    vm->global_env = ge;
    bool ok = js_lib_init(vm);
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
