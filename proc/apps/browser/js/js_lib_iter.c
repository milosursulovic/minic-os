// The Iterator constructor and the iterator helpers (ECMAScript 27.1.3 -
// 27.1.4, iterator helpers + Iterator.concat). A helper is a native state
// machine (js_iter_helper) rather than the spec's abstract closure: next()
// runs one step, return() closes what it wraps; a re-entrant call while a
// callback runs is a TypeError, as for a running generator.

#include "js_lib.h"

enum {
    I_ITERATOR = NF_ITER, I_FROM, I_CONCAT, I_ZIP, I_ZIP_KEYED, I_TAG_GET, I_TAG_SET, I_CTOR_GET, I_CTOR_SET,
    I_MAP, I_FILTER, I_TAKE, I_DROP, I_FLAT_MAP, I_REDUCE, I_TO_ARRAY, I_FOR_EACH, I_SOME, I_EVERY, I_FIND,
    I_CHUNKS, I_WINDOWS, I_INCLUDES, I_JOIN,
    I_HELPER_NEXT, I_HELPER_RETURN, I_WRAP_NEXT, I_WRAP_RETURN,
};

enum { H_MAP, H_FILTER, H_TAKE, H_DROP, H_FLAT_MAP, H_CONCAT, H_CHUNKS, H_WINDOWS, H_ZIP };
enum { Z_SHORTEST, Z_LONGEST, Z_STRICT };
// a zip helper's fn: [iters (iterator, next pairs; null once done in "longest"), open flags,
// padding (or undefined), keys (zipKeyed; else undefined)]; counter: the mode
enum { ZS_ITERS, ZS_OPEN, ZS_PADDING, ZS_KEYS, ZS_SIZE };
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

