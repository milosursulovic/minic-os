// Proxy (ECMAScript 10.5, 28.2): the internal methods of a proxy object,
// each a trap on its handler (or the target's own method when the handler
// has none) checked against the target's invariants. js_obj.c dispatches
// every internal method of a JS_CLASS_PROXY object here; call_value()
// does [[Call]] / [[Construct]].

#include "js_lib.h"

enum { PX_PROXY = NF_PROXY, PX_REVOCABLE, PX_REVOKE };

static js_proxy* PX(js_object* o) {
    return (js_proxy*) o;
}

// the handler's trap: 1 found (*trap), 0 none, -1 exception (revoked: TypeError)
// (target and handler are read before the trap is looked up: a trap may revoke the proxy)
static int trap_of(js_vm* vm, jsv hdl, const char* name, jsv* trap) {
    if (hdl == JSV_NULL) return js_throw_error(vm, JS_ERR_TYPE, "Cannot perform an operation on a revoked proxy");
    jsv t;
    if (js_get(vm, hdl, js_intern_ascii(vm, name), hdl, &t) < 0) return -1;
    if (jsv_is_nullish(t)) return 0;
    if (!js_is_callable(t)) return js_throw_error(vm, JS_ERR_TYPE, "proxy trap is not a function");
    *trap = t;
    return 1;
}

static jsv key_value(js_vm* vm, jsv key) {  // a property key as the trap sees it
    return jsv_is_num(key) ? js_num_to_str(vm, jsv_num(key)) : key;
}

static int invariant(js_vm* vm, const char* what) {
    return js_throw_error(vm, JS_ERR_TYPE, what);
}

static bool is_accessor(const js_desc* d) {
    return (d->has & (JS_D_GET | JS_D_SET)) != 0;
}

static bool is_data(const js_desc* d) {
    return (d->has & (JS_D_VALUE | JS_D_WRITABLE)) != 0;
}

// IsCompatiblePropertyDescriptor (ValidateAndApplyPropertyDescriptor without an object)
static bool compatible(bool extensible, const js_desc* d, const js_desc* cur, bool has_cur) {
    if (!has_cur) return extensible;
    if (!d->has) return true;
    if (!(cur->attrs & JS_P_CONFIGURABLE)) {
        if ((d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) return false;
        if ((d->has & JS_D_ENUMERABLE) && ((d->attrs ^ cur->attrs) & JS_P_ENUMERABLE)) return false;
        if ((is_accessor(d) || is_data(d)) && is_accessor(d) != is_accessor(cur)) return false;
        if (is_accessor(cur)) {
            if ((d->has & JS_D_GET) && !js_same_value(d->get, cur->get)) return false;
            if ((d->has & JS_D_SET) && !js_same_value(d->set, cur->set)) return false;
        } else if (!(cur->attrs & JS_P_WRITABLE)) {
            if ((d->has & JS_D_WRITABLE) && (d->attrs & JS_P_WRITABLE)) return false;
            if ((d->has & JS_D_VALUE) && !js_same_value(d->value, cur->value)) return false;
        }
    }
    return true;
}

int js_proxy_get_proto(js_vm* vm, js_object* o, js_object** out) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "getPrototypeOf", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_get_proto(vm, target, out);
    jsv tv = tgt;
    if (js_call(vm, trap, hdl, 1, &tv, &r) < 0) return -1;
    if (!jsv_is_obj(r) && r != JSV_NULL) return invariant(vm, "getPrototypeOf trap returned neither object nor null");
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    *out = r == JSV_NULL ? 0 : OBJ(r);
    if (ext) return 0;
    js_object* tp;
    if (js_get_proto(vm, target, &tp) < 0) return -1;
    if (tp != *out) return invariant(vm, "getPrototypeOf trap result differs from the non-extensible target's prototype");
    return 0;
}

