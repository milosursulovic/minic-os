// Array: the constructor, Array.isArray/of/from, Array.prototype and the
// array iterators. The methods are the spec's generic algorithms over
// Get/Set/HasProperty (they work on any array-like), with
// ArraySpeciesCreate where the spec has it.

#include "js_lib.h"

enum {
    A_ARRAY = NF_ARRAY, A_IS_ARRAY, A_OF, A_FROM,
    A_AT, A_CONCAT, A_COPY_WITHIN, A_ENTRIES, A_EVERY, A_FILL, A_FILTER, A_FIND, A_FIND_INDEX, A_FIND_LAST,
    A_FIND_LAST_INDEX, A_FLAT, A_FLAT_MAP, A_FOR_EACH, A_INCLUDES, A_INDEX_OF, A_JOIN, A_KEYS, A_LAST_INDEX_OF,
    A_MAP, A_POP, A_PUSH, A_REDUCE, A_REDUCE_RIGHT, A_REVERSE, A_SHIFT, A_SLICE, A_SOME, A_SORT, A_SPLICE,
    A_TO_LOCALE_STRING, A_TO_STRING, A_UNSHIFT, A_VALUES, A_TO_REVERSED, A_TO_SORTED, A_TO_SPLICED, A_WITH,
    A_ITER_NEXT, A_SPECIES, A_FROM_ASYNC, A_FA_OK, A_FA_ERR,
};

static int range_error(js_vm* vm, const char* m) {
    return js_throw_error(vm, JS_ERR_RANGE, m);
}

// relative index argument clamped to [0, len]
static int rel_index(js_vm* vm, jsv v, double len, double def, double* out) {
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

static int set_length(js_vm* vm, jsv o, double len) {
    return js_set(vm, o, JS_A(vm, JS_ATOM_LENGTH), jsv_from_num(len), o, true) < 0 ? -1 : 0;
}

static int array_create(js_vm* vm, double len, jsv* out) {
    if (len > 4294967295.0) return range_error(vm, "Invalid array length");
    jsv a = js_array_new(vm, (uint32_t) len);
    if (a == JSV_UNDEF) return lib_oom(vm);
    *out = a;
    return 0;
}

static int species_create(js_vm* vm, jsv orig, double len, jsv* out) {
    if (!lib_is_array(orig)) return array_create(vm, len, out);
    jsv c;
    if (js_get(vm, orig, JS_A(vm, JS_ATOM_CONSTRUCTOR), orig, &c) < 0) return -1;
    if (js_is_constructor(c)) {
        // another realm's %Array% makes an array of this realm
        js_object* realm;
        if (js_function_realm(vm, c, &realm) < 0) return -1;
        if (realm != vm->realm && OBJ(c) == ((js_realm*) realm)->ctor[JS_PROTO_ARRAY]) c = JSV_UNDEF;
    }
    if (jsv_is_obj(c)) {
        if (js_get(vm, c, vm->sym[JS_SYM_SPECIES], c, &c) < 0) return -1;
        if (c == JSV_NULL) c = JSV_UNDEF;
    }
    if (c == JSV_UNDEF) return array_create(vm, len, out);
    if (!js_is_constructor(c)) return lib_type_error(vm, "species is not a constructor");
    jsv n = jsv_from_num(len);
    return js_construct(vm, c, 1, &n, c, out);
}

static int callback(js_vm* vm, jsv f) {
    if (!js_is_callable(f)) return lib_type_error(vm, "callback is not a function");
    return 0;
}

static int is_concat_spreadable(js_vm* vm, jsv o) {
    if (!jsv_is_obj(o)) return 0;
    jsv s;
    if (js_get(vm, o, vm->sym[JS_SYM_IS_CONCAT_SPREADABLE], o, &s) < 0) return -1;
    if (s != JSV_UNDEF) return js_to_bool(s);
    return js_is_array(vm, o);
}

// join the first len elements with sep (toLocaleString when locale)
static int join(js_vm* vm, jsv o, double len, jsv sep, bool locale, jsv* out) {
    if (sep == JSV_UNDEF) sep = js_str_from_ascii(vm, ",");
    if (sep == JSV_UNDEF) return lib_oom(vm);
    // collect pieces, then concatenate once
    jsv parts = js_array_new(vm, 0);
    if (parts == JSV_UNDEF) return lib_oom(vm);
    uint64_t total = 0;
    uint32_t seplen = ((js_string*) jsv_ptr(sep))->len;
    for (double i = 0; i < len; i++) {
        jsv v, s = JS_A(vm, JS_ATOM_EMPTY);
        if (lib_get_index(vm, o, i, &v) < 0) return -1;
        if (!jsv_is_nullish(v)) {
            if (locale) {
                jsv f;
                if (js_get(vm, v, lib_atom(vm, "toLocaleString"), v, &f) < 0) return -1;
                if (js_call(vm, f, v, 0, 0, &v) < 0) return -1;
            }
            if (js_to_string(vm, v, &s) < 0) return -1;
        }
        total += ((js_string*) jsv_ptr(s))->len + (i > 0 ? seplen : 0);
        if (total > (1u << 30)) return range_error(vm, "Invalid string length");
        if (!js_array_push(vm, OBJ(parts), s)) return lib_oom(vm);
    }
    js_string* r = js_str_new(vm, (uint32_t) total);
    if (!r) return lib_oom(vm);
    js_object* pa = OBJ(parts);
    js_string* sp = (js_string*) jsv_ptr(sep);
    uint32_t at = 0;
    for (uint32_t i = 0; i < pa->elen; i++) {
        if (i) for (uint32_t j = 0; j < seplen; j++) r->u[at++] = sp->u[j];
        js_string* s = (js_string*) jsv_ptr(pa->elems[i]);
        for (uint32_t j = 0; j < s->len; j++) r->u[at++] = s->u[j];
    }
    *out = JSV_MK(JSV_TAG_STR, (uintptr_t) r);
    return 0;
}

// SortCompare
static int sort_compare(js_vm* vm, jsv cmp, jsv x, jsv y, int* out) {
    if (x == JSV_UNDEF && y == JSV_UNDEF) {
        *out = 0;
        return 0;
    }
    if (x == JSV_UNDEF) {
        *out = 1;
        return 0;
    }
    if (y == JSV_UNDEF) {
        *out = -1;
        return 0;
    }
    if (cmp != JSV_UNDEF) {
        jsv args[2] = {x, y}, r;
        if (js_call(vm, cmp, JSV_UNDEF, 2, args, &r) < 0) return -1;
        double d;
        if (js_to_number(vm, r, &d) < 0) return -1;
        *out = d < 0 ? -1 : d > 0 ? 1 : 0;
        return 0;
    }
    jsv a, b;
    if (js_to_string(vm, x, &a) < 0 || js_to_string(vm, y, &b) < 0) return -1;
    *out = js_str_cmp(a, b);
    return 0;
}

// Stable merge sort of a dense array's elements (values may be moved by the comparator's side effects only through the array we own).
static int sort_values(js_vm* vm, jsv arr, jsv cmp) {
    js_object* a = OBJ(arr);
    uint32_t n = a->elen;
    if (n < 2) return 0;
    jsv tmpa = js_array_new(vm, 0);
    if (tmpa == JSV_UNDEF) return lib_oom(vm);
    for (uint32_t i = 0; i < n; i++)
        if (!js_array_push(vm, OBJ(tmpa), JSV_UNDEF)) return lib_oom(vm);
    for (uint32_t w = 1; w < n; w *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * w) {
            uint32_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            uint32_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                int c;
                if (sort_compare(vm, cmp, OBJ(arr)->elems[j], OBJ(arr)->elems[i], &c) < 0) return -1;
                OBJ(tmpa)->elems[k++] = c < 0 ? OBJ(arr)->elems[j++] : OBJ(arr)->elems[i++];
            }
            while (i < mid) OBJ(tmpa)->elems[k++] = OBJ(arr)->elems[i++];
            while (j < hi) OBJ(tmpa)->elems[k++] = OBJ(arr)->elems[j++];
        }
        for (uint32_t i = 0; i < n; i++) OBJ(arr)->elems[i] = OBJ(tmpa)->elems[i];
    }
    return 0;
}

