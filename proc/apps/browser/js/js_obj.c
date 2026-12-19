// Objects: own properties (insertion order, hashed past 8), dense
// elements with a sparse fallback, the exotic parts of arrays (length),
// String wrappers (index properties) and mapped arguments objects, and the
// ordinary internal methods ([[GetOwnProperty]], [[DefineOwnProperty]],
// [[Get]], [[Set]], [[Delete]], [[OwnPropertyKeys]]).

#include "js_rt.h"

#define DENSE_SLACK 64

#define OBJ_CLS(v) (((js_object*) jsv_ptr(v))->h.cls)

static inline jsv mk_obj(js_object* o) {
    return JSV_MK(JSV_TAG_OBJ, (uintptr_t) o);
}

js_object* js_obj_new(js_vm* vm, js_object* proto, uint32_t cls, uint64_t size) {
    js_object* o = (js_object*) js_cell_alloc(vm, JS_CELL_OBJECT, size);
    if (!o) return 0;
    o->h.cls = (uint16_t) cls;
    o->h.aux = JS_O_EXTENSIBLE;
    o->proto = proto;
    if (cls == JS_CLASS_NATIVE) ((js_native*) o)->realm = vm->realm;  // CreateBuiltinFunction: the current realm
    return o;
}

jsv js_obj_plain(js_vm* vm) {
    js_object* o = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    return o ? mk_obj(o) : JSV_UNDEF;
}

jsv js_array_new(js_vm* vm, uint32_t len) {
    js_object* o = js_obj_new(vm, vm->proto[JS_PROTO_ARRAY], JS_CLASS_ARRAY, sizeof(js_object));
    if (!o) return JSV_UNDEF;
    o->length = len;
    return mk_obj(o);
}

bool js_key_index(jsv key, uint32_t* idx) {
    if (!jsv_is_num(key)) return false;
    double d = jsv_num(key);
    *idx = (uint32_t) d;
    return true;  // keys that are numbers are always canonical indices
}

// ---- the property table ----

static uint32_t key_hash(jsv k) {
    uint64_t x = k * 0x9E3779B97F4A7C15ull;
    return (uint32_t) (x >> 32);
}

static void index_rebuild(js_vm* vm, js_object* o) {
    js_buf_free(vm, o->index);
    o->index = 0;
    o->icap = 0;
    if (o->plive < 8) return;
    uint32_t cap = 16;
    while (cap < o->plive * 2) cap *= 2;
    uint32_t* ix = (uint32_t*) js_buf_alloc(vm, (uint64_t) cap * 4);
    if (!ix) return;  // linear search still works
    for (uint32_t i = 0; i < o->pcount; i++) {
        if (o->props[i].key == JSV_HOLE) continue;
        uint32_t j = key_hash(o->props[i].key) & (cap - 1);
        while (ix[j]) j = (j + 1) & (cap - 1);
        ix[j] = i + 1;
    }
    o->index = ix;
    o->icap = cap;
}

js_prop* js_own_prop(js_object* o, jsv key) {
    if (o->icap) {
        uint32_t j = key_hash(key) & (o->icap - 1);
        for (;;) {
            uint32_t e = o->index[j];
            if (!e) return 0;
            if (o->props[e - 1].key == key) return &o->props[e - 1];
            j = (j + 1) & (o->icap - 1);
        }
    }
    for (uint32_t i = 0; i < o->pcount; i++)
        if (o->props[i].key == key) return &o->props[i];
    return 0;
}

static js_prop* add_prop(js_vm* vm, js_object* o, jsv key) {
    if (o->pcount == o->pcap) {
        if (o->pcount > o->plive * 2 + 8) {
            // compact deleted entries
            uint32_t n = 0;
            for (uint32_t i = 0; i < o->pcount; i++)
                if (o->props[i].key != JSV_HOLE) o->props[n++] = o->props[i];
            o->pcount = n;
            index_rebuild(vm, o);
        } else {
            uint32_t cap = o->pcap ? o->pcap * 2 : 4;
            js_prop* p = (js_prop*) js_buf_realloc(vm, o->props, (uint64_t) cap * sizeof(js_prop));
            if (!p) return 0;
            o->props = p;
            o->pcap = cap;
        }
    }
    js_prop* p = &o->props[o->pcount++];
    p->key = key;
    p->value = JSV_UNDEF;
    p->set = JSV_UNDEF;
    p->attrs = 0;
    o->plive++;
    if (o->icap && o->plive * 2 <= o->icap) {
        uint32_t j = key_hash(key) & (o->icap - 1);
        while (o->index[j]) j = (j + 1) & (o->icap - 1);
        o->index[j] = o->pcount;
    } else if (o->plive >= 8) {
        index_rebuild(vm, o);
    }
    return p;
}

static void del_prop(js_vm* vm, js_object* o, js_prop* p) {
    p->key = JSV_HOLE;
    p->value = JSV_UNDEF;
    p->set = JSV_UNDEF;
    o->plive--;
    if (o->icap) index_rebuild(vm, o);
}

// ---- dense elements ----

