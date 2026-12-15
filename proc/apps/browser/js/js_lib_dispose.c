// Explicit resource management: the resource lists using / await using
// fill (the compiler's OP_USING_* / OP_DISPOSE_* run DisposeResources one
// step at a time, awaiting in bytecode), SuppressedError, DisposableStack,
// AsyncDisposableStack (its disposeAsync driven by promise reactions) and
// the iterators' Symbol.dispose / Symbol.asyncDispose.

#include "js_lib.h"

enum {
    X_SUPPRESSED = NF_DISPOSE, X_DS, X_ADS, X_USE, X_ADOPT, X_DEFER, X_MOVE, X_DISPOSE, X_DISPOSE_ASYNC, X_DISPOSED,
    X_DRIVE, X_DRIVE_ERR, X_ITER_DISPOSE, X_AITER_DISPOSE, X_SETTLE_OK, X_SETTLE_ERR,
};

// record kinds: bit 0 the result is awaited, bit 1 an async disposal through a sync method (its
// result ignored, undefined awaited); bits 2-3 the call: method.call(value), onDispose(value), onDispose()
enum { K_AWAIT = 1, K_FROM_SYNC = 2, K_ADOPT = 4, K_DEFER = 8 };

static js_object* A(jsv v) {
    return (js_object*) jsv_ptr(v);
}

static jsv take_exc(js_vm* vm) {
    jsv e = vm->exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    return e;
}

jsv js_dispose_list(js_vm* vm) {
    jsv a = js_array_new(vm, 0);
    if (a == JSV_UNDEF || !js_array_push(vm, A(a), JSV_FALSE) || !js_array_push(vm, A(a), JSV_FALSE)) return JSV_UNDEF;
    return a;
}

static int add_record(js_vm* vm, jsv list, jsv v, jsv method, int kind) {
    if (!js_array_push(vm, A(list), v) || !js_array_push(vm, A(list), method) ||
        !js_array_push(vm, A(list), jsv_from_num(kind)))
        return lib_oom(vm);
    return 0;
}

static int get_method(js_vm* vm, jsv v, jsv key, jsv* out) {
    if (js_get(vm, v, key, v, out) < 0) return -1;
    if (jsv_is_nullish(*out)) {
        *out = JSV_UNDEF;
        return 0;
    }
    if (!js_is_callable(*out)) return lib_type_error(vm, "dispose method is not a function");
    return 0;
}

// AddDisposableResource(list, V, hint)
int js_dispose_add(js_vm* vm, jsv list, jsv v, int hint) {
    if (jsv_is_nullish(v)) return hint ? add_record(vm, list, JSV_UNDEF, JSV_UNDEF, K_AWAIT) : 0;
    if (!jsv_is_obj(v)) return lib_type_error(vm, "using: the value is neither an object nor null / undefined");
    jsv m;
    int kind = 0;
    if (hint) {
        if (get_method(vm, v, vm->sym[JS_SYM_ASYNC_DISPOSE], &m) < 0) return -1;
        kind = K_AWAIT;
        if (m == JSV_UNDEF) {
            if (get_method(vm, v, vm->sym[JS_SYM_DISPOSE], &m) < 0) return -1;
            kind = K_AWAIT | K_FROM_SYNC;
        }
    } else if (get_method(vm, v, vm->sym[JS_SYM_DISPOSE], &m) < 0) {
        return -1;
    }
    if (m == JSV_UNDEF) return lib_type_error(vm, "using: the value has no dispose method");
    return add_record(vm, list, v, m, kind);
}

jsv js_suppressed_error(js_vm* vm, jsv error, jsv suppressed) {
    js_object* o = js_obj_new(vm, vm->proto[JS_PROTO_SUPPRESSED_ERROR], JS_CLASS_ERROR, sizeof(js_object));
    uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
    if (!o || !js_define_value(vm, o, lib_atom(vm, "error"), error, wc) ||
        !js_define_value(vm, o, lib_atom(vm, "suppressed"), suppressed, wc))
        return JSV_UNDEF;
    return mk_obj(o);
}

void js_dispose_combine(js_vm* vm, jsv* err, jsv e) {
    if (*err == JSV_HOLE) {
        *err = e;
        return;
    }
    jsv s = js_suppressed_error(vm, e, *err);
    *err = s == JSV_UNDEF ? e : s;
}