// SortIndexedProperties: the values (holes skipped when skip_holes), sorted
static int sorted_values(js_vm* vm, jsv o, double len, jsv cmp, bool skip_holes, jsv* out) {
    jsv vals = js_array_new(vm, 0);
    if (vals == JSV_UNDEF) return lib_oom(vm);
    for (double i = 0; i < len; i++) {
        if (skip_holes) {
            int h = lib_has_index(vm, o, i);
            if (h < 0) return -1;
            if (!h) continue;
        }
        jsv v;
        if (lib_get_index(vm, o, i, &v) < 0) return -1;
        if (!js_array_push(vm, OBJ(vals), v)) return lib_oom(vm);
    }
    if (sort_values(vm, vals, cmp) < 0) return -1;
    *out = vals;
    return 0;
}

static int flatten(js_vm* vm, jsv target, jsv src, double srclen, double* start, double depth, jsv mapper, jsv this_arg) {
    for (double i = 0; i < srclen; i++) {
        int h = lib_has_index(vm, src, i);
        if (h < 0) return -1;
        if (!h) continue;
        jsv e;
        if (lib_get_index(vm, src, i, &e) < 0) return -1;
        if (mapper != JSV_UNDEF) {
            jsv args[3] = {e, jsv_from_num(i), src};
            if (js_call(vm, mapper, this_arg, 3, args, &e) < 0) return -1;
        }
        if (depth > 0 && lib_is_array(e)) {
            double l;
            if (lib_length(vm, e, &l) < 0) return -1;
            if (flatten(vm, target, e, l, start, depth - 1, JSV_UNDEF, JSV_UNDEF) < 0) return -1;
            continue;
        }
        if (*start >= 9007199254740991.0) return lib_type_error(vm, "array too long");
        jsv k;
        if (lib_index_key(vm, *start, &k) < 0 || lib_create_data(vm, target, k, e) < 0) return -1;
        *start += 1;
    }
    return 0;
}

static int make_iterator(js_vm* vm, jsv o, uint32_t kind, jsv* out) {
    js_for_in* it = (js_for_in*) js_obj_new(vm, vm->proto[JS_PROTO_ARRAY_ITERATOR], JS_CLASS_ARRAY_ITERATOR, sizeof(js_for_in));
    if (!it) return lib_oom(vm);
    it->obj = o;
    it->keys = it->visited = JSV_UNDEF;
    it->pad = kind;
    *out = mk_obj(it);
    return 0;
}

static int iter_result(js_vm* vm, jsv v, bool done, jsv* out) {
    jsv r = js_obj_plain(vm);
    if (r == JSV_UNDEF || !js_define_value(vm, OBJ(r), JS_A(vm, JS_ATOM_VALUE), v, JS_P_DEFAULT) ||
        !js_define_value(vm, OBJ(r), JS_A(vm, JS_ATOM_DONE), jsv_bool(done), JS_P_DEFAULT))
        return lib_oom(vm);
    *out = r;
    return 0;
}

// ---- Array.fromAsync: a native async function, resumed by promise reactions ----
// state: an internal array
enum { FA_A, FA_ITER, FA_NEXT, FA_MAPFN, FA_THIS, FA_PROMISE, FA_K, FA_ITEMS, FA_LEN, FA_PHASE, FA_ERROR, FA_SIZE };
enum { PH_NEXT, PH_MAP, PH_GET, PH_MAP_AL, PH_CLOSE };

static jsv fa_take(js_vm* vm) {
    jsv e = vm->exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    return e;
}

static jsv* fa_st(jsv state) {
    return OBJ(state)->elems;
}

static int fa_settle(js_vm* vm, jsv state, bool reject, jsv v) {
    return js_promise_settle(vm, fa_st(state)[FA_PROMISE], reject, v);
}

// the pending exception rejects the promise
static int fa_fail(js_vm* vm, jsv state) {
    if (vm->interrupted) return -1;
    return fa_settle(vm, state, true, fa_take(vm));
}

static int fa_await(js_vm* vm, jsv state, jsv v, int phase) {
    fa_st(state)[FA_PHASE] = jsv_from_num(phase);
    jsv ok = js_native_new(vm, A_FA_OK, 0, "", 1);
    if (ok == JSV_UNDEF) return lib_oom(vm);
    ((js_native*) OBJ(ok))->slots[0] = state;
    jsv err = js_native_new(vm, A_FA_ERR, 0, "", 1);
    if (err == JSV_UNDEF) return lib_oom(vm);
    ((js_native*) OBJ(err))->slots[0] = state;
    return js_promise_react(vm, v, ok, err);
}

