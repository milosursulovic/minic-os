// Map, Set, WeakMap, WeakSet (ECMAScript 24). One ordered hash table
// (js_map): entries in insertion order - a deleted one keeps its slot with
// key JSV_HOLE - and an open-addressed index of entry numbers, keyed by
// SameValueZero. Iterators walk the entries by position, so they see what
// is added while they run; the table is compacted only while no iterator
// is live (niters), and a clear() restarts the iterators from before it.
// Weak collections hold their keys strongly (no ephemerons): nothing can
// observe the difference without WeakRef / FinalizationRegistry.

#include "js_lib.h"

enum {
    M_MAP = NF_MAP, M_SET, M_WEAKMAP, M_WEAKSET, M_GROUP_BY, M_OBJ_GROUP_BY, M_SPECIES,
    // shared by the four: magic = the class they accept
    M_GET, M_SET_ENTRY, M_HAS, M_GET_OR_INSERT, M_GET_OR_INSERT_COMPUTED, M_DELETE, M_CLEAR, M_SIZE, M_FOR_EACH, M_ADD,
    M_KEYS, M_VALUES, M_ENTRIES, M_ITER_NEXT,
    M_UNION, M_INTERSECTION, M_DIFFERENCE, M_SYM_DIFFERENCE, M_IS_SUBSET, M_IS_SUPERSET, M_IS_DISJOINT,
};

enum { IT_KEYS, IT_VALUES, IT_ENTRIES };

static js_map* as_map(jsv v, uint32_t cls) {
    return jsv_is_obj(v) && OBJ(v)->h.cls == cls ? (js_map*) OBJ(v) : 0;
}

// ---- the table ----

static uint32_t hash_key(jsv k) {
    if (jsv_is_big(k)) return js_big_hash(k);
    if (jsv_is_str(k)) {
        js_string* s = (js_string*) jsv_ptr(k);
        return js_str_hash(s->u, s->len);
    }
    uint64_t x = k;
    if (jsv_is_num(k)) {
        double d = jsv_num(k);
        if (d == 0) d = 0;  // +0 and -0 alike
        x = jsv_from_num(d);
    }
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33;
    return (uint32_t) x;
}

// the entry holding key, or -1
static int64_t find(js_map* m, jsv key) {
    if (!m->icap) return -1;
    uint32_t mask = m->icap - 1;
    for (uint32_t i = hash_key(key) & mask;; i = (i + 1) & mask) {
        uint32_t e = m->index[i];
        if (!e) return -1;
        if (js_same_value_zero(m->keys[e - 1], key)) return e - 1;
    }
}

static bool rebuild(js_vm* vm, js_map* m, uint32_t need) {
    // compacts when no iterator could be looking (the entries keep their order)
    if (!m->niters && m->len > m->size) {
        uint32_t j = 0;
        for (uint32_t i = 0; i < m->len; i++) {
            if (m->keys[i] == JSV_HOLE) continue;
            m->keys[j] = m->keys[i];
            if (m->vals) m->vals[j] = m->vals[i];
            j++;
        }
        m->len = j;
    }
    uint32_t cap = m->cap ? m->cap : 8;
    while (cap < need || cap < m->len + 1) cap *= 2;
    if (cap != m->cap) {
        jsv* k = (jsv*) js_buf_realloc(vm, m->keys, (uint64_t) cap * sizeof(jsv));
        if (!k) return false;
        m->keys = k;
        if (m->kind_map) {
            jsv* v = (jsv*) js_buf_realloc(vm, m->vals, (uint64_t) cap * sizeof(jsv));
            if (!v) return false;
            m->vals = v;
        }
        m->cap = cap;
    }
    uint32_t icap = 16;
    while (icap < cap * 2) icap *= 2;
    uint32_t* idx = (uint32_t*) js_buf_alloc(vm, (uint64_t) icap * 4);  // zeroed
    if (!idx) return false;
    js_buf_free(vm, m->index);
    m->index = idx;
    m->icap = icap;
    for (uint32_t i = 0; i < m->len; i++) {
        if (m->keys[i] == JSV_HOLE) continue;
        uint32_t s = hash_key(m->keys[i]) & (icap - 1);
        while (idx[s]) s = (s + 1) & (icap - 1);
        idx[s] = i + 1;
    }
    return true;
}

