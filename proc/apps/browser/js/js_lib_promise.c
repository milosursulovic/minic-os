// Promise (ECMAScript 27.2), the job queue it runs on, AggregateError and
// the reactions an await leaves behind. Jobs are (kind, a, b, c, d)
// records in vm->jobs; js_run_jobs() drains them (the host calls it after
// a script, as the HTML event loop runs microtasks).

#include "js_lib.h"

enum {
    P_PROMISE = NF_PROMISE, P_RESOLVE_FN, P_REJECT_FN, P_CAP_EXECUTOR,
    P_THEN, P_CATCH, P_FINALLY, P_S_RESOLVE, P_S_REJECT, P_ALL, P_ALL_SETTLED, P_ANY, P_RACE, P_WITH_RESOLVERS,
    P_TRY, P_SPECIES, P_ALL_KEYED, P_ALL_SETTLED_KEYED, P_ELEMENT, P_THEN_FINALLY, P_CATCH_FINALLY, P_VALUE_THUNK, P_THROWER,
    P_AWAIT_FULFILL, P_AWAIT_REJECT, P_AGG_ERROR,
    P_ASYNC_ITER_SELF, P_AG_NEXT, P_AG_THROW, P_AG_RETURN, P_AFS_NEXT, P_AFS_RETURN, P_AFS_THROW, P_UNWRAP,
    P_CLOSE_REJECT,
};

enum { JOB_FULFILL, JOB_REJECT, JOB_THENABLE };

// P_ELEMENT magic: what an element function of a combinator does
enum { EL_ALL, EL_SETTLED_OK, EL_SETTLED_ERR, EL_ANY };

static js_promise* as_promise(jsv v) {
    return jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_PROMISE ? (js_promise*) OBJ(v) : 0;
}

// the pending exception, cleared
static jsv take_exc(js_vm* vm) {
    jsv e = vm->exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    return e;
}

static jsv native(js_vm* vm, uint32_t id, uint32_t len, jsv s0, jsv s1, jsv s2, jsv s3) {
    jsv f = js_native_new(vm, id, 0, "", len);
    if (f == JSV_UNDEF) return f;
    js_native* n = (js_native*) OBJ(f);
    n->slots[0] = s0;
    n->slots[1] = s1;
    n->slots[2] = s2;
    n->slots[3] = s3;
    return f;
}

static int enqueue(js_vm* vm, int kind, jsv a, jsv b, jsv c, jsv d) {
    if (!jsv_is_obj(vm->jobs)) {
        vm->jobs = js_array_new(vm, 0);
        if (vm->jobs == JSV_UNDEF) return lib_oom(vm);
        vm->job_head = 0;
    }
    js_object* q = OBJ(vm->jobs);
    if (!js_array_push(vm, q, jsv_from_num(kind)) || !js_array_push(vm, q, a) || !js_array_push(vm, q, b) ||
        !js_array_push(vm, q, c) || !js_array_push(vm, q, d))
        return lib_oom(vm);
    return 0;
}

// a job calling f(arg), its outcome ignored (f settles what it must itself)
int js_enqueue_call(js_vm* vm, jsv f, jsv arg) {
    return enqueue(vm, JOB_FULFILL, f, JSV_UNDEF, JSV_UNDEF, arg);
}

// ---- settling ----

static int trigger(js_vm* vm, js_promise* p, bool reject, jsv v) {
    jsv r = p->reactions;
    p->reactions = JSV_UNDEF;
    if (!jsv_is_obj(r)) return 0;
    js_object* a = OBJ(r);
    for (uint32_t i = 0; i + 4 < a->elen; i += 5)
        if (enqueue(vm, reject ? JOB_REJECT : JOB_FULFILL, a->elems[i + (reject ? 4 : 3)], a->elems[i + 1],
                    a->elems[i + 2], v) < 0)
            return -1;
    return 0;
}

static int settle(js_vm* vm, js_promise* p, bool reject, jsv v) {
    p->state = reject ? JS_PROMISE_REJECTED : JS_PROMISE_FULFILLED;
    p->result = v;
    return trigger(vm, p, reject, v);
}

// the resolve function's steps (27.2.1.3.2) once it may still resolve
static int resolve_promise(js_vm* vm, jsv pv, jsv x) {
    js_promise* p = as_promise(pv);
    if (x == pv) {
        jsv e = js_make_error(vm, JS_ERR_TYPE, lib_str(vm, "Chaining cycle detected for promise"));
        return settle(vm, p, true, e);
    }
    if (!jsv_is_obj(x)) return settle(vm, p, false, x);
    jsv then;
    if (js_get(vm, x, lib_atom(vm, "then"), x, &then) < 0) {
        if (vm->interrupted) return -1;
        return settle(vm, p, true, take_exc(vm));
    }
    if (!js_is_callable(then)) return settle(vm, p, false, x);
    return enqueue(vm, JOB_THENABLE, pv, x, then, JSV_UNDEF);
}

int js_promise_settle(js_vm* vm, jsv p, bool reject, jsv v) {
    return reject ? settle(vm, as_promise(p), true, v) : resolve_promise(vm, p, v);
}