static bool elems_reserve(js_vm* vm, js_object* o, uint32_t n) {
    if (n <= o->ecap) return true;
    uint32_t cap = o->ecap ? o->ecap : 4;
    while (cap < n) cap = cap * 2 > cap ? cap * 2 : n;
    jsv* e = (jsv*) js_buf_realloc(vm, o->elems, (uint64_t) cap * sizeof(jsv));
    if (!e) return false;
    for (uint32_t i = o->ecap; i < cap; i++) e[i] = JSV_HOLE;
    o->elems = e;
    o->ecap = cap;
    return true;
}

bool js_array_push(js_vm* vm, js_object* a, jsv v) {
    uint32_t i = a->h.cls == JS_CLASS_ARRAY ? a->length : a->elen;
    if (!(a->h.aux & JS_O_SPARSE) && i == a->elen) {
        if (!elems_reserve(vm, a, i + 1)) return false;
        a->elems[i] = v;
        a->elen = i + 1;
    } else {
        js_define_value(vm, a, jsv_from_num(i), v, JS_P_DEFAULT);
    }
    if (a->h.cls == JS_CLASS_ARRAY) a->length = i + 1;
    return true;
}

// Moves every dense element into the property table (non-default
// attributes, freezing): the object becomes sparse.
static bool make_sparse(js_vm* vm, js_object* o) {
    if (o->h.aux & JS_O_SPARSE && o->elen == 0) return true;
    o->h.aux |= JS_O_SPARSE;
    uint32_t n = o->elen;
    jsv* e = o->elems;
    o->elems = 0;
    o->elen = o->ecap = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (e[i] == JSV_HOLE) continue;
        js_prop* p = add_prop(vm, o, jsv_from_num(i));
        if (!p) return false;
        p->value = e[i];
        p->attrs = JS_P_DEFAULT;
    }
    js_buf_free(vm, e);
    return true;
}

// ---- exotic own properties ----

static uint32_t str_len(jsv s) {
    return ((js_string*) jsv_ptr(s))->len;
}

static jsv string_wrapper_char(js_vm* vm, js_object* o, uint32_t i) {
    js_string* s = (js_string*) jsv_ptr(((js_wrapper*) o)->value);
    return js_str_from_u16(vm, &s->u[i], 1);
}

static bool is_mapped(js_object* o, uint32_t i) {
    js_arguments* a = (js_arguments*) o;
    return o->h.cls == JS_CLASS_MAPPED_ARGUMENTS && i < a->nmapped && a->map && a->map[i];
}

int js_get_own(js_vm* vm, js_object* o, jsv key, js_desc* d) {
    uint32_t idx;
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_get_own(vm, o, key, d);
    if (o->h.cls == JS_CLASS_NAMESPACE) {
        int r = js_ns_get_own(vm, o, key, d);
        if (r != 2) return r;
    }
    d->has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE;
    d->get = d->set = JSV_UNDEF;
    double ti;
    if (o->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti)) {
        if (!js_ta_valid(o, ti)) return 0;
        d->value = js_ta_get(vm, o, (uint64_t) ti);
        d->attrs = js_ta_immutable(o) ? JS_P_ENUMERABLE : JS_P_DEFAULT;
        return 1;
    }
    if (js_key_index(key, &idx)) {
        if (o->h.cls == JS_CLASS_STRING) {
            jsv s = ((js_wrapper*) o)->value;
            if (idx < str_len(s)) {
                d->value = string_wrapper_char(vm, o, idx);
                d->attrs = JS_P_ENUMERABLE;
                return 1;
            }
        }
        if (idx < o->elen && o->elems[idx] != JSV_HOLE) {
            d->value = o->elems[idx];
            d->attrs = JS_P_DEFAULT;
            return 1;
        }
        if (!(o->h.aux & JS_O_SPARSE)) return 0;
    } else if (o->h.cls == JS_CLASS_ARRAY && key == JS_A(vm, JS_ATOM_LENGTH)) {
        d->value = jsv_from_num(o->length);
        d->attrs = o->h.aux & JS_O_LENGTH_RO ? 0 : JS_P_WRITABLE;
        return 1;
    } else if (o->h.cls == JS_CLASS_STRING && key == JS_A(vm, JS_ATOM_LENGTH)) {
        d->value = jsv_from_num(str_len(((js_wrapper*) o)->value));
        d->attrs = 0;
        return 1;
    }
    js_prop* p = js_own_prop(o, key);
    if (!p) return 0;
    d->attrs = p->attrs;
    if (p->attrs & JS_P_ACCESSOR) {
        d->has = JS_D_GET | JS_D_SET | JS_D_ENUMERABLE | JS_D_CONFIGURABLE;
        d->get = p->value;
        d->set = p->set;
        d->value = JSV_UNDEF;
    } else {
        d->value = p->value;
        if (js_key_index(key, &idx) && is_mapped(o, idx)) {
            js_arguments* a = (js_arguments*) o;
            d->value = a->env->slots[a->map[idx] - 1];
        }
    }
    return 1;
}