int js_proxy_set_proto(js_vm* vm, js_object* o, js_object* p) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "setPrototypeOf", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_set_proto(vm, target, p);
    jsv args[2] = {tgt, p ? mk_obj(p) : JSV_NULL};
    if (js_call(vm, trap, hdl, 2, args, &r) < 0) return -1;
    if (!js_to_bool(r)) return 0;
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    if (ext) return 1;
    js_object* tp;
    if (js_get_proto(vm, target, &tp) < 0) return -1;
    if (tp != p) return invariant(vm, "setPrototypeOf trap succeeded on a non-extensible target with another prototype");
    return 1;
}

int js_proxy_is_extensible(js_vm* vm, js_object* o) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "isExtensible", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_is_extensible(vm, target);
    jsv tv = tgt;
    if (js_call(vm, trap, hdl, 1, &tv, &r) < 0) return -1;
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    if (js_to_bool(r) != (ext == 1)) return invariant(vm, "isExtensible trap result differs from the target's");
    return ext;
}

int js_proxy_prevent_extensions(js_vm* vm, js_object* o) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "preventExtensions", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_prevent_extensions(vm, target);
    jsv tv = tgt;
    if (js_call(vm, trap, hdl, 1, &tv, &r) < 0) return -1;
    if (!js_to_bool(r)) return 0;
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    if (ext) return invariant(vm, "preventExtensions trap returned true but the target is extensible");
    return 1;
}

int js_proxy_get_own(js_vm* vm, js_object* o, jsv key, js_desc* d) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "getOwnPropertyDescriptor", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_get_own(vm, target, key, d);
    jsv args[2] = {tgt, key_value(vm, key)};
    if (js_call(vm, trap, hdl, 2, args, &r) < 0) return -1;
    if (!jsv_is_obj(r) && r != JSV_UNDEF) return invariant(vm, "getOwnPropertyDescriptor trap returned neither object nor undefined");
    js_desc cur;
    int has = js_get_own(vm, target, key, &cur);
    if (has < 0) return -1;
    if (r == JSV_UNDEF) {
        if (!has) return 0;
        if (!(cur.attrs & JS_P_CONFIGURABLE)) return invariant(vm, "getOwnPropertyDescriptor trap hid a non-configurable property");
        int ext = js_is_extensible(vm, target);
        if (ext < 0) return -1;
        if (!ext) return invariant(vm, "getOwnPropertyDescriptor trap hid a property of a non-extensible target");
        return 0;
    }
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    if (js_to_desc(vm, r, d) < 0) return -1;
    // CompletePropertyDescriptor
    if (is_accessor(d)) {
        d->has |= JS_D_GET | JS_D_SET;
    } else {
        d->has |= JS_D_VALUE | JS_D_WRITABLE;
    }
    d->has |= JS_D_ENUMERABLE | JS_D_CONFIGURABLE;
    if (!compatible(ext == 1, d, &cur, has)) return invariant(vm, "getOwnPropertyDescriptor trap result is incompatible with the target");
    if (!(d->attrs & JS_P_CONFIGURABLE)) {
        if (!has || (cur.attrs & JS_P_CONFIGURABLE))
            return invariant(vm, "getOwnPropertyDescriptor trap reported a non-configurable property the target doesn't have so");
        if (!is_accessor(d) && !(d->attrs & JS_P_WRITABLE) && is_data(&cur) && (cur.attrs & JS_P_WRITABLE))
            return invariant(vm, "getOwnPropertyDescriptor trap reported non-writable for a writable property");
    }
    if (is_accessor(d)) d->attrs |= JS_P_ACCESSOR;
    return 1;
}