static int make_resolvers(js_vm* vm, jsv p, jsv* res, jsv* rej) {
    jsv rec = js_array_new(vm, 0);  // [already resolved]
    if (rec == JSV_UNDEF || !js_array_push(vm, OBJ(rec), JSV_FALSE)) return lib_oom(vm);
    *res = native(vm, P_RESOLVE_FN, 1, p, rec, JSV_UNDEF, JSV_UNDEF);
    *rej = native(vm, P_REJECT_FN, 1, p, rec, JSV_UNDEF, JSV_UNDEF);
    return *res == JSV_UNDEF || *rej == JSV_UNDEF ? lib_oom(vm) : 0;
}

static jsv promise_alloc(js_vm* vm, js_object* proto) {
    js_promise* p = (js_promise*) js_obj_new(vm, proto, JS_CLASS_PROMISE, sizeof(js_promise));
    if (!p) return JSV_UNDEF;
    p->state = JS_PROMISE_PENDING;
    p->result = JSV_UNDEF;
    p->reactions = JSV_UNDEF;
    return mk_obj(p);
}

jsv js_promise_new(js_vm* vm) {
    return promise_alloc(vm, vm->proto[JS_PROTO_PROMISE]);
}

// NewPromiseCapability(C): cap = promise, resolve, reject
static int new_capability(js_vm* vm, jsv c, jsv cap[3]) {
    if (!js_is_constructor(c)) return lib_type_error(vm, "Promise capability: not a constructor");
    jsv rec = js_array_new(vm, 0);
    if (rec == JSV_UNDEF || !js_array_push(vm, OBJ(rec), JSV_UNDEF) || !js_array_push(vm, OBJ(rec), JSV_UNDEF))
        return lib_oom(vm);
    jsv ex = native(vm, P_CAP_EXECUTOR, 2, rec, JSV_UNDEF, JSV_UNDEF, JSV_UNDEF);
    if (ex == JSV_UNDEF) return lib_oom(vm);
    jsv p;
    if (js_construct(vm, c, 1, &ex, c, &p) < 0) return -1;
    jsv res = OBJ(rec)->elems[0], rej = OBJ(rec)->elems[1];
    if (!js_is_callable(res) || !js_is_callable(rej)) return lib_type_error(vm, "Promise resolve or reject function is not callable");
    cap[0] = p;
    cap[1] = res;
    cap[2] = rej;
    return 0;
}

// PerformPromiseThen; cap NULL: no derived promise (await)
static int perform_then(js_vm* vm, js_promise* p, jsv on_ok, jsv on_err, const jsv* cap) {
    if (!js_is_callable(on_ok)) on_ok = JSV_UNDEF;
    if (!js_is_callable(on_err)) on_err = JSV_UNDEF;
    jsv cr = cap ? cap[1] : JSV_UNDEF, cj = cap ? cap[2] : JSV_UNDEF;
    p->handled = true;
    if (p->state == JS_PROMISE_FULFILLED) return enqueue(vm, JOB_FULFILL, on_ok, cr, cj, p->result);
    if (p->state == JS_PROMISE_REJECTED) return enqueue(vm, JOB_REJECT, on_err, cr, cj, p->result);
    if (!jsv_is_obj(p->reactions)) {
        p->reactions = js_array_new(vm, 0);
        if (p->reactions == JSV_UNDEF) return lib_oom(vm);
    }
    js_object* a = OBJ(p->reactions);
    if (!js_array_push(vm, a, cap ? cap[0] : JSV_UNDEF) || !js_array_push(vm, a, cr) || !js_array_push(vm, a, cj) ||
        !js_array_push(vm, a, on_ok) || !js_array_push(vm, a, on_err))
        return lib_oom(vm);
    return 0;
}

// PromiseResolve(C, x)
static int promise_resolve(js_vm* vm, jsv c, jsv x, jsv* out) {
    if (as_promise(x)) {
        jsv xc;
        if (js_get(vm, x, JS_A(vm, JS_ATOM_CONSTRUCTOR), x, &xc) < 0) return -1;
        if (xc == c) {
            *out = x;
            return 0;
        }
    }
    jsv cap[3], r;
    if (new_capability(vm, c, cap) < 0 || js_call(vm, cap[1], JSV_UNDEF, 1, &x, &r) < 0) return -1;
    *out = cap[0];
    return 0;
}

int js_promise_await(js_vm* vm, jsv v, jsv gen) {
    jsv p;
    if (promise_resolve(vm, mk_obj(vm->ctor[JS_PROTO_PROMISE]), v, &p) < 0) return -1;
    jsv ok = native(vm, P_AWAIT_FULFILL, 1, gen, JSV_UNDEF, JSV_UNDEF, JSV_UNDEF);
    jsv err = native(vm, P_AWAIT_REJECT, 1, gen, JSV_UNDEF, JSV_UNDEF, JSV_UNDEF);
    if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
    return perform_then(vm, as_promise(p), ok, err, 0);
}

int js_promise_react(js_vm* vm, jsv v, jsv on_ok, jsv on_err) {
    jsv p;
    if (promise_resolve(vm, mk_obj(vm->ctor[JS_PROTO_PROMISE]), v, &p) < 0) return -1;
    return perform_then(vm, as_promise(p), on_ok, on_err, 0);
}

// ---- jobs ----