// adds or replaces; false: out of memory
static bool put(js_vm* vm, js_map* m, jsv key, jsv v) {
    if (jsv_is_num(key) && jsv_num(key) == 0) key = jsv_from_num(0);  // -0 becomes +0
    int64_t e = find(m, key);
    if (e >= 0) {
        if (m->vals) m->vals[e] = v;
        return true;
    }
    if (m->len + 1 > m->cap || (uint64_t) (m->len + 1) * 2 > m->icap) {
        if (!rebuild(vm, m, m->len + 1)) return false;
    }
    uint32_t i = m->len++;
    m->keys[i] = key;
    if (m->vals) m->vals[i] = v;
    m->size++;
    uint32_t s = hash_key(key) & (m->icap - 1);
    while (m->index[s]) s = (s + 1) & (m->icap - 1);
    m->index[s] = i + 1;
    return true;
}

static bool erase(js_vm* vm, js_map* m, jsv key) {
    int64_t e = find(m, key);
    if (e < 0) return false;
    m->keys[e] = JSV_HOLE;
    if (m->vals) m->vals[e] = JSV_UNDEF;
    m->size--;
    // the index keeps pointing at the hole (a tombstone) until the next rebuild; shrink after many
    if (!m->niters && m->size * 4 < m->len && m->len > 64) rebuild(vm, m, m->size);
    return true;
}

static void clear(js_map* m) {
    for (uint32_t i = 0; i < m->len; i++) {
        m->keys[i] = JSV_HOLE;
        if (m->vals) m->vals[i] = JSV_UNDEF;
    }
    for (uint32_t i = 0; i < m->icap; i++) m->index[i] = 0;
    m->len = 0;
    m->size = 0;
    m->clears++;
}

static jsv new_map(js_vm* vm, js_object* proto, uint32_t cls) {
    js_map* m = (js_map*) js_obj_new(vm, proto, cls, sizeof(js_map));
    if (!m) return JSV_UNDEF;
    m->kind_map = cls == JS_CLASS_MAP || cls == JS_CLASS_WEAKMAP;
    return mk_obj(m);
}

// CanBeHeldWeakly
static bool weak_key(jsv v) {
    if (jsv_is_obj(v)) return true;
    return jsv_is_sym(v) && ((js_symbol*) jsv_ptr(v))->h.aux != JS_SYM_REGISTERED;
}

// ---- iterators ----

static int new_iter(js_vm* vm, jsv mv, int proto, uint32_t kind, jsv* out) {
    js_map* m = (js_map*) OBJ(mv);
    js_for_in* it = (js_for_in*) js_obj_new(vm, vm->proto[proto], JS_CLASS_MAP_ITERATOR, sizeof(js_for_in));
    if (!it) return lib_oom(vm);
    it->obj = mv;
    it->keys = jsv_from_num(m->clears);
    it->pos = 0;
    it->pad = kind;
    it->visited = JSV_UNDEF;
    m->niters++;
    *out = mk_obj(it);
    return 0;
}

static int iter_next(js_vm* vm, jsv this_val, jsv* out) {
    if (!jsv_is_obj(this_val) || OBJ(this_val)->h.cls != JS_CLASS_MAP_ITERATOR)
        return lib_type_error(vm, "next called on a non-iterator");
    js_for_in* it = (js_for_in*) OBJ(this_val);
    jsv v = JSV_UNDEF;
    bool done = true;
    if (it->obj != JSV_UNDEF) {
        js_map* m = (js_map*) OBJ(it->obj);
        if (jsv_num(it->keys) != m->clears) {
            it->keys = jsv_from_num(m->clears);
            it->pos = 0;
        }
        while (it->pos < m->len && m->keys[it->pos] == JSV_HOLE) it->pos++;
        if (it->pos < m->len) {
            uint32_t i = it->pos++;
            done = false;
            if (it->pad == IT_KEYS || !m->vals) v = m->keys[i];
            if (it->pad == IT_VALUES && m->vals) v = m->vals[i];
            if (it->pad == IT_ENTRIES) {
                jsv pair[2] = {m->keys[i], m->vals ? m->vals[i] : m->keys[i]};
                v = lib_array_from_list(vm, pair, 2);
                if (v == JSV_UNDEF) return lib_oom(vm);
            }
        } else {
            m->niters--;
            it->obj = JSV_UNDEF;
        }
    }
    *out = js_iter_result(vm, v, done);
    return *out == JSV_UNDEF ? lib_oom(vm) : 0;
}