// DisposeResources, one step: runs sync disposals until an await is due
int js_dispose_step(js_vm* vm, jsv list, jsv* err, jsv* aw) {
    js_object* l = A(list);
    for (;;) {
        bool needs = l->elems[0] == JSV_TRUE, has = l->elems[1] == JSV_TRUE;
        if (l->elen <= 2) {
            if (needs && !has) {
                l->elems[1] = JSV_TRUE;
                *aw = JSV_UNDEF;
                return 1;
            }
            return 0;
        }
        int kind = (int) jsv_num(l->elems[l->elen - 1]);
        if (!(kind & K_AWAIT) && needs && !has) {
            l->elems[0] = JSV_FALSE;  // an await before the next sync disposal
            *aw = JSV_UNDEF;
            return 1;
        }
        jsv v = l->elems[l->elen - 3], m = l->elems[l->elen - 2];
        l->elen -= 3;
        l->length = l->elen;
        if (m == JSV_UNDEF) {  // await using null
            l->elems[0] = JSV_TRUE;
            continue;
        }
        jsv r;
        int st;
        if (kind & K_DEFER) st = js_call(vm, m, JSV_UNDEF, 0, 0, &r);
        else if (kind & K_ADOPT) st = js_call(vm, m, JSV_UNDEF, 1, &v, &r);
        else st = js_call(vm, m, v, 0, 0, &r);
        if (st < 0) {
            if (vm->interrupted) return -1;
            js_dispose_combine(vm, err, take_exc(vm));
            if (kind & K_FROM_SYNC) {  // the wrapper's rejected promise is still awaited
                l->elems[1] = JSV_TRUE;
                *aw = JSV_UNDEF;
                return 1;
            }
            continue;
        }
        if (kind & K_AWAIT) {
            l->elems[1] = JSV_TRUE;
            *aw = kind & K_FROM_SYNC ? JSV_UNDEF : r;
            return 1;
        }
    }
}

// ---- DisposableStack / AsyncDisposableStack ----

static js_for_in* stack_of(js_vm* vm, jsv t, bool async) {
    if (!jsv_is_obj(t) || A(t)->h.cls != JS_CLASS_DISPOSABLE || (((js_for_in*) A(t))->pad != 0) != async) {
        lib_type_error(vm, async ? "not an AsyncDisposableStack" : "not a DisposableStack");
        return 0;
    }
    return (js_for_in*) A(t);
}

static jsv new_stack(js_vm* vm, js_object* proto, bool async) {
    js_for_in* s = (js_for_in*) js_obj_new(vm, proto, JS_CLASS_DISPOSABLE, sizeof(js_for_in));
    if (!s) return JSV_UNDEF;
    s->obj = s->visited = JSV_UNDEF;
    s->keys = js_dispose_list(vm);
    s->pos = 0;
    s->pad = async;
    if (s->keys == JSV_UNDEF) return JSV_UNDEF;
    return mk_obj(s);
}

static jsv native2(js_vm* vm, uint32_t id, jsv s0) {
    jsv f = js_native_new(vm, id, 0, "", 1);
    if (f != JSV_UNDEF) ((js_native*) A(f))->slots[0] = s0;
    return f;
}

// disposeAsync's loop: state = [list, error (hole), promise]
static int drive(js_vm* vm, jsv state) {
    js_object* st = A(state);
    for (;;) {
        jsv aw;
        int r = js_dispose_step(vm, st->elems[0], &st->elems[1], &aw);
        if (r < 0) return -1;
        if (!r) {
            bool bad = st->elems[1] != JSV_HOLE;
            return js_promise_settle(vm, st->elems[2], bad, bad ? st->elems[1] : JSV_UNDEF);
        }
        jsv ok = native2(vm, X_DRIVE, state), err = native2(vm, X_DRIVE_ERR, state);
        if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
        if (js_promise_react(vm, aw, ok, err) < 0) {
            if (vm->interrupted) return -1;
            js_dispose_combine(vm, &st->elems[1], take_exc(vm));
            continue;
        }
        return 0;
    }
}