// a step that reads done but not the value (drop's skipped results): 1 more, 0 done
static int step_skip(js_vm* vm, jsv iter, jsv next) {
    jsv r, d;
    if (js_call(vm, next, iter, 0, 0, &r) < 0) return -1;
    if (!jsv_is_obj(r)) return lib_type_error(vm, "iterator result is not an object");
    if (js_get(vm, r, JS_A(vm, JS_ATOM_DONE), r, &d) < 0) return -1;
    return js_to_bool(d) ? 0 : 1;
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

// ---- Iterator.zip / zipKeyed ----

// IteratorCloseAll(open iterators of list, completion), last first: throwing keeps the pending
// exception; a normal completion becomes the first close's error. -1 when it ends abrupt.
static int close_all(js_vm* vm, jsv iters, jsv open, bool throwing) {
    js_object* it = OBJ(iters);
    js_object* op = OBJ(open);
    for (uint32_t i = op->elen; i-- > 0;) {
        if (op->elems[i] != JSV_TRUE) continue;
        op->elems[i] = JSV_FALSE;
        if (throwing) {
            if (vm->interrupted) return -1;
            js_iter_close(vm, it->elems[2 * i], true);
        } else if (js_iter_close(vm, it->elems[2 * i], false) < 0) {
            if (vm->interrupted) return -1;
            throwing = true;
        }
    }
    return throwing ? -1 : 0;
}

static int zip_next(js_vm* vm, js_iter_helper* h, jsv* out) {
    js_object* st = OBJ(h->fn);
    jsv iters = st->elems[ZS_ITERS], open = st->elems[ZS_OPEN];
    uint32_t n = OBJ(open)->elen;
    if (n == 0) return 0;
    jsv results = js_array_new(vm, 0);
    if (results == JSV_UNDEF) return lib_oom(vm);
    for (uint32_t i = 0; i < n; i++) {
        jsv iter = OBJ(iters)->elems[2 * i], v;
        if (iter == JSV_NULL) {
            v = OBJ(st->elems[ZS_PADDING])->elems[i];
        } else {
            int r = step(vm, iter, OBJ(iters)->elems[2 * i + 1], &v);
            if (r < 0) {
                OBJ(open)->elems[i] = JSV_FALSE;
                return close_all(vm, iters, open, true);
            }
            if (!r) {
                OBJ(open)->elems[i] = JSV_FALSE;
                if (h->counter == Z_SHORTEST) return close_all(vm, iters, open, false) < 0 ? -1 : 0;
                if (h->counter == Z_STRICT) {
                    if (i != 0) {
                        lib_type_error(vm, "Iterator.zip: iterators of different lengths (strict)");
                        return close_all(vm, iters, open, true);
                    }
                    for (uint32_t k = 1; k < n; k++) {
                        int s2 = step_skip(vm, OBJ(iters)->elems[2 * k], OBJ(iters)->elems[2 * k + 1]);
                        if (s2 < 0) {
                            OBJ(open)->elems[k] = JSV_FALSE;
                            return close_all(vm, iters, open, true);
                        }
                        if (s2 == 0) {
                            OBJ(open)->elems[k] = JSV_FALSE;
                        } else {
                            lib_type_error(vm, "Iterator.zip: iterators of different lengths (strict)");
                            return close_all(vm, iters, open, true);
                        }
                    }
                    return 0;
                }
                // longest: padding from now on, done once every iterator is
                bool any = false;
                for (uint32_t k = 0; k < n; k++) any = any || OBJ(open)->elems[k] == JSV_TRUE;
                if (!any) return 0;
                OBJ(iters)->elems[2 * i] = JSV_NULL;
                v = OBJ(st->elems[ZS_PADDING])->elems[i];
            }
        }
        if (!js_array_push(vm, OBJ(results), v)) return lib_oom(vm);
    }
    jsv keys = st->elems[ZS_KEYS];
    if (keys != JSV_UNDEF) {
        js_object* o = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
        if (!o) return lib_oom(vm);
        for (uint32_t i = 0; i < n; i++)
            if (lib_create_data(vm, mk_obj(o), OBJ(keys)->elems[i], OBJ(results)->elems[i]) < 0) return -1;
        results = mk_obj(o);
    }
    *out = results;
    return 1;
}

// Iterator.zip(iterables, options) / Iterator.zipKeyed(iterables, options)
static int zip(js_vm* vm, bool keyed, jsv iterables, jsv options, jsv* out) {
    if (!jsv_is_obj(iterables)) return lib_type_error(vm, "Iterator.zip: iterables is not an object");
    int mode = Z_SHORTEST;
    jsv padopt = JSV_UNDEF;
    if (options != JSV_UNDEF) {
        if (!jsv_is_obj(options)) return lib_type_error(vm, "Iterator.zip: options is not an object");
        jsv m;
        if (js_get(vm, options, lib_atom(vm, "mode"), options, &m) < 0) return -1;
        if (m != JSV_UNDEF) {
            if (jsv_is_str(m) && js_str_eq(m, lib_str(vm, "longest"))) mode = Z_LONGEST;
            else if (jsv_is_str(m) && js_str_eq(m, lib_str(vm, "strict"))) mode = Z_STRICT;
            else if (!jsv_is_str(m) || !js_str_eq(m, lib_str(vm, "shortest")))
                return lib_type_error(vm, "Iterator.zip: mode must be \"shortest\", \"longest\" or \"strict\"");
        }
        if (mode == Z_LONGEST) {
            if (js_get(vm, options, lib_atom(vm, "padding"), options, &padopt) < 0) return -1;
            if (padopt != JSV_UNDEF && !jsv_is_obj(padopt)) return lib_type_error(vm, "Iterator.zip: padding is not an object");
        }
    }
    jsv state = js_array_new(vm, 0), iters = js_array_new(vm, 0), open = js_array_new(vm, 0);
    jsv keys = keyed ? js_array_new(vm, 0) : JSV_UNDEF;
    if (state == JSV_UNDEF || iters == JSV_UNDEF || open == JSV_UNDEF || (keyed && keys == JSV_UNDEF)) return lib_oom(vm);
    if (keyed) {
        jsv own;
        if (js_own_keys(vm, OBJ(iterables), &own, JS_KEYS_STRINGS | JS_KEYS_SYMBOLS) < 0) return -1;
        for (uint32_t i = 0; i < OBJ(own)->elen; i++) {
            jsv key = OBJ(own)->elems[i], v, it, nx;
            js_desc d;
            int r = js_get_own(vm, OBJ(iterables), key, &d);
            if (r < 0) return close_all(vm, iters, open, true);
            if (!r || !(d.attrs & JS_P_ENUMERABLE)) continue;
            if (js_get(vm, iterables, key, iterables, &v) < 0) return close_all(vm, iters, open, true);
            if (v == JSV_UNDEF) continue;
            if (flattenable(vm, v, false, &it, &nx) < 0) return close_all(vm, iters, open, true);
            if (!js_array_push(vm, OBJ(keys), key) || !js_array_push(vm, OBJ(iters), it) ||
                !js_array_push(vm, OBJ(iters), nx) || !js_array_push(vm, OBJ(open), JSV_TRUE))
                return lib_oom(vm);
        }
    } else {
        jsv in_iter, in_next, v, it, nx;
        if (js_get_iterator(vm, iterables, &in_iter, &in_next) < 0) return -1;
        for (;;) {
            int r = step(vm, in_iter, in_next, &v);
            if (r < 0) return close_all(vm, iters, open, true);
            if (!r) break;
            if (flattenable(vm, v, false, &it, &nx) < 0) {  // IteratorCloseAll(« inputIter » + iters)
                close_all(vm, iters, open, true);
                if (!vm->interrupted) js_iter_close(vm, in_iter, true);
                return -1;
            }
            if (!js_array_push(vm, OBJ(iters), it) || !js_array_push(vm, OBJ(iters), nx) ||
                !js_array_push(vm, OBJ(open), JSV_TRUE))
                return lib_oom(vm);
        }
    }
    uint32_t n = OBJ(open)->elen;
    jsv padding = JSV_UNDEF;
    if (mode == Z_LONGEST) {
        padding = js_array_new(vm, 0);
        if (padding == JSV_UNDEF) return lib_oom(vm);
        if (padopt == JSV_UNDEF || keyed) {
            for (uint32_t i = 0; i < n; i++) {
                jsv v = JSV_UNDEF;
                if (padopt != JSV_UNDEF && js_get(vm, padopt, OBJ(keys)->elems[i], padopt, &v) < 0)
                    return close_all(vm, iters, open, true);
                if (!js_array_push(vm, OBJ(padding), v)) return lib_oom(vm);
            }
        } else {
            jsv pit, pnx, v;
            if (js_get_iterator(vm, padopt, &pit, &pnx) < 0) return close_all(vm, iters, open, true);
            bool using = true;
            for (uint32_t i = 0; i < n; i++) {
                v = JSV_UNDEF;
                if (using) {
                    int r = step(vm, pit, pnx, &v);
                    if (r < 0) return close_all(vm, iters, open, true);
                    if (!r) {
                        using = false;
                        v = JSV_UNDEF;
                    }
                }
                if (!js_array_push(vm, OBJ(padding), v)) return lib_oom(vm);
            }
            if (using && js_iter_close(vm, pit, false) < 0) return close_all(vm, iters, open, true);
        }
    }
    jsv init[ZS_SIZE] = {iters, open, padding, keys};
    for (int i = 0; i < ZS_SIZE; i++)
        if (!js_array_push(vm, OBJ(state), init[i])) return lib_oom(vm);
    jsv h = new_helper(vm, JS_PROTO_ITER_HELPER, JS_CLASS_ITER_HELPER, H_ZIP, JSV_UNDEF, JSV_UNDEF, state);
    if (h == JSV_UNDEF) return lib_oom(vm);
    ((js_iter_helper*) OBJ(h))->counter = mode;
    *out = h;
    return 0;
}

// ---- helper objects ----

static int helper_next(js_vm* vm, js_iter_helper* h, jsv* out) {
    if (h->state == HS_RUNNING) return lib_type_error(vm, "Iterator helper is already running");
    if (h->state == HS_DONE) return result(vm, JSV_UNDEF, true, out);
    uint8_t prev = h->state;
    h->state = HS_RUNNING;
    jsv v, r;
    int st;
    if (h->kind == H_ZIP) {
        jsv zr = JSV_UNDEF;
        int z = zip_next(vm, h, &zr);
        if (z <= 0) {
            h->state = HS_DONE;
            return z < 0 ? -1 : result(vm, JSV_UNDEF, true, out);
        }
        h->state = HS_SUSPENDED;
        return result(vm, zr, false, out);
    }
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
        if (h->kind == H_CHUNKS || h->kind == H_WINDOWS) {
            // limit: the size; windows: fn the current window, counter 1 for "allow-partial"
            bool win = h->kind == H_WINDOWS;
            jsv arr = win ? h->fn : JSV_UNDEF;
            if (arr == JSV_UNDEF) {
                arr = js_array_new(vm, 0);
                if (arr == JSV_UNDEF) {
                    lib_oom(vm);
                    goto fail;
                }
                if (win) h->fn = arr;
            }
            for (;;) {
                if (win && OBJ(arr)->elen == h->limit) {
                    // a full window slides by one
                    st = step(vm, h->iter, h->next, &v);
                    if (st < 0) goto fail;
                    if (!st) goto done;
                    js_object* a = OBJ(arr);
                    for (uint32_t i = 1; i < a->elen; i++) a->elems[i - 1] = a->elems[i];
                    a->elems[a->elen - 1] = v;
                    break;
                }
                st = step(vm, h->iter, h->next, &v);
                if (st < 0) goto fail;
                if (!st) {
                    uint32_t n = OBJ(arr)->elen;
                    // a partial last chunk; a partial window only when no window was full
                    if (n == 0 || (win && h->counter == 0)) goto done;
                    h->state = HS_DONE;
                    jsv last = win ? lib_array_from_list(vm, OBJ(arr)->elems, n) : arr;
                    if (last == JSV_UNDEF) return lib_oom(vm);
                    return result(vm, last, false, out);
                }
                if (!js_array_push(vm, OBJ(arr), v)) {
                    lib_oom(vm);
                    goto fail;
                }
                if (OBJ(arr)->elen == h->limit) break;
            }
            h->state = HS_SUSPENDED;
            if (win) {
                h->counter = 0;  // a full window was yielded: no partial one at the end
                arr = lib_array_from_list(vm, OBJ(arr)->elems, OBJ(arr)->elen);
                if (arr == JSV_UNDEF) return lib_oom(vm);
            }
            return result(vm, arr, false, out);
        }
        if (h->kind == H_DROP && prev == HS_START) {
            for (; h->limit > 0; h->limit != 1.0 / 0.0 ? h->limit-- : 0) {
                st = step_skip(vm, h->iter, h->next);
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
        // a suspended helper resumes to close what it wraps: running meanwhile (a re-entrant call
        // is a TypeError); one never started is completed first
        bool started = h->state != HS_START;
        h->state = started ? HS_RUNNING : HS_DONE;
        int r = 0;
        if (h->kind == H_ZIP) {
            js_object* st = OBJ(h->fn);
            r = close_all(vm, st->elems[ZS_ITERS], st->elems[ZS_OPEN], false);
        } else if (h->kind == H_CONCAT) {
            if (h->inner != JSV_UNDEF) r = js_iter_close(vm, h->inner, false);
        } else if (started && h->kind == H_FLAT_MAP && h->inner != JSV_UNDEF && js_iter_close(vm, h->inner, false) < 0) {
            r = close_throw(vm, h->iter);
        } else {
            r = js_iter_close(vm, h->iter, false);
        }
        h->state = HS_DONE;
        if (r < 0) return -1;
    }
    return result(vm, JSV_UNDEF, true, out);
}

// ---- Iterator.prototype methods ----

// a size or count argument, never coerced: an integral Number in [lo, hi] (hi may be Infinity);
// otherwise TypeError (not an integral finite Number) or RangeError, the iterator closed
static int count_arg(js_vm* vm, jsv o, jsv v, double lo, double hi, bool inf_ok, double* out) {
    double n = jsv_is_num(v) ? jsv_num(v) : 0.0 / 0.0;
    bool inf = n == 1.0 / 0.0 || n == -1.0 / 0.0;
    bool integral = n == n && (inf ? inf_ok : n == js_trunc(n));
    if (!jsv_is_num(v) || !integral) {
        lib_type_error(vm, "argument must be an integral Number");
        return close_throw(vm, o);
    }
    if (n < lo || (n > hi && !(inf_ok && n == 1.0 / 0.0))) {
        js_throw_error(vm, JS_ERR_RANGE, "argument is out of range");
        return close_throw(vm, o);
    }
    *out = n == 0 ? 0 : n;
    return 0;
}

static int proto_method(js_vm* vm, uint32_t id, jsv o, jsv fn, jsv init, uint32_t argc, jsv* out) {
    if (!jsv_is_obj(o)) return lib_type_error(vm, "Iterator.prototype method called on a non-object");
    double limit = 0, partial = 0;
    jsv sep = JSV_UNDEF;
    if (id == I_CHUNKS || id == I_WINDOWS) {
        if (count_arg(vm, o, fn, 1, 4294967295.0, false, &limit) < 0) return -1;
        if (id == I_WINDOWS && init != JSV_UNDEF) {
            bool full = jsv_is_str(init) && js_str_eq(init, lib_str(vm, "only-full"));
            partial = jsv_is_str(init) && js_str_eq(init, lib_str(vm, "allow-partial"));
            if (!full && !partial) {
                lib_type_error(vm, "undersized must be \"only-full\" or \"allow-partial\"");
                return close_throw(vm, o);
            }
        }
    } else if (id == I_INCLUDES) {
        if (init != JSV_UNDEF && count_arg(vm, o, init, 0, 9007199254740991.0, true, &limit) < 0) return -1;
    } else if (id == I_JOIN) {
        sep = lib_str(vm, ",");
        if (fn != JSV_UNDEF && js_to_string(vm, fn, &sep) < 0) return close_throw(vm, o);
    } else if (id == I_TAKE || id == I_DROP) {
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
    } else if (id != I_TO_ARRAY && id != I_CHUNKS && id != I_WINDOWS && !js_is_callable(fn)) {
        lib_type_error(vm, "Iterator.prototype method: argument is not a function");
        return close_throw(vm, o);
    }
    jsv next;
    if (js_get(vm, o, JS_A(vm, JS_ATOM_NEXT), o, &next) < 0) return -1;
    switch (id) {
    case I_CHUNKS: case I_WINDOWS: {
        jsv h = new_helper(vm, JS_PROTO_ITER_HELPER, JS_CLASS_ITER_HELPER, id == I_CHUNKS ? H_CHUNKS : H_WINDOWS, o, next,
                           JSV_UNDEF);
        if (h == JSV_UNDEF) return lib_oom(vm);
        ((js_iter_helper*) OBJ(h))->limit = limit;
        ((js_iter_helper*) OBJ(h))->counter = partial;
        *out = h;
        return 0;
    }
    case I_INCLUDES: {
        jsv v;
        for (double skipped = 0;; skipped++) {
            int st = step(vm, o, next, &v);
            if (st < 0) return -1;
            if (!st) {
                *out = JSV_FALSE;
                return 0;
            }
            if (skipped < limit) continue;
            if (js_same_value_zero(v, fn)) {
                if (js_iter_close(vm, o, false) < 0) return -1;
                *out = JSV_TRUE;
                return 0;
            }
        }
    }
    case I_JOIN: {
        jsv r = JS_A(vm, JS_ATOM_EMPTY), v, s;
        for (bool first = true;; first = false) {
            int st = step(vm, o, next, &v);
            if (st < 0) return -1;
            if (!st) break;
            s = JS_A(vm, JS_ATOM_EMPTY);
            if (!jsv_is_nullish(v) && js_to_string(vm, v, &s) < 0) return close_throw(vm, o);
            if (!first) r = js_str_concat(vm, r, sep);
            if (r != JSV_UNDEF) r = js_str_concat(vm, r, s);
            if (r == JSV_UNDEF) {
                js_throw_error(vm, JS_ERR_RANGE, "Invalid string length");
                return close_throw(vm, o);
            }
        }
        *out = r;
        return 0;
    }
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

static int ignoring_setter(js_vm* vm, jsv this_val, jsv key, jsv v) {
    return lib_ignoring_setter(vm, this_val, vm->proto[JS_PROTO_ITERATOR], key, v);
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
    case I_ZIP: case I_ZIP_KEYED: return zip(vm, f->id == I_ZIP_KEYED, a0, ARG(1), out);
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
    FN(c, "zip", I_ZIP, 1);
    FN(c, "zipKeyed", I_ZIP_KEYED, 1);
    static const char names[] = "map\0filter\0take\0drop\0flatMap\0reduce\0toArray\0forEach\0some\0every\0find\0"
                                "chunks\0windows\0includes\0join";
    static const uint8_t lens[] = {1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1};
    const char* n = names;
    for (uint32_t i = 0; i <= I_JOIN - I_MAP; i++) {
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