bool js_define_value(js_vm* vm, js_object* o, jsv key, jsv v, uint32_t attrs) {
    uint32_t idx;
    if (js_key_index(key, &idx) && attrs == JS_P_DEFAULT && !(o->h.aux & JS_O_SPARSE) &&
        o->h.cls != JS_CLASS_MAPPED_ARGUMENTS && o->h.cls != JS_CLASS_STRING && idx <= o->elen + DENSE_SLACK &&
        idx < (1u << 30)) {
        if (!elems_reserve(vm, o, idx + 1)) return false;
        o->elems[idx] = v;
        if (idx >= o->elen) o->elen = idx + 1;
        if (o->h.cls == JS_CLASS_ARRAY && idx >= o->length) o->length = idx + 1;
        return true;
    }
    if (js_key_index(key, &idx)) {
        if (idx < o->elen && !make_sparse(vm, o)) return false;
        o->h.aux |= JS_O_SPARSE;
        if (o->h.cls == JS_CLASS_ARRAY && idx >= o->length) o->length = idx + 1;
    }
    js_prop* p = js_own_prop(o, key);
    if (!p) p = add_prop(vm, o, key);
    if (!p) return false;
    p->value = v;
    p->set = JSV_UNDEF;
    p->attrs = attrs;
    return true;
}

bool js_define_accessor(js_vm* vm, js_object* o, jsv key, jsv get, jsv set, uint32_t attrs) {
    uint32_t idx;
    if (js_key_index(key, &idx)) {
        if (!make_sparse(vm, o)) return false;
        if (o->h.cls == JS_CLASS_ARRAY && idx >= o->length) o->length = idx + 1;
    }
    js_prop* p = js_own_prop(o, key);
    if (!p) p = add_prop(vm, o, key);
    if (!p) return false;
    p->value = get;
    p->set = set;
    p->attrs = attrs | JS_P_ACCESSOR;
    return true;
}

// ---- [[DefineOwnProperty]] ----

static int reject(js_vm* vm, bool throw, const char* msg) {
    if (throw) return js_throw_error(vm, JS_ERR_TYPE, msg);
    return 0;
}

static int array_set_length(js_vm* vm, js_object* a, const js_desc* d, bool throw);