static int run_job(js_vm* vm, int kind, jsv a, jsv b, jsv c, jsv d) {
    jsv r;
    if (kind == JOB_THENABLE) {
        jsv res, rej, args[2];
        if (make_resolvers(vm, a, &res, &rej) < 0) return -1;
        args[0] = res;
        args[1] = rej;
        if (js_call(vm, c, b, 2, args, &r) < 0) {
            if (vm->interrupted) return -1;
            jsv e = take_exc(vm);
            if (js_call(vm, rej, JSV_UNDEF, 1, &e, &r) < 0) return -1;
        }
        return 0;
    }
    bool abrupt = kind == JOB_REJECT;
    jsv v = d;
    if (a != JSV_UNDEF) {
        abrupt = false;
        if (js_call(vm, a, JSV_UNDEF, 1, &d, &v) < 0) {
            if (vm->interrupted) return -1;
            v = take_exc(vm);
            abrupt = true;
        }
    }
    jsv f = abrupt ? c : b;
    if (f == JSV_UNDEF) return 0;  // an await's reaction: no derived promise
    if (js_call(vm, f, JSV_UNDEF, 1, &v, &r) < 0) {
        if (vm->interrupted) return -1;
        take_exc(vm);  // HostReportErrors
    }
    return 0;
}

int js_run_jobs(js_vm* vm) {
    // a top-level entry like js_eval_script: the C stack is scanned from here down
    if (vm->nframes == 0) vm->stack_top = (uintptr_t) __builtin_frame_address(0);
    while (jsv_is_obj(vm->jobs) && vm->job_head + 4 < OBJ(vm->jobs)->elen) {
        js_object* q = OBJ(vm->jobs);
        jsv* e = q->elems + vm->job_head;
        int kind = (int) jsv_num(e[0]);
        jsv a = e[1], b = e[2], c = e[3], d = e[4];
        vm->job_head += 5;
        if (run_job(vm, kind, a, b, c, d) < 0) return -1;
        if (vm->interrupted) return -1;
        // a queue that keeps refilling itself: drop the done part now and then
        q = OBJ(vm->jobs);
        if (vm->job_head >= 5 * 4096 && vm->job_head * 2 >= q->elen) {
            uint32_t rest = q->elen - vm->job_head;
            for (uint32_t i = 0; i < rest; i++) q->elems[i] = q->elems[vm->job_head + i];
            q->elen = q->length = rest;
            vm->job_head = 0;
        }
    }
    if (jsv_is_obj(vm->jobs)) {
        OBJ(vm->jobs)->elen = 0;
        OBJ(vm->jobs)->length = 0;
    }
    vm->job_head = 0;
    return 0;
}

// ---- %AsyncFromSyncIteratorPrototype% ----

int js_async_from_sync(js_vm* vm, jsv iter, jsv next, jsv* out_iter, jsv* out_next) {
    js_for_in* a = (js_for_in*) js_obj_new(vm, vm->proto[JS_PROTO_ASYNC_FROM_SYNC], JS_CLASS_ASYNC_FROM_SYNC, sizeof(js_for_in));
    if (!a) return lib_oom(vm);
    a->obj = iter;
    a->keys = next;
    a->visited = JSV_UNDEF;
    *out_iter = mk_obj(a);
    return js_get(vm, *out_iter, JS_A(vm, JS_ATOM_NEXT), *out_iter, out_next);
}

// a promise of %Promise% with its resolving functions
static int internal_cap(js_vm* vm, jsv cap[3]) {
    cap[0] = js_promise_new(vm);
    if (cap[0] == JSV_UNDEF) return lib_oom(vm);
    return make_resolvers(vm, cap[0], &cap[1], &cap[2]);
}

// AsyncFromSyncIteratorContinuation
static int afs_continue(js_vm* vm, jsv result, const jsv* cap, jsv sync, bool close_on_reject) {
    jsv d, v, wrap, r;
    if (js_get(vm, result, JS_A(vm, JS_ATOM_DONE), result, &d) < 0) return -1;
    bool done = js_to_bool(d);
    if (js_get(vm, result, JS_A(vm, JS_ATOM_VALUE), result, &v) < 0) return -1;
    if (promise_resolve(vm, mk_obj(vm->ctor[JS_PROTO_PROMISE]), v, &wrap) < 0) {
        if (!done && close_on_reject && !vm->interrupted) js_iter_close(vm, sync, true);
        return -1;
    }
    jsv ok = native(vm, P_UNWRAP, 1, jsv_bool(done), JSV_UNDEF, JSV_UNDEF, JSV_UNDEF);
    jsv err = done || !close_on_reject ? JSV_UNDEF : native(vm, P_CLOSE_REJECT, 1, sync, JSV_UNDEF, JSV_UNDEF, JSV_UNDEF);
    if (ok == JSV_UNDEF) return lib_oom(vm);
    (void) r;
    return perform_then(vm, as_promise(wrap), ok, err, cap);
}

