// The Iterator constructor and the iterator helpers (ECMAScript 27.1.3 -
// 27.1.4, iterator helpers + Iterator.concat). A helper is a native state
// machine (js_iter_helper) rather than the spec's abstract closure: next()
// runs one step, return() closes what it wraps; a re-entrant call while a
// callback runs is a TypeError, as for a running generator.

#include "js_lib.h"

enum {
    I_ITERATOR = NF_ITER, I_FROM, I_CONCAT, I_TAG_GET, I_TAG_SET, I_CTOR_GET, I_CTOR_SET,
    I_MAP, I_FILTER, I_TAKE, I_DROP, I_FLAT_MAP, I_REDUCE, I_TO_ARRAY, I_FOR_EACH, I_SOME, I_EVERY, I_FIND,
    I_HELPER_NEXT, I_HELPER_RETURN, I_WRAP_NEXT, I_WRAP_RETURN,
};

enum { H_MAP, H_FILTER, H_TAKE, H_DROP, H_FLAT_MAP, H_CONCAT };
enum { HS_START, HS_SUSPENDED, HS_RUNNING, HS_DONE };

static js_iter_helper* as_helper(jsv v, uint32_t cls) {
    return jsv_is_obj(v) && OBJ(v)->h.cls == cls ? (js_iter_helper*) OBJ(v) : 0;
}

static int result(js_vm* vm, jsv v, bool done, jsv* out) {
    *out = js_iter_result(vm, v, done);
    return *out == JSV_UNDEF ? lib_oom(vm) : 0;
}

// a step of a (record) iterator: 1 value, 0 done
static int step(js_vm* vm, jsv iter, jsv next, jsv* v) {
    bool done;
    if (js_iter_step(vm, iter, next, v, &done) < 0) return -1;
    return done ? 0 : 1;
}

// IteratorClose(iter, ThrowCompletion(the pending exception)): -1 always
static int close_throw(js_vm* vm, jsv iter) {
    if (!vm->interrupted) js_iter_close(vm, iter, true);
    return -1;
}

// GetIteratorFlattenable(v, primitives): strings iterate only for Iterator.from
static int flattenable(js_vm* vm, jsv v, bool strings, jsv* iter, jsv* next) {
    if (!jsv_is_obj(v) && !(strings && jsv_is_str(v))) return lib_type_error(vm, "value is not an object");
    jsv m;
    if (js_get(vm, v, vm->sym[JS_SYM_ITERATOR], v, &m) < 0) return -1;
    if (jsv_is_nullish(m)) {
        *iter = v;
    } else {
        if (!js_is_callable(m)) return lib_type_error(vm, "Symbol.iterator is not a function");
        if (js_call(vm, m, v, 0, 0, iter) < 0) return -1;
    }
    if (!jsv_is_obj(*iter)) return lib_type_error(vm, "iterator is not an object");
    return js_get(vm, *iter, JS_A(vm, JS_ATOM_NEXT), *iter, next);
}

static jsv new_helper(js_vm* vm, int proto, uint32_t cls, uint32_t kind, jsv iter, jsv next, jsv fn) {
    js_iter_helper* h = (js_iter_helper*) js_obj_new(vm, vm->proto[proto], cls, sizeof(js_iter_helper));
    if (!h) return JSV_UNDEF;
    h->iter = iter;
    h->next = next;
    h->fn = fn;
    h->inner = h->inner_next = JSV_UNDEF;
    h->kind = kind;
    h->state = HS_START;
    return mk_obj(h);
}

// ---- helper objects ----

