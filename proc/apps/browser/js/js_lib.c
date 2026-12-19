// The built-in library: realm setup and the core objects - Object,
// Function, the Error types, Boolean, Symbol, Reflect and the global
// functions. Arrays, strings, numbers/Math and JSON are their own parts
// (js_lib_*.c); js_native_call() dispatches by id range.

#include "js_lib.h"

static uint32_t cstr_len(const char* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

// ================= helpers =================

jsv lib_atom(js_vm* vm, const char* s) {
    jsv v = js_str_from_utf8(vm, s, cstr_len(s));
    return v == JSV_UNDEF ? v : js_intern(vm, v);
}

jsv lib_str(js_vm* vm, const char* s) {
    return js_str_from_utf8(vm, s, cstr_len(s));
}

int lib_type_error(js_vm* vm, const char* msg) {
    return js_throw_error(vm, JS_ERR_TYPE, msg);
}

int lib_oom(js_vm* vm) {
    return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
}

jsv lib_fn_key(js_vm* vm, js_object* target, jsv key, const char* name, uint32_t id, uint32_t length, uint32_t attrs) {
    jsv f = js_native_new(vm, id, 0, name, length);
    if (f == JSV_UNDEF || key == JSV_UNDEF || !js_define_value(vm, target, key, f, attrs)) return JSV_UNDEF;
    return f;
}

jsv lib_fn(js_vm* vm, js_object* target, const char* name, uint32_t id, uint32_t length) {
    return lib_fn_key(vm, target, lib_atom(vm, name), name, id, length, JS_P_WRITABLE | JS_P_CONFIGURABLE);
}

bool lib_val(js_vm* vm, js_object* target, const char* name, jsv v, uint32_t attrs) {
    jsv k = lib_atom(vm, name);
    return k != JSV_UNDEF && js_define_value(vm, target, k, v, attrs);
}

bool lib_getter(js_vm* vm, js_object* target, jsv key, const char* name, uint32_t id) {
    jsv f = js_native_new(vm, id, 0, name, 0);
    return f != JSV_UNDEF && js_define_accessor(vm, target, key, f, JSV_UNDEF, JS_P_CONFIGURABLE);
}

js_object* lib_ctor(js_vm* vm, const char* name, uint32_t id, uint32_t length, int slot) {
    jsv c = js_native_new(vm, id, 0, name, length);
    if (c == JSV_UNDEF) return 0;
    js_object* co = OBJ(c);
    co->h.aux |= JS_O_CONSTRUCTOR;
    js_object* p = vm->proto[slot];
    if (!js_define_value(vm, co, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(p), 0) ||
        !js_define_value(vm, p, JS_A(vm, JS_ATOM_CONSTRUCTOR), c, JS_P_WRITABLE | JS_P_CONFIGURABLE) ||
        !lib_val(vm, vm->global, name, c, JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return 0;
    vm->ctor[slot] = co;
    return co;
}

bool lib_is_array(jsv v) {
    while (jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_PROXY && ((js_proxy*) OBJ(v))->handler != JSV_NULL)
        v = ((js_proxy*) OBJ(v))->target;
    return jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_ARRAY;
}

int lib_index_key(js_vm* vm, double i, jsv* key) {
    if (i >= 0 && i < 4294967295.0) {
        *key = jsv_from_num(i);
        return 0;
    }
    return js_to_key(vm, jsv_from_num(i), key);
}

int lib_length(js_vm* vm, jsv o, double* out) {
    jsv v;
    if (jsv_is_obj(o) && OBJ(o)->h.cls == JS_CLASS_ARRAY) {
        *out = OBJ(o)->length;
        return 0;
    }
    if (js_get(vm, o, JS_A(vm, JS_ATOM_LENGTH), o, &v) < 0) return -1;
    return js_to_length(vm, v, out);
}

int lib_get_index(js_vm* vm, jsv o, double i, jsv* out) {
    jsv k;
    if (lib_index_key(vm, i, &k) < 0) return -1;
    return js_get(vm, o, k, o, out);
}

int lib_set_index(js_vm* vm, jsv o, double i, jsv v) {
    jsv k;
    if (lib_index_key(vm, i, &k) < 0) return -1;
    return js_set(vm, o, k, v, o, true) < 0 ? -1 : 0;
}

int lib_has_index(js_vm* vm, jsv o, double i) {
    jsv k;
    if (lib_index_key(vm, i, &k) < 0) return -1;
    return js_has(vm, OBJ(o), k);
}

int lib_delete_index(js_vm* vm, jsv o, double i) {
    jsv k;
    if (lib_index_key(vm, i, &k) < 0) return -1;
    return js_delete(vm, OBJ(o), k, true) < 0 ? -1 : 0;
}

// SetterThatIgnoresPrototypeProperties(this, home, p, v)
int lib_ignoring_setter(js_vm* vm, jsv this_val, js_object* home, jsv key, jsv v) {
    if (!jsv_is_obj(this_val)) return lib_type_error(vm, "setter called on a non-object");
    if (OBJ(this_val) == home) return lib_type_error(vm, "cannot set it on the prototype that holds the accessor");
    js_desc d;
    int r = js_get_own(vm, OBJ(this_val), key, &d);
    if (r < 0) return -1;
    if (!r) return lib_create_data(vm, this_val, key, v);
    return js_set(vm, this_val, key, v, this_val, true) < 0 ? -1 : 0;
}

// a data property found along the prototype chain without running any code
static jsv plain_data(js_object* o, jsv key) {
    for (int n = 0; o && n < 64; o = o->proto, n++) {
        if (o->h.cls == JS_CLASS_PROXY) return JSV_UNDEF;
        js_prop* p = js_own_prop(o, key);
        if (p) return (p->attrs & JS_P_ACCESSOR) ? JSV_UNDEF : p->value;
    }
    return JSV_UNDEF;
}

int lib_create_data(js_vm* vm, jsv o, jsv key, jsv v) {
    js_desc d = {.value = v, .attrs = JS_P_DEFAULT, .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
    return js_define(vm, OBJ(o), key, &d, true) < 0 ? -1 : 0;
}

jsv lib_array_from_list(js_vm* vm, const jsv* v, uint32_t n) {
    jsv a = js_array_new(vm, 0);
    if (a == JSV_UNDEF) return a;
    for (uint32_t i = 0; i < n; i++)
        if (!js_array_push(vm, OBJ(a), v[i])) return JSV_UNDEF;
    return a;
}

int lib_list_from_array_like(js_vm* vm, jsv o, jsv* arr) {
    if (!jsv_is_obj(o)) return lib_type_error(vm, "CreateListFromArrayLike called on non-object");
    double len;
    if (lib_length(vm, o, &len) < 0) return -1;
    if (len > 10000000) return js_throw_error(vm, JS_ERR_RANGE, "too many arguments");
    jsv a = js_array_new(vm, 0);
    if (a == JSV_UNDEF) return lib_oom(vm);
    for (double i = 0; i < len; i++) {
        jsv v;
        if (lib_get_index(vm, o, i, &v) < 0) return -1;
        if (!js_array_push(vm, OBJ(a), v)) return lib_oom(vm);
    }
    *arr = a;
    return 0;
}

int lib_this_number(js_vm* vm, jsv t, double* out) {
    if (jsv_is_num(t)) {
        *out = jsv_num(t);
        return 0;
    }
    if (jsv_is_obj(t) && OBJ(t)->h.cls == JS_CLASS_NUMBER) {
        *out = jsv_num(((js_wrapper*) OBJ(t))->value);
        return 0;
    }
    return lib_type_error(vm, "this is not a Number");
}

int lib_this_string(js_vm* vm, jsv t, jsv* out) {
    if (jsv_is_nullish(t)) return lib_type_error(vm, "String.prototype method called on null or undefined");
    return js_to_string(vm, t, out);
}

// ================= ids =================

enum {
    F_OBJECT = NF_CORE, F_OBJ_GET_PROTO, F_OBJ_SET_PROTO, F_OBJ_CREATE, F_OBJ_DEFINE_PROP, F_OBJ_DEFINE_PROPS,
    F_OBJ_GOPD, F_OBJ_GOPDS, F_OBJ_GOPN, F_OBJ_GOPS, F_OBJ_KEYS, F_OBJ_VALUES, F_OBJ_ENTRIES, F_OBJ_ASSIGN,
    F_OBJ_FREEZE, F_OBJ_IS_FROZEN, F_OBJ_SEAL, F_OBJ_IS_SEALED, F_OBJ_PREVENT_EXT, F_OBJ_IS_EXT, F_OBJ_IS,
    F_OBJ_HAS_OWN, F_OBJ_FROM_ENTRIES,
    F_OP_HAS_OWN, F_OP_IS_PROTO_OF, F_OP_PROP_IS_ENUM, F_OP_TO_STRING, F_OP_TO_LOCALE, F_OP_VALUE_OF,
    F_OP_PROTO_GET, F_OP_PROTO_SET, F_OP_DEFINE_GETTER, F_OP_DEFINE_SETTER, F_OP_LOOKUP_GETTER, F_OP_LOOKUP_SETTER,
    F_FUNCTION, F_FP, F_FP_CALL, F_FP_APPLY, F_FP_BIND, F_FP_TO_STRING, F_FP_HAS_INSTANCE,
    F_ERROR, F_ERR_TO_STRING, F_ERR_IS_ERROR, F_ERR_STACK_GET, F_ERR_STACK_SET,
    F_BOOLEAN, F_BOOL_TO_STRING, F_BOOL_VALUE_OF,
    F_SYMBOL, F_SYM_FOR, F_SYM_KEY_FOR, F_SYM_TO_STRING, F_SYM_VALUE_OF, F_SYM_DESC, F_SYM_TO_PRIM,
    F_REF_APPLY, F_REF_CONSTRUCT, F_REF_DEFINE, F_REF_DELETE, F_REF_GET, F_REF_GOPD, F_REF_GET_PROTO, F_REF_HAS,
    F_REF_IS_EXT, F_REF_OWN_KEYS, F_REF_PREVENT_EXT, F_REF_SET, F_REF_SET_PROTO,
    F_EVAL, F_IS_NAN, F_IS_FINITE, F_PRINT, F_THROW_TYPE_ERROR, F_GC, F_EVAL_SCRIPT, F_CREATE_REALM,
    F_ITER_PROTO_ITER, F_GEN_NEXT, F_GEN_THROW, F_GEN_RETURN,
};

// ================= descriptors =================

int js_to_desc(js_vm* vm, jsv o, js_desc* d) {
    if (!jsv_is_obj(o)) return lib_type_error(vm, "Property description must be an object");
    d->has = 0;
    d->attrs = 0;
    d->value = d->get = d->set = JSV_UNDEF;
    static const uint8_t atoms[6] = {JS_ATOM_ENUMERABLE, JS_ATOM_CONFIGURABLE, JS_ATOM_VALUE, JS_ATOM_WRITABLE,
                                     JS_ATOM_GET, JS_ATOM_SET};
    static const uint8_t flags[6] = {JS_D_ENUMERABLE, JS_D_CONFIGURABLE, JS_D_VALUE, JS_D_WRITABLE, JS_D_GET, JS_D_SET};
    for (int i = 0; i < 6; i++) {
        jsv key = JS_A(vm, atoms[i]);
        int h = js_has(vm, OBJ(o), key);
        if (h < 0) return -1;
        if (!h) continue;
        jsv v;
        if (js_get(vm, o, key, o, &v) < 0) return -1;
        d->has |= flags[i];
        switch (flags[i]) {
        case JS_D_ENUMERABLE: if (js_to_bool(v)) d->attrs |= JS_P_ENUMERABLE; break;
        case JS_D_CONFIGURABLE: if (js_to_bool(v)) d->attrs |= JS_P_CONFIGURABLE; break;
        case JS_D_WRITABLE: if (js_to_bool(v)) d->attrs |= JS_P_WRITABLE; break;
        case JS_D_VALUE: d->value = v; break;
        case JS_D_GET:
            if (v != JSV_UNDEF && !js_is_callable(v)) return lib_type_error(vm, "Getter must be a function");
            d->get = v;
            break;
        case JS_D_SET:
            if (v != JSV_UNDEF && !js_is_callable(v)) return lib_type_error(vm, "Setter must be a function");
            d->set = v;
            break;
        }
    }
    if ((d->has & (JS_D_GET | JS_D_SET)) && (d->has & (JS_D_VALUE | JS_D_WRITABLE)))
        return lib_type_error(vm, "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute");
    return 0;
}

int js_from_desc_partial(js_vm* vm, const js_desc* d, jsv* out) {
    jsv o = js_obj_plain(vm);
    if (o == JSV_UNDEF) return lib_oom(vm);
    js_object* ob = OBJ(o);
    bool ok = true;
    if (d->has & JS_D_VALUE) ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_VALUE), d->value, JS_P_DEFAULT);
    if (d->has & JS_D_WRITABLE)
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_WRITABLE), jsv_bool(d->attrs & JS_P_WRITABLE), JS_P_DEFAULT);
    if (d->has & JS_D_GET) ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_GET), d->get, JS_P_DEFAULT);
    if (d->has & JS_D_SET) ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_SET), d->set, JS_P_DEFAULT);
    if (d->has & JS_D_ENUMERABLE)
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_ENUMERABLE), jsv_bool(d->attrs & JS_P_ENUMERABLE), JS_P_DEFAULT);
    if (d->has & JS_D_CONFIGURABLE)
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_CONFIGURABLE), jsv_bool(d->attrs & JS_P_CONFIGURABLE), JS_P_DEFAULT);
    if (!ok) return lib_oom(vm);
    *out = o;
    return 0;
}