static int ordinary_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw) {
    js_desc cur;
    int has = js_get_own(vm, o, key, &cur);
    if (has < 0) return -1;
    bool is_acc = (d->has & (JS_D_GET | JS_D_SET)) != 0;
    if (!has) {
        if (!(o->h.aux & JS_O_EXTENSIBLE)) return reject(vm, throw, "object is not extensible");
        uint32_t attrs = 0;
        if ((d->has & JS_D_ENUMERABLE) && (d->attrs & JS_P_ENUMERABLE)) attrs |= JS_P_ENUMERABLE;
        if ((d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) attrs |= JS_P_CONFIGURABLE;
        bool ok;
        if (is_acc) {
            ok = js_define_accessor(vm, o, key, d->has & JS_D_GET ? d->get : JSV_UNDEF,
                                    d->has & JS_D_SET ? d->set : JSV_UNDEF, attrs);
        } else {
            if ((d->has & JS_D_WRITABLE) && (d->attrs & JS_P_WRITABLE)) attrs |= JS_P_WRITABLE;
            ok = js_define_value(vm, o, key, d->has & JS_D_VALUE ? d->value : JSV_UNDEF, attrs);
        }
        if (!ok) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        return 1;
    }
    bool cur_acc = (cur.has & JS_D_GET) != 0;
    if (!(cur.attrs & JS_P_CONFIGURABLE)) {
        if ((d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) return reject(vm, throw, "property is not configurable");
        if ((d->has & JS_D_ENUMERABLE) && ((d->attrs ^ cur.attrs) & JS_P_ENUMERABLE)) return reject(vm, throw, "property is not configurable");
        bool generic = !(d->has & (JS_D_GET | JS_D_SET | JS_D_VALUE | JS_D_WRITABLE));
        if (!generic && is_acc != cur_acc) return reject(vm, throw, "property is not configurable");
        if (cur_acc) {
            if ((d->has & JS_D_GET) && !js_same_value(d->get, cur.get)) return reject(vm, throw, "property is not configurable");
            if ((d->has & JS_D_SET) && !js_same_value(d->set, cur.set)) return reject(vm, throw, "property is not configurable");
        } else if (!is_acc && !(cur.attrs & JS_P_WRITABLE)) {
            if ((d->has & JS_D_WRITABLE) && (d->attrs & JS_P_WRITABLE)) return reject(vm, throw, "property is not writable");
            if ((d->has & JS_D_VALUE) && !js_same_value(d->value, cur.value)) return reject(vm, throw, "property is not writable");
        }
    }
    // apply
    uint32_t attrs = cur.attrs & (JS_P_ENUMERABLE | JS_P_CONFIGURABLE);
    if (d->has & JS_D_ENUMERABLE) attrs = (attrs & ~JS_P_ENUMERABLE) | (d->attrs & JS_P_ENUMERABLE);
    if (d->has & JS_D_CONFIGURABLE) attrs = (attrs & ~JS_P_CONFIGURABLE) | (d->attrs & JS_P_CONFIGURABLE);
    bool ok;
    if (is_acc || (cur_acc && !(d->has & (JS_D_VALUE | JS_D_WRITABLE)))) {
        jsv g = cur_acc ? cur.get : JSV_UNDEF, s = cur_acc ? cur.set : JSV_UNDEF;
        if (d->has & JS_D_GET) g = d->get;
        if (d->has & JS_D_SET) s = d->set;
        ok = js_define_accessor(vm, o, key, g, s, attrs);
    } else {
        uint32_t w = cur_acc ? 0 : (cur.attrs & JS_P_WRITABLE);
        if (d->has & JS_D_WRITABLE) w = d->attrs & JS_P_WRITABLE;
        jsv v = cur_acc ? JSV_UNDEF : cur.value;
        if (d->has & JS_D_VALUE) v = d->value;
        uint32_t idx;
        if (o->h.cls == JS_CLASS_STRING && js_key_index(key, &idx) && idx < str_len(((js_wrapper*) o)->value))
            return 1;  // string indices never change (only same-value redefinitions reach here)
        ok = js_define_value(vm, o, key, v, attrs | w);
    }
    if (!ok) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
    return 1;
}

int js_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw) {
    uint32_t idx;
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_define(vm, o, key, d, throw);
    if (o->h.cls == JS_CLASS_NAMESPACE) {
        int r = js_ns_define(vm, o, key, d, throw);
        if (r != 2) return r;
    }
    double ti;
    if (o->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti)) {
        if (!js_ta_valid(o, ti)) return reject(vm, throw, "invalid typed array index");
        if (js_ta_immutable(o)) {
            // non-writable, non-configurable: only what it already is
            if (((d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) ||
                ((d->has & JS_D_ENUMERABLE) && !(d->attrs & JS_P_ENUMERABLE)) || (d->has & (JS_D_GET | JS_D_SET)) ||
                ((d->has & JS_D_WRITABLE) && (d->attrs & JS_P_WRITABLE)))
                return reject(vm, throw, "typed array elements of an immutable buffer are read-only");
            if (d->has & JS_D_VALUE) {
                jsv cur = js_ta_get(vm, o, (uint64_t) ti);
                if (cur == JSV_UNDEF) return -1;
                if (!js_same_value(cur, d->value)) return reject(vm, throw, "typed array elements of an immutable buffer are read-only");
            }
            return 1;
        }
        if (((d->has & JS_D_CONFIGURABLE) && !(d->attrs & JS_P_CONFIGURABLE)) ||
            ((d->has & JS_D_ENUMERABLE) && !(d->attrs & JS_P_ENUMERABLE)) || (d->has & (JS_D_GET | JS_D_SET)) ||
            ((d->has & JS_D_WRITABLE) && !(d->attrs & JS_P_WRITABLE)))
            return reject(vm, throw, "typed array elements are writable, enumerable, configurable data");
        if ((d->has & JS_D_VALUE) && js_ta_set(vm, o, ti, d->value) < 0) return -1;
        return 1;
    }
    if (o->h.cls == JS_CLASS_ARRAY) {
        if (key == JS_A(vm, JS_ATOM_LENGTH)) return array_set_length(vm, o, d, throw);
        if (js_key_index(key, &idx)) {
            if (idx >= o->length && (o->h.aux & JS_O_LENGTH_RO)) return reject(vm, throw, "array length is not writable");
            uint32_t old = o->length;
            int r = ordinary_define(vm, o, key, d, throw);
            if (r <= 0) {
                o->length = old;
                return r;
            }
            if (idx >= old) o->length = idx + 1;
            return 1;
        }
    }
    if (o->h.cls == JS_CLASS_MAPPED_ARGUMENTS && js_key_index(key, &idx) && is_mapped(o, idx)) {
        js_arguments* a = (js_arguments*) o;
        js_desc nd = *d;
        if (!(d->has & (JS_D_GET | JS_D_SET)) && !(d->has & JS_D_VALUE) && (d->has & JS_D_WRITABLE) &&
            !(d->attrs & JS_P_WRITABLE)) {
            nd.value = a->env->slots[a->map[idx] - 1];
            nd.has |= JS_D_VALUE;
        }
        // keep the property's stored value current before validating
        js_prop* p = js_own_prop(o, key);
        if (p) p->value = a->env->slots[a->map[idx] - 1];
        int r = ordinary_define(vm, o, key, &nd, throw);
        if (r <= 0) return r;
        if (d->has & (JS_D_GET | JS_D_SET)) {
            a->map[idx] = 0;
        } else {
            if (d->has & JS_D_VALUE) a->env->slots[a->map[idx] - 1] = d->value;
            if ((d->has & JS_D_WRITABLE) && !(d->attrs & JS_P_WRITABLE)) a->map[idx] = 0;
        }
        return 1;
    }
    return ordinary_define(vm, o, key, d, throw);
}

// ArraySetLength (10.4.2.4).
static int array_set_length(js_vm* vm, js_object* a, const js_desc* d, bool throw) {
    if (!(d->has & JS_D_VALUE)) {
        // only attributes
        if ((d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) return reject(vm, throw, "length is not configurable");
        if ((d->has & JS_D_ENUMERABLE) && (d->attrs & JS_P_ENUMERABLE)) return reject(vm, throw, "length is not configurable");
        if (d->has & (JS_D_GET | JS_D_SET)) return reject(vm, throw, "length is not configurable");
        if (d->has & JS_D_WRITABLE) {
            if (d->attrs & JS_P_WRITABLE) {
                if (a->h.aux & JS_O_LENGTH_RO) return reject(vm, throw, "length is not writable");
            } else {
                a->h.aux |= JS_O_LENGTH_RO;
            }
        }
        return 1;
    }
    double num;
    uint32_t nl;
    if (js_to_uint32(vm, d->value, &nl) < 0) return -1;
    if (js_to_number(vm, d->value, &num) < 0) return -1;
    if ((double) nl != num) return js_throw_error(vm, JS_ERR_RANGE, "invalid array length");
    if ((d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) return reject(vm, throw, "length is not configurable");
    if ((d->has & JS_D_ENUMERABLE) && (d->attrs & JS_P_ENUMERABLE)) return reject(vm, throw, "length is not configurable");
    if (d->has & (JS_D_GET | JS_D_SET)) return reject(vm, throw, "length is not configurable");
    if (a->h.aux & JS_O_LENGTH_RO) {
        if ((d->has & JS_D_WRITABLE) && (d->attrs & JS_P_WRITABLE)) return reject(vm, throw, "length is not writable");
        if (nl != a->length) return reject(vm, throw, "length is not writable");
        return 1;
    }
    bool make_ro = (d->has & JS_D_WRITABLE) && !(d->attrs & JS_P_WRITABLE);
    if (nl >= a->length) {
        a->length = nl;
        if (make_ro) a->h.aux |= JS_O_LENGTH_RO;
        return 1;
    }
    // shrink: dense part
    if (a->elen > nl) {
        for (uint32_t i = nl; i < a->elen; i++) a->elems[i] = JSV_HOLE;
        a->elen = nl;
    }
    if (a->h.aux & JS_O_SPARSE) {
        // delete sparse indices >= nl from the highest; stop at a non-configurable one
        for (;;) {
            int64_t best = -1;
            js_prop* bp = 0;
            for (uint32_t i = 0; i < a->pcount; i++) {
                js_prop* p = &a->props[i];
                uint32_t idx;
                if (p->key != JSV_HOLE && js_key_index(p->key, &idx) && idx >= nl && (int64_t) idx > best) {
                    best = idx;
                    bp = p;
                }
            }
            if (!bp) break;
            if (!(bp->attrs & JS_P_CONFIGURABLE)) {
                a->length = (uint32_t) best + 1;
                if (make_ro) a->h.aux |= JS_O_LENGTH_RO;
                return reject(vm, throw, "array element is not configurable");
            }
            del_prop(vm, a, bp);
        }
    }
    a->length = nl;
    if (make_ro) a->h.aux |= JS_O_LENGTH_RO;
    return 1;
}

int js_set_length(js_vm* vm, js_object* a, jsv len, bool strict) {
    js_desc d = {.value = len, .has = JS_D_VALUE};
    return array_set_length(vm, a, &d, strict);
}

// ---- [[Get]] / [[Set]] / [[HasProperty]] / [[Delete]] ----

int js_get(js_vm* vm, jsv objv, jsv key, jsv receiver, jsv* out) {
    js_object* o;
    if (!jsv_is_obj(objv)) {
        // primitives: string indices/length, then the prototype
        if (jsv_is_str(objv)) {
            uint32_t idx;
            js_string* s = (js_string*) jsv_ptr(objv);
            if (js_key_index(key, &idx)) {
                if (idx < s->len) {
                    *out = js_str_from_u16(vm, &s->u[idx], 1);
                    return 0;
                }
            } else if (key == JS_A(vm, JS_ATOM_LENGTH)) {
                *out = jsv_from_num(s->len);
                return 0;
            }
            o = vm->proto[JS_PROTO_STRING];
        } else if (jsv_is_num(objv)) {
            o = vm->proto[JS_PROTO_NUMBER];
        } else if (jsv_is_bool(objv)) {
            o = vm->proto[JS_PROTO_BOOLEAN];
        } else if (jsv_is_sym(objv)) {
            o = vm->proto[JS_PROTO_SYMBOL];
        } else if (jsv_is_big(objv)) {
            o = vm->proto[JS_PROTO_BIGINT];
        } else {
            jsv ks;
            if (js_to_string(vm, key, &ks) < 0) return -1;
            return js_throw_error_v(vm, JS_ERR_TYPE, "cannot read property of null or undefined: ", ks);
        }
    } else {
        o = (js_object*) jsv_ptr(objv);
    }
    for (uint32_t depth = 0; o; depth++) {
        uint32_t idx;
        double ti;
        if (o->h.cls == JS_CLASS_PROXY) return js_proxy_get(vm, o, key, receiver, out);
        if (o->h.cls == JS_CLASS_NAMESPACE) {
            int r = js_ns_get(vm, o, key, out);
            if (r != 2) return r;
        }
        if (o->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti)) {
            *out = js_ta_valid(o, ti) ? js_ta_get(vm, o, (uint64_t) ti) : JSV_UNDEF;
            return 0;
        }
        // fast paths
        if (js_key_index(key, &idx) && idx < o->elen && o->elems[idx] != JSV_HOLE) {
            *out = o->elems[idx];
            return 0;
        }
        if (o->h.cls == JS_CLASS_OBJECT || o->h.cls == JS_CLASS_FUNCTION || o->h.cls == JS_CLASS_NATIVE ||
            o->h.cls == JS_CLASS_ERROR || (o->h.cls == JS_CLASS_ARRAY && key != JS_A(vm, JS_ATOM_LENGTH))) {
            js_prop* p = (jsv_is_num(key) && !(o->h.aux & JS_O_SPARSE)) ? 0 : js_own_prop(o, key);
            if (p) {
                if (p->attrs & JS_P_ACCESSOR) {
                    if (p->value == JSV_UNDEF) {
                        *out = JSV_UNDEF;
                        return 0;
                    }
                    return js_call(vm, p->value, receiver, 0, 0, out);
                }
                *out = p->value;
                return 0;
            }
        } else {
            js_desc d;
            int r = js_get_own(vm, o, key, &d);
            if (r < 0) return -1;
            if (r) {
                if (d.has & JS_D_GET) {
                    if (d.get == JSV_UNDEF) {
                        *out = JSV_UNDEF;
                        return 0;
                    }
                    return js_call(vm, d.get, receiver, 0, 0, out);
                }
                *out = d.value;
                return 0;
            }
        }
        o = o->proto;
        if (depth > 100000) return js_throw_error(vm, JS_ERR_RANGE, "prototype chain too long");
    }
    *out = JSV_UNDEF;
    return 0;
}

jsv js_get_simple(js_vm* vm, jsv obj, jsv key) {
    jsv v = JSV_UNDEF;
    if (js_get(vm, obj, key, obj, &v) < 0) {
        vm->has_exc = false;
        vm->exc = JSV_UNDEF;
        return JSV_UNDEF;
    }
    return v;
}

// TypedArray [[Set]] (10.4.5.5) for a canonical numeric key: 1 / 0 / -1 when
// done, 2 to go on with OrdinarySet (another receiver, a valid index)
static int ta_set_numeric(js_vm* vm, js_object* t, double ti, jsv v, jsv receiver, bool strict) {
    if (js_ta_immutable(t)) return reject(vm, strict, "typed array elements of an immutable buffer are read-only");
    if (jsv_is_obj(receiver) && jsv_ptr(receiver) == (void*) t) return js_ta_set(vm, t, ti, v) < 0 ? -1 : 1;
    return js_ta_valid(t, ti) ? 2 : 1;
}

// OrdinarySet (10.1.9.2), walking the prototype chain.
int js_set(js_vm* vm, jsv objv, jsv key, jsv v, jsv receiver, bool strict) {
    js_object* o;
    if (jsv_is_obj(objv)) {
        o = (js_object*) jsv_ptr(objv);
    } else if (jsv_is_nullish(objv)) {
        jsv ks;
        if (js_to_string(vm, key, &ks) < 0) return -1;
        return js_throw_error_v(vm, JS_ERR_TYPE, "cannot set property of null or undefined: ", ks);
    } else {
        jsv w;
        if (js_to_object(vm, objv, &w) < 0) return -1;
        o = (js_object*) jsv_ptr(w);
    }
    double ti;
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_set(vm, o, key, v, receiver, strict);
    if (o->h.cls == JS_CLASS_NAMESPACE) return reject(vm, strict, "Cannot assign to a module namespace property");
    if (o->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti)) {
        int r = ta_set_numeric(vm, o, ti, v, receiver, strict);
        if (r != 2) return r;
    }
    // fast path: an existing writable own data property of an ordinary object, receiver == o
    if (jsv_is_obj(receiver) && jsv_ptr(receiver) == (void*) o) {
        uint32_t idx;
        if (js_key_index(key, &idx)) {
            if (idx < o->elen && o->elems[idx] != JSV_HOLE && o->h.cls != JS_CLASS_STRING) {
                o->elems[idx] = v;
                return 1;
            }
        } else if (o->h.cls == JS_CLASS_OBJECT || o->h.cls == JS_CLASS_FUNCTION) {
            js_prop* p = js_own_prop(o, key);
            if (p && (p->attrs & (JS_P_ACCESSOR | JS_P_WRITABLE)) == JS_P_WRITABLE) {
                p->value = v;
                return 1;
            }
        }
    }
    js_desc own;
    bool found = false;
    for (js_object* c = o; c; c = c->proto) {
        if (c != o && c->h.cls == JS_CLASS_PROXY) return js_proxy_set(vm, c, key, v, receiver, strict);  // parent.[[Set]]
        if (c != o && c->h.cls == JS_CLASS_NAMESPACE) return reject(vm, strict, "Cannot assign to a module namespace property");
        if (c != o && c->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti)) {
            // a typed array up the chain: its own [[Set]]
            int r = ta_set_numeric(vm, c, ti, v, receiver, strict);
            if (r != 2) return r;
        }
        int r = js_get_own(vm, c, key, &own);
        if (r < 0) return -1;
        if (r) {
            found = true;
            break;
        }
    }
    if (!found) {
        own.has = JS_D_VALUE | JS_D_WRITABLE;
        own.attrs = JS_P_DEFAULT;
        own.value = JSV_UNDEF;
    }
    if (own.has & JS_D_GET) {
        if (own.set == JSV_UNDEF) return reject(vm, strict, "property has no setter");
        jsv ignored;
        if (js_call(vm, own.set, receiver, 1, &v, &ignored) < 0) return -1;
        return 1;
    }
    if (!(own.attrs & JS_P_WRITABLE)) return reject(vm, strict, "property is not writable");
    if (!jsv_is_obj(receiver)) return reject(vm, strict, "cannot create property on a primitive");
    js_object* r = (js_object*) jsv_ptr(receiver);
    js_desc ex;
    int has = js_get_own(vm, r, key, &ex);
    if (has < 0) return -1;
    if (has) {
        if (ex.has & JS_D_GET) return reject(vm, strict, "property is an accessor");
        if (!(ex.attrs & JS_P_WRITABLE)) return reject(vm, strict, "property is not writable");
        js_desc nd = {.value = v, .has = JS_D_VALUE};
        return js_define(vm, r, key, &nd, strict);
    }
    js_desc nd = {.value = v, .attrs = JS_P_DEFAULT,
                  .has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
    return js_define(vm, r, key, &nd, strict);
}

int js_has(js_vm* vm, js_object* o, jsv key) {
    for (; o; o = o->proto) {
        double ti;
        if (o->h.cls == JS_CLASS_PROXY) return js_proxy_has(vm, o, key);
        if (o->h.cls == JS_CLASS_NAMESPACE) {
            int r = js_ns_has(vm, o, key);
            if (r != 2) return r;
        }
        if (o->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti)) return js_ta_valid(o, ti);
        js_desc d;
        int r = js_get_own(vm, o, key, &d);
        if (r) return r;
    }
    return 0;
}