int js_proxy_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "defineProperty", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_define(vm, target, key, d, throw);
    jsv dobj;
    if (js_from_desc_partial(vm, d, &dobj) < 0) return -1;
    jsv args[3] = {tgt, key_value(vm, key), dobj};
    if (js_call(vm, trap, hdl, 3, args, &r) < 0) return -1;
    if (!js_to_bool(r)) return throw ? js_throw_error(vm, JS_ERR_TYPE, "defineProperty trap returned false") : 0;
    js_desc cur;
    int has = js_get_own(vm, target, key, &cur);
    if (has < 0) return -1;
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    bool config_false = (d->has & JS_D_CONFIGURABLE) && !(d->attrs & JS_P_CONFIGURABLE);
    if (!has) {
        if (!ext) return invariant(vm, "defineProperty trap added a property to a non-extensible target");
        if (config_false) return invariant(vm, "defineProperty trap defined a non-configurable property the target doesn't have");
    } else {
        if (!compatible(ext == 1, d, &cur, true)) return invariant(vm, "defineProperty trap result is incompatible with the target");
        if (config_false && (cur.attrs & JS_P_CONFIGURABLE))
            return invariant(vm, "defineProperty trap defined non-configurable for a configurable property");
        if (is_data(&cur) && !(cur.attrs & JS_P_CONFIGURABLE) && (cur.attrs & JS_P_WRITABLE) && (d->has & JS_D_WRITABLE) &&
            !(d->attrs & JS_P_WRITABLE))
            return invariant(vm, "defineProperty trap made a non-configurable writable property non-writable");
    }
    return 1;
}

int js_proxy_has(js_vm* vm, js_object* o, jsv key) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "has", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_has(vm, target, key);
    jsv args[2] = {tgt, key_value(vm, key)};
    if (js_call(vm, trap, hdl, 2, args, &r) < 0) return -1;
    if (js_to_bool(r)) return 1;
    js_desc cur;
    int has = js_get_own(vm, target, key, &cur);
    if (has < 0) return -1;
    if (has) {
        if (!(cur.attrs & JS_P_CONFIGURABLE)) return invariant(vm, "has trap hid a non-configurable property");
        int ext = js_is_extensible(vm, target);
        if (ext < 0) return -1;
        if (!ext) return invariant(vm, "has trap hid a property of a non-extensible target");
    }
    return 0;
}

int js_proxy_get(js_vm* vm, js_object* o, jsv key, jsv receiver, jsv* out) {
    jsv trap;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "get", &trap);
    if (t < 0) return -1;
    if (!t) return js_get(vm, tgt, key, receiver, out);
    jsv args[3] = {tgt, key_value(vm, key), receiver};
    if (js_call(vm, trap, hdl, 3, args, out) < 0) return -1;
    js_desc cur;
    int has = js_get_own(vm, OBJ(tgt), key, &cur);
    if (has < 0) return -1;
    if (has && !(cur.attrs & JS_P_CONFIGURABLE)) {
        if (is_data(&cur) && !(cur.attrs & JS_P_WRITABLE) && !js_same_value(*out, cur.value))
            return invariant(vm, "get trap result differs from a non-writable, non-configurable property's value");
        if (is_accessor(&cur) && cur.get == JSV_UNDEF && *out != JSV_UNDEF)
            return invariant(vm, "get trap returned a value for a non-configurable accessor without a getter");
    }
    return 0;
}

int js_proxy_set(js_vm* vm, js_object* o, jsv key, jsv v, jsv receiver, bool strict) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "set", &trap);
    if (t < 0) return -1;
    if (!t) return js_set(vm, tgt, key, v, receiver, strict);
    jsv args[4] = {tgt, key_value(vm, key), v, receiver};
    if (js_call(vm, trap, hdl, 4, args, &r) < 0) return -1;
    if (!js_to_bool(r)) return strict ? js_throw_error(vm, JS_ERR_TYPE, "set trap returned false") : 0;
    js_desc cur;
    int has = js_get_own(vm, OBJ(tgt), key, &cur);
    if (has < 0) return -1;
    if (has && !(cur.attrs & JS_P_CONFIGURABLE)) {
        if (is_data(&cur) && !(cur.attrs & JS_P_WRITABLE) && !js_same_value(v, cur.value))
            return invariant(vm, "set trap changed a non-writable, non-configurable property");
        if (is_accessor(&cur) && cur.set == JSV_UNDEF) return invariant(vm, "set trap succeeded on an accessor without a setter");
    }
    return 1;
}