static int from_desc(js_vm* vm, const js_desc* d, jsv* out) {
    jsv o = js_obj_plain(vm);
    if (o == JSV_UNDEF) return lib_oom(vm);
    js_object* ob = OBJ(o);
    bool ok = true;
    if (d->has & JS_D_GET) {
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_GET), d->get, JS_P_DEFAULT);
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_SET), d->set, JS_P_DEFAULT);
    } else {
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_VALUE), d->value, JS_P_DEFAULT);
        ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_WRITABLE), jsv_bool(d->attrs & JS_P_WRITABLE), JS_P_DEFAULT);
    }
    ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_ENUMERABLE), jsv_bool(d->attrs & JS_P_ENUMERABLE), JS_P_DEFAULT);
    ok = ok && js_define_value(vm, ob, JS_A(vm, JS_ATOM_CONFIGURABLE), jsv_bool(d->attrs & JS_P_CONFIGURABLE), JS_P_DEFAULT);
    if (!ok) return lib_oom(vm);
    *out = o;
    return 0;
}

// Own keys as property-key values (index numbers become strings).
static int own_keys_list(js_vm* vm, js_object* o, uint32_t which, jsv* out) {
    jsv a;
    if (js_own_keys(vm, o, &a, which) < 0) return -1;
    js_object* ao = OBJ(a);
    for (uint32_t i = 0; i < ao->elen; i++) {
        if (jsv_is_num(ao->elems[i])) {
            jsv s = js_num_to_str(vm, jsv_num(ao->elems[i]));
            if (s == JSV_UNDEF) return lib_oom(vm);
            ao->elems[i] = s;
        }
    }
    *out = a;
    return 0;
}