static int afs_method(js_vm* vm, uint32_t id, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    jsv cap[3], r, m;
    if (internal_cap(vm, cap) < 0) return -1;
    *out = cap[0];
    js_for_in* a = (js_for_in*) OBJ(this_val);
    jsv sync = a->obj;
    int st;
    if (id == P_AFS_NEXT) {
        st = js_call(vm, a->keys, sync, argc ? 1 : 0, argv, &r);
        if (st == 0 && !jsv_is_obj(r)) st = lib_type_error(vm, "Iterator result is not an object");
        if (st == 0) st = afs_continue(vm, r, cap, sync, true);
    } else {
        st = js_get(vm, sync, JS_A(vm, id == P_AFS_RETURN ? JS_ATOM_RETURN : JS_ATOM_THROW), sync, &m);
        if (st == 0 && jsv_is_nullish(m)) {
            if (id == P_AFS_RETURN) {
                jsv res = js_iter_result(vm, argc ? argv[0] : JSV_UNDEF, true);
                if (res == JSV_UNDEF) return lib_oom(vm);
                return js_call(vm, cap[1], JSV_UNDEF, 1, &res, &r);
            }
            // no throw method: the protocol was violated; close the iterator, then a TypeError
            st = js_iter_close(vm, sync, false);
            if (st == 0) st = lib_type_error(vm, "The iterator does not provide a 'throw' method");
        } else if (st == 0) {
            if (!js_is_callable(m)) st = lib_type_error(vm, "iterator method is not a function");
            else st = js_call(vm, m, sync, argc ? 1 : 0, argv, &r);
            if (st == 0 && !jsv_is_obj(r)) st = lib_type_error(vm, "Iterator result is not an object");
            if (st == 0) st = afs_continue(vm, r, cap, sync, id == P_AFS_THROW);
        }
    }
    if (st < 0) {
        if (vm->interrupted) return -1;
        jsv e = take_exc(vm);
        return js_call(vm, cap[2], JSV_UNDEF, 1, &e, &r);
    }
    return 0;
}

// ---- natives ----

static int species_ctor(js_vm* vm, jsv o, jsv* out) {
    jsv c, s;
    jsv def = mk_obj(vm->ctor[JS_PROTO_PROMISE]);
    if (js_get(vm, o, JS_A(vm, JS_ATOM_CONSTRUCTOR), o, &c) < 0) return -1;
    if (c == JSV_UNDEF) {
        *out = def;
        return 0;
    }
    if (!jsv_is_obj(c)) return lib_type_error(vm, "constructor is not an object");
    if (js_get(vm, c, vm->sym[JS_SYM_SPECIES], c, &s) < 0) return -1;
    if (jsv_is_nullish(s)) {
        *out = def;
        return 0;
    }
    if (!js_is_constructor(s)) return lib_type_error(vm, "species is not a constructor");
    *out = s;
    return 0;
}

static int invoke_then(js_vm* vm, jsv p, jsv a, jsv b, jsv* out) {
    jsv then, args[2] = {a, b};
    if (js_get(vm, p, lib_atom(vm, "then"), p, &then) < 0) return -1;
    if (!js_is_callable(then)) return lib_type_error(vm, "then is not a function");
    return js_call(vm, then, p, 2, args, out);
}

// an abrupt completion inside a combinator rejects its promise (IfAbruptRejectPromise)
static int reject_cap(js_vm* vm, const jsv* cap, jsv* out) {
    if (vm->interrupted) return -1;
    jsv e = take_exc(vm), r;
    if (js_call(vm, cap[2], JSV_UNDEF, 1, &e, &r) < 0) return -1;
    *out = cap[0];
    return 0;
}

static jsv settled_record(js_vm* vm, bool ok, jsv v) {
    jsv o = js_obj_plain(vm);
    if (o == JSV_UNDEF) return o;
    if (!js_define_value(vm, OBJ(o), lib_atom(vm, "status"), lib_str(vm, ok ? "fulfilled" : "rejected"), JS_P_DEFAULT) ||
        !js_define_value(vm, OBJ(o), lib_atom(vm, ok ? "value" : "reason"), v, JS_P_DEFAULT))
        return JSV_UNDEF;
    return o;
}