static int helper_next(js_vm* vm, js_iter_helper* h, jsv* out) {
    if (h->state == HS_RUNNING) return lib_type_error(vm, "Iterator helper is already running");
    if (h->state == HS_DONE) return result(vm, JSV_UNDEF, true, out);
    uint8_t prev = h->state;
    h->state = HS_RUNNING;
    jsv v, r;
    int st;
    for (;;) {
        if (h->kind == H_CONCAT) {
            // h->fn: the array of (iterable, method) pairs; counter: the next pair
            if (h->inner != JSV_UNDEF) {
                st = step(vm, h->inner, h->inner_next, &v);
                if (st < 0) goto fail;
                if (st) {
                    h->state = HS_SUSPENDED;
                    return result(vm, v, false, out);
                }
                h->inner = JSV_UNDEF;
            }
            js_object* list = OBJ(h->fn);
            if (h->counter >= list->elen) goto done;
            uint32_t i = (uint32_t) h->counter;
            h->counter += 2;
            jsv it, nx;
            if (js_call(vm, list->elems[i + 1], list->elems[i], 0, 0, &it) < 0) goto fail;
            if (!jsv_is_obj(it)) {
                lib_type_error(vm, "iterator is not an object");
                goto fail;
            }
            if (js_get(vm, it, JS_A(vm, JS_ATOM_NEXT), it, &nx) < 0) goto fail;
            h->inner = it;
            h->inner_next = nx;
            continue;
        }
        if (h->kind == H_FLAT_MAP && h->inner != JSV_UNDEF) {
            st = step(vm, h->inner, h->inner_next, &v);
            if (st < 0) goto fail_close;
            if (st) {
                h->state = HS_SUSPENDED;
                return result(vm, v, false, out);
            }
            h->inner = JSV_UNDEF;
            continue;
        }
        if (h->kind == H_TAKE) {
            if (h->limit == 0) {
                h->state = HS_DONE;
                if (js_iter_close(vm, h->iter, false) < 0) return -1;
                return result(vm, JSV_UNDEF, true, out);
            }
            if (h->limit != 1.0 / 0.0) h->limit--;
        }
        if (h->kind == H_DROP && prev == HS_START) {
            for (; h->limit > 0; h->limit != 1.0 / 0.0 ? h->limit-- : 0) {
                st = step(vm, h->iter, h->next, &v);
                if (st < 0) goto fail;
                if (!st) goto done;
            }
            prev = HS_SUSPENDED;
        }
        st = step(vm, h->iter, h->next, &v);
        if (st < 0) goto fail;
        if (!st) goto done;
        jsv args[2] = {v, jsv_from_num(h->counter)};
        switch (h->kind) {
        case H_MAP:
            if (js_call(vm, h->fn, JSV_UNDEF, 2, args, &r) < 0) goto fail_close;
            h->counter++;
            h->state = HS_SUSPENDED;
            return result(vm, r, false, out);
        case H_FILTER:
            if (js_call(vm, h->fn, JSV_UNDEF, 2, args, &r) < 0) goto fail_close;
            h->counter++;
            if (!js_to_bool(r)) continue;
            h->state = HS_SUSPENDED;
            return result(vm, v, false, out);
        case H_FLAT_MAP: {
            jsv it, nx;
            if (js_call(vm, h->fn, JSV_UNDEF, 2, args, &r) < 0) goto fail_close;
            h->counter++;
            if (flattenable(vm, r, false, &it, &nx) < 0) goto fail_close;
            h->inner = it;
            h->inner_next = nx;
            continue;
        }
        default:  // take, drop
            h->state = HS_SUSPENDED;
            return result(vm, v, false, out);
        }
    }
done:
    h->state = HS_DONE;
    return result(vm, JSV_UNDEF, true, out);
fail_close:
    h->state = HS_DONE;
    return close_throw(vm, h->iter);
fail:
    h->state = HS_DONE;
    return -1;
}