int js_proxy_delete(js_vm* vm, js_object* o, jsv key, bool strict) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "deleteProperty", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_delete(vm, target, key, strict);
    jsv args[2] = {tgt, key_value(vm, key)};
    if (js_call(vm, trap, hdl, 2, args, &r) < 0) return -1;
    if (!js_to_bool(r)) return strict ? js_throw_error(vm, JS_ERR_TYPE, "deleteProperty trap returned false") : 0;
    js_desc cur;
    int has = js_get_own(vm, target, key, &cur);
    if (has < 0) return -1;
    if (!has) return 1;
    if (!(cur.attrs & JS_P_CONFIGURABLE)) return invariant(vm, "deleteProperty trap deleted a non-configurable property");
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    if (!ext) return invariant(vm, "deleteProperty trap deleted a property of a non-extensible target");
    return 1;
}

// [[OwnPropertyKeys]]: an array of keys (index numbers, atoms, symbols) in the trap's order
int js_proxy_own_keys(js_vm* vm, js_object* o, jsv* out) {
    jsv trap, r;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "ownKeys", &trap);
    if (t < 0) return -1;
    js_object* target = OBJ(tgt);
    if (!t) return js_own_keys(vm, target, out, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS);
    jsv tv = tgt;
    if (js_call(vm, trap, hdl, 1, &tv, &r) < 0) return -1;
    if (!jsv_is_obj(r)) return invariant(vm, "ownKeys trap result is not an object");
    double len;
    if (lib_length(vm, r, &len) < 0) return -1;
    jsv keys = js_array_new(vm, 0);
    if (keys == JSV_UNDEF) return lib_oom(vm);
    for (double i = 0; i < len; i++) {
        jsv e, k;
        if (lib_get_index(vm, r, i, &e) < 0) return -1;
        if (!jsv_is_str(e) && !jsv_is_sym(e)) return invariant(vm, "ownKeys trap result has an element that is neither string nor symbol");
        if (js_to_key(vm, e, &k) < 0) return -1;
        js_object* ka = OBJ(keys);
        for (uint32_t j = 0; j < ka->elen; j++)
            if (js_same_value(ka->elems[j], k)) return invariant(vm, "ownKeys trap result has duplicate entries");
        if (!js_array_push(vm, OBJ(keys), k)) return lib_oom(vm);
    }
    int ext = js_is_extensible(vm, target);
    if (ext < 0) return -1;
    jsv tkeys;
    if (js_own_keys(vm, target, &tkeys, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
    // every non-configurable key (every key, for a non-extensible target) must be in the result, once
    js_object* tk = OBJ(tkeys);
    uint32_t n = OBJ(keys)->elen;
    uint8_t* used = (uint8_t*) js_buf_alloc(vm, n + 1);
    if (!used) return lib_oom(vm);
    int st = 0;
    for (int pass = 0; pass < 2 && !st; pass++) {
        for (uint32_t i = 0; i < tk->elen && !st; i++) {
            js_desc d;
            int has = js_get_own(vm, target, tk->elems[i], &d);
            if (has < 0) {
                st = -1;
                break;
            }
            bool nonconfig = has && !(d.attrs & JS_P_CONFIGURABLE);
            if (pass == 0 ? !nonconfig : (nonconfig || ext)) continue;
            uint32_t j = 0;
            js_object* ka = OBJ(keys);
            while (j < n && !js_same_value(ka->elems[j], tk->elems[i])) j++;
            if (j == n) st = invariant(vm, "ownKeys trap result lacks a key the target requires");
            else used[j] = 1;
        }
    }
    if (!st && !ext)
        for (uint32_t j = 0; j < n && !st; j++)
            if (!used[j]) st = invariant(vm, "ownKeys trap result has a key a non-extensible target doesn't have");
    js_buf_free(vm, used);
    if (st < 0) return -1;
    *out = keys;
    return 0;
}

int js_proxy_call(js_vm* vm, js_object* o, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    jsv trap;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "apply", &trap);
    if (t < 0) return -1;
    if (!t) return js_call(vm, tgt, this_val, argc, argv, out);
    jsv arr = lib_array_from_list(vm, argv, argc);
    if (arr == JSV_UNDEF) return lib_oom(vm);
    jsv args[3] = {tgt, this_val, arr};
    return js_call(vm, trap, hdl, 3, args, out);
}