int js_delete(js_vm* vm, js_object* o, jsv key, bool strict) {
    uint32_t idx;
    js_desc d;
    double ti;
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_delete(vm, o, key, strict);
    if (o->h.cls == JS_CLASS_NAMESPACE) {
        int r = js_ns_delete(vm, o, key, strict);
        if (r != 2) return r;
    }
    if (o->h.cls == JS_CLASS_TYPED_ARRAY && js_ta_numeric_key(vm, key, &ti))
        return js_ta_valid(o, ti) ? reject(vm, strict, "typed array elements cannot be deleted") : 1;
    int r = js_get_own(vm, o, key, &d);
    if (r <= 0) return r < 0 ? -1 : 1;
    if (!(d.attrs & JS_P_CONFIGURABLE)) return reject(vm, strict, "property is not configurable");
    if (js_key_index(key, &idx)) {
        if (idx < o->elen && o->elems[idx] != JSV_HOLE) {
            o->elems[idx] = JSV_HOLE;
            while (o->elen && o->elems[o->elen - 1] == JSV_HOLE) o->elen--;
            return 1;
        }
        if (o->h.cls == JS_CLASS_MAPPED_ARGUMENTS && is_mapped(o, idx)) ((js_arguments*) o)->map[idx] = 0;
    }
    js_prop* p = js_own_prop(o, key);
    if (p) del_prop(vm, o, p);
    return 1;
}