int js_lib_dispose_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    uint32_t id = f->id;
    switch (id) {
    case X_SUPPRESSED: {
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target == JSV_UNDEF ? mk_obj(&f->o) : new_target, JS_PROTO_SUPPRESSED_ERROR,
                                       &proto) < 0)
            return -1;
        js_object* o = js_obj_new(vm, proto, JS_CLASS_ERROR, sizeof(js_object));
        if (!o) return lib_oom(vm);
        uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
        jsv msg = ARG(2);
        if (msg != JSV_UNDEF) {
            if (js_to_string(vm, msg, &msg) < 0) return -1;
            if (!js_define_value(vm, o, JS_A(vm, JS_ATOM_MESSAGE), msg, wc)) return lib_oom(vm);
        }
        if (!js_define_value(vm, o, lib_atom(vm, "error"), a0, wc) || !js_define_value(vm, o, lib_atom(vm, "suppressed"), a1, wc))
            return lib_oom(vm);
        *out = mk_obj(o);
        return 0;
    }
    case X_DS: case X_ADS: {
        if (new_target == JSV_UNDEF) return lib_type_error(vm, "Constructor requires 'new'");
        js_object* proto;
        int slot = id == X_DS ? JS_PROTO_DISPOSABLE_STACK : JS_PROTO_ASYNC_DISPOSABLE_STACK;
        if (js_get_prototype_from_ctor(vm, new_target, slot, &proto) < 0) return -1;
        *out = new_stack(vm, proto, id == X_ADS);
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    }
    case X_ITER_DISPOSE: {
        jsv m, r;
        if (js_get(vm, this_val, JS_A(vm, JS_ATOM_RETURN), this_val, &m) < 0) return -1;
        if (jsv_is_nullish(m)) return 0;
        if (!js_is_callable(m)) return lib_type_error(vm, "return is not a function");
        return js_call(vm, m, this_val, 0, 0, &r);
    }
    case X_AITER_DISPOSE: {
        jsv p = js_promise_new(vm), m, r;
        if (p == JSV_UNDEF) return lib_oom(vm);
        *out = p;
        int st = js_get(vm, this_val, JS_A(vm, JS_ATOM_RETURN), this_val, &m);
        if (st == 0 && jsv_is_nullish(m)) return js_promise_settle(vm, p, false, JSV_UNDEF);
        if (st == 0 && !js_is_callable(m)) st = lib_type_error(vm, "return is not a function");
        if (st == 0) st = js_call(vm, m, this_val, 0, 0, &r);
        jsv ok = native2(vm, X_SETTLE_OK, p), err = native2(vm, X_SETTLE_ERR, p);
        if (st == 0 && (ok == JSV_UNDEF || err == JSV_UNDEF)) return lib_oom(vm);
        if (st == 0) st = js_promise_react(vm, r, ok, err);
        if (st < 0) {
            if (vm->interrupted) return -1;
            return js_promise_settle(vm, p, true, take_exc(vm));
        }
        return 0;
    }
    case X_SETTLE_OK: return js_promise_settle(vm, f->slots[0], false, JSV_UNDEF);
    case X_SETTLE_ERR: return js_promise_settle(vm, f->slots[0], true, a0);
    case X_DRIVE: return drive(vm, f->slots[0]);
    case X_DRIVE_ERR:
        js_dispose_combine(vm, &A(f->slots[0])->elems[1], a0);
        return drive(vm, f->slots[0]);
    case X_DISPOSE_ASYNC: {
        jsv p = js_promise_new(vm);
        if (p == JSV_UNDEF) return lib_oom(vm);
        *out = p;
        js_for_in* s = stack_of(vm, this_val, true);
        if (!s) return js_promise_settle(vm, p, true, take_exc(vm));
        if (s->pos) return js_promise_settle(vm, p, false, JSV_UNDEF);
        s->pos = 1;
        jsv state = js_array_new(vm, 0);
        if (state == JSV_UNDEF || !js_array_push(vm, A(state), s->keys) || !js_array_push(vm, A(state), JSV_HOLE) ||
            !js_array_push(vm, A(state), p))
            return lib_oom(vm);
        s->keys = js_dispose_list(vm);
        return drive(vm, state);
    }
    }
    // the stacks' other methods: magic 1 for AsyncDisposableStack
    bool async = f->magic != 0;
    js_for_in* s = stack_of(vm, this_val, async);
    if (!s) return -1;
    if (id == X_DISPOSED) {
        *out = jsv_bool(s->pos);
        return 0;
    }
    if (id == X_DISPOSE) {
        if (s->pos) return 0;
        s->pos = 1;
        jsv list = s->keys, err = JSV_HOLE, aw;
        s->keys = js_dispose_list(vm);
        while (js_dispose_step(vm, list, &err, &aw) > 0) {}
        if (vm->interrupted) return -1;
        if (err != JSV_HOLE) return js_throw(vm, err);
        return 0;
    }
    if (s->pos) return js_throw_error(vm, JS_ERR_REFERENCE, "the stack is already disposed");
    switch (id) {
    case X_USE:
        if (js_dispose_add(vm, s->keys, a0, async) < 0) return -1;
        *out = a0;
        return 0;
    case X_ADOPT:
        if (!js_is_callable(a1)) return lib_type_error(vm, "onDispose is not a function");
        if (add_record(vm, s->keys, a0, a1, K_ADOPT | (async ? K_AWAIT : 0)) < 0) return -1;
        *out = a0;
        return 0;
    case X_DEFER:
        if (!js_is_callable(a0)) return lib_type_error(vm, "onDispose is not a function");
        return add_record(vm, s->keys, JSV_UNDEF, a0, K_DEFER | (async ? K_AWAIT : 0));
    case X_MOVE: {
        jsv n = new_stack(vm, vm->proto[async ? JS_PROTO_ASYNC_DISPOSABLE_STACK : JS_PROTO_DISPOSABLE_STACK], async);
        if (n == JSV_UNDEF) return lib_oom(vm);
        jsv fresh = js_dispose_list(vm);
        if (fresh == JSV_UNDEF) return lib_oom(vm);
        ((js_for_in*) A(n))->keys = s->keys;
        s->keys = fresh;
        s->pos = 1;
        *out = n;
        return 0;
    }
    }
    return lib_type_error(vm, "unknown disposal function");
}