// ---- constructors ----

// AddEntriesFromIterable / the Set constructor's adder loop
static int fill(js_vm* vm, jsv target, jsv iterable, bool pairs) {
    jsv adder, iter, next, item, r;
    bool done;
    if (js_get(vm, target, lib_atom(vm, pairs ? "set" : "add"), target, &adder) < 0) return -1;
    if (!js_is_callable(adder)) return lib_type_error(vm, pairs ? "'set' is not a function" : "'add' is not a function");
    if (js_get_iterator(vm, iterable, &iter, &next) < 0) return -1;
    for (;;) {
        if (js_iter_step(vm, iter, next, &item, &done) < 0) return -1;
        if (done) return 0;
        int st;
        if (pairs) {
            jsv kv[2];
            if (!jsv_is_obj(item)) st = lib_type_error(vm, "Iterator value is not an entry object");
            else if ((st = lib_get_index(vm, item, 0, &kv[0])) == 0 && (st = lib_get_index(vm, item, 1, &kv[1])) == 0)
                st = js_call(vm, adder, target, 2, kv, &r);
        } else {
            st = js_call(vm, adder, target, 1, &item, &r);
        }
        if (st < 0) {
            if (!vm->interrupted) js_iter_close(vm, iter, true);
            return -1;
        }
    }
}

// ---- set methods (24.2.4): GetSetRecord and its uses ----

typedef struct {
    jsv obj, has, keys;
    double size;
} set_rec;

static int get_set_record(js_vm* vm, jsv o, set_rec* r) {
    if (!jsv_is_obj(o)) return lib_type_error(vm, "set-like argument is not an object");
    jsv raw;
    double n;
    if (js_get(vm, o, lib_atom(vm, "size"), o, &raw) < 0 || js_to_number(vm, raw, &n) < 0) return -1;
    if (n != n) return lib_type_error(vm, "set-like size is NaN");
    double i = js_trunc(n);
    if (i < 0) return js_throw_error(vm, JS_ERR_RANGE, "set-like size is negative");
    if (js_get(vm, o, lib_atom(vm, "has"), o, &r->has) < 0) return -1;
    if (!js_is_callable(r->has)) return lib_type_error(vm, "set-like has is not a function");
    if (js_get(vm, o, lib_atom(vm, "keys"), o, &r->keys) < 0) return -1;
    if (!js_is_callable(r->keys)) return lib_type_error(vm, "set-like keys is not a function");
    r->obj = o;
    r->size = i;
    return 0;
}

static int rec_has(js_vm* vm, set_rec* r, jsv k, bool* out) {
    jsv v;
    if (js_call(vm, r->has, r->obj, 1, &k, &v) < 0) return -1;
    *out = js_to_bool(v);
    return 0;
}

// GetIteratorFromMethod(obj, keys) with next read once
static int rec_iter(js_vm* vm, set_rec* r, jsv* iter, jsv* next) {
    if (js_call(vm, r->keys, r->obj, 0, 0, iter) < 0) return -1;
    if (!jsv_is_obj(*iter)) return lib_type_error(vm, "keys() result is not an object");
    return js_get(vm, *iter, JS_A(vm, JS_ATOM_NEXT), *iter, next);
}