static int helper_return(js_vm* vm, js_iter_helper* h, jsv* out) {
    if (h->state == HS_RUNNING) return lib_type_error(vm, "Iterator helper is already running");
    if (h->state != HS_DONE) {
        bool started = h->state != HS_START;
        h->state = HS_DONE;
        if (h->kind == H_CONCAT) {
            if (h->inner != JSV_UNDEF && js_iter_close(vm, h->inner, false) < 0) return -1;
        } else {
            if (started && h->kind == H_FLAT_MAP && h->inner != JSV_UNDEF && js_iter_close(vm, h->inner, false) < 0)
                return close_throw(vm, h->iter);
            if (js_iter_close(vm, h->iter, false) < 0) return -1;
        }
    }
    return result(vm, JSV_UNDEF, true, out);
}

// ---- Iterator.prototype methods ----

static int proto_method(js_vm* vm, uint32_t id, jsv o, jsv fn, jsv init, uint32_t argc, jsv* out) {
    if (!jsv_is_obj(o)) return lib_type_error(vm, "Iterator.prototype method called on a non-object");
    double limit = 0;
    if (id == I_TAKE || id == I_DROP) {
        double n;
        if (js_to_number(vm, fn, &n) < 0) return close_throw(vm, o);
        if (n != n) {
            js_throw_error(vm, JS_ERR_RANGE, "limit is NaN");
            return close_throw(vm, o);
        }
        if (js_to_integer(vm, jsv_from_num(n), &limit) < 0) return close_throw(vm, o);
        if (limit < 0 || (limit > 9007199254740991.0 && limit != 1.0 / 0.0)) {
            js_throw_error(vm, JS_ERR_RANGE, "limit is out of range");
            return close_throw(vm, o);
        }
    } else if (id != I_TO_ARRAY && !js_is_callable(fn)) {
        lib_type_error(vm, "Iterator.prototype method: argument is not a function");
        return close_throw(vm, o);
    }
    jsv next;
    if (js_get(vm, o, JS_A(vm, JS_ATOM_NEXT), o, &next) < 0) return -1;
    switch (id) {
    case I_MAP: case I_FILTER: case I_TAKE: case I_DROP: case I_FLAT_MAP: {
        static const uint8_t kinds[] = {H_MAP, H_FILTER, H_TAKE, H_DROP, H_FLAT_MAP};
        jsv h = new_helper(vm, JS_PROTO_ITER_HELPER, JS_CLASS_ITER_HELPER, kinds[id - I_MAP], o, next,
                           id == I_TAKE || id == I_DROP ? JSV_UNDEF : fn);
        if (h == JSV_UNDEF) return lib_oom(vm);
        ((js_iter_helper*) OBJ(h))->limit = limit;
        *out = h;
        return 0;
    }
    case I_TO_ARRAY: case I_REDUCE: case I_FOR_EACH: case I_SOME: case I_EVERY: case I_FIND: break;
    }
    jsv acc = init, arr = JSV_UNDEF, v, r;
    double counter = 0;
    if (id == I_TO_ARRAY) {
        arr = js_array_new(vm, 0);
        if (arr == JSV_UNDEF) return lib_oom(vm);
    }
    if (id == I_REDUCE && argc < 2) {
        int st = step(vm, o, next, &acc);
        if (st < 0) return -1;
        if (!st) return lib_type_error(vm, "Reduce of an empty iterator with no initial value");
        counter = 1;
    }
    for (;; counter++) {
        int st = step(vm, o, next, &v);
        if (st < 0) return -1;
        if (!st) break;
        if (id == I_TO_ARRAY) {
            if (!js_array_push(vm, OBJ(arr), v)) return lib_oom(vm);
            continue;
        }
        jsv args[3] = {v, jsv_from_num(counter), JSV_UNDEF};
        if (id == I_REDUCE) {
            args[0] = acc;
            args[1] = v;
            args[2] = jsv_from_num(counter);
        }
        if (js_call(vm, fn, JSV_UNDEF, id == I_REDUCE ? 3 : 2, args, &r) < 0) return close_throw(vm, o);
        if (id == I_REDUCE) {
            acc = r;
            continue;
        }
        bool t = js_to_bool(r);
        if ((id == I_SOME && t) || (id == I_EVERY && !t) || (id == I_FIND && t)) {
            if (js_iter_close(vm, o, false) < 0) return -1;
            *out = id == I_FIND ? v : jsv_bool(id == I_SOME);
            return 0;
        }
    }
    switch (id) {
    case I_TO_ARRAY: *out = arr; break;
    case I_REDUCE: *out = acc; break;
    case I_SOME: *out = JSV_FALSE; break;
    case I_EVERY: *out = JSV_TRUE; break;
    default: *out = JSV_UNDEF; break;
    }
    return 0;
}