static jsv method(js_vm* vm, js_object* o, const char* name, uint32_t id, uint32_t len, bool async) {
    jsv f = lib_fn(vm, o, name, id, len);
    if (f != JSV_UNDEF) ((js_native*) A(f))->magic = async;
    return f;
}

bool js_lib_dispose_init(js_vm* vm) {
    uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
    // SuppressedError
    js_object* sp = js_obj_new(vm, vm->proto[JS_PROTO_ERROR], JS_CLASS_OBJECT, sizeof(js_object));
    if (!sp) return false;
    vm->proto[JS_PROTO_SUPPRESSED_ERROR] = sp;
    js_object* sc = lib_ctor(vm, "SuppressedError", X_SUPPRESSED, 3, JS_PROTO_SUPPRESSED_ERROR);
    if (!sc) return false;
    sc->proto = vm->ctor[JS_PROTO_ERROR];
    if (!lib_val(vm, sp, "name", lib_str(vm, "SuppressedError"), wc) || !lib_val(vm, sp, "message", JS_A(vm, JS_ATOM_EMPTY), wc))
        return false;
    // DisposableStack, AsyncDisposableStack
    for (int k = 0; k < 2; k++) {
        bool async = k == 1;
        js_object* p = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
        if (!p) return false;
        int slot = async ? JS_PROTO_ASYNC_DISPOSABLE_STACK : JS_PROTO_DISPOSABLE_STACK;
        vm->proto[slot] = p;
        if (!lib_ctor(vm, async ? "AsyncDisposableStack" : "DisposableStack", async ? X_ADS : X_DS, 0, slot)) return false;
        if (method(vm, p, "use", X_USE, 1, async) == JSV_UNDEF || method(vm, p, "adopt", X_ADOPT, 2, async) == JSV_UNDEF ||
            method(vm, p, "defer", X_DEFER, 1, async) == JSV_UNDEF || method(vm, p, "move", X_MOVE, 0, async) == JSV_UNDEF)
            return false;
        jsv d = method(vm, p, async ? "disposeAsync" : "dispose", async ? X_DISPOSE_ASYNC : X_DISPOSE, 0, async);
        jsv g = js_native_new(vm, X_DISPOSED, async, "get disposed", 0);
        if (d == JSV_UNDEF || g == JSV_UNDEF ||
            !js_define_accessor(vm, p, lib_atom(vm, "disposed"), g, JSV_UNDEF, JS_P_CONFIGURABLE) ||
            !js_define_value(vm, p, vm->sym[async ? JS_SYM_ASYNC_DISPOSE : JS_SYM_DISPOSE], d, wc) ||
            !js_define_value(vm, p, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, async ? "AsyncDisposableStack" : "DisposableStack"),
                             JS_P_CONFIGURABLE))
            return false;
    }
    // %IteratorPrototype%[Symbol.dispose], %AsyncIteratorPrototype%[Symbol.asyncDispose]
    return lib_fn_key(vm, vm->proto[JS_PROTO_ITERATOR], vm->sym[JS_SYM_DISPOSE], "[Symbol.dispose]", X_ITER_DISPOSE, 0, wc) !=
               JSV_UNDEF &&
           lib_fn_key(vm, vm->proto[JS_PROTO_ASYNC_ITERATOR], vm->sym[JS_SYM_ASYNC_DISPOSE], "[Symbol.asyncDispose]",
                      X_AITER_DISPOSE, 0, wc) != JSV_UNDEF;
}