static int define_props(js_vm* vm, js_object* o, jsv props) {
    jsv po, keys;
    if (js_to_object(vm, props, &po) < 0) return -1;
    if (js_own_keys(vm, OBJ(po), &keys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
    js_object* ka = OBJ(keys);
    jsv descs = js_array_new(vm, 0);
    if (descs == JSV_UNDEF) return lib_oom(vm);
    for (uint32_t i = 0; i < ka->elen; i++) {
        js_desc pd;
        int r = js_get_own(vm, OBJ(po), ka->elems[i], &pd);
        if (r < 0) return -1;
        if (!r || !(pd.attrs & JS_P_ENUMERABLE)) continue;
        jsv dv;
        if (js_get(vm, po, ka->elems[i], po, &dv) < 0) return -1;
        js_desc d;
        if (js_to_desc(vm, dv, &d) < 0) return -1;
        if (!js_array_push(vm, OBJ(descs), ka->elems[i]) || !js_array_push(vm, OBJ(descs), dv)) return lib_oom(vm);
    }
    js_object* da = OBJ(descs);
    for (uint32_t i = 0; i + 1 < da->elen; i += 2) {
        js_desc d;
        if (js_to_desc(vm, da->elems[i + 1], &d) < 0) return -1;
        if (js_define(vm, o, da->elems[i], &d, true) < 0) return -1;
    }
    return 0;
}

// SetIntegrityLevel / TestIntegrityLevel; frozen: also not writable.
int js_set_integrity(js_vm* vm, js_object* o, bool frozen) {
    int pe = js_prevent_extensions(vm, o);
    if (pe <= 0) return pe < 0 ? -1 : lib_type_error(vm, "cannot prevent extensions");
    jsv keys;
    if (js_own_keys(vm, o, &keys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
    js_object* ka = OBJ(keys);
    for (uint32_t i = 0; i < ka->elen; i++) {
        js_desc d = {.has = JS_D_CONFIGURABLE, .attrs = 0};
        if (frozen) {
            js_desc cur;
            int r = js_get_own(vm, o, ka->elems[i], &cur);
            if (r < 0) return -1;
            if (!r) continue;
            if (!(cur.has & JS_D_GET)) d.has |= JS_D_WRITABLE;
        }
        if (js_define(vm, o, ka->elems[i], &d, true) < 0) return -1;
    }
    return 0;
}

static int test_integrity(js_vm* vm, js_object* o, bool frozen) {
    int ext = js_is_extensible(vm, o);
    if (ext) return ext < 0 ? -1 : 0;
    jsv keys;
    if (js_own_keys(vm, o, &keys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
    js_object* ka = OBJ(keys);
    for (uint32_t i = 0; i < ka->elen; i++) {
        js_desc d;
        int r = js_get_own(vm, o, ka->elems[i], &d);
        if (r < 0) return -1;
        if (!r) continue;
        if (d.attrs & JS_P_CONFIGURABLE) return 0;
        if (frozen && !(d.has & JS_D_GET) && (d.attrs & JS_P_WRITABLE)) return 0;
    }
    return 1;
}

// Object.keys / values / entries: kind 0 / 1 / 2
static int enum_own(js_vm* vm, jsv ov, int kind, jsv* out) {
    jsv o, keys;
    if (js_to_object(vm, ov, &o) < 0) return -1;
    if (js_own_keys(vm, OBJ(o), &keys, JS_KEYS_STRINGS) < 0) return -1;
    jsv res = js_array_new(vm, 0);
    if (res == JSV_UNDEF) return lib_oom(vm);
    js_object* ka = OBJ(keys);
    for (uint32_t i = 0; i < ka->elen; i++) {
        jsv key = ka->elems[i];
        js_desc d;
        int r = js_get_own(vm, OBJ(o), key, &d);
        if (r < 0) return -1;
        if (!r || !(d.attrs & JS_P_ENUMERABLE)) continue;
        jsv ks = key;
        if (jsv_is_num(key)) {
            ks = js_num_to_str(vm, jsv_num(key));
            if (ks == JSV_UNDEF) return lib_oom(vm);
        }
        jsv item = ks;
        if (kind) {
            jsv v;
            if (js_get(vm, o, key, o, &v) < 0) return -1;
            item = v;
            if (kind == 2) {
                jsv pair[2] = {ks, v};
                item = lib_array_from_list(vm, pair, 2);
                if (item == JSV_UNDEF) return lib_oom(vm);
            }
        }
        if (!js_array_push(vm, OBJ(res), item)) return lib_oom(vm);
    }
    *out = res;
    return 0;
}

// ================= Function.prototype.toString =================

static int fn_to_string(js_vm* vm, jsv f, jsv* out) {
    if (!js_is_callable(f)) return lib_type_error(vm, "Function.prototype.toString requires that 'this' be a Function");
    js_object* o = OBJ(f);
    if (o->h.cls == JS_CLASS_FUNCTION) {
        js_code* k = ((js_function*) o)->code;
        if (jsv_is_str(k->source)) {
            js_string* s = (js_string*) jsv_ptr(k->source);
            if (k->src_end <= s->len && k->src_start < k->src_end) {
                jsv r = js_str_sub(vm, k->source, k->src_start, k->src_end);
                if (r == JSV_UNDEF) return lib_oom(vm);
                *out = r;
                return 0;
            }
        }
    }
    jsv name = js_get_simple(vm, f, JS_A(vm, JS_ATOM_NAME));
    if (!jsv_is_str(name)) name = JS_A(vm, JS_ATOM_EMPTY);
    jsv a = lib_str(vm, "function "), b = lib_str(vm, "() { [native code] }");
    if (a == JSV_UNDEF || b == JSV_UNDEF) return lib_oom(vm);
    jsv r = js_str_concat(vm, a, name);
    if (r != JSV_UNDEF) r = js_str_concat(vm, r, b);
    if (r == JSV_UNDEF) return lib_oom(vm);
    *out = r;
    return 0;
}

// new Function(p1, ..., body)
// kind: 0 Function, 1 GeneratorFunction, 2 AsyncFunction, 3 AsyncGeneratorFunction
static int create_dynamic_function(js_vm* vm, int kind, jsv self, jsv new_target, uint32_t argc, const jsv* argv,
                                   jsv* out) {
    jsv params = JS_A(vm, JS_ATOM_EMPTY), body = JS_A(vm, JS_ATOM_EMPTY);
    jsv comma = lib_str(vm, ",");
    if (comma == JSV_UNDEF) return lib_oom(vm);
    for (uint32_t i = 0; i + 1 < argc; i++) {
        jsv s;
        if (js_to_string(vm, argv[i], &s) < 0) return -1;
        if (i) params = js_str_concat(vm, params, comma);
        if (params != JSV_UNDEF) params = js_str_concat(vm, params, s);
        if (params == JSV_UNDEF) return lib_oom(vm);
    }
    if (argc && js_to_string(vm, argv[argc - 1], &body) < 0) return -1;
    const char* head = "(function anonymous(";
    int slot = JS_PROTO_FUNCTION;
    switch (kind) {
    case 1: head = "(function* anonymous("; slot = JS_PROTO_GENERATOR_FUNCTION; break;
    case 2: head = "(async function anonymous("; slot = JS_PROTO_ASYNC_FUNCTION; break;
    case 3: head = "(async function* anonymous("; slot = JS_PROTO_ASYNC_GENERATOR_FUNCTION; break;
    }
    jsv a = lib_str(vm, head), b = lib_str(vm, "\n) {\n"), c = lib_str(vm, "\n})");
    if (a == JSV_UNDEF || b == JSV_UNDEF || c == JSV_UNDEF) return lib_oom(vm);
    jsv src = js_str_concat(vm, a, params);
    if (src != JSV_UNDEF) src = js_str_concat(vm, src, b);
    if (src != JSV_UNDEF) src = js_str_concat(vm, src, body);
    if (src != JSV_UNDEF) src = js_str_concat(vm, src, c);
    if (src == JSV_UNDEF) return lib_oom(vm);
    if (js_direct_eval(vm, src, false, 0, JSV_UNDEF, 0, JSV_UNDEF, 0, out) < 0) return -1;
    if (new_target != JSV_UNDEF && new_target != self) {
        js_object* p;
        if (js_get_prototype_from_ctor(vm, new_target, slot, &p) < 0) return -1;
        OBJ(*out)->proto = p;
    }
    return 0;
}

// %GeneratorFunction%, %AsyncFunction%, %AsyncGeneratorFunction%: not globals
static bool dyn_ctors(js_vm* vm) {
    for (int k = 1; k <= 3; k++) {
        int slot = k == 1 ? JS_PROTO_GENERATOR_FUNCTION : k == 2 ? JS_PROTO_ASYNC_FUNCTION : JS_PROTO_ASYNC_GENERATOR_FUNCTION;
        const char* name = k == 1 ? "GeneratorFunction" : k == 2 ? "AsyncFunction" : "AsyncGeneratorFunction";
        jsv c = js_native_new(vm, F_FUNCTION, (uint32_t) k, name, 1);
        if (c == JSV_UNDEF) return false;
        js_object* co = OBJ(c);
        co->h.aux |= JS_O_CONSTRUCTOR;
        co->proto = vm->ctor[JS_PROTO_FUNCTION];
        js_object* p = vm->proto[slot];
        if (!js_define_value(vm, co, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(p), 0) ||
            !js_define_value(vm, p, JS_A(vm, JS_ATOM_CONSTRUCTOR), c, JS_P_CONFIGURABLE))
            return false;
        vm->ctor[slot] = co;
    }
    return true;
}

static int bind(js_vm* vm, jsv target, uint32_t argc, const jsv* argv, jsv* out) {
    if (!js_is_callable(target)) return lib_type_error(vm, "Bind must be called on a function");
    js_object* t = OBJ(target);
    js_object* tp;
    if (js_get_proto(vm, t, &tp) < 0) return -1;
    js_bound* b = (js_bound*) js_obj_new(vm, tp, JS_CLASS_BOUND, sizeof(js_bound));
    if (!b) return lib_oom(vm);
    b->target = target;
    b->this_val = argc ? argv[0] : JSV_UNDEF;
    uint32_t n = argc > 1 ? argc - 1 : 0;
    if (n) {
        // filled before argc says so: an allocation may collect, and b is traced
        jsv* a = (jsv*) js_buf_alloc(vm, (uint64_t) n * 8);
        if (!a) return lib_oom(vm);
        for (uint32_t i = 0; i < n; i++) a[i] = argv[i + 1];
        b->argv = a;
        b->argc = n;
    }
    b->o.h.aux |= JS_O_CALLABLE | (t->h.aux & JS_O_CONSTRUCTOR);
    double len = 0;
    js_desc d;
    int r = js_get_own(vm, t, JS_A(vm, JS_ATOM_LENGTH), &d);
    if (r < 0) return -1;
    if (r) {
        jsv lv;
        if (js_get(vm, target, JS_A(vm, JS_ATOM_LENGTH), target, &lv) < 0) return -1;
        if (jsv_is_num(lv)) {
            double l = jsv_num(lv);
            if (l != l) l = 0;
            else if (l == 1.0 / 0.0) len = l;
            else if (l == -1.0 / 0.0) l = 0;
            if (len == 0) {
                l = js_trunc(l);
                len = l > b->argc ? l - b->argc : 0;
            } else {
                len = l;
            }
        }
    }
    jsv name;
    if (js_get(vm, target, JS_A(vm, JS_ATOM_NAME), target, &name) < 0) return -1;
    if (!jsv_is_str(name)) name = JS_A(vm, JS_ATOM_EMPTY);
    jsv pre = lib_str(vm, "bound ");
    if (pre == JSV_UNDEF) return lib_oom(vm);
    name = js_str_concat(vm, pre, name);
    if (name == JSV_UNDEF ||
        !js_define_value(vm, &b->o, JS_A(vm, JS_ATOM_LENGTH), jsv_from_num(len), JS_P_CONFIGURABLE) ||
        !js_define_value(vm, &b->o, JS_A(vm, JS_ATOM_NAME), name, JS_P_CONFIGURABLE))
        return lib_oom(vm);
    *out = mk_obj(b);
    return 0;
}

static jsv builtin_tag(js_vm* vm, jsv o) {
    const char* t = "Object";
    if (o == JSV_UNDEF) t = "Undefined";
    else if (o == JSV_NULL) t = "Null";
    else {
        js_object* ob = OBJ(o);
        switch (ob->h.cls) {
        case JS_CLASS_ARRAY: t = "Array"; break;
        case JS_CLASS_ARGUMENTS: case JS_CLASS_MAPPED_ARGUMENTS: t = "Arguments"; break;
        case JS_CLASS_ERROR: t = "Error"; break;
        case JS_CLASS_BOOLEAN: t = "Boolean"; break;
        case JS_CLASS_NUMBER: t = "Number"; break;
        case JS_CLASS_STRING: t = "String"; break;
        case JS_CLASS_DATE: t = "Date"; break;
        case JS_CLASS_REGEXP: t = "RegExp"; break;
        case JS_CLASS_PROXY: t = lib_is_array(o) ? "Array" : (ob->h.aux & JS_O_CALLABLE) ? "Function" : "Object"; break;
        default:
            if (ob->h.aux & JS_O_CALLABLE) t = "Function";
        }
    }
    return lib_str(vm, t);
}

int lib_obj_to_string(js_vm* vm, jsv this_val, jsv* out) {
    jsv o = this_val, tag;
    if (!jsv_is_nullish(o) && js_to_object(vm, this_val, &o) < 0) return -1;
    tag = builtin_tag(vm, o);
    if (jsv_is_obj(o)) {
        jsv t;
        if (js_get(vm, o, vm->sym[JS_SYM_TO_STRING_TAG], o, &t) < 0) return -1;
        if (jsv_is_str(t)) tag = t;
    }
    jsv a = lib_str(vm, "[object "), b = lib_str(vm, "]");
    if (a == JSV_UNDEF || b == JSV_UNDEF || tag == JSV_UNDEF) return lib_oom(vm);
    jsv r = js_str_concat(vm, a, tag);
    if (r != JSV_UNDEF) r = js_str_concat(vm, r, b);
    if (r == JSV_UNDEF) return lib_oom(vm);
    *out = r;
    return 0;
}

static int this_bool(js_vm* vm, jsv t, bool* out) {
    if (jsv_is_bool(t)) {
        *out = t == JSV_TRUE;
        return 0;
    }
    if (jsv_is_obj(t) && OBJ(t)->h.cls == JS_CLASS_BOOLEAN) {
        *out = ((js_wrapper*) OBJ(t))->value == JSV_TRUE;
        return 0;
    }
    return lib_type_error(vm, "this is not a Boolean");
}

static int this_symbol(js_vm* vm, jsv t, jsv* out) {
    if (jsv_is_sym(t)) {
        *out = t;
        return 0;
    }
    if (jsv_is_obj(t) && OBJ(t)->h.cls == JS_CLASS_SYMBOL) {
        *out = ((js_wrapper*) OBJ(t))->value;
        return 0;
    }
    return lib_type_error(vm, "this is not a Symbol");
}

static int symbol_descriptive(js_vm* vm, jsv sym, jsv* out) {
    jsv d = ((js_symbol*) jsv_ptr(sym))->desc;
    jsv a = lib_str(vm, "Symbol("), b = lib_str(vm, ")");
    if (a == JSV_UNDEF || b == JSV_UNDEF) return lib_oom(vm);
    jsv r = jsv_is_str(d) ? js_str_concat(vm, a, d) : a;
    if (r != JSV_UNDEF) r = js_str_concat(vm, r, b);
    if (r == JSV_UNDEF) return lib_oom(vm);
    *out = r;
    return 0;
}

static int print_values(js_vm* vm, uint32_t argc, const jsv* argv) {
    if (!vm->print) return 0;
    for (uint32_t i = 0; i < argc; i++) {
        jsv s;
        if (js_to_string(vm, argv[i], &s) < 0) return -1;
        js_string* str = (js_string*) jsv_ptr(s);
        uint64_t cap = (uint64_t) str->len * 3 + 2;
        char* buf = (char*) html_pages_alloc(cap);
        if (!buf) return lib_oom(vm);
        uint32_t n = js_str_to_utf8(s, buf, (uint32_t) cap);
        if (i + 1 < argc) buf[n++] = ' ';
        vm->print(vm->print_ctx, buf, n);
        html_pages_free(buf, cap);
    }
    vm->print(vm->print_ctx, "\n", 1);
    return 0;
}

// ================= dispatch =================

static int core_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    jsv tmp;
    *out = JSV_UNDEF;
    switch (f->id) {
    // ---- Object ----
    case F_OBJECT: {
        if (new_target != JSV_UNDEF && new_target != mk_obj(f)) {
            js_object* p;
            if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_OBJECT, &p) < 0) return -1;
            js_object* o = js_obj_new(vm, p, JS_CLASS_OBJECT, sizeof(js_object));
            if (!o) return lib_oom(vm);
            *out = mk_obj(o);
            return 0;
        }
        if (jsv_is_nullish(a0)) {
            *out = js_obj_plain(vm);
            return *out == JSV_UNDEF ? lib_oom(vm) : 0;
        }
        return js_to_object(vm, a0, out);
    }
    case F_OBJ_GET_PROTO: case F_REF_GET_PROTO: {
        if (f->id == F_REF_GET_PROTO && !jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.getPrototypeOf called on non-object");
        if (js_to_object(vm, a0, &tmp) < 0) return -1;
        js_object* p;
        if (js_get_proto(vm, OBJ(tmp), &p) < 0) return -1;
        *out = p ? mk_obj(p) : JSV_NULL;
        return 0;
    }
    case F_OBJ_SET_PROTO: case F_REF_SET_PROTO: {
        bool reflect = f->id == F_REF_SET_PROTO;
        if (reflect ? !jsv_is_obj(a0) : jsv_is_nullish(a0)) return lib_type_error(vm, "setPrototypeOf called on non-object");
        if (!jsv_is_obj(a1) && a1 != JSV_NULL) return lib_type_error(vm, "Object prototype may only be an Object or null");
        if (!jsv_is_obj(a0)) {
            *out = a0;
            return 0;
        }
        int r = js_set_proto(vm, OBJ(a0), a1 == JSV_NULL ? 0 : OBJ(a1));
        if (r < 0) return -1;
        if (reflect) {
            *out = jsv_bool(r);
            return 0;
        }
        if (!r) return lib_type_error(vm, "Cannot set prototype");
        *out = a0;
        return 0;
    }
    case F_OBJ_CREATE: {
        if (!jsv_is_obj(a0) && a0 != JSV_NULL) return lib_type_error(vm, "Object prototype may only be an Object or null");
        js_object* o = js_obj_new(vm, a0 == JSV_NULL ? 0 : OBJ(a0), JS_CLASS_OBJECT, sizeof(js_object));
        if (!o) return lib_oom(vm);
        if (a1 != JSV_UNDEF && define_props(vm, o, a1) < 0) return -1;
        *out = mk_obj(o);
        return 0;
    }
    case F_OBJ_DEFINE_PROP: case F_REF_DEFINE: {
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Object.defineProperty called on non-object");
        jsv key;
        js_desc d;
        if (js_to_key(vm, a1, &key) < 0 || js_to_desc(vm, ARG(2), &d) < 0) return -1;
        int r = js_define(vm, OBJ(a0), key, &d, f->id == F_OBJ_DEFINE_PROP);
        if (r < 0) return -1;
        *out = f->id == F_REF_DEFINE ? jsv_bool(r) : a0;
        return 0;
    }
    case F_OBJ_DEFINE_PROPS:
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Object.defineProperties called on non-object");
        if (define_props(vm, OBJ(a0), a1) < 0) return -1;
        *out = a0;
        return 0;
    case F_OBJ_GOPD: case F_REF_GOPD: {
        if (f->id == F_REF_GOPD && !jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.getOwnPropertyDescriptor called on non-object");
        jsv key;
        if (js_to_object(vm, a0, &tmp) < 0 || js_to_key(vm, a1, &key) < 0) return -1;
        js_desc d;
        int r = js_get_own(vm, OBJ(tmp), key, &d);
        if (r <= 0) return r;
        return from_desc(vm, &d, out);
    }
    case F_OBJ_GOPDS: {
        jsv keys;
        if (js_to_object(vm, a0, &tmp) < 0) return -1;
        if (js_own_keys(vm, OBJ(tmp), &keys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
        jsv res = js_obj_plain(vm);
        if (res == JSV_UNDEF) return lib_oom(vm);
        js_object* ka = OBJ(keys);
        for (uint32_t i = 0; i < ka->elen; i++) {
            js_desc d;
            int r = js_get_own(vm, OBJ(tmp), ka->elems[i], &d);
            if (r < 0) return -1;
            if (!r) continue;
            jsv dv;
            if (from_desc(vm, &d, &dv) < 0 || lib_create_data(vm, res, ka->elems[i], dv) < 0) return -1;
        }
        *out = res;
        return 0;
    }
    case F_OBJ_GOPN: case F_OBJ_GOPS: case F_REF_OWN_KEYS: {
        if (f->id == F_REF_OWN_KEYS) {
            if (!jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.ownKeys called on non-object");
            tmp = a0;
        } else if (js_to_object(vm, a0, &tmp) < 0) {
            return -1;
        }
        uint32_t which = f->id == F_OBJ_GOPN ? JS_KEYS_STRINGS : f->id == F_OBJ_GOPS ? JS_KEYS_SYMBOLS
                                                                                 : JS_KEYS_STRINGS | JS_KEYS_SYMBOLS;
        return own_keys_list(vm, OBJ(tmp), which, out);
    }
    case F_OBJ_KEYS: return enum_own(vm, a0, 0, out);
    case F_OBJ_VALUES: return enum_own(vm, a0, 1, out);
    case F_OBJ_ENTRIES: return enum_own(vm, a0, 2, out);
    case F_OBJ_ASSIGN: {
        jsv to;
        if (js_to_object(vm, a0, &to) < 0) return -1;
        for (uint32_t i = 1; i < argc; i++) {
            if (jsv_is_nullish(argv[i])) continue;
            jsv from, keys;
            if (js_to_object(vm, argv[i], &from) < 0) return -1;
            if (js_own_keys(vm, OBJ(from), &keys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
            js_object* ka = OBJ(keys);
            for (uint32_t j = 0; j < ka->elen; j++) {
                js_desc d;
                int r = js_get_own(vm, OBJ(from), ka->elems[j], &d);
                if (r < 0) return -1;
                if (!r || !(d.attrs & JS_P_ENUMERABLE)) continue;
                jsv v;
                if (js_get(vm, from, ka->elems[j], from, &v) < 0) return -1;
                if (js_set(vm, to, ka->elems[j], v, to, true) < 0) return -1;
            }
        }
        *out = to;
        return 0;
    }
    case F_OBJ_FREEZE: case F_OBJ_SEAL:
        *out = a0;
        if (!jsv_is_obj(a0)) return 0;
        return js_set_integrity(vm, OBJ(a0), f->id == F_OBJ_FREEZE);
    case F_OBJ_IS_FROZEN: case F_OBJ_IS_SEALED: {
        if (!jsv_is_obj(a0)) {
            *out = JSV_TRUE;
            return 0;
        }
        int r = test_integrity(vm, OBJ(a0), f->id == F_OBJ_IS_FROZEN);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    case F_OBJ_PREVENT_EXT:
        *out = a0;
        if (jsv_is_obj(a0)) {
            int pe = js_prevent_extensions(vm, OBJ(a0));
            if (pe <= 0) return pe < 0 ? -1 : lib_type_error(vm, "cannot prevent extensions");
        }
        return 0;
    case F_REF_PREVENT_EXT:
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.preventExtensions called on non-object");
        {
            int pe = js_prevent_extensions(vm, OBJ(a0));
            if (pe < 0) return -1;
            *out = jsv_bool(pe == 1);
        }
        return 0;
    case F_OBJ_IS_EXT: case F_REF_IS_EXT:
        if (!jsv_is_obj(a0)) {
            if (f->id == F_REF_IS_EXT) return lib_type_error(vm, "Reflect.isExtensible called on non-object");
            *out = JSV_FALSE;
            return 0;
        }
        {
            int ext = js_is_extensible(vm, OBJ(a0));
            if (ext < 0) return -1;
            *out = jsv_bool(ext);
        }
        return 0;
    case F_OBJ_IS: *out = jsv_bool(js_same_value(a0, a1)); return 0;
    case F_OBJ_HAS_OWN: case F_OP_HAS_OWN: {
        jsv o = f->id == F_OBJ_HAS_OWN ? a0 : this_val, k = f->id == F_OBJ_HAS_OWN ? a1 : a0, key;
        if (f->id == F_OP_HAS_OWN) {
            if (js_to_key(vm, k, &key) < 0 || js_to_object(vm, o, &tmp) < 0) return -1;
        } else {
            if (js_to_object(vm, o, &tmp) < 0 || js_to_key(vm, k, &key) < 0) return -1;
        }
        js_desc d;
        int r = js_get_own(vm, OBJ(tmp), key, &d);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    case F_OBJ_FROM_ENTRIES: {
        if (jsv_is_nullish(a0)) return lib_type_error(vm, "Object.fromEntries requires an iterable");
        jsv res = js_obj_plain(vm), iter, next, e;
        if (res == JSV_UNDEF) return lib_oom(vm);
        if (js_get_iterator(vm, a0, &iter, &next) < 0) return -1;
        for (;;) {
            bool done;
            if (js_iter_step(vm, iter, next, &e, &done) < 0) return -1;
            if (done) break;
            jsv k, v, key;
            int st = 0;
            if (!jsv_is_obj(e)) st = lib_type_error(vm, "Iterator value is not an entry object");
            if (st == 0) st = lib_get_index(vm, e, 0, &k);
            if (st == 0) st = lib_get_index(vm, e, 1, &v);
            if (st == 0) st = js_to_key(vm, k, &key);
            if (st == 0) st = lib_create_data(vm, res, key, v);
            if (st < 0) {
                if (!vm->interrupted) js_iter_close(vm, iter, true);
                return -1;
            }
        }
        *out = res;
        return 0;
    }
    // ---- Object.prototype ----
    case F_OP_IS_PROTO_OF: {
        if (!jsv_is_obj(a0)) {
            *out = JSV_FALSE;
            return 0;
        }
        if (js_to_object(vm, this_val, &tmp) < 0) return -1;
        *out = JSV_FALSE;
        for (js_object* p = OBJ(a0);;) {
            if (js_get_proto(vm, p, &p) < 0) return -1;
            if (!p) break;
            if (p == OBJ(tmp)) {
                *out = JSV_TRUE;
                break;
            }
        }
        return 0;
    }
    case F_OP_PROP_IS_ENUM: {
        jsv key;
        if (js_to_key(vm, a0, &key) < 0 || js_to_object(vm, this_val, &tmp) < 0) return -1;
        js_desc d;
        int r = js_get_own(vm, OBJ(tmp), key, &d);
        if (r < 0) return -1;
        *out = jsv_bool(r && (d.attrs & JS_P_ENUMERABLE));
        return 0;
    }
    case F_OP_TO_STRING: return lib_obj_to_string(vm, this_val, out);
    case F_OP_TO_LOCALE: {
        jsv fn;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_TO_STRING), this_val, &fn) < 0) return -1;
        return js_call(vm, fn, this_val, 0, 0, out);
    }
    case F_OP_VALUE_OF: return js_to_object(vm, this_val, out);
    case F_OP_PROTO_GET: {
        if (js_to_object(vm, this_val, &tmp) < 0) return -1;
        js_object* p;
        if (js_get_proto(vm, OBJ(tmp), &p) < 0) return -1;
        *out = p ? mk_obj(p) : JSV_NULL;
        return 0;
    }
    case F_OP_PROTO_SET: {
        if (jsv_is_nullish(this_val)) return lib_type_error(vm, "__proto__ setter called on null or undefined");
        if ((!jsv_is_obj(a0) && a0 != JSV_NULL) || !jsv_is_obj(this_val)) return 0;
        int sp = js_set_proto(vm, OBJ(this_val), a0 == JSV_NULL ? 0 : OBJ(a0));
        if (sp < 0) return -1;
        if (!sp) return lib_type_error(vm, "Cannot set prototype");
        return 0;
    }
    case F_OP_DEFINE_GETTER: case F_OP_DEFINE_SETTER: {
        if (js_to_object(vm, this_val, &tmp) < 0) return -1;
        if (!js_is_callable(a1)) return lib_type_error(vm, "accessor is not a function");
        jsv key;
        if (js_to_key(vm, a0, &key) < 0) return -1;
        js_desc d = {.attrs = JS_P_ENUMERABLE | JS_P_CONFIGURABLE, .has = JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
        if (f->id == F_OP_DEFINE_GETTER) {
            d.get = a1;
            d.has |= JS_D_GET;
        } else {
            d.set = a1;
            d.has |= JS_D_SET;
        }
        return js_define(vm, OBJ(tmp), key, &d, true) < 0 ? -1 : 0;
    }
    case F_OP_LOOKUP_GETTER: case F_OP_LOOKUP_SETTER: {
        jsv key;
        if (js_to_object(vm, this_val, &tmp) < 0 || js_to_key(vm, a0, &key) < 0) return -1;
        for (js_object* o = OBJ(tmp); o;) {
            js_desc d;
            int r = js_get_own(vm, o, key, &d);
            if (r < 0) return -1;
            if (r) {
                if (d.has & JS_D_GET) *out = f->id == F_OP_LOOKUP_GETTER ? d.get : d.set;
                return 0;
            }
            if (js_get_proto(vm, o, &o) < 0) return -1;
        }
        return 0;
    }
    // ---- Function ----
    case F_FUNCTION: return create_dynamic_function(vm, (int) f->magic, mk_obj(f), new_target, argc, argv, out);
    case F_FP: return 0;
    case F_FP_CALL:
        if (!js_is_callable(this_val)) return lib_type_error(vm, "Function.prototype.call called on non-function");
        return js_call(vm, this_val, a0, argc ? argc - 1 : 0, argv + (argc ? 1 : 0), out);
    case F_FP_APPLY: {
        if (!js_is_callable(this_val)) return lib_type_error(vm, "Function.prototype.apply called on non-function");
        if (jsv_is_nullish(a1)) return js_call(vm, this_val, a0, 0, 0, out);
        jsv list;
        if (lib_list_from_array_like(vm, a1, &list) < 0) return -1;
        return js_call(vm, this_val, a0, OBJ(list)->elen, OBJ(list)->elems, out);
    }
    case F_FP_BIND: return bind(vm, this_val, argc, argv, out);
    case F_FP_TO_STRING: return fn_to_string(vm, this_val, out);
    case F_FP_HAS_INSTANCE: {
        int r = js_ordinary_has_instance(vm, this_val, a0);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    // ---- errors ----
    case F_ERR_IS_ERROR:  // [[ErrorData]]: every native error object, never a proxy
        *out = jsv_bool(jsv_is_obj(a0) && OBJ(a0)->h.cls == JS_CLASS_ERROR);
        return 0;
    case F_ERROR: {
        static const uint8_t protos[] = {JS_PROTO_ERROR, JS_PROTO_EVAL_ERROR, JS_PROTO_RANGE_ERROR,
                                         JS_PROTO_REFERENCE_ERROR, JS_PROTO_SYNTAX_ERROR, JS_PROTO_TYPE_ERROR,
                                         JS_PROTO_URI_ERROR};
        js_object* p;
        if (js_get_prototype_from_ctor(vm, new_target == JSV_UNDEF ? mk_obj(f) : new_target, protos[f->magic], &p) < 0)
            return -1;
        js_object* o = js_obj_new(vm, p, JS_CLASS_ERROR, sizeof(js_object));
        if (!o) return lib_oom(vm);
        if (a0 != JSV_UNDEF) {
            jsv m;
            if (js_to_string(vm, a0, &m) < 0) return -1;
            if (!js_define_value(vm, o, JS_A(vm, JS_ATOM_MESSAGE), m, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return lib_oom(vm);
        }
        if (jsv_is_obj(a1)) {
            int h = js_has(vm, OBJ(a1), JS_A(vm, JS_ATOM_CAUSE));
            if (h < 0) return -1;
            if (h) {
                jsv c;
                if (js_get(vm, a1, JS_A(vm, JS_ATOM_CAUSE), a1, &c) < 0) return -1;
                if (!js_define_value(vm, o, JS_A(vm, JS_ATOM_CAUSE), c, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return lib_oom(vm);
            }
        }
        *out = mk_obj(o);
        return 0;
    }
    case F_ERR_STACK_GET: {
        // implementation-defined for an error: "name: message" (no trace is kept),
        // read from data properties only
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Error.prototype.stack getter called on non-object");
        if (OBJ(this_val)->h.cls != JS_CLASS_ERROR) {
            *out = JSV_UNDEF;
            return 0;
        }
        jsv name = plain_data(OBJ(this_val), JS_A(vm, JS_ATOM_NAME)), msg = plain_data(OBJ(this_val), JS_A(vm, JS_ATOM_MESSAGE));
        if (!jsv_is_str(name)) name = lib_str(vm, "Error");
        jsv r = name;
        if (jsv_is_str(msg) && ((js_string*) jsv_ptr(msg))->len) {
            jsv sep = lib_str(vm, ": ");
            r = sep == JSV_UNDEF || name == JSV_UNDEF ? JSV_UNDEF : js_str_concat(vm, name, sep);
            if (r != JSV_UNDEF) r = js_str_concat(vm, r, msg);
        }
        if (r == JSV_UNDEF) return lib_oom(vm);
        *out = r;
        return 0;
    }
    case F_ERR_STACK_SET:
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Error.prototype.stack setter called on non-object");
        if (!jsv_is_str(a0)) return lib_type_error(vm, "Error.prototype.stack must be set to a string");
        return lib_ignoring_setter(vm, this_val, vm->proto[JS_PROTO_ERROR], lib_atom(vm, "stack"), a0);
    case F_ERR_TO_STRING: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Error.prototype.toString called on non-object");
        jsv name, msg;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_NAME), this_val, &name) < 0) return -1;
        if (name == JSV_UNDEF) name = lib_str(vm, "Error");
        else if (js_to_string(vm, name, &name) < 0) return -1;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_MESSAGE), this_val, &msg) < 0) return -1;
        if (msg == JSV_UNDEF) msg = JS_A(vm, JS_ATOM_EMPTY);
        else if (js_to_string(vm, msg, &msg) < 0) return -1;
        if (name == JSV_UNDEF) return lib_oom(vm);
        if (((js_string*) jsv_ptr(name))->len == 0) {
            *out = msg;
            return 0;
        }
        if (((js_string*) jsv_ptr(msg))->len == 0) {
            *out = name;
            return 0;
        }
        jsv sep = lib_str(vm, ": ");
        jsv r = sep == JSV_UNDEF ? sep : js_str_concat(vm, name, sep);
        if (r != JSV_UNDEF) r = js_str_concat(vm, r, msg);
        if (r == JSV_UNDEF) return lib_oom(vm);
        *out = r;
        return 0;
    }
    // ---- Boolean ----
    case F_BOOLEAN: {
        jsv b = jsv_bool(js_to_bool(a0));
        if (new_target == JSV_UNDEF) {
            *out = b;
            return 0;
        }
        js_object* p;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_BOOLEAN, &p) < 0) return -1;
        js_wrapper* w = (js_wrapper*) js_obj_new(vm, p, JS_CLASS_BOOLEAN, sizeof(js_wrapper));
        if (!w) return lib_oom(vm);
        w->value = b;
        *out = mk_obj(w);
        return 0;
    }
    case F_BOOL_TO_STRING: case F_BOOL_VALUE_OF: {
        bool b = false;
        if (this_bool(vm, this_val, &b) < 0) return -1;
        if (f->id == F_BOOL_VALUE_OF) *out = jsv_bool(b);
        else *out = JS_A(vm, b ? JS_ATOM_TRUE : JS_ATOM_FALSE);
        return 0;
    }
    // ---- Symbol ----
    case F_SYMBOL: {
        if (new_target != JSV_UNDEF) return lib_type_error(vm, "Symbol is not a constructor");
        jsv d = JSV_UNDEF;
        if (a0 != JSV_UNDEF && js_to_string(vm, a0, &d) < 0) return -1;
        js_symbol* s = (js_symbol*) js_cell_alloc(vm, JS_CELL_SYMBOL, sizeof(js_symbol));
        if (!s) return lib_oom(vm);
        s->desc = d;
        *out = JSV_MK(JSV_TAG_SYM, (uintptr_t) s);
        return 0;
    }
    case F_SYM_FOR: {
        jsv key;
        if (js_to_string(vm, a0, &key) < 0) return -1;
        key = js_intern(vm, key);
        if (key == JSV_UNDEF) return lib_oom(vm);
        js_prop* p = js_own_prop(vm->symbol_registry, key);
        if (p) {
            *out = p->value;
            return 0;
        }
        js_symbol* s = (js_symbol*) js_cell_alloc(vm, JS_CELL_SYMBOL, sizeof(js_symbol));
        if (!s) return lib_oom(vm);
        s->desc = key;
        s->h.aux = 1;
        *out = JSV_MK(JSV_TAG_SYM, (uintptr_t) s);
        if (!js_define_value(vm, vm->symbol_registry, key, *out, JS_P_DEFAULT)) return lib_oom(vm);
        return 0;
    }
    case F_SYM_KEY_FOR:
        if (!jsv_is_sym(a0)) return lib_type_error(vm, "Symbol.keyFor: not a symbol");
        if (((js_symbol*) jsv_ptr(a0))->h.aux == 1) *out = ((js_symbol*) jsv_ptr(a0))->desc;
        return 0;
    case F_SYM_TO_STRING: {
        jsv s = JSV_UNDEF;
        if (this_symbol(vm, this_val, &s) < 0) return -1;
        return symbol_descriptive(vm, s, out);
    }
    case F_SYM_VALUE_OF: case F_SYM_TO_PRIM: return this_symbol(vm, this_val, out);
    case F_SYM_DESC: {
        jsv s = JSV_UNDEF;
        if (this_symbol(vm, this_val, &s) < 0) return -1;
        *out = ((js_symbol*) jsv_ptr(s))->desc;
        return 0;
    }
    // ---- Reflect ----
    case F_REF_APPLY: {
        if (!js_is_callable(a0)) return lib_type_error(vm, "Reflect.apply target is not callable");
        jsv list;
        if (lib_list_from_array_like(vm, ARG(2), &list) < 0) return -1;
        return js_call(vm, a0, a1, OBJ(list)->elen, OBJ(list)->elems, out);
    }
    case F_REF_CONSTRUCT: {
        if (!js_is_constructor(a0)) return lib_type_error(vm, "Reflect.construct target is not a constructor");
        jsv nt = argc > 2 ? argv[2] : a0;
        if (!js_is_constructor(nt)) return lib_type_error(vm, "Reflect.construct newTarget is not a constructor");
        jsv list;
        if (lib_list_from_array_like(vm, a1, &list) < 0) return -1;
        return js_construct(vm, a0, OBJ(list)->elen, OBJ(list)->elems, nt, out);
    }
    case F_REF_DELETE: {
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.deleteProperty called on non-object");
        jsv key;
        if (js_to_key(vm, a1, &key) < 0) return -1;
        int r = js_delete(vm, OBJ(a0), key, false);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    case F_REF_GET: {
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.get called on non-object");
        jsv key;
        if (js_to_key(vm, a1, &key) < 0) return -1;
        return js_get(vm, a0, key, argc > 2 ? argv[2] : a0, out);
    }
    case F_REF_HAS: {
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.has called on non-object");
        jsv key;
        if (js_to_key(vm, a1, &key) < 0) return -1;
        int r = js_has(vm, OBJ(a0), key);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    case F_REF_SET: {
        if (!jsv_is_obj(a0)) return lib_type_error(vm, "Reflect.set called on non-object");
        jsv key;
        if (js_to_key(vm, a1, &key) < 0) return -1;
        int r = js_set(vm, a0, key, ARG(2), argc > 3 ? argv[3] : a0, false);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    // ---- globals ----
    case F_EVAL:
        if (!jsv_is_str(a0)) {
            *out = a0;
            return 0;
        }
        return js_direct_eval(vm, a0, false, 0, JSV_UNDEF, 0, JSV_UNDEF, 0, out);
    case F_IS_NAN: case F_IS_FINITE: {
        double d;
        if (js_to_number(vm, a0, &d) < 0) return -1;
        if (f->id == F_IS_NAN) *out = jsv_bool(d != d);
        else *out = jsv_bool(d == d && d - d == 0);
        return 0;
    }
    case F_PRINT: return print_values(vm, argc, argv);
    case F_THROW_TYPE_ERROR: return lib_type_error(vm, "'caller', 'callee', and 'arguments' properties may not be accessed");
    case F_GC: js_gc(vm); return 0;
    case F_CREATE_REALM: {
        // a new realm with its own $262 (made in it, so its evalScript runs there)
        js_object* r = js_realm_new(vm);
        if (!r) return lib_oom(vm);
        js_object* caller = vm->realm;
        js_realm_enter(vm, r);
        js_object* host = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
        bool ok = host && js_lib_host_init(vm, host) && js_define_value(vm, vm->global, lib_atom(vm, "$262"), mk_obj(host), JS_P_WRITABLE | JS_P_CONFIGURABLE);
        js_realm_enter(vm, caller);
        if (!ok) return lib_oom(vm);
        *out = mk_obj(host);
        return 0;
    }
    case F_EVAL_SCRIPT: {
        jsv s;
        if (js_to_string(vm, a0, &s) < 0) return -1;
        js_string* str = (js_string*) jsv_ptr(s);
        uint64_t cap = (uint64_t) str->len * 3 + 1;
        char* buf = (char*) html_pages_alloc(cap);
        if (!buf) return lib_oom(vm);
        uint32_t n = js_str_to_utf8(s, buf, (uint32_t) cap);
        js_result r = js_eval_script(vm, (const uint8_t*) buf, n, false);
        html_pages_free(buf, cap);
        if (!r.ok) return js_throw(vm, r.value);
        *out = r.value;
        return 0;
    }
    case F_ITER_PROTO_ITER: *out = this_val; return 0;
    case F_GEN_NEXT: case F_GEN_THROW: case F_GEN_RETURN:
        return js_gen_resume(vm, this_val, (int) (f->id - F_GEN_NEXT), argc ? argv[0] : JSV_UNDEF, out);
    }
    return lib_type_error(vm, "unknown native function");
}

int js_native_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    *out = JSV_UNDEF;
    if (f->id < NF_ARRAY) return core_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_STRING) return js_lib_array_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_NUMBER) return js_lib_string_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_JSON) return js_lib_number_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_REGEXP) return js_lib_json_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_DATE) return js_lib_regexp_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_PROMISE) return js_lib_date_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_MAP) return js_lib_promise_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_TYPED) return js_lib_map_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_ITER) return js_lib_typed_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_PROXY) return js_lib_iter_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_MODULE) return js_lib_proxy_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id < NF_DISPOSE) return js_lib_module_call(vm, f, this_val, argc, argv, new_target, out);
    if (f->id >= NF_HOST)
        return vm->host_call ? vm->host_call(vm, f, this_val, argc, argv, new_target, out) : lib_type_error(vm, "unknown host function");
    return js_lib_dispose_call(vm, f, this_val, argc, argv, new_target, out);
}