// SetterThatIgnoresPrototypeProperties(this, home, p, v)
static int ignoring_setter(js_vm* vm, jsv this_val, jsv key, jsv v) {
    if (!jsv_is_obj(this_val)) return lib_type_error(vm, "setter called on a non-object");
    if (OBJ(this_val) == vm->proto[JS_PROTO_ITERATOR]) return lib_type_error(vm, "cannot set it on Iterator.prototype");
    js_desc d;
    int r = js_get_own(vm, OBJ(this_val), key, &d);
    if (r < 0) return -1;
    if (!r) return lib_create_data(vm, this_val, key, v);
    return js_set(vm, this_val, key, v, this_val, true) < 0 ? -1 : 0;
}

int js_lib_iter_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0);
    switch (f->id) {
    case I_ITERATOR: {
        if (new_target == JSV_UNDEF || new_target == mk_obj(&f->o))
            return lib_type_error(vm, "Abstract class Iterator not directly constructable");
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_ITERATOR, &proto) < 0) return -1;
        js_object* o = js_obj_new(vm, proto, JS_CLASS_OBJECT, sizeof(js_object));
        if (!o) return lib_oom(vm);
        *out = mk_obj(o);
        return 0;
    }
    case I_FROM: {
        jsv it, nx;
        if (flattenable(vm, a0, true, &it, &nx) < 0) return -1;
        int has = js_ordinary_has_instance(vm, mk_obj(vm->ctor[JS_PROTO_ITERATOR]), it);
        if (has < 0) return -1;
        if (has) {
            *out = it;
            return 0;
        }
        *out = new_helper(vm, JS_PROTO_ITER_WRAP, JS_CLASS_ITER_WRAP, 0, it, nx, JSV_UNDEF);
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    }
    case I_CONCAT: {
        jsv list = js_array_new(vm, 0);
        if (list == JSV_UNDEF) return lib_oom(vm);
        for (uint32_t i = 0; i < argc; i++) {
            jsv m;
            if (!jsv_is_obj(argv[i])) return lib_type_error(vm, "Iterator.concat: argument is not an object");
            if (js_get(vm, argv[i], vm->sym[JS_SYM_ITERATOR], argv[i], &m) < 0) return -1;
            if (!js_is_callable(m)) return lib_type_error(vm, "Iterator.concat: argument is not iterable");
            if (!js_array_push(vm, OBJ(list), argv[i]) || !js_array_push(vm, OBJ(list), m)) return lib_oom(vm);
        }
        *out = new_helper(vm, JS_PROTO_ITER_HELPER, JS_CLASS_ITER_HELPER, H_CONCAT, JSV_UNDEF, JSV_UNDEF, list);
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    }
    case I_TAG_GET: *out = lib_str(vm, "Iterator"); return 0;
    case I_CTOR_GET: *out = mk_obj(vm->ctor[JS_PROTO_ITERATOR]); return 0;
    case I_TAG_SET: return ignoring_setter(vm, this_val, vm->sym[JS_SYM_TO_STRING_TAG], a0);
    case I_CTOR_SET: return ignoring_setter(vm, this_val, JS_A(vm, JS_ATOM_CONSTRUCTOR), a0);
    case I_HELPER_NEXT: case I_HELPER_RETURN: {
        js_iter_helper* h = as_helper(this_val, JS_CLASS_ITER_HELPER);
        if (!h) return lib_type_error(vm, "not an iterator helper");
        return f->id == I_HELPER_NEXT ? helper_next(vm, h, out) : helper_return(vm, h, out);
    }
    case I_WRAP_NEXT: {
        js_iter_helper* h = as_helper(this_val, JS_CLASS_ITER_WRAP);
        if (!h) return lib_type_error(vm, "not a wrapped iterator");
        return js_call(vm, h->next, h->iter, 0, 0, out);
    }
    case I_WRAP_RETURN: {
        js_iter_helper* h = as_helper(this_val, JS_CLASS_ITER_WRAP);
        if (!h) return lib_type_error(vm, "not a wrapped iterator");
        jsv m;
        if (js_get(vm, h->iter, JS_A(vm, JS_ATOM_RETURN), h->iter, &m) < 0) return -1;
        if (jsv_is_nullish(m)) return result(vm, JSV_UNDEF, true, out);
        return js_call(vm, m, h->iter, 0, 0, out);
    }
    }
    return proto_method(vm, f->id, this_val, a0, ARG(1), argc, out);
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