static jsv copy_set(js_vm* vm, js_map* src) {
    jsv rv = new_map(vm, vm->proto[JS_PROTO_SET], JS_CLASS_SET);
    if (rv == JSV_UNDEF) return rv;
    for (uint32_t i = 0; i < src->len; i++)
        if (src->keys[i] != JSV_HOLE && !put(vm, (js_map*) OBJ(rv), src->keys[i], JSV_UNDEF)) return JSV_UNDEF;
    return rv;
}

static int set_method(js_vm* vm, uint32_t id, jsv this_val, jsv other, jsv* out) {
    js_map* m = as_map(this_val, JS_CLASS_SET);
    if (!m) return lib_type_error(vm, "Set method called on an incompatible receiver");
    set_rec r;
    if (get_set_record(vm, other, &r) < 0) return -1;
    jsv iter, next, k, res = JSV_UNDEF;
    bool done, b;
    switch (id) {
    case M_UNION: case M_SYM_DIFFERENCE: {
        if (rec_iter(vm, &r, &iter, &next) < 0) return -1;
        res = copy_set(vm, m);
        if (res == JSV_UNDEF) return lib_oom(vm);
        js_map* rm = (js_map*) OBJ(res);
        for (;;) {
            if (js_iter_step(vm, iter, next, &k, &done) < 0) return -1;
            if (done) break;
            if (jsv_is_num(k) && jsv_num(k) == 0) k = jsv_from_num(0);
            if (id == M_SYM_DIFFERENCE && find(m, k) >= 0) erase(vm, rm, k);
            else if (find(rm, k) < 0 && !put(vm, rm, k, JSV_UNDEF)) return lib_oom(vm);
        }
        break;
    }
    case M_INTERSECTION: case M_DIFFERENCE: {
        res = id == M_DIFFERENCE ? copy_set(vm, m) : new_map(vm, vm->proto[JS_PROTO_SET], JS_CLASS_SET);
        if (res == JSV_UNDEF) return lib_oom(vm);
        js_map* rm = (js_map*) OBJ(res);
        if (m->size <= r.size) {
            // this one's elements, checked against other.has (which may change this set)
            for (uint32_t i = 0; i < m->len; i++) {
                jsv e = m->keys[i];
                if (e == JSV_HOLE) continue;
                if (rec_has(vm, &r, e, &b) < 0) return -1;
                if (id == M_INTERSECTION && b && !put(vm, rm, e, JSV_UNDEF)) return lib_oom(vm);
                if (id == M_DIFFERENCE && b) erase(vm, rm, e);
            }
        } else {
            if (rec_iter(vm, &r, &iter, &next) < 0) return -1;
            for (;;) {
                if (js_iter_step(vm, iter, next, &k, &done) < 0) return -1;
                if (done) break;
                if (jsv_is_num(k) && jsv_num(k) == 0) k = jsv_from_num(0);
                if (find(m, k) < 0) continue;
                if (id == M_INTERSECTION && !put(vm, rm, k, JSV_UNDEF)) return lib_oom(vm);
                if (id == M_DIFFERENCE) erase(vm, rm, k);
            }
        }
        break;
    }
    case M_IS_SUBSET:
        res = JSV_FALSE;
        if (m->size > r.size) break;
        for (uint32_t i = 0; i < m->len; i++) {
            if (m->keys[i] == JSV_HOLE) continue;
            if (rec_has(vm, &r, m->keys[i], &b) < 0) return -1;
            if (!b) goto out;
        }
        res = JSV_TRUE;
        break;
    case M_IS_SUPERSET: case M_IS_DISJOINT: {
        res = JSV_FALSE;
        if (id == M_IS_SUPERSET && m->size < r.size) break;
        if (id == M_IS_DISJOINT && m->size <= r.size) {
            for (uint32_t i = 0; i < m->len; i++) {
                if (m->keys[i] == JSV_HOLE) continue;
                if (rec_has(vm, &r, m->keys[i], &b) < 0) return -1;
                if (b) goto out;
            }
            res = JSV_TRUE;
            break;
        }
        if (rec_iter(vm, &r, &iter, &next) < 0) return -1;
        for (;;) {
            if (js_iter_step(vm, iter, next, &k, &done) < 0) return -1;
            if (done) break;
            bool in = find(m, k) >= 0;
            if ((id == M_IS_SUPERSET && !in) || (id == M_IS_DISJOINT && in)) {
                if (js_iter_close(vm, iter, false) < 0) return -1;
                goto out;
            }
        }
        res = JSV_TRUE;
        break;
    }
    }
out:
    *out = res;
    return 0;
}