// AsyncIteratorClose with a throw completion e: return() is called and awaited, then e rejects
static int fa_close(js_vm* vm, jsv state, jsv e) {
    if (vm->interrupted) return -1;
    jsv* st = fa_st(state);
    st[FA_ERROR] = e;
    jsv it = st[FA_ITER], m, r;
    if (js_get(vm, it, JS_A(vm, JS_ATOM_RETURN), it, &m) < 0 || jsv_is_nullish(m) || js_call(vm, m, it, 0, 0, &r) < 0 ||
        fa_await(vm, state, r, PH_CLOSE) < 0) {
        if (vm->interrupted) return -1;
        fa_take(vm);
        return fa_settle(vm, state, true, fa_st(state)[FA_ERROR]);
    }
    return 0;
}

static int fa_step(js_vm* vm, jsv state) {
    jsv* st = fa_st(state);
    double k = jsv_num(st[FA_K]);
    if (st[FA_ITER] != JSV_UNDEF) {
        jsv r;
        if (k >= 9007199254740991.0) {
            lib_type_error(vm, "Array.fromAsync: too many elements");
            return fa_close(vm, state, fa_take(vm));
        }
        if (js_call(vm, st[FA_NEXT], st[FA_ITER], 0, 0, &r) < 0 || fa_await(vm, state, r, PH_NEXT) < 0)
            return fa_fail(vm, state);
        return 0;
    }
    if (k >= jsv_num(st[FA_LEN])) {
        if (set_length(vm, st[FA_A], k) < 0) return fa_fail(vm, state);
        return fa_settle(vm, state, false, fa_st(state)[FA_A]);
    }
    jsv v;
    if (lib_get_index(vm, st[FA_ITEMS], k, &v) < 0 || fa_await(vm, state, v, PH_GET) < 0) return fa_fail(vm, state);
    return 0;
}

// CreateDataPropertyOrThrow(A, k, v), k++, next step
static int fa_define(js_vm* vm, jsv state, jsv v) {
    jsv* st = fa_st(state);
    double k = jsv_num(st[FA_K]);
    jsv key;
    if (lib_index_key(vm, k, &key) < 0 || lib_create_data(vm, st[FA_A], key, v) < 0)
        return st[FA_ITER] != JSV_UNDEF ? fa_close(vm, state, fa_take(vm)) : fa_fail(vm, state);
    fa_st(state)[FA_K] = jsv_from_num(k + 1);
    return fa_step(vm, state);
}

static int fa_resume(js_vm* vm, jsv state, bool ok, jsv v) {
    jsv* st = fa_st(state);
    int phase = (int) jsv_num(st[FA_PHASE]);
    if (phase == PH_CLOSE) return fa_settle(vm, state, true, st[FA_ERROR]);
    if (!ok) {
        if (phase == PH_MAP) return fa_close(vm, state, v);
        return fa_settle(vm, state, true, v);
    }
    if (phase == PH_MAP || phase == PH_MAP_AL) return fa_define(vm, state, v);
    jsv value = v;
    if (phase == PH_NEXT) {
        jsv done;
        if (!jsv_is_obj(v)) {
            lib_type_error(vm, "iterator result is not an object");
            return fa_fail(vm, state);
        }
        if (js_get(vm, v, JS_A(vm, JS_ATOM_DONE), v, &done) < 0) return fa_fail(vm, state);
        if (js_to_bool(done)) {
            st = fa_st(state);
            if (set_length(vm, st[FA_A], jsv_num(st[FA_K])) < 0) return fa_fail(vm, state);
            return fa_settle(vm, state, false, fa_st(state)[FA_A]);
        }
        if (js_get(vm, v, JS_A(vm, JS_ATOM_VALUE), v, &value) < 0) return fa_fail(vm, state);
    }
    st = fa_st(state);
    if (st[FA_MAPFN] == JSV_UNDEF) return fa_define(vm, state, value);
    jsv args[2] = {value, st[FA_K]}, mapped;
    if (js_call(vm, st[FA_MAPFN], st[FA_THIS], 2, args, &mapped) < 0 ||
        fa_await(vm, state, mapped, phase == PH_NEXT ? PH_MAP : PH_MAP_AL) < 0)
        return phase == PH_NEXT ? fa_close(vm, state, fa_take(vm)) : fa_fail(vm, state);
    return 0;
}

static int from_async(js_vm* vm, jsv c, jsv items, jsv mapfn, jsv this_arg, jsv p) {
    if (mapfn != JSV_UNDEF && !js_is_callable(mapfn)) return lib_type_error(vm, "Array.fromAsync: mapper is not a function");
    jsv m, it = JSV_UNDEF, next = JSV_UNDEF, a, al = JSV_UNDEF;
    double len = 0;
    if (jsv_is_nullish(items)) return lib_type_error(vm, "Array.fromAsync: items is null or undefined");
    if (js_get(vm, items, vm->sym[JS_SYM_ASYNC_ITERATOR], items, &m) < 0) return -1;
    bool sync = jsv_is_nullish(m);
    if (sync && js_get(vm, items, vm->sym[JS_SYM_ITERATOR], items, &m) < 0) return -1;
    if (!jsv_is_nullish(m)) {
        if (!js_is_callable(m)) return lib_type_error(vm, "iterator method is not a function");
        if (js_call(vm, m, items, 0, 0, &it) < 0) return -1;
        if (!jsv_is_obj(it)) return lib_type_error(vm, "iterator is not an object");
        if (js_get(vm, it, JS_A(vm, JS_ATOM_NEXT), it, &next) < 0) return -1;
        if (sync && js_async_from_sync(vm, it, next, &it, &next) < 0) return -1;
        if (js_is_constructor(c)) {
            if (js_construct(vm, c, 0, 0, c, &a) < 0) return -1;
        } else if (array_create(vm, 0, &a) < 0) {
            return -1;
        }
    } else {
        if (js_to_object(vm, items, &al) < 0 || lib_length(vm, al, &len) < 0) return -1;
        if (js_is_constructor(c)) {
            jsv nv = jsv_from_num(len);
            if (js_construct(vm, c, 1, &nv, c, &a) < 0) return -1;
        } else if (array_create(vm, len, &a) < 0) {
            return -1;
        }
    }
    jsv state = js_array_new(vm, 0);
    if (state == JSV_UNDEF) return lib_oom(vm);
    jsv init[FA_SIZE] = {a, it, next, mapfn, this_arg, p, jsv_from_num(0), al, jsv_from_num(len), jsv_from_num(0),
                         JSV_UNDEF};
    for (int i = 0; i < FA_SIZE; i++)
        if (!js_array_push(vm, OBJ(state), init[i])) return lib_oom(vm);
    return fa_step(vm, state);
}