int js_proxy_construct(js_vm* vm, js_object* o, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv trap;
    jsv tgt = PX(o)->target, hdl = PX(o)->handler;
    int t = trap_of(vm, hdl, "construct", &trap);
    if (t < 0) return -1;
    if (!t) return js_construct(vm, tgt, argc, argv, new_target, out);
    jsv arr = lib_array_from_list(vm, argv, argc);
    if (arr == JSV_UNDEF) return lib_oom(vm);
    jsv args[3] = {tgt, arr, new_target};
    if (js_call(vm, trap, hdl, 3, args, out) < 0) return -1;
    if (!jsv_is_obj(*out)) return invariant(vm, "construct trap returned a non-object");
    return 0;
}

// ProxyCreate
static int proxy_create(js_vm* vm, jsv target, jsv handler, jsv* out) {
    if (!jsv_is_obj(target) || !jsv_is_obj(handler)) return lib_type_error(vm, "Cannot create proxy with a non-object as target or handler");
    js_proxy* p = (js_proxy*) js_obj_new(vm, 0, JS_CLASS_PROXY, sizeof(js_proxy));
    if (!p) return lib_oom(vm);
    p->target = target;
    p->handler = handler;
    p->o.h.aux &= ~(uint32_t) JS_O_EXTENSIBLE;  // never consulted: the target decides
    p->o.h.aux |= OBJ(target)->h.aux & (JS_O_CALLABLE | JS_O_CONSTRUCTOR);
    *out = mk_obj(p);
    return 0;
}

int js_lib_proxy_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    (void) this_val;
    switch (f->id) {
    case PX_PROXY:
        if (new_target == JSV_UNDEF) return lib_type_error(vm, "Constructor Proxy requires 'new'");
        return proxy_create(vm, ARG(0), ARG(1), out);
    case PX_REVOCABLE: {
        jsv p;
        if (proxy_create(vm, ARG(0), ARG(1), &p) < 0) return -1;
        jsv revoke = js_native_new(vm, PX_REVOKE, 0, "", 0);
        jsv r = js_obj_plain(vm);
        if (revoke == JSV_UNDEF || r == JSV_UNDEF) return lib_oom(vm);
        ((js_native*) OBJ(revoke))->slots[0] = p;
        if (!js_define_value(vm, OBJ(r), lib_atom(vm, "proxy"), p, JS_P_DEFAULT) ||
            !js_define_value(vm, OBJ(r), lib_atom(vm, "revoke"), revoke, JS_P_DEFAULT))
            return lib_oom(vm);
        *out = r;
        return 0;
    }
    case PX_REVOKE: {
        jsv p = f->slots[0];
        f->slots[0] = JSV_NULL;
        if (jsv_is_obj(p)) {
            PX(OBJ(p))->target = JSV_NULL;
            PX(OBJ(p))->handler = JSV_NULL;
        }
        return 0;
    }
    }
    return lib_type_error(vm, "unknown proxy function");
}

bool js_lib_proxy_init(js_vm* vm) {
    jsv c = js_native_new(vm, PX_PROXY, 0, "Proxy", 2);
    if (c == JSV_UNDEF) return false;
    OBJ(c)->h.aux |= JS_O_CONSTRUCTOR;  // without a prototype property
    return lib_fn(vm, OBJ(c), "revocable", PX_REVOCABLE, 2) != JSV_UNDEF &&
           lib_val(vm, vm->global, "Proxy", c, JS_P_WRITABLE | JS_P_CONFIGURABLE);
}