int js_lib_map_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    uint32_t id = f->id;
    switch (id) {
    case M_MAP: case M_SET: case M_WEAKMAP: case M_WEAKSET: {
        static const uint8_t cls[] = {JS_CLASS_MAP, JS_CLASS_SET, JS_CLASS_WEAKMAP, JS_CLASS_WEAKSET};
        static const uint8_t pr[] = {JS_PROTO_MAP, JS_PROTO_SET, JS_PROTO_WEAKMAP, JS_PROTO_WEAKSET};
        uint32_t k = id - M_MAP;
        if (new_target == JSV_UNDEF) return lib_type_error(vm, "Constructor requires 'new'");
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, pr[k], &proto) < 0) return -1;
        jsv m = new_map(vm, proto, cls[k]);
        if (m == JSV_UNDEF) return lib_oom(vm);
        *out = m;
        if (jsv_is_nullish(a0)) return 0;
        return fill(vm, m, a0, id == M_MAP || id == M_WEAKMAP);
    }
    case M_SPECIES: *out = this_val; return 0;
    case M_GROUP_BY: case M_OBJ_GROUP_BY: {
        // Map.groupBy / Object.groupBy(items, callback): groups collected in a Map (insertion order)
        if (!js_is_callable(a1)) return lib_type_error(vm, "callback is not a function");
        jsv res = new_map(vm, vm->proto[JS_PROTO_MAP], JS_CLASS_MAP), iter, next, v, key;
        bool done;
        if (res == JSV_UNDEF) return lib_oom(vm);
        if (jsv_is_nullish(a0)) return lib_type_error(vm, "groupBy items is null or undefined");
        if (js_get_iterator(vm, a0, &iter, &next) < 0) return -1;
        js_map* m = (js_map*) OBJ(res);
        for (double k = 0;; k++) {
            if (js_iter_step(vm, iter, next, &v, &done) < 0) return -1;
            if (done) break;
            jsv args[2] = {v, jsv_from_num(k)};
            if (js_call(vm, a1, JSV_UNDEF, 2, args, &key) < 0) {
                if (!vm->interrupted) js_iter_close(vm, iter, true);
                return -1;
            }
            if (id == M_OBJ_GROUP_BY && js_to_key(vm, key, &key) < 0) {
                if (!vm->interrupted) js_iter_close(vm, iter, true);
                return -1;
            }
            if (jsv_is_num(key) && jsv_num(key) == 0) key = jsv_from_num(0);
            int64_t e = find(m, key);
            jsv list;
            if (e >= 0) {
                list = m->vals[e];
            } else {
                list = js_array_new(vm, 0);
                if (list == JSV_UNDEF || !put(vm, m, key, list)) return lib_oom(vm);
            }
            if (!js_array_push(vm, OBJ(list), v)) return lib_oom(vm);
        }
        if (id == M_OBJ_GROUP_BY) {
            js_object* o = js_obj_new(vm, NULL, JS_CLASS_OBJECT, sizeof(js_object));
            if (!o) return lib_oom(vm);
            jsv ov = mk_obj(o);
            for (uint32_t i = 0; i < m->len; i++)
                if (m->keys[i] != JSV_HOLE && lib_create_data(vm, ov, m->keys[i], m->vals[i]) < 0) return -1;
            res = ov;
        }
        *out = res;
        return 0;
    }
    case M_ITER_NEXT: return iter_next(vm, this_val, out);
    }
    // prototype methods: magic is the class they work on
    js_map* m = as_map(this_val, f->magic);
    if (!m) return lib_type_error(vm, "method called on an incompatible receiver");
    bool weak = f->magic == JS_CLASS_WEAKMAP || f->magic == JS_CLASS_WEAKSET;
    switch (id) {
    case M_GET: {
        int64_t e = (weak && !weak_key(a0)) ? -1 : find(m, a0);
        *out = e >= 0 ? m->vals[e] : JSV_UNDEF;
        return 0;
    }
    case M_HAS:
        *out = jsv_bool((!weak || weak_key(a0)) && find(m, a0) >= 0);
        return 0;
    case M_GET_OR_INSERT: case M_GET_OR_INSERT_COMPUTED: {
        if (id == M_GET_OR_INSERT_COMPUTED && !js_is_callable(a1)) return lib_type_error(vm, "callback is not a function");
        if (weak && !weak_key(a0)) return lib_type_error(vm, "Invalid value used as weak collection key");
        jsv key = jsv_is_num(a0) && jsv_num(a0) == 0 ? jsv_from_num(0) : a0;
        int64_t e = find(m, key);
        if (e >= 0) {
            *out = m->vals[e];
            return 0;
        }
        jsv v = a1;
        if (id == M_GET_OR_INSERT_COMPUTED && js_call(vm, a1, JSV_UNDEF, 1, &key, &v) < 0) return -1;
        if (!put(vm, m, key, v)) return lib_oom(vm);  // the callback may have added it: replaced
        *out = v;
        return 0;
    }
    case M_SET_ENTRY: case M_ADD:
        if (weak && !weak_key(a0)) return lib_type_error(vm, "Invalid value used as weak collection key");
        if (!put(vm, m, a0, id == M_ADD ? JSV_UNDEF : a1)) return lib_oom(vm);
        *out = this_val;
        return 0;
    case M_DELETE:
        *out = jsv_bool((!weak || weak_key(a0)) && erase(vm, m, a0));
        return 0;
    case M_CLEAR: clear(m); return 0;
    case M_SIZE: *out = jsv_from_num(m->size); return 0;
    case M_FOR_EACH: {
        if (!js_is_callable(a0)) return lib_type_error(vm, "forEach callback is not a function");
        uint32_t epoch = m->clears;
        m->niters++;  // entries may be added and deleted meanwhile: no compaction
        for (uint32_t i = 0; i < m->len; i++) {
            if (m->clears != epoch) {
                epoch = m->clears;
                i = 0;
                if (!m->len) break;
            }
            if (m->keys[i] == JSV_HOLE) continue;
            jsv args[3] = {m->vals ? m->vals[i] : m->keys[i], m->keys[i], this_val}, r;
            if (js_call(vm, a0, a1, 3, args, &r) < 0) {
                m->niters--;
                return -1;
            }
        }
        m->niters--;
        return 0;
    }
    case M_KEYS: case M_VALUES: case M_ENTRIES:
        return new_iter(vm, this_val, f->magic == JS_CLASS_MAP ? JS_PROTO_MAP_ITERATOR : JS_PROTO_SET_ITERATOR,
                        id == M_KEYS ? IT_KEYS : id == M_VALUES ? IT_VALUES : IT_ENTRIES, out);
    default: return set_method(vm, id, this_val, a0, out);
    }
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