int js_lib_array_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    jsv o = this_val;
    double len = 0;
    uint32_t id = f->id;
    // the prototype methods start with ToObject(this) and the length
    if ((id == A_SORT || id == A_TO_SORTED) && a0 != JSV_UNDEF && !js_is_callable(a0))  // before ToObject(this)
        return lib_type_error(vm, "The comparison function must be either a function or undefined");
    if (id >= A_AT && id <= A_WITH && id != A_ENTRIES && id != A_KEYS && id != A_VALUES && id != A_TO_STRING) {
        if (js_to_object(vm, this_val, &o) < 0 || lib_length(vm, o, &len) < 0) return -1;
    }
    switch (id) {
    case A_ARRAY: {
        js_object* p;
        if (js_get_prototype_from_ctor(vm, new_target == JSV_UNDEF ? mk_obj(f) : new_target, JS_PROTO_ARRAY, &p) < 0)
            return -1;
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) return lib_oom(vm);
        OBJ(a)->proto = p;
        if (argc == 1 && jsv_is_num(a0)) {
            double d = jsv_num(a0);
            if (d < 0 || d > 4294967295.0 || (double) (uint32_t) d != d) return range_error(vm, "Invalid array length");
            OBJ(a)->length = (uint32_t) d;
        } else {
            for (uint32_t i = 0; i < argc; i++)
                if (!js_array_push(vm, OBJ(a), argv[i])) return lib_oom(vm);
        }
        *out = a;
        return 0;
    }
    case A_IS_ARRAY: {
        int r = js_is_array(vm, a0);
        if (r < 0) return -1;
        *out = jsv_bool(r);
        return 0;
    }
    case A_OF: {
        jsv a;
        if (js_is_constructor(this_val)) {
            jsv n = jsv_from_num(argc);
            if (js_construct(vm, this_val, 1, &n, this_val, &a) < 0) return -1;
        } else if (array_create(vm, argc, &a) < 0) {
            return -1;
        }
        for (uint32_t i = 0; i < argc; i++)
            if (lib_create_data(vm, a, jsv_from_num(i), argv[i]) < 0) return -1;
        if (set_length(vm, a, argc) < 0) return -1;
        *out = a;
        return 0;
    }
    case A_FROM_ASYNC: {
        jsv p = js_promise_new(vm);
        if (p == JSV_UNDEF) return lib_oom(vm);
        *out = p;
        if (from_async(vm, this_val, a0, a1, ARG(2), p) < 0) {
            if (vm->interrupted) return -1;
            return js_promise_settle(vm, p, true, fa_take(vm));
        }
        return 0;
    }
    case A_FA_OK: case A_FA_ERR: return fa_resume(vm, f->slots[0], id == A_FA_OK, a0);
    case A_FROM: {
        jsv mapfn = a1, this_arg = ARG(2);
        if (mapfn != JSV_UNDEF && callback(vm, mapfn) < 0) return -1;
        jsv items = a0, usingit;
        if (jsv_is_nullish(items)) return lib_type_error(vm, "Array.from: items is null or undefined");
        if (js_get(vm, items, vm->sym[JS_SYM_ITERATOR], items, &usingit) < 0) return -1;
        jsv a;
        if (!jsv_is_nullish(usingit)) {
            if (!js_is_callable(usingit)) return lib_type_error(vm, "Symbol.iterator is not a function");
            if (js_is_constructor(this_val)) {
                if (js_construct(vm, this_val, 0, 0, this_val, &a) < 0) return -1;
            } else if (array_create(vm, 0, &a) < 0) {
                return -1;
            }
            jsv it, next;
            if (js_call(vm, usingit, items, 0, 0, &it) < 0) return -1;
            if (!jsv_is_obj(it)) return lib_type_error(vm, "iterator is not an object");
            if (js_get(vm, it, JS_A(vm, JS_ATOM_NEXT), it, &next) < 0) return -1;
            for (double k = 0;; k++) {
                jsv r, done, v;
                if (js_call(vm, next, it, 0, 0, &r) < 0) return -1;
                if (!jsv_is_obj(r)) return lib_type_error(vm, "iterator result is not an object");
                if (js_get(vm, r, JS_A(vm, JS_ATOM_DONE), r, &done) < 0) return -1;
                if (js_to_bool(done)) {
                    if (set_length(vm, a, k) < 0) return -1;
                    *out = a;
                    return 0;
                }
                if (js_get(vm, r, JS_A(vm, JS_ATOM_VALUE), r, &v) < 0) return -1;
                int fail = 0;
                if (mapfn != JSV_UNDEF) {
                    jsv args[2] = {v, jsv_from_num(k)};
                    fail = js_call(vm, mapfn, this_arg, 2, args, &v);
                }
                jsv key;
                if (!fail) fail = lib_index_key(vm, k, &key);
                if (!fail) fail = lib_create_data(vm, a, key, v);
                if (fail < 0) {
                    // IteratorClose, keeping the original exception
                    jsv exc = vm->exc, ret;
                    vm->has_exc = false;
                    if (js_get(vm, it, lib_atom(vm, "return"), it, &ret) == 0 && js_is_callable(ret)) {
                        jsv ignored;
                        js_call(vm, ret, it, 0, 0, &ignored);
                    }
                    return js_throw(vm, exc);
                }
            }
        }
        jsv al;
        if (js_to_object(vm, items, &al) < 0) return -1;
        double n;
        if (lib_length(vm, al, &n) < 0) return -1;
        if (js_is_constructor(this_val)) {
            jsv nv = jsv_from_num(n);
            if (js_construct(vm, this_val, 1, &nv, this_val, &a) < 0) return -1;
        } else if (array_create(vm, n, &a) < 0) {
            return -1;
        }
        for (double k = 0; k < n; k++) {
            jsv v, key;
            if (lib_get_index(vm, al, k, &v) < 0) return -1;
            if (mapfn != JSV_UNDEF) {
                jsv args[2] = {v, jsv_from_num(k)};
                if (js_call(vm, mapfn, this_arg, 2, args, &v) < 0) return -1;
            }
            if (lib_index_key(vm, k, &key) < 0 || lib_create_data(vm, a, key, v) < 0) return -1;
        }
        if (set_length(vm, a, n) < 0) return -1;
        *out = a;
        return 0;
    }
    case A_SPECIES: *out = this_val; return 0;
    // ---- prototype ----
    case A_AT: {
        double k;
        if (js_to_integer(vm, a0, &k) < 0) return -1;
        if (k < 0) k += len;
        if (k < 0 || k >= len) return 0;
        return lib_get_index(vm, o, k, out);
    }
    case A_CONCAT: {
        jsv a;
        if (species_create(vm, o, 0, &a) < 0) return -1;
        double n = 0;
        for (uint32_t i = 0; i <= argc; i++) {
            jsv e = i == 0 ? o : argv[i - 1];
            int sp = is_concat_spreadable(vm, e);
            if (sp < 0) return -1;
            if (sp) {
                double l;
                if (lib_length(vm, e, &l) < 0) return -1;
                if (n + l > 9007199254740991.0) return lib_type_error(vm, "array too long");
                for (double k = 0; k < l; k++, n++) {
                    int h = lib_has_index(vm, e, k);
                    if (h < 0) return -1;
                    if (!h) continue;
                    jsv v, key;
                    if (lib_get_index(vm, e, k, &v) < 0 || lib_index_key(vm, n, &key) < 0 || lib_create_data(vm, a, key, v) < 0)
                        return -1;
                }
            } else {
                if (n >= 9007199254740991.0) return lib_type_error(vm, "array too long");
                jsv key;
                if (lib_index_key(vm, n, &key) < 0 || lib_create_data(vm, a, key, e) < 0) return -1;
                n++;
            }
        }
        if (set_length(vm, a, n) < 0) return -1;
        *out = a;
        return 0;
    }
    case A_COPY_WITHIN: {
        double to, from, fin;
        if (rel_index(vm, a0, len, 0, &to) < 0 || rel_index(vm, a1, len, 0, &from) < 0 ||
            rel_index(vm, ARG(2), len, len, &fin) < 0)
            return -1;
        double count = fin - from < len - to ? fin - from : len - to;
        double dir = 1;
        if (from < to && to < from + count) {
            dir = -1;
            from += count - 1;
            to += count - 1;
        }
        for (; count > 0; count--, from += dir, to += dir) {
            int h = lib_has_index(vm, o, from);
            if (h < 0) return -1;
            if (h) {
                jsv v;
                if (lib_get_index(vm, o, from, &v) < 0 || lib_set_index(vm, o, to, v) < 0) return -1;
            } else if (lib_delete_index(vm, o, to) < 0) {
                return -1;
            }
        }
        *out = o;
        return 0;
    }
    case A_ENTRIES: case A_KEYS: case A_VALUES:
        if (js_to_object(vm, this_val, &o) < 0) return -1;
        return make_iterator(vm, o, id == A_KEYS ? 0 : id == A_VALUES ? 1 : 2, out);
    case A_EVERY: case A_SOME: case A_FOR_EACH: case A_MAP: case A_FILTER: {
        if (callback(vm, a0) < 0) return -1;
        jsv res = JSV_UNDEF;
        if (id == A_MAP && species_create(vm, o, len, &res) < 0) return -1;
        if (id == A_FILTER && species_create(vm, o, 0, &res) < 0) return -1;
        double to = 0;
        for (double k = 0; k < len; k++) {
            int h = lib_has_index(vm, o, k);
            if (h < 0) return -1;
            if (!h) continue;
            jsv v, r;
            if (lib_get_index(vm, o, k, &v) < 0) return -1;
            jsv args[3] = {v, jsv_from_num(k), o};
            if (js_call(vm, a0, a1, 3, args, &r) < 0) return -1;
            bool b = js_to_bool(r);
            if (id == A_EVERY && !b) {
                *out = JSV_FALSE;
                return 0;
            }
            if (id == A_SOME && b) {
                *out = JSV_TRUE;
                return 0;
            }
            jsv key;
            if (id == A_MAP && (lib_index_key(vm, k, &key) < 0 || lib_create_data(vm, res, key, r) < 0)) return -1;
            if (id == A_FILTER && b) {
                if (lib_index_key(vm, to, &key) < 0 || lib_create_data(vm, res, key, v) < 0) return -1;
                to++;
            }
        }
        *out = id == A_EVERY ? JSV_TRUE : id == A_SOME ? JSV_FALSE : res;
        return 0;
    }
    case A_FILL: {
        double k, fin;
        if (rel_index(vm, a1, len, 0, &k) < 0 || rel_index(vm, ARG(2), len, len, &fin) < 0) return -1;
        for (; k < fin; k++)
            if (lib_set_index(vm, o, k, a0) < 0) return -1;
        *out = o;
        return 0;
    }
    case A_FIND: case A_FIND_INDEX: case A_FIND_LAST: case A_FIND_LAST_INDEX: {
        if (callback(vm, a0) < 0) return -1;
        bool last = id == A_FIND_LAST || id == A_FIND_LAST_INDEX;
        bool index = id == A_FIND_INDEX || id == A_FIND_LAST_INDEX;
        for (double i = 0; i < len; i++) {
            double k = last ? len - 1 - i : i;
            jsv v, r;
            if (lib_get_index(vm, o, k, &v) < 0) return -1;
            jsv args[3] = {v, jsv_from_num(k), o};
            if (js_call(vm, a0, a1, 3, args, &r) < 0) return -1;
            if (js_to_bool(r)) {
                *out = index ? jsv_from_num(k) : v;
                return 0;
            }
        }
        *out = index ? jsv_from_num(-1) : JSV_UNDEF;
        return 0;
    }
    case A_FLAT: case A_FLAT_MAP: {
        double depth = 1;
        jsv mapper = JSV_UNDEF;
        if (id == A_FLAT) {
            if (a0 != JSV_UNDEF) {
                if (js_to_integer(vm, a0, &depth) < 0) return -1;
                if (depth < 0) depth = 0;
            }
        } else {
            if (callback(vm, a0) < 0) return -1;
            mapper = a0;
        }
        jsv a;
        if (species_create(vm, o, 0, &a) < 0) return -1;
        double n = 0;
        if (flatten(vm, a, o, len, &n, depth, mapper, a1) < 0) return -1;
        *out = a;
        return 0;
    }
    case A_INCLUDES: case A_INDEX_OF: case A_LAST_INDEX_OF: {
        bool last = id == A_LAST_INDEX_OF;
        *out = id == A_INCLUDES ? JSV_FALSE : jsv_from_num(-1);
        if (len == 0) return 0;
        double k;
        if (last) {
            k = len - 1;
            if (argc > 1) {
                double n;
                if (js_to_integer(vm, a1, &n) < 0) return -1;
                k = n >= 0 ? (n < len - 1 ? n : len - 1) : len + n;
            }
            for (; k >= 0; k--) {
                int h = lib_has_index(vm, o, k);
                if (h < 0) return -1;
                if (!h) continue;
                jsv v;
                if (lib_get_index(vm, o, k, &v) < 0) return -1;
                if (js_strict_eq(v, a0)) {
                    *out = jsv_from_num(k);
                    return 0;
                }
            }
            return 0;
        }
        double n;
        if (js_to_integer(vm, a1, &n) < 0) return -1;
        if (n >= len) return 0;
        k = n >= 0 ? n : (len + n < 0 ? 0 : len + n);
        for (; k < len; k++) {
            if (id == A_INDEX_OF) {
                int h = lib_has_index(vm, o, k);
                if (h < 0) return -1;
                if (!h) continue;
            }
            jsv v;
            if (lib_get_index(vm, o, k, &v) < 0) return -1;
            if (id == A_INCLUDES ? js_same_value_zero(v, a0) : js_strict_eq(v, a0)) {
                *out = id == A_INCLUDES ? JSV_TRUE : jsv_from_num(k);
                return 0;
            }
        }
        return 0;
    }
    case A_JOIN: {
        jsv sep = JSV_UNDEF;
        if (a0 != JSV_UNDEF && js_to_string(vm, a0, &sep) < 0) return -1;
        return join(vm, o, len, sep, false, out);
    }
    case A_TO_LOCALE_STRING: return join(vm, o, len, JSV_UNDEF, true, out);
    case A_TO_STRING: {
        jsv fn;
        if (js_to_object(vm, this_val, &o) < 0 || js_get(vm, o, JS_A(vm, JS_ATOM_JOIN), o, &fn) < 0) return -1;
        if (js_is_callable(fn)) return js_call(vm, fn, o, 0, 0, out);
        return lib_obj_to_string(vm, o, out);  // %Object.prototype.toString%, whatever is installed
    }
    case A_POP: {
        if (len == 0) {
            if (set_length(vm, o, 0) < 0) return -1;
            return 0;
        }
        if (lib_get_index(vm, o, len - 1, out) < 0 || lib_delete_index(vm, o, len - 1) < 0) return -1;
        return set_length(vm, o, len - 1);
    }
    case A_PUSH: {
        if (len + argc > 9007199254740991.0) return lib_type_error(vm, "array too long");
        if (jsv_is_obj(o) && OBJ(o)->h.cls == JS_CLASS_ARRAY && !(OBJ(o)->h.aux & (JS_O_SPARSE | JS_O_LENGTH_RO)) && OBJ(o)->elen == len &&
            (OBJ(o)->h.aux & JS_O_EXTENSIBLE) && len + argc < 4294967295.0) {
            bool fast = true;
            for (js_object* p = OBJ(o)->proto; p && fast; p = p->proto)
                if (p->elen || (p->h.aux & JS_O_SPARSE)) fast = false;
            if (fast) {
                for (uint32_t i = 0; i < argc; i++)
                    if (!js_array_push(vm, OBJ(o), argv[i])) return lib_oom(vm);
                *out = jsv_from_num(OBJ(o)->length);
                return 0;
            }
        }
        for (uint32_t i = 0; i < argc; i++)
            if (lib_set_index(vm, o, len + i, argv[i]) < 0) return -1;
        if (set_length(vm, o, len + argc) < 0) return -1;
        *out = jsv_from_num(len + argc);
        return 0;
    }
    case A_REDUCE: case A_REDUCE_RIGHT: {
        if (callback(vm, a0) < 0) return -1;
        bool right = id == A_REDUCE_RIGHT;
        double i = 0;
        jsv acc = JSV_UNDEF;
        bool have = argc > 1;
        if (have) acc = a1;
        for (; !have && i < len; i++) {
            double k = right ? len - 1 - i : i;
            int h = lib_has_index(vm, o, k);
            if (h < 0) return -1;
            if (h) {
                if (lib_get_index(vm, o, k, &acc) < 0) return -1;
                have = true;
            }
        }
        if (!have) return lib_type_error(vm, "Reduce of empty array with no initial value");
        for (; i < len; i++) {
            double k = right ? len - 1 - i : i;
            int h = lib_has_index(vm, o, k);
            if (h < 0) return -1;
            if (!h) continue;
            jsv v;
            if (lib_get_index(vm, o, k, &v) < 0) return -1;
            jsv args[4] = {acc, v, jsv_from_num(k), o};
            if (js_call(vm, a0, JSV_UNDEF, 4, args, &acc) < 0) return -1;
        }
        *out = acc;
        return 0;
    }
    case A_REVERSE: {
        double mid = js_floor(len / 2);
        for (double lo = 0; lo < mid; lo++) {
            double hi = len - 1 - lo;
            int hl = lib_has_index(vm, o, lo);
            if (hl < 0) return -1;
            jsv lv = JSV_UNDEF, hv = JSV_UNDEF;
            if (hl && lib_get_index(vm, o, lo, &lv) < 0) return -1;
            int hh = lib_has_index(vm, o, hi);
            if (hh < 0) return -1;
            if (hh && lib_get_index(vm, o, hi, &hv) < 0) return -1;
            if (hh) {
                if (lib_set_index(vm, o, lo, hv) < 0) return -1;
            } else if (hl && lib_delete_index(vm, o, lo) < 0) {
                return -1;
            }
            if (hl) {
                if (lib_set_index(vm, o, hi, lv) < 0) return -1;
            } else if (hh && lib_delete_index(vm, o, hi) < 0) {
                return -1;
            }
        }
        *out = o;
        return 0;
    }
    case A_SHIFT: {
        if (len == 0) return set_length(vm, o, 0);
        if (lib_get_index(vm, o, 0, out) < 0) return -1;
        for (double k = 1; k < len; k++) {
            int h = lib_has_index(vm, o, k);
            if (h < 0) return -1;
            if (h) {
                jsv v;
                if (lib_get_index(vm, o, k, &v) < 0 || lib_set_index(vm, o, k - 1, v) < 0) return -1;
            } else if (lib_delete_index(vm, o, k - 1) < 0) {
                return -1;
            }
        }
        if (lib_delete_index(vm, o, len - 1) < 0) return -1;
        return set_length(vm, o, len - 1);
    }
    case A_UNSHIFT: {
        if (argc) {
            if (len + argc > 9007199254740991.0) return lib_type_error(vm, "array too long");
            for (double k = len; k > 0; k--) {
                int h = lib_has_index(vm, o, k - 1);
                if (h < 0) return -1;
                if (h) {
                    jsv v;
                    if (lib_get_index(vm, o, k - 1, &v) < 0 || lib_set_index(vm, o, k + argc - 1, v) < 0) return -1;
                } else if (lib_delete_index(vm, o, k + argc - 1) < 0) {
                    return -1;
                }
            }
            for (uint32_t j = 0; j < argc; j++)
                if (lib_set_index(vm, o, j, argv[j]) < 0) return -1;
        }
        if (set_length(vm, o, len + argc) < 0) return -1;
        *out = jsv_from_num(len + argc);
        return 0;
    }
    case A_SLICE: {
        double k, fin;
        if (rel_index(vm, a0, len, 0, &k) < 0 || rel_index(vm, a1, len, len, &fin) < 0) return -1;
        double count = fin > k ? fin - k : 0;
        jsv a;
        if (species_create(vm, o, count, &a) < 0) return -1;
        double n = 0;
        for (; k < fin; k++, n++) {
            int h = lib_has_index(vm, o, k);
            if (h < 0) return -1;
            if (!h) continue;
            jsv v, key;
            if (lib_get_index(vm, o, k, &v) < 0 || lib_index_key(vm, n, &key) < 0 || lib_create_data(vm, a, key, v) < 0)
                return -1;
        }
        if (set_length(vm, a, n) < 0) return -1;
        *out = a;
        return 0;
    }
    case A_SORT: case A_TO_SORTED: {
        if (a0 != JSV_UNDEF && !js_is_callable(a0)) return lib_type_error(vm, "The comparison function must be either a function or undefined");
        if (id == A_TO_SORTED) {
            if (len > 4294967295.0) return js_throw_error(vm, JS_ERR_RANGE, "Invalid array length");
            jsv vals, a = JSV_UNDEF;
            if (sorted_values(vm, o, len, a0, false, &vals) < 0) return -1;
            if (array_create(vm, len, &a) < 0) return -1;
            for (uint32_t i = 0; i < OBJ(vals)->elen; i++)
                if (lib_create_data(vm, a, jsv_from_num(i), OBJ(vals)->elems[i]) < 0) return -1;
            *out = a;
            return 0;
        }
        jsv vals;
        if (sorted_values(vm, o, len, a0, true, &vals) < 0) return -1;
        uint32_t n = OBJ(vals)->elen;
        for (uint32_t i = 0; i < n; i++)
            if (lib_set_index(vm, o, i, OBJ(vals)->elems[i]) < 0) return -1;
        for (double k = n; k < len; k++)  // the holes: DeletePropertyOrThrow, no HasProperty first
            if (lib_delete_index(vm, o, k) < 0) return -1;
        *out = o;
        return 0;
    }
    case A_SPLICE: case A_TO_SPLICED: {
        double start, del;
        if (rel_index(vm, a0, len, 0, &start) < 0) return -1;
        uint32_t nins = argc > 2 ? argc - 2 : 0;
        if (argc == 0) del = 0;
        else if (argc == 1) del = len - start;
        else {
            if (js_to_integer(vm, a1, &del) < 0) return -1;
            if (del < 0) del = 0;
            if (del > len - start) del = len - start;
        }
        double newlen = len + nins - del;
        if (newlen > 9007199254740991.0) return lib_type_error(vm, "array too long");
        if (id == A_TO_SPLICED) {
            jsv a = JSV_UNDEF;
            if (array_create(vm, newlen, &a) < 0) return -1;
            double i = 0, r = start + del;
            for (; i < start; i++) {
                jsv v;
                if (lib_get_index(vm, o, i, &v) < 0 || lib_create_data(vm, a, jsv_from_num(i), v) < 0) return -1;
            }
            for (uint32_t j = 0; j < nins; j++, i++)
                if (lib_create_data(vm, a, jsv_from_num(i), argv[j + 2]) < 0) return -1;
            for (; i < newlen; i++, r++) {
                jsv v;
                if (lib_get_index(vm, o, r, &v) < 0 || lib_create_data(vm, a, jsv_from_num(i), v) < 0) return -1;
            }
            *out = a;
            return 0;
        }
        jsv removed;
        if (species_create(vm, o, del, &removed) < 0) return -1;
        for (double k = 0; k < del; k++) {
            int h = lib_has_index(vm, o, start + k);
            if (h < 0) return -1;
            if (!h) continue;
            jsv v, key;
            if (lib_get_index(vm, o, start + k, &v) < 0 || lib_index_key(vm, k, &key) < 0 ||
                lib_create_data(vm, removed, key, v) < 0)
                return -1;
        }
        if (set_length(vm, removed, del) < 0) return -1;
        if (nins < del) {
            for (double k = start; k < len - del; k++) {
                int h = lib_has_index(vm, o, k + del);
                if (h < 0) return -1;
                if (h) {
                    jsv v;
                    if (lib_get_index(vm, o, k + del, &v) < 0 || lib_set_index(vm, o, k + nins, v) < 0) return -1;
                } else if (lib_delete_index(vm, o, k + nins) < 0) {
                    return -1;
                }
            }
            for (double k = len; k > newlen; k--)
                if (lib_delete_index(vm, o, k - 1) < 0) return -1;
        } else if (nins > del) {
            for (double k = len - del; k > start; k--) {
                int h = lib_has_index(vm, o, k + del - 1);
                if (h < 0) return -1;
                if (h) {
                    jsv v;
                    if (lib_get_index(vm, o, k + del - 1, &v) < 0 || lib_set_index(vm, o, k + nins - 1, v) < 0) return -1;
                } else if (lib_delete_index(vm, o, k + nins - 1) < 0) {
                    return -1;
                }
            }
        }
        for (uint32_t j = 0; j < nins; j++)
            if (lib_set_index(vm, o, start + j, argv[j + 2]) < 0) return -1;
        if (set_length(vm, o, newlen) < 0) return -1;
        *out = removed;
        return 0;
    }
    case A_TO_REVERSED: {
        jsv a = JSV_UNDEF;
        if (array_create(vm, len, &a) < 0) return -1;
        for (double k = 0; k < len; k++) {
            jsv v;
            if (lib_get_index(vm, o, len - 1 - k, &v) < 0 || lib_create_data(vm, a, jsv_from_num(k), v) < 0) return -1;
        }
        *out = a;
        return 0;
    }
    case A_WITH: {
        double rel;
        if (js_to_integer(vm, a0, &rel) < 0) return -1;
        double idx = rel >= 0 ? rel : len + rel;
        if (idx >= len || idx < 0) return range_error(vm, "Invalid index");
        jsv a = JSV_UNDEF;
        if (array_create(vm, len, &a) < 0) return -1;
        for (double k = 0; k < len; k++) {
            jsv v = a1;
            if (k != idx && lib_get_index(vm, o, k, &v) < 0) return -1;
            if (lib_create_data(vm, a, jsv_from_num(k), v) < 0) return -1;
        }
        *out = a;
        return 0;
    }
    case A_ITER_NEXT: {
        if (!jsv_is_obj(this_val) || OBJ(this_val)->h.cls != JS_CLASS_ARRAY_ITERATOR)
            return lib_type_error(vm, "next called on incompatible receiver");
        js_for_in* it = (js_for_in*) OBJ(this_val);
        if (it->obj == JSV_UNDEF) return iter_result(vm, JSV_UNDEF, true, out);
        double i = it->pos, n;  // the index is read before the length (a getter may call next)
        if (OBJ(it->obj)->h.cls == JS_CLASS_TYPED_ARRAY) {
            // a typed array's own length; detached or out of bounds is an error
            if (js_ta_length_oob(OBJ(it->obj))) return lib_type_error(vm, "typed array is detached or out of bounds");
            n = (double) js_ta_length(OBJ(it->obj));
        } else if (lib_length(vm, it->obj, &n) < 0) {
            return -1;
        }
        if (i >= n) {
            it->obj = JSV_UNDEF;
            return iter_result(vm, JSV_UNDEF, true, out);
        }
        it->pos = i + 1;
        jsv v = jsv_from_num(i);
        if (it->pad != 0) {
            jsv e;
            if (lib_get_index(vm, it->obj, i, &e) < 0) return -1;
            if (it->pad == 1) {
                v = e;
            } else {
                jsv pair[2] = {v, e};
                v = lib_array_from_list(vm, pair, 2);
                if (v == JSV_UNDEF) return lib_oom(vm);
            }
        }
        return iter_result(vm, v, false, out);
    }
    }
    return lib_type_error(vm, "unknown array function");
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