// ================= setup =================

static js_object* new_proto(js_vm* vm, int slot, js_object* parent, uint32_t cls, uint64_t size) {
    js_object* p = js_obj_new(vm, parent, cls, size);
    if (p) vm->proto[slot] = p;
    return p;
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false
#define FNK(target, key, name, id, len, attrs) \
    if (lib_fn_key(vm, target, key, name, id, len, attrs) == JSV_UNDEF) return false

bool js_lib_init(js_vm* vm) {
    // Object.prototype, Function.prototype (a function), the global object
    js_object* op = new_proto(vm, JS_PROTO_OBJECT, 0, JS_CLASS_OBJECT, sizeof(js_object));
    if (!op) return false;
    js_native* fp = (js_native*) js_obj_new(vm, op, JS_CLASS_NATIVE, sizeof(js_native));
    if (!fp) return false;
    fp->id = F_FP;
    for (int i = 0; i < 4; i++) fp->slots[i] = JSV_UNDEF;
    fp->o.h.aux |= JS_O_CALLABLE;
    vm->proto[JS_PROTO_FUNCTION] = &fp->o;
    if (!js_define_value(vm, &fp->o, JS_A(vm, JS_ATOM_LENGTH), jsv_from_num(0), JS_P_CONFIGURABLE) ||
        !js_define_value(vm, &fp->o, JS_A(vm, JS_ATOM_NAME), JS_A(vm, JS_ATOM_EMPTY), JS_P_CONFIGURABLE))
        return false;
    vm->global = js_obj_new(vm, op, JS_CLASS_OBJECT, sizeof(js_object));
    if (!vm->symbol_registry) vm->symbol_registry = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));  // all realms share it
    if (!vm->global || !vm->symbol_registry) return false;
    js_object* g = vm->global;
    const uint32_t WC = JS_P_WRITABLE | JS_P_CONFIGURABLE;

    // %ThrowTypeError%
    jsv tte = js_native_new(vm, F_THROW_TYPE_ERROR, 0, "", 0);
    if (tte == JSV_UNDEF) return false;
    js_prop* p;
    p = js_own_prop(OBJ(tte), JS_A(vm, JS_ATOM_LENGTH));
    if (p) p->attrs = 0;
    p = js_own_prop(OBJ(tte), JS_A(vm, JS_ATOM_NAME));
    if (p) p->attrs = 0;
    OBJ(tte)->h.aux &= ~(uint32_t) JS_O_EXTENSIBLE;
    vm->throw_type_error = tte;
    if (!js_define_accessor(vm, &fp->o, JS_A(vm, JS_ATOM_CALLER), tte, tte, JS_P_CONFIGURABLE) ||
        !js_define_accessor(vm, &fp->o, JS_A(vm, JS_ATOM_ARGUMENTS), tte, tte, JS_P_CONFIGURABLE))
        return false;

    // Object
    js_object* oc = lib_ctor(vm, "Object", F_OBJECT, 1, JS_PROTO_OBJECT);
    if (!oc) return false;
    FN(oc, "getPrototypeOf", F_OBJ_GET_PROTO, 1);
    FN(oc, "setPrototypeOf", F_OBJ_SET_PROTO, 2);
    FN(oc, "create", F_OBJ_CREATE, 2);
    FN(oc, "defineProperty", F_OBJ_DEFINE_PROP, 3);
    FN(oc, "defineProperties", F_OBJ_DEFINE_PROPS, 2);
    FN(oc, "getOwnPropertyDescriptor", F_OBJ_GOPD, 2);
    FN(oc, "getOwnPropertyDescriptors", F_OBJ_GOPDS, 1);
    FN(oc, "getOwnPropertyNames", F_OBJ_GOPN, 1);
    FN(oc, "getOwnPropertySymbols", F_OBJ_GOPS, 1);
    FN(oc, "keys", F_OBJ_KEYS, 1);
    FN(oc, "values", F_OBJ_VALUES, 1);
    FN(oc, "entries", F_OBJ_ENTRIES, 1);
    FN(oc, "assign", F_OBJ_ASSIGN, 2);
    FN(oc, "freeze", F_OBJ_FREEZE, 1);
    FN(oc, "isFrozen", F_OBJ_IS_FROZEN, 1);
    FN(oc, "seal", F_OBJ_SEAL, 1);
    FN(oc, "isSealed", F_OBJ_IS_SEALED, 1);
    FN(oc, "preventExtensions", F_OBJ_PREVENT_EXT, 1);
    FN(oc, "isExtensible", F_OBJ_IS_EXT, 1);
    FN(oc, "is", F_OBJ_IS, 2);
    FN(oc, "hasOwn", F_OBJ_HAS_OWN, 2);
    FN(oc, "fromEntries", F_OBJ_FROM_ENTRIES, 1);
    FN(op, "hasOwnProperty", F_OP_HAS_OWN, 1);
    FN(op, "isPrototypeOf", F_OP_IS_PROTO_OF, 1);
    FN(op, "propertyIsEnumerable", F_OP_PROP_IS_ENUM, 1);
    FN(op, "toString", F_OP_TO_STRING, 0);
    FN(op, "toLocaleString", F_OP_TO_LOCALE, 0);
    FN(op, "valueOf", F_OP_VALUE_OF, 0);
    FN(op, "__defineGetter__", F_OP_DEFINE_GETTER, 2);
    FN(op, "__defineSetter__", F_OP_DEFINE_SETTER, 2);
    FN(op, "__lookupGetter__", F_OP_LOOKUP_GETTER, 1);
    FN(op, "__lookupSetter__", F_OP_LOOKUP_SETTER, 1);
    {
        jsv get = js_native_new(vm, F_OP_PROTO_GET, 0, "get __proto__", 0);
        jsv set = js_native_new(vm, F_OP_PROTO_SET, 0, "set __proto__", 1);
        if (get == JSV_UNDEF || set == JSV_UNDEF || !js_define_accessor(vm, op, lib_atom(vm, "__proto__"), get, set, JS_P_CONFIGURABLE))
            return false;
    }

    // Function
    js_object* fc = lib_ctor(vm, "Function", F_FUNCTION, 1, JS_PROTO_FUNCTION);
    if (!fc) return false;
    FN(&fp->o, "call", F_FP_CALL, 1);
    FN(&fp->o, "apply", F_FP_APPLY, 2);
    FN(&fp->o, "bind", F_FP_BIND, 1);
    FN(&fp->o, "toString", F_FP_TO_STRING, 0);
    FNK(&fp->o, vm->sym[JS_SYM_HAS_INSTANCE], "[Symbol.hasInstance]", F_FP_HAS_INSTANCE, 1, 0);

    // errors
    {
        static const char names[] = "Error\0EvalError\0RangeError\0ReferenceError\0SyntaxError\0TypeError\0URIError";
        static const uint8_t slots[] = {JS_PROTO_ERROR, JS_PROTO_EVAL_ERROR, JS_PROTO_RANGE_ERROR,
                                        JS_PROTO_REFERENCE_ERROR, JS_PROTO_SYNTAX_ERROR, JS_PROTO_TYPE_ERROR,
                                        JS_PROTO_URI_ERROR};
        const char* n = names;
        js_object* ep = 0;
        js_object* ec = 0;
        for (int i = 0; i < 7; i++) {
            js_object* pr = new_proto(vm, slots[i], i == 0 ? op : ep, JS_CLASS_OBJECT, sizeof(js_object));
            if (!pr) return false;
            js_object* c = lib_ctor(vm, n, F_ERROR, 1, slots[i]);
            if (!c) return false;
            ((js_native*) c)->magic = (uint16_t) i;
            if (i == 0) {
                ep = pr;
                ec = c;
                FN(pr, "toString", F_ERR_TO_STRING, 0);
                FN(c, "isError", F_ERR_IS_ERROR, 1);
                jsv sg = js_native_new(vm, F_ERR_STACK_GET, 0, "get stack", 0), ss = js_native_new(vm, F_ERR_STACK_SET, 0, "set stack", 1);
                if (sg == JSV_UNDEF || ss == JSV_UNDEF || !js_define_accessor(vm, pr, lib_atom(vm, "stack"), sg, ss, JS_P_CONFIGURABLE))
                    return false;
            } else {
                c->proto = ec;
            }
            if (!lib_val(vm, pr, "name", lib_str(vm, n), WC) || !lib_val(vm, pr, "message", JS_A(vm, JS_ATOM_EMPTY), WC))
                return false;
            n += cstr_len(n) + 1;
        }
    }

    // Boolean
    {
        js_wrapper* bp = (js_wrapper*) new_proto(vm, JS_PROTO_BOOLEAN, op, JS_CLASS_BOOLEAN, sizeof(js_wrapper));
        if (!bp) return false;
        bp->value = JSV_FALSE;
        if (!lib_ctor(vm, "Boolean", F_BOOLEAN, 1, JS_PROTO_BOOLEAN)) return false;
        FN(&bp->o, "toString", F_BOOL_TO_STRING, 0);
        FN(&bp->o, "valueOf", F_BOOL_VALUE_OF, 0);
    }

    // Symbol
    {
        js_object* sp = new_proto(vm, JS_PROTO_SYMBOL, op, JS_CLASS_OBJECT, sizeof(js_object));
        if (!sp) return false;
        js_object* sc = lib_ctor(vm, "Symbol", F_SYMBOL, 0, JS_PROTO_SYMBOL);
        if (!sc) return false;
        FN(sc, "for", F_SYM_FOR, 1);
        FN(sc, "keyFor", F_SYM_KEY_FOR, 1);
        static const char wk[] = "iterator\0hasInstance\0toPrimitive\0toStringTag\0unscopables\0species\0"
                                 "isConcatSpreadable\0asyncIterator\0match\0matchAll\0replace\0search\0split\0dispose\0"
                                 "asyncDispose";
        const char* n = wk;
        for (int i = 0; i < JS_SYM_COUNT; i++) {
            if (!lib_val(vm, sc, n, vm->sym[i], 0)) return false;
            n += cstr_len(n) + 1;
        }
        FN(sp, "toString", F_SYM_TO_STRING, 0);
        FN(sp, "valueOf", F_SYM_VALUE_OF, 0);
        if (!lib_getter(vm, sp, lib_atom(vm, "description"), "get description", F_SYM_DESC)) return false;
        FNK(sp, vm->sym[JS_SYM_TO_PRIMITIVE], "[Symbol.toPrimitive]", F_SYM_TO_PRIM, 1, JS_P_CONFIGURABLE);
        if (!js_define_value(vm, sp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "Symbol"), JS_P_CONFIGURABLE)) return false;
    }

    // Reflect
    {
        js_object* r = js_obj_new(vm, op, JS_CLASS_OBJECT, sizeof(js_object));
        if (!r || !lib_val(vm, g, "Reflect", mk_obj(r), WC)) return false;
        if (!js_define_value(vm, r, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "Reflect"), JS_P_CONFIGURABLE)) return false;
        FN(r, "apply", F_REF_APPLY, 3);
        FN(r, "construct", F_REF_CONSTRUCT, 2);
        FN(r, "defineProperty", F_REF_DEFINE, 3);
        FN(r, "deleteProperty", F_REF_DELETE, 2);
        FN(r, "get", F_REF_GET, 2);
        FN(r, "getOwnPropertyDescriptor", F_REF_GOPD, 2);
        FN(r, "getPrototypeOf", F_REF_GET_PROTO, 1);
        FN(r, "has", F_REF_HAS, 2);
        FN(r, "isExtensible", F_REF_IS_EXT, 1);
        FN(r, "ownKeys", F_REF_OWN_KEYS, 1);
        FN(r, "preventExtensions", F_REF_PREVENT_EXT, 1);
        FN(r, "set", F_REF_SET, 3);
        FN(r, "setPrototypeOf", F_REF_SET_PROTO, 2);
    }

    // RegExp.prototype (filled by js_lib_regexp_init)
    if (!new_proto(vm, JS_PROTO_REGEXP, op, JS_CLASS_OBJECT, sizeof(js_object))) return false;

    // %IteratorPrototype%
    {
        js_object* ip = new_proto(vm, JS_PROTO_ITERATOR, op, JS_CLASS_OBJECT, sizeof(js_object));
        if (!ip) return false;
        FNK(ip, vm->sym[JS_SYM_ITERATOR], "[Symbol.iterator]", F_ITER_PROTO_ITER, 0, WC);
    }

    // %GeneratorPrototype% and %GeneratorFunction.prototype%
    {
        js_object* gp = new_proto(vm, JS_PROTO_GENERATOR, vm->proto[JS_PROTO_ITERATOR], JS_CLASS_OBJECT, sizeof(js_object));
        js_object* gfp = new_proto(vm, JS_PROTO_GENERATOR_FUNCTION, vm->proto[JS_PROTO_FUNCTION], JS_CLASS_OBJECT,
                                   sizeof(js_object));
        if (!gp || !gfp) return false;
        FN(gp, "next", F_GEN_NEXT, 1);
        FN(gp, "return", F_GEN_RETURN, 1);
        FN(gp, "throw", F_GEN_THROW, 1);
        if (!js_define_value(vm, gp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "Generator"), JS_P_CONFIGURABLE) ||
            !js_define_value(vm, gp, JS_A(vm, JS_ATOM_CONSTRUCTOR), mk_obj(gfp), JS_P_CONFIGURABLE) ||
            !js_define_value(vm, gfp, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(gp), JS_P_CONFIGURABLE) ||
            !js_define_value(vm, gfp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "GeneratorFunction"), JS_P_CONFIGURABLE))
            return false;
    }

    // globals
    if (!lib_val(vm, g, "globalThis", mk_obj(g), WC) ||
        !lib_val(vm, g, "NaN", JSV_NAN, 0) ||
        !lib_val(vm, g, "Infinity", jsv_from_num(1.0 / 0.0), 0) ||
        !lib_val(vm, g, "undefined", JSV_UNDEF, 0))
        return false;
    vm->eval_fn = lib_fn(vm, g, "eval", F_EVAL, 1);
    if (vm->eval_fn == JSV_UNDEF) return false;
    FN(g, "isNaN", F_IS_NAN, 1);
    FN(g, "isFinite", F_IS_FINITE, 1);
    FN(g, "print", F_PRINT, 1);

    return js_lib_array_init(vm) && js_lib_string_init(vm) && js_lib_number_init(vm) && js_lib_json_init(vm) &&
           js_lib_regexp_init(vm) && js_lib_date_init(vm) && js_lib_promise_init(vm) && js_lib_map_init(vm) &&
           js_lib_typed_init(vm) && js_lib_iter_init(vm) && js_lib_proxy_init(vm) &&
           js_lib_dispose_init(vm) && dyn_ctors(vm);
}

// Host hooks for the test harness ($262): gc, evalScript, createRealm,
// detachArrayBuffer and global.
bool js_lib_host_init(js_vm* vm, js_object* target) {
    return lib_fn(vm, target, "gc", F_GC, 0) != JSV_UNDEF && lib_fn(vm, target, "evalScript", F_EVAL_SCRIPT, 1) != JSV_UNDEF &&
           lib_fn(vm, target, "createRealm", F_CREATE_REALM, 0) != JSV_UNDEF && js_lib_typed_host_init(vm, target) &&
           js_define_value(vm, target, lib_atom(vm, "global"), mk_obj(vm->global), JS_P_DEFAULT);
}