static jsv method(js_vm* vm, js_object* target, const char* name, uint32_t id, uint32_t len, uint32_t cls) {
    jsv f = lib_fn(vm, target, name, id, len);
    if (f != JSV_UNDEF) ((js_native*) OBJ(f))->magic = (uint16_t) cls;
    return f;
}

#define METHOD(target, name, id, len, cls) \
    if (method(vm, target, name, id, len, cls) == JSV_UNDEF) return false

static bool tag(js_vm* vm, js_object* o, const char* s) {
    return js_define_value(vm, o, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, s), JS_P_CONFIGURABLE);
}

bool js_lib_map_init(js_vm* vm) {
    uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
    static const char names[] = "Map\0Set\0WeakMap\0WeakSet";
    static const uint8_t pr[] = {JS_PROTO_MAP, JS_PROTO_SET, JS_PROTO_WEAKMAP, JS_PROTO_WEAKSET};
    static const uint8_t cls[] = {JS_CLASS_MAP, JS_CLASS_SET, JS_CLASS_WEAKMAP, JS_CLASS_WEAKSET};
    const char* n = names;
    for (int k = 0; k < 4; k++) {
        js_object* p = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
        if (!p) return false;
        vm->proto[pr[k]] = p;
        js_object* c = lib_ctor(vm, n, M_MAP + (uint32_t) k, 0, pr[k]);
        if (!c || !tag(vm, p, n)) return false;
        uint32_t cl = cls[k];
        bool map = k == 0 || k == 2;
        if (k < 2 && !lib_getter(vm, c, vm->sym[JS_SYM_SPECIES], "get [Symbol.species]", M_SPECIES)) return false;
        METHOD(p, "delete", M_DELETE, 1, cl);
        METHOD(p, "has", M_HAS, 1, cl);
        if (map) {
            METHOD(p, "get", M_GET, 1, cl);
            METHOD(p, "set", M_SET_ENTRY, 2, cl);
            METHOD(p, "getOrInsert", M_GET_OR_INSERT, 2, cl);
            METHOD(p, "getOrInsertComputed", M_GET_OR_INSERT_COMPUTED, 2, cl);
        } else {
            METHOD(p, "add", M_ADD, 1, cl);
        }
        if (k < 2) {
            METHOD(p, "clear", M_CLEAR, 0, cl);
            METHOD(p, "forEach", M_FOR_EACH, 1, cl);
            jsv sz = js_native_new(vm, M_SIZE, cl, "get size", 0);
            if (sz == JSV_UNDEF || !js_define_accessor(vm, p, lib_atom(vm, "size"), sz, JSV_UNDEF, JS_P_CONFIGURABLE)) return false;
            jsv entries = method(vm, p, "entries", M_ENTRIES, 0, cl);
            jsv values = method(vm, p, "values", M_VALUES, 0, cl);
            if (entries == JSV_UNDEF || values == JSV_UNDEF) return false;
            if (k == 0) {
                METHOD(p, "keys", M_KEYS, 0, cl);
                if (!js_define_value(vm, p, vm->sym[JS_SYM_ITERATOR], entries, wc)) return false;
            } else {
                // Set.prototype.keys and [Symbol.iterator] are the values function itself
                if (!js_define_value(vm, p, lib_atom(vm, "keys"), values, wc) ||
                    !js_define_value(vm, p, vm->sym[JS_SYM_ITERATOR], values, wc))
                    return false;
                METHOD(p, "union", M_UNION, 1, cl);
                METHOD(p, "intersection", M_INTERSECTION, 1, cl);
                METHOD(p, "difference", M_DIFFERENCE, 1, cl);
                METHOD(p, "symmetricDifference", M_SYM_DIFFERENCE, 1, cl);
                METHOD(p, "isSubsetOf", M_IS_SUBSET, 1, cl);
                METHOD(p, "isSupersetOf", M_IS_SUPERSET, 1, cl);
                METHOD(p, "isDisjointFrom", M_IS_DISJOINT, 1, cl);
            }
            if (k == 0) FN(c, "groupBy", M_GROUP_BY, 2);
        }
        while (*n) n++;
        n++;
    }
    FN(vm->ctor[JS_PROTO_OBJECT], "groupBy", M_OBJ_GROUP_BY, 2);
    // %MapIteratorPrototype%, %SetIteratorPrototype%
    for (int k = 0; k < 2; k++) {
        js_object* ip = js_obj_new(vm, vm->proto[JS_PROTO_ITERATOR], JS_CLASS_OBJECT, sizeof(js_object));
        if (!ip) return false;
        vm->proto[k ? JS_PROTO_SET_ITERATOR : JS_PROTO_MAP_ITERATOR] = ip;
        FN(ip, "next", M_ITER_NEXT, 0);
        if (!tag(vm, ip, k ? "Set Iterator" : "Map Iterator")) return false;
    }
    return true;
}