bool js_lib_array_init(js_vm* vm) {
    js_object* ap = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_ARRAY, sizeof(js_object));
    if (!ap) return false;
    vm->proto[JS_PROTO_ARRAY] = ap;
    js_object* ac = lib_ctor(vm, "Array", A_ARRAY, 1, JS_PROTO_ARRAY);
    if (!ac) return false;
    FN(ac, "isArray", A_IS_ARRAY, 1);
    FN(ac, "of", A_OF, 0);
    FN(ac, "from", A_FROM, 1);
    FN(ac, "fromAsync", A_FROM_ASYNC, 1);
    if (!lib_getter(vm, ac, vm->sym[JS_SYM_SPECIES], "get [Symbol.species]", A_SPECIES)) return false;
    FN(ap, "at", A_AT, 1);
    FN(ap, "concat", A_CONCAT, 1);
    FN(ap, "copyWithin", A_COPY_WITHIN, 2);
    FN(ap, "entries", A_ENTRIES, 0);
    FN(ap, "every", A_EVERY, 1);
    FN(ap, "fill", A_FILL, 1);
    FN(ap, "filter", A_FILTER, 1);
    FN(ap, "find", A_FIND, 1);
    FN(ap, "findIndex", A_FIND_INDEX, 1);
    FN(ap, "findLast", A_FIND_LAST, 1);
    FN(ap, "findLastIndex", A_FIND_LAST_INDEX, 1);
    FN(ap, "flat", A_FLAT, 0);
    FN(ap, "flatMap", A_FLAT_MAP, 1);
    FN(ap, "forEach", A_FOR_EACH, 1);
    FN(ap, "includes", A_INCLUDES, 1);
    FN(ap, "indexOf", A_INDEX_OF, 1);
    FN(ap, "join", A_JOIN, 1);
    FN(ap, "keys", A_KEYS, 0);
    FN(ap, "lastIndexOf", A_LAST_INDEX_OF, 1);
    FN(ap, "map", A_MAP, 1);
    FN(ap, "pop", A_POP, 0);
    FN(ap, "push", A_PUSH, 1);
    FN(ap, "reduce", A_REDUCE, 1);
    FN(ap, "reduceRight", A_REDUCE_RIGHT, 1);
    FN(ap, "reverse", A_REVERSE, 0);
    FN(ap, "shift", A_SHIFT, 0);
    FN(ap, "slice", A_SLICE, 2);
    FN(ap, "some", A_SOME, 1);
    FN(ap, "sort", A_SORT, 1);
    FN(ap, "splice", A_SPLICE, 2);
    FN(ap, "toLocaleString", A_TO_LOCALE_STRING, 0);
    FN(ap, "toString", A_TO_STRING, 0);
    FN(ap, "unshift", A_UNSHIFT, 1);
    FN(ap, "toReversed", A_TO_REVERSED, 0);
    FN(ap, "toSorted", A_TO_SORTED, 1);
    FN(ap, "toSpliced", A_TO_SPLICED, 2);
    FN(ap, "with", A_WITH, 2);
    jsv values = lib_fn(vm, ap, "values", A_VALUES, 0);
    if (values == JSV_UNDEF || !js_define_value(vm, ap, vm->sym[JS_SYM_ITERATOR], values, JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return false;
    // @@unscopables
    js_object* un = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
    if (!un) return false;
    static const char names[] = "at\0copyWithin\0entries\0fill\0find\0findIndex\0findLast\0findLastIndex\0flat\0"
                                "flatMap\0includes\0keys\0toReversed\0toSorted\0toSpliced\0values";
    const char* n = names;
    for (int i = 0; i < 16; i++) {
        if (!lib_val(vm, un, n, JSV_TRUE, JS_P_DEFAULT)) return false;
        while (*n) n++;
        n++;
    }
    if (!js_define_value(vm, ap, vm->sym[JS_SYM_UNSCOPABLES], mk_obj(un), JS_P_CONFIGURABLE)) return false;
    // %ArrayIteratorPrototype%
    js_object* aip = js_obj_new(vm, vm->proto[JS_PROTO_ITERATOR], JS_CLASS_OBJECT, sizeof(js_object));
    if (!aip) return false;
    vm->proto[JS_PROTO_ARRAY_ITERATOR] = aip;
    FN(aip, "next", A_ITER_NEXT, 0);
    jsv tag = lib_str(vm, "Array Iterator");
    return tag != JSV_UNDEF && js_define_value(vm, aip, vm->sym[JS_SYM_TO_STRING_TAG], tag, JS_P_CONFIGURABLE);
}