int js_is_extensible(js_vm* vm, js_object* o) {
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_is_extensible(vm, o);
    return (o->h.aux & JS_O_EXTENSIBLE) != 0;
}

int js_get_proto(js_vm* vm, js_object* o, js_object** out) {
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_get_proto(vm, o, out);
    if (o->h.cls == JS_CLASS_NAMESPACE) {
        *out = 0;
        return 0;
    }
    *out = o->proto;
    return 0;
}

// OrdinarySetPrototypeOf
int js_set_proto(js_vm* vm, js_object* o, js_object* p) {
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_set_proto(vm, o, p);
    if (o->h.cls == JS_CLASS_NAMESPACE) return p == 0;  // SetImmutablePrototype
    if (o == vm->proto[JS_PROTO_OBJECT]) return o->proto == p;  // %Object.prototype% is immutable too
    if (o->proto == p) return 1;
    if (!(o->h.aux & JS_O_EXTENSIBLE)) return 0;
    for (js_object* q = p; q; q = q->proto) {
        if (q == o) return 0;
        if (q->h.cls == JS_CLASS_PROXY) break;  // its [[GetPrototypeOf]] isn't ordinary: the loop ends
    }
    o->proto = p;
    return 1;
}

int js_is_array(js_vm* vm, jsv v) {
    while (jsv_is_obj(v) && OBJ_CLS(v) == JS_CLASS_PROXY) {
        js_proxy* p = (js_proxy*) jsv_ptr(v);
        if (p->handler == JSV_NULL) return js_throw_error(vm, JS_ERR_TYPE, "Cannot perform 'IsArray' on a revoked proxy");
        v = p->target;
    }
    return jsv_is_obj(v) && OBJ_CLS(v) == JS_CLASS_ARRAY;
}