bool js_lib_iter_init(js_vm* vm) {
    uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
    js_object* ip = vm->proto[JS_PROTO_ITERATOR];
    js_object* c = lib_ctor(vm, "Iterator", I_ITERATOR, 0, JS_PROTO_ITERATOR);
    if (!c) return false;
    // lib_ctor made constructor a data property: Iterator.prototype.constructor is an accessor
    jsv cg = js_native_new(vm, I_CTOR_GET, 0, "get constructor", 0), cs = js_native_new(vm, I_CTOR_SET, 0, "set constructor", 1);
    jsv tg = js_native_new(vm, I_TAG_GET, 0, "get [Symbol.toStringTag]", 0),
        ts = js_native_new(vm, I_TAG_SET, 0, "set [Symbol.toStringTag]", 1);
    if (cg == JSV_UNDEF || cs == JSV_UNDEF || tg == JSV_UNDEF || ts == JSV_UNDEF) return false;
    js_desc d = {.get = cg, .set = cs, .attrs = JS_P_CONFIGURABLE,
                 .has = JS_D_GET | JS_D_SET | JS_D_ENUMERABLE | JS_D_CONFIGURABLE};
    if (js_define(vm, ip, JS_A(vm, JS_ATOM_CONSTRUCTOR), &d, false) <= 0) return false;
    d.get = tg;
    d.set = ts;
    if (js_define(vm, ip, vm->sym[JS_SYM_TO_STRING_TAG], &d, false) <= 0) return false;
    FN(c, "from", I_FROM, 1);
    FN(c, "concat", I_CONCAT, 0);
    static const char names[] = "map\0filter\0take\0drop\0flatMap\0reduce\0toArray\0forEach\0some\0every\0find";
    static const uint8_t lens[] = {1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1};
    const char* n = names;
    for (uint32_t i = 0; i <= I_FIND - I_MAP; i++) {
        FN(ip, n, I_MAP + i, lens[i]);
        while (*n) n++;
        n++;
    }
    // %IteratorHelperPrototype%, %WrapForValidIteratorPrototype%
    js_object* hp = js_obj_new(vm, ip, JS_CLASS_OBJECT, sizeof(js_object));
    js_object* wp = js_obj_new(vm, ip, JS_CLASS_OBJECT, sizeof(js_object));
    if (!hp || !wp) return false;
    vm->proto[JS_PROTO_ITER_HELPER] = hp;
    vm->proto[JS_PROTO_ITER_WRAP] = wp;
    FN(hp, "next", I_HELPER_NEXT, 0);
    FN(hp, "return", I_HELPER_RETURN, 0);
    FN(wp, "next", I_WRAP_NEXT, 0);
    FN(wp, "return", I_WRAP_RETURN, 0);
    (void) wc;
    return js_define_value(vm, hp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "Iterator Helper"), JS_P_CONFIGURABLE);
}