static jsv aggregate_error(js_vm* vm, jsv errors) {
    js_object* e = js_obj_new(vm, vm->proto[JS_PROTO_AGGREGATE_ERROR], JS_CLASS_ERROR, sizeof(js_object));
    if (!e || !js_define_value(vm, e, lib_atom(vm, "errors"), errors, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return JSV_UNDEF;
    return mk_obj(e);
}

// Promise.all / allSettled / any / race
static int combinator(js_vm* vm, uint32_t id, jsv c, jsv iterable, jsv* out) {
    jsv cap[3];
    if (new_capability(vm, c, cap) < 0) return -1;
    jsv presolve, iter, next;
    if (js_get(vm, c, lib_atom(vm, "resolve"), c, &presolve) < 0) return reject_cap(vm, cap, out);
    if (!js_is_callable(presolve)) {
        lib_type_error(vm, "Promise resolve is not callable");
        return reject_cap(vm, cap, out);
    }
    if (js_get_iterator(vm, iterable, &iter, &next) < 0) return reject_cap(vm, cap, out);
    jsv values = js_array_new(vm, 0);
    jsv rec = js_array_new(vm, 0);  // [remaining, resolve, reject]
    if (values == JSV_UNDEF || rec == JSV_UNDEF || !js_array_push(vm, OBJ(rec), jsv_from_num(1)) ||
        !js_array_push(vm, OBJ(rec), cap[1]) || !js_array_push(vm, OBJ(rec), cap[2]))
        return lib_oom(vm);
    for (uint32_t index = 0;; index++) {
        jsv v, np, r;
        bool done;
        if (js_iter_step(vm, iter, next, &v, &done) < 0) return reject_cap(vm, cap, out);
        if (done) break;
        if (js_call(vm, presolve, c, 1, &v, &np) < 0) goto close;
        if (id == P_RACE) {
            if (invoke_then(vm, np, cap[1], cap[2], &r) < 0) goto close;
            continue;
        }
        if (!js_array_push(vm, OBJ(values), JSV_UNDEF)) return lib_oom(vm);
        jsv flag = js_array_new(vm, 0);  // [already called], shared by an allSettled pair
        if (flag == JSV_UNDEF || !js_array_push(vm, OBJ(flag), JSV_FALSE)) return lib_oom(vm);
        jsv ok, err;
        jsv idx = jsv_from_num(index);
        if (id == P_ANY) {
            ok = cap[1];
            err = native(vm, P_ELEMENT, 1, values, rec, idx, flag);
            if (err != JSV_UNDEF) ((js_native*) OBJ(err))->magic = EL_ANY;
        } else {
            ok = native(vm, P_ELEMENT, 1, values, rec, idx, flag);
            if (ok != JSV_UNDEF) ((js_native*) OBJ(ok))->magic = id == P_ALL ? EL_ALL : EL_SETTLED_OK;
            err = cap[2];
            if (id == P_ALL_SETTLED) {
                err = native(vm, P_ELEMENT, 1, values, rec, idx, flag);
                if (err != JSV_UNDEF) ((js_native*) OBJ(err))->magic = EL_SETTLED_ERR;
            }
        }
        if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
        OBJ(rec)->elems[0] = jsv_from_num(jsv_num(OBJ(rec)->elems[0]) + 1);
        if (invoke_then(vm, np, ok, err, &r) < 0) goto close;
    }
    if (id != P_RACE) {
        double left = jsv_num(OBJ(rec)->elems[0]) - 1;
        OBJ(rec)->elems[0] = jsv_from_num(left);
        if (left == 0) {
            jsv r, x = values;
            if (id == P_ANY) {
                x = aggregate_error(vm, values);
                if (x == JSV_UNDEF) return lib_oom(vm);
            }
            if (js_call(vm, id == P_ANY ? cap[2] : cap[1], JSV_UNDEF, 1, &x, &r) < 0) return reject_cap(vm, cap, out);
        }
    }
    *out = cap[0];
    return 0;
close:
    if (vm->interrupted) return -1;
    js_iter_close(vm, iter, true);
    return reject_cap(vm, cap, out);
}

// CreateKeyedPromiseCombinatorResultObject: a null-prototype object of keys[i]: values[i]
static jsv keyed_result(js_vm* vm, jsv keys, jsv values) {
    js_object* o = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
    if (!o) return lib_oom(vm), JSV_UNDEF;
    for (uint32_t i = 0; i < OBJ(keys)->elen; i++)
        if (lib_create_data(vm, mk_obj(o), OBJ(keys)->elems[i], OBJ(values)->elems[i]) < 0) return JSV_UNDEF;
    return mk_obj(o);
}

// Promise.allKeyed / allSettledKeyed: the own enumerable properties of an object, awaited
static int keyed_combinator(js_vm* vm, uint32_t id, jsv c, jsv promises, jsv* out) {
    jsv cap[3];
    if (new_capability(vm, c, cap) < 0) return -1;
    jsv presolve, own;
    if (js_get(vm, c, lib_atom(vm, "resolve"), c, &presolve) < 0) return reject_cap(vm, cap, out);
    if (!js_is_callable(presolve)) {
        lib_type_error(vm, "Promise resolve is not callable");
        return reject_cap(vm, cap, out);
    }
    if (!jsv_is_obj(promises)) {
        lib_type_error(vm, "Promise.allKeyed: argument is not an object");
        return reject_cap(vm, cap, out);
    }
    if (js_own_keys(vm, OBJ(promises), &own, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return reject_cap(vm, cap, out);
    jsv values = js_array_new(vm, 0), keys = js_array_new(vm, 0);
    jsv rec = js_array_new(vm, 0);  // [remaining, resolve, reject, keys]
    if (values == JSV_UNDEF || keys == JSV_UNDEF || rec == JSV_UNDEF || !js_array_push(vm, OBJ(rec), jsv_from_num(1)) ||
        !js_array_push(vm, OBJ(rec), cap[1]) || !js_array_push(vm, OBJ(rec), cap[2]) || !js_array_push(vm, OBJ(rec), keys))
        return lib_oom(vm);
    for (uint32_t i = 0, index = 0; i < OBJ(own)->elen; i++) {
        jsv key = OBJ(own)->elems[i], v, np, r;
        js_desc d;
        int g = js_get_own(vm, OBJ(promises), key, &d);
        if (g < 0) return reject_cap(vm, cap, out);
        if (!g || !(d.attrs & JS_P_ENUMERABLE)) continue;
        if (js_get(vm, promises, key, promises, &v) < 0) return reject_cap(vm, cap, out);
        if (!js_array_push(vm, OBJ(keys), key) || !js_array_push(vm, OBJ(values), JSV_UNDEF)) return lib_oom(vm);
        if (js_call(vm, presolve, c, 1, &v, &np) < 0) return reject_cap(vm, cap, out);
        jsv flag = js_array_new(vm, 0);  // [already called], shared by an allSettledKeyed pair
        if (flag == JSV_UNDEF || !js_array_push(vm, OBJ(flag), JSV_FALSE)) return lib_oom(vm);
        jsv idx = jsv_from_num(index++);
        jsv ok = native(vm, P_ELEMENT, 1, values, rec, idx, flag), err = cap[2];
        if (ok != JSV_UNDEF) ((js_native*) OBJ(ok))->magic = id == P_ALL_KEYED ? EL_ALL : EL_SETTLED_OK;
        if (id == P_ALL_SETTLED_KEYED) {
            err = native(vm, P_ELEMENT, 1, values, rec, idx, flag);
            if (err != JSV_UNDEF) ((js_native*) OBJ(err))->magic = EL_SETTLED_ERR;
        }
        if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
        OBJ(rec)->elems[0] = jsv_from_num(jsv_num(OBJ(rec)->elems[0]) + 1);
        if (invoke_then(vm, np, ok, err, &r) < 0) return reject_cap(vm, cap, out);
    }
    double left = jsv_num(OBJ(rec)->elems[0]) - 1;
    OBJ(rec)->elems[0] = jsv_from_num(left);
    if (left == 0) {
        jsv r, x = keyed_result(vm, keys, values);
        if (x == JSV_UNDEF || js_call(vm, cap[1], JSV_UNDEF, 1, &x, &r) < 0) return reject_cap(vm, cap, out);
    }
    *out = cap[0];
    return 0;
}

static int element(js_vm* vm, js_native* f, jsv x, jsv* out) {
    js_object* flag = OBJ(f->slots[3]);
    *out = JSV_UNDEF;
    if (flag->elems[0] == JSV_TRUE) return 0;
    flag->elems[0] = JSV_TRUE;
    js_object* values = OBJ(f->slots[0]);
    js_object* rec = OBJ(f->slots[1]);
    uint32_t i = (uint32_t) jsv_num(f->slots[2]);
    jsv v = x;
    if (f->magic == EL_SETTLED_OK || f->magic == EL_SETTLED_ERR) {
        v = settled_record(vm, f->magic == EL_SETTLED_OK, x);
        if (v == JSV_UNDEF) return lib_oom(vm);
    }
    values->elems[i] = v;
    double left = jsv_num(rec->elems[0]) - 1;
    rec->elems[0] = jsv_from_num(left);
    if (left != 0) return 0;
    jsv r, res = mk_obj(values);
    if (rec->elen > 3) {  // a keyed combinator
        res = keyed_result(vm, rec->elems[3], res);
        if (res == JSV_UNDEF) return -1;
    }
    if (f->magic == EL_ANY) {
        res = aggregate_error(vm, res);
        if (res == JSV_UNDEF) return lib_oom(vm);
        return js_call(vm, rec->elems[2], JSV_UNDEF, 1, &res, &r);
    }
    return js_call(vm, rec->elems[1], JSV_UNDEF, 1, &res, &r);
}

int js_lib_promise_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0), a1 = ARG(1);
    switch (f->id) {
    case P_PROMISE: {
        if (new_target == JSV_UNDEF) return lib_type_error(vm, "Promise constructor cannot be invoked without 'new'");
        if (!js_is_callable(a0)) return lib_type_error(vm, "Promise resolver is not a function");
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_PROMISE, &proto) < 0) return -1;
        jsv p = promise_alloc(vm, proto);
        jsv res, rej, args[2], r;
        if (p == JSV_UNDEF) return lib_oom(vm);
        if (make_resolvers(vm, p, &res, &rej) < 0) return -1;
        args[0] = res;
        args[1] = rej;
        if (js_call(vm, a0, JSV_UNDEF, 2, args, &r) < 0) {
            if (vm->interrupted) return -1;
            jsv e = take_exc(vm);
            if (js_call(vm, rej, JSV_UNDEF, 1, &e, &r) < 0) return -1;
        }
        *out = p;
        return 0;
    }
    case P_RESOLVE_FN: case P_REJECT_FN: {
        js_object* rec = OBJ(f->slots[1]);
        if (rec->elems[0] == JSV_TRUE) return 0;
        rec->elems[0] = JSV_TRUE;
        if (f->id == P_REJECT_FN) return settle(vm, as_promise(f->slots[0]), true, a0);
        return resolve_promise(vm, f->slots[0], a0);
    }
    case P_CAP_EXECUTOR: {
        js_object* rec = OBJ(f->slots[0]);
        if (rec->elems[0] != JSV_UNDEF || rec->elems[1] != JSV_UNDEF) return lib_type_error(vm, "Promise executor has already been invoked");
        rec->elems[0] = a0;
        rec->elems[1] = a1;
        return 0;
    }
    case P_THEN: {
        js_promise* p = as_promise(this_val);
        if (!p) return lib_type_error(vm, "Promise.prototype.then called on a non-promise");
        jsv c, cap[3];
        if (species_ctor(vm, this_val, &c) < 0 || new_capability(vm, c, cap) < 0) return -1;
        if (perform_then(vm, as_promise(this_val), a0, a1, cap) < 0) return -1;
        *out = cap[0];
        return 0;
    }
    case P_CATCH: return invoke_then(vm, this_val, JSV_UNDEF, a0, out);
    case P_FINALLY: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Promise.prototype.finally called on a non-object");
        jsv c;
        if (species_ctor(vm, this_val, &c) < 0) return -1;
        jsv ok = a0, err = a0;
        if (js_is_callable(a0)) {
            ok = native(vm, P_THEN_FINALLY, 1, a0, c, JSV_UNDEF, JSV_UNDEF);
            err = native(vm, P_CATCH_FINALLY, 1, a0, c, JSV_UNDEF, JSV_UNDEF);
            if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
        }
        return invoke_then(vm, this_val, ok, err, out);
    }
    case P_THEN_FINALLY: case P_CATCH_FINALLY: {
        jsv r, p;
        if (js_call(vm, f->slots[0], JSV_UNDEF, 0, 0, &r) < 0) return -1;
        if (promise_resolve(vm, f->slots[1], r, &p) < 0) return -1;
        jsv thunk = native(vm, f->id == P_THEN_FINALLY ? P_VALUE_THUNK : P_THROWER, 0, a0, JSV_UNDEF, JSV_UNDEF, JSV_UNDEF);
        if (thunk == JSV_UNDEF) return lib_oom(vm);
        jsv then;  // Invoke(promise, "then", « thunk »): one argument
        if (js_get(vm, p, lib_atom(vm, "then"), p, &then) < 0) return -1;
        if (!js_is_callable(then)) return lib_type_error(vm, "then is not a function");
        return js_call(vm, then, p, 1, &thunk, out);
    }
    case P_VALUE_THUNK: *out = f->slots[0]; return 0;
    case P_THROWER: return js_throw(vm, f->slots[0]);
    case P_S_RESOLVE:
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Promise.resolve called on a non-object");
        return promise_resolve(vm, this_val, a0, out);
    case P_TRY: {
        // the callback's value goes through PromiseResolve (a promise of this constructor is returned as is)
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Promise.try called on a non-object");
        jsv v, cap[3], r;
        if (js_call(vm, a0, JSV_UNDEF, argc ? argc - 1 : 0, argv + (argc ? 1 : 0), &v) == 0)
            return promise_resolve(vm, this_val, v, out);
        if (vm->interrupted) return -1;
        v = take_exc(vm);
        if (new_capability(vm, this_val, cap) < 0 || js_call(vm, cap[2], JSV_UNDEF, 1, &v, &r) < 0) return -1;
        *out = cap[0];
        return 0;
    }
    case P_S_REJECT: case P_WITH_RESOLVERS: {
        jsv cap[3], r;
        if (new_capability(vm, this_val, cap) < 0) return -1;
        if (f->id == P_S_REJECT) {
            if (js_call(vm, cap[2], JSV_UNDEF, 1, &a0, &r) < 0) return -1;
        } else {
            jsv o = js_obj_plain(vm);
            if (o == JSV_UNDEF || !js_define_value(vm, OBJ(o), lib_atom(vm, "promise"), cap[0], JS_P_DEFAULT) ||
                !js_define_value(vm, OBJ(o), lib_atom(vm, "resolve"), cap[1], JS_P_DEFAULT) ||
                !js_define_value(vm, OBJ(o), lib_atom(vm, "reject"), cap[2], JS_P_DEFAULT))
                return lib_oom(vm);
            *out = o;
            return 0;
        }
        *out = cap[0];
        return 0;
    }
    case P_ALL: case P_ALL_SETTLED: case P_ANY: case P_RACE: return combinator(vm, f->id, this_val, a0, out);
    case P_ALL_KEYED: case P_ALL_SETTLED_KEYED: return keyed_combinator(vm, f->id, this_val, a0, out);
    case P_SPECIES: *out = this_val; return 0;
    case P_ELEMENT: return element(vm, f, a0, out);
    case P_AWAIT_FULFILL: case P_AWAIT_REJECT:
        return js_async_resume(vm, f->slots[0], f->id == P_AWAIT_REJECT, a0);
    case P_ASYNC_ITER_SELF: *out = this_val; return 0;
    case P_AG_NEXT: case P_AG_THROW: case P_AG_RETURN:
        return js_async_gen_request(vm, this_val, (int) (f->id - P_AG_NEXT), a0, out);
    case P_AFS_NEXT: case P_AFS_RETURN: case P_AFS_THROW:
        if (!jsv_is_obj(this_val) || OBJ(this_val)->h.cls != JS_CLASS_ASYNC_FROM_SYNC)
            return lib_type_error(vm, "not an async-from-sync iterator");
        return afs_method(vm, f->id, this_val, argc, argv, out);
    case P_UNWRAP:
        *out = js_iter_result(vm, a0, f->slots[0] == JSV_TRUE);
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    case P_CLOSE_REJECT:
        js_throw(vm, a0);
        js_iter_close(vm, f->slots[0], true);
        return -1;
    case P_AGG_ERROR: {
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target == JSV_UNDEF ? mk_obj(&f->o) : new_target, JS_PROTO_AGGREGATE_ERROR,
                                       &proto) < 0)
            return -1;
        js_object* o = js_obj_new(vm, proto, JS_CLASS_ERROR, sizeof(js_object));
        if (!o) return lib_oom(vm);
        *out = mk_obj(o);
        if (a1 != JSV_UNDEF) {
            jsv m;
            if (js_to_string(vm, a1, &m) < 0) return -1;
            if (!js_define_value(vm, o, JS_A(vm, JS_ATOM_MESSAGE), m, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return lib_oom(vm);
        }
        jsv opt = ARG(2);
        if (jsv_is_obj(opt)) {
            int h = js_has(vm, OBJ(opt), JS_A(vm, JS_ATOM_CAUSE));
            if (h < 0) return -1;
            if (h) {
                jsv cv;
                if (js_get(vm, opt, JS_A(vm, JS_ATOM_CAUSE), opt, &cv) < 0) return -1;
                if (!js_define_value(vm, o, JS_A(vm, JS_ATOM_CAUSE), cv, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return lib_oom(vm);
            }
        }
        jsv list = js_array_new(vm, 0), iter, next, v;
        bool done;
        if (list == JSV_UNDEF) return lib_oom(vm);
        if (js_get_iterator(vm, a0, &iter, &next) < 0) return -1;
        for (;;) {
            if (js_iter_step(vm, iter, next, &v, &done) < 0) return -1;
            if (done) break;
            if (!js_array_push(vm, OBJ(list), v)) return lib_oom(vm);
        }
        if (!js_define_value(vm, o, lib_atom(vm, "errors"), list, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return lib_oom(vm);
        return 0;
    }
    }
    return lib_type_error(vm, "unknown promise function");
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

bool js_lib_promise_init(js_vm* vm) {
    uint32_t wc = JS_P_WRITABLE | JS_P_CONFIGURABLE;
    js_object* p = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!p) return false;
    vm->proto[JS_PROTO_PROMISE] = p;
    js_object* c = lib_ctor(vm, "Promise", P_PROMISE, 1, JS_PROTO_PROMISE);
    if (!c) return false;
    FN(c, "all", P_ALL, 1);
    FN(c, "allSettled", P_ALL_SETTLED, 1);
    FN(c, "allKeyed", P_ALL_KEYED, 1);
    FN(c, "allSettledKeyed", P_ALL_SETTLED_KEYED, 1);
    FN(c, "any", P_ANY, 1);
    FN(c, "race", P_RACE, 1);
    FN(c, "reject", P_S_REJECT, 1);
    FN(c, "resolve", P_S_RESOLVE, 1);
    FN(c, "try", P_TRY, 1);
    FN(c, "withResolvers", P_WITH_RESOLVERS, 0);
    if (!lib_getter(vm, c, vm->sym[JS_SYM_SPECIES], "get [Symbol.species]", P_SPECIES)) return false;
    FN(p, "then", P_THEN, 2);
    FN(p, "catch", P_CATCH, 1);
    FN(p, "finally", P_FINALLY, 1);
    if (!js_define_value(vm, p, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "Promise"), JS_P_CONFIGURABLE)) return false;

    // AggregateError
    js_object* ap = js_obj_new(vm, vm->proto[JS_PROTO_ERROR], JS_CLASS_OBJECT, sizeof(js_object));
    if (!ap) return false;
    vm->proto[JS_PROTO_AGGREGATE_ERROR] = ap;
    js_object* ac = lib_ctor(vm, "AggregateError", P_AGG_ERROR, 2, JS_PROTO_AGGREGATE_ERROR);
    if (!ac) return false;
    ac->proto = vm->ctor[JS_PROTO_ERROR];
    if (!lib_val(vm, ap, "name", lib_str(vm, "AggregateError"), wc) || !lib_val(vm, ap, "message", JS_A(vm, JS_ATOM_EMPTY), wc))
        return false;

    // %AsyncFunction.prototype%
    js_object* afp = js_obj_new(vm, vm->proto[JS_PROTO_FUNCTION], JS_CLASS_OBJECT, sizeof(js_object));
    if (!afp) return false;
    vm->proto[JS_PROTO_ASYNC_FUNCTION] = afp;
    if (!js_define_value(vm, afp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "AsyncFunction"), JS_P_CONFIGURABLE))
        return false;

    // %AsyncIteratorPrototype%, %AsyncGeneratorPrototype%, %AsyncGeneratorFunction.prototype%,
    // %AsyncFromSyncIteratorPrototype%
    js_object* aip = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    js_object* agp = aip ? js_obj_new(vm, aip, JS_CLASS_OBJECT, sizeof(js_object)) : 0;
    js_object* agfp = js_obj_new(vm, vm->proto[JS_PROTO_FUNCTION], JS_CLASS_OBJECT, sizeof(js_object));
    js_object* afsp = aip ? js_obj_new(vm, aip, JS_CLASS_OBJECT, sizeof(js_object)) : 0;
    if (!agp || !agfp || !afsp) return false;
    vm->proto[JS_PROTO_ASYNC_ITERATOR] = aip;
    vm->proto[JS_PROTO_ASYNC_GENERATOR] = agp;
    vm->proto[JS_PROTO_ASYNC_GENERATOR_FUNCTION] = agfp;
    vm->proto[JS_PROTO_ASYNC_FROM_SYNC] = afsp;
    if (lib_fn_key(vm, aip, vm->sym[JS_SYM_ASYNC_ITERATOR], "[Symbol.asyncIterator]", P_ASYNC_ITER_SELF, 0, wc) == JSV_UNDEF)
        return false;
    FN(agp, "next", P_AG_NEXT, 1);
    FN(agp, "return", P_AG_RETURN, 1);
    FN(agp, "throw", P_AG_THROW, 1);
    FN(afsp, "next", P_AFS_NEXT, 1);
    FN(afsp, "return", P_AFS_RETURN, 1);
    FN(afsp, "throw", P_AFS_THROW, 1);
    return js_define_value(vm, agp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "AsyncGenerator"), JS_P_CONFIGURABLE) &&
           js_define_value(vm, agp, JS_A(vm, JS_ATOM_CONSTRUCTOR), mk_obj(agfp), JS_P_CONFIGURABLE) &&
           js_define_value(vm, agfp, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(agp), JS_P_CONFIGURABLE) &&
           js_define_value(vm, agfp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "AsyncGeneratorFunction"),
                           JS_P_CONFIGURABLE);
}