int js_prevent_extensions(js_vm* vm, js_object* o) {
    (void) vm;
    if (o->h.cls == JS_CLASS_PROXY) return js_proxy_prevent_extensions(vm, o);
    if (o->h.cls == JS_CLASS_TYPED_ARRAY && !js_ta_fixed(o)) return 0;  // a length that may still change
    o->h.aux &= ~(uint32_t) JS_O_EXTENSIBLE;
    return 1;
}

// ---- [[OwnPropertyKeys]] ----

static void sort_u32(uint32_t* a, uint32_t n, uint32_t* tmp) {
    // merge sort
    for (uint32_t w = 1; w < n; w *= 2) {
        for (uint32_t i = 0; i < n; i += 2 * w) {
            uint32_t m = i + w < n ? i + w : n, e = i + 2 * w < n ? i + 2 * w : n;
            uint32_t x = i, y = m, k = i;
            while (x < m && y < e) tmp[k++] = a[x] <= a[y] ? a[x++] : a[y++];
            while (x < m) tmp[k++] = a[x++];
            while (y < e) tmp[k++] = a[y++];
        }
        for (uint32_t i = 0; i < n; i++) a[i] = tmp[i];
    }
}

int js_own_keys(js_vm* vm, js_object* o, jsv* out, uint32_t which) {
    if (o->h.cls == JS_CLASS_NAMESPACE && (which & JS_KEYS_STRINGS)) {
        // the export names (enumerable ones checked through [[GetOwnProperty]]: TDZ throws), then symbols
        jsv names = js_array_new(vm, 0), arr = js_array_new(vm, 0), syms;
        if (names == JSV_UNDEF || arr == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        if (js_ns_own_keys(vm, o, names) < 0) return -1;
        js_object* na = (js_object*) jsv_ptr(names);
        for (uint32_t i = 0; i < na->elen; i++) {
            if (which & JS_KEYS_ENUM_ONLY) {
                js_desc d;
                if (js_get_own(vm, o, na->elems[i], &d) < 0) return -1;
            }
            js_array_push(vm, (js_object*) jsv_ptr(arr), na->elems[i]);
        }
        if (which & JS_KEYS_SYMBOLS) {
            if (js_own_keys(vm, o, &syms, which & ~(uint32_t) JS_KEYS_STRINGS) < 0) return -1;
            js_object* sa = (js_object*) jsv_ptr(syms);
            for (uint32_t i = 0; i < sa->elen; i++) js_array_push(vm, (js_object*) jsv_ptr(arr), sa->elems[i]);
        }
        *out = arr;
        return 0;
    }
    if (o->h.cls == JS_CLASS_PROXY) {
        // the trap's keys, filtered (enumerable ones through [[GetOwnProperty]])
        jsv all;
        if (js_proxy_own_keys(vm, o, &all) < 0) return -1;
        jsv arr = js_array_new(vm, 0);
        if (arr == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        for (uint32_t i = 0; i < ((js_object*) jsv_ptr(all))->elen; i++) {
            jsv k = ((js_object*) jsv_ptr(all))->elems[i];
            if (!(which & (jsv_is_sym(k) ? JS_KEYS_SYMBOLS : JS_KEYS_STRINGS))) continue;
            if (which & JS_KEYS_ENUM_ONLY) {
                js_desc d;
                int r = js_get_own(vm, o, k, &d);
                if (r < 0) return -1;
                if (!r || !(d.attrs & JS_P_ENUMERABLE)) continue;
            }
            js_array_push(vm, (js_object*) jsv_ptr(arr), k);
        }
        *out = arr;
        return 0;
    }
    jsv arr = js_array_new(vm, 0);
    if (arr == JSV_UNDEF) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
    js_object* a = (js_object*) jsv_ptr(arr);
    bool enum_only = (which & JS_KEYS_ENUM_ONLY) != 0;
    if (which & JS_KEYS_STRINGS) {
        // indices
        uint32_t nsparse = 0;
        if (o->h.aux & JS_O_SPARSE)
            for (uint32_t i = 0; i < o->pcount; i++)
                if (jsv_is_num(o->props[i].key)) nsparse++;
        uint32_t slen = o->h.cls == JS_CLASS_STRING ? str_len(((js_wrapper*) o)->value) : 0;
        if (o->h.cls == JS_CLASS_TYPED_ARRAY) slen = (uint32_t) js_ta_length(o);
        for (uint32_t i = 0; i < slen; i++) js_array_push(vm, a, jsv_from_num(i));
        if (nsparse == 0) {
            for (uint32_t i = 0; i < o->elen; i++)
                if (o->elems[i] != JSV_HOLE && i >= slen) js_array_push(vm, a, jsv_from_num(i));
        } else {
            uint32_t n = 0;
            uint32_t* ix = (uint32_t*) js_buf_alloc(vm, (uint64_t) (nsparse + o->elen) * 8 + 8);
            if (!ix) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
            for (uint32_t i = 0; i < o->elen; i++)
                if (o->elems[i] != JSV_HOLE) ix[n++] = i;
            for (uint32_t i = 0; i < o->pcount; i++) {
                js_prop* p = &o->props[i];
                if (jsv_is_num(p->key) && (!enum_only || (p->attrs & JS_P_ENUMERABLE))) ix[n++] = (uint32_t) jsv_num(p->key);
            }
            sort_u32(ix, n, ix + n);
            for (uint32_t i = 0; i < n; i++)
                if (ix[i] >= slen) js_array_push(vm, a, jsv_from_num(ix[i]));
            js_buf_free(vm, ix);
        }
        if (o->h.cls == JS_CLASS_ARRAY || o->h.cls == JS_CLASS_STRING)
            if (!enum_only) js_array_push(vm, a, JS_A(vm, JS_ATOM_LENGTH));
        for (uint32_t i = 0; i < o->pcount; i++) {
            js_prop* p = &o->props[i];
            if (jsv_is_str(p->key) && (!enum_only || (p->attrs & JS_P_ENUMERABLE))) js_array_push(vm, a, p->key);
        }
    }
    if (which & JS_KEYS_SYMBOLS) {
        for (uint32_t i = 0; i < o->pcount; i++) {
            js_prop* p = &o->props[i];
            // private names (class #x) are no properties to anyone else
            if (jsv_is_sym(p->key) && ((js_symbol*) jsv_ptr(p->key))->h.aux != JS_SYM_PRIVATE &&
                (!enum_only || (p->attrs & JS_P_ENUMERABLE)))
                js_array_push(vm, a, p->key);
        }
    }
    *out = arr;
    return 0;
}
