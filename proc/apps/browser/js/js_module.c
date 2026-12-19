// Modules (ECMAScript 16.2): Source Text Module Records loaded through the
// host's hooks (vm->module_resolve / vm->module_fetch), linked (ResolveExport,
// InitializeEnvironment - a module's environment, its imports as indirect
// bindings to the exporting module's environment slots, function
// declarations hoisted by its init code) and evaluated with the top-level
// await algorithm (16.2.1.5.3: async modules, their parents waiting on
// counters, ordered by async evaluation). Loading is synchronous: a module
// and everything it imports is fetched before linking. Namespace objects
// are exotic (js_obj.c dispatches JS_CLASS_NAMESPACE here); dynamic
// import() and import.meta are OP_IMPORT_CALL / OP_IMPORT_META.

#include "js_lib.h"

enum { MD_UNLINKED, MD_LINKING, MD_LINKED, MD_EVALUATING, MD_EVALUATING_ASYNC, MD_EVALUATED };
enum { MOD_ASYNC_OK = NF_MODULE, MOD_ASYNC_ERR, MOD_DYN_OK, MOD_DYN_ERR, MOD_DYN_LOAD };

// desc fields (js_compile_module)
enum { D_REQUESTS, D_IMPORTS, D_LOCALS, D_INDIRECT, D_STARS, D_TLA };

static js_object* A(jsv v) {
    return (js_object*) jsv_ptr(v);
}

static js_module* M(jsv v) {
    return (js_module*) jsv_ptr(v);
}

static jsv field(js_module* m, int i) {
    return A(m->desc)->elems[i];
}

static jsv take_exc(js_vm* vm) {
    jsv e = vm->exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    return e;
}

static bool push(js_vm* vm, jsv arr, jsv v) {
    return js_array_push(vm, A(arr), v);
}

// ---- loading ----

static jsv registry(js_vm* vm) {
    if (!jsv_is_obj(vm->modules)) vm->modules = js_obj_plain(vm);
    return vm->modules;
}

// a fetched module's bytes as text: the Encoding Standard's UTF-8 decode (a
// BOM dropped, each maximal invalid subpart one U+FFFD)
static jsv utf8_decode(js_vm* vm, jsv bytes) {
    js_array_buffer* b = (js_array_buffer*) A(bytes);
    const uint8_t* s = b->data;
    uint64_t len = b->len, start = len >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF ? 3 : 0;
    if (len > 0x3FFFFFFF) return js_throw_error(vm, JS_ERR_RANGE, "module too large"), JSV_UNDEF;
    js_string* r = 0;
    uint32_t units = 0;
    for (int pass = 0; pass < 2; pass++) {  // count the code units, then write them
        if (pass && !(r = js_str_new(vm, units))) return lib_oom(vm), JSV_UNDEF;
        uint32_t n = 0;
        for (uint64_t i = start; i < len;) {
            uint32_t c = s[i++], need = 0, lo = 0x80, hi = 0xBF, cp = c;
            if (c >= 0xC2 && c <= 0xDF) need = 1, cp = c & 0x1F;
            else if (c >= 0xE0 && c <= 0xEF) need = 2, cp = c & 0xF, lo = c == 0xE0 ? 0xA0 : 0x80, hi = c == 0xED ? 0x9F : 0xBF;
            else if (c >= 0xF0 && c <= 0xF4) need = 3, cp = c & 7, lo = c == 0xF0 ? 0x90 : 0x80, hi = c == 0xF4 ? 0x8F : 0xBF;
            else if (c >= 0x80) cp = 0xFFFD;
            for (; need && i < len && s[i] >= lo && s[i] <= hi; need--, lo = 0x80, hi = 0xBF) cp = cp << 6 | (s[i++] & 0x3F);
            if (need) cp = 0xFFFD;
            if (cp >= 0x10000) {
                if (r) r->u[n] = (uint16_t) (0xD800 + ((cp - 0x10000) >> 10)), r->u[n + 1] = (uint16_t) (0xDC00 + (cp & 0x3FF));
                n += 2;
            } else {
                if (r) r->u[n] = (uint16_t) cp;
                n++;
            }
        }
        units = n;
    }
    return JSV_MK(JSV_TAG_STR, (uintptr_t) r);
}

// a synthetic module's default export (import ... with { type: T })
static int synthetic_value(js_vm* vm, js_module* m, jsv type, jsv bytes) {
    if (js_str_eq(type, js_intern_ascii(vm, "bytes"))) {
        // an immutable ArrayBuffer under a Uint8Array
        ((js_array_buffer*) A(bytes))->immutable = true;
        m->json = js_uint8_array_of(vm, bytes);
        return m->json == JSV_UNDEF ? -1 : 0;
    }
    jsv text = utf8_decode(vm, bytes);
    if (text == JSV_UNDEF) return -1;
    if (js_str_eq(type, js_intern_ascii(vm, "text"))) {
        m->json = text;
        return 0;
    }
    return js_json_parse(vm, text, &m->json);
}

static int load(js_vm* vm, jsv referrer, jsv spec, jsv type, js_module** out);

// a module's bytes: parsed, compiled (or made a synthetic module), registered
// under key, then its requests loaded
static int create(js_vm* vm, jsv url, jsv key, jsv type, jsv bytes, js_module** out) {
    js_module* m = (js_module*) js_obj_new(vm, 0, JS_CLASS_MODULE, sizeof(js_module));
    if (!m) return lib_oom(vm);
    m->url = url;
    m->desc = m->requested = m->imports = m->ns = m->meta = m->error = m->cap = m->async_parents = m->json = JSV_UNDEF;
    m->cycle_root = JSV_UNDEF;
    jsv mv = mk_obj(m);
    if (type != JSV_UNDEF) {
        if (synthetic_value(vm, m, type, bytes) < 0) return -1;
        m->synthetic = true;
    } else {
        jsv source = utf8_decode(vm, bytes);
        if (source == JSV_UNDEF) return -1;
        js_string* s = (js_string*) jsv_ptr(source);
        uint64_t cap = (uint64_t) s->len * 3 + 1;
        char* u8 = (char*) html_pages_alloc(cap);
        if (!u8) return lib_oom(vm);
        uint32_t n = js_str_to_wtf8(source, u8, (uint32_t) cap);
        js_program prog = {0};
        if (!js_parse((const uint8_t*) u8, n, JS_PARSE_MODULE | JS_PARSE_WTF8, &prog)) {
            jsv msg = lib_str(vm, prog.err);
            js_program_free(&prog);
            html_pages_free(u8, cap);
            return js_throw(vm, js_make_error(vm, JS_ERR_SYNTAX, msg));
        }
        const char* err = 0;
        js_code* body = 0;
        jsv desc = JSV_UNDEF;
        js_code* init = js_compile_module(vm, &prog, (const uint8_t*) u8, n, source, &body, &desc, &err);
        js_program_free(&prog);
        html_pages_free(u8, cap);
        if (!init) return js_throw_error(vm, JS_ERR_SYNTAX, err ? err : "compile error");
        m->init = init;
        m->body = body;
        m->desc = desc;
        m->has_tla = field(m, D_TLA) == JSV_TRUE;
    }
    if (!js_define_value(vm, A(registry(vm)), key, mv, JS_P_DEFAULT)) return lib_oom(vm);
    *out = m;
    if (m->synthetic) return 0;
    jsv reqs = field(m, D_REQUESTS);
    m->requested = js_array_new(vm, 0);
    if (m->requested == JSV_UNDEF) return lib_oom(vm);
    for (uint32_t i = 0; i + 1 < A(reqs)->elen; i += 2) {
        js_module* r;
        if (load(vm, url, A(reqs)->elems[i], A(reqs)->elems[i + 1], &r) < 0) {
            js_delete(vm, A(vm->modules), key, false);  // a later import tries again
            return -1;
        }
        if (!push(vm, m->requested, mk_obj(r))) return lib_oom(vm);
    }
    return 0;
}

// HostLoadImportedModule: the registry's record for the resolved specifier
// and type (undefined: JavaScript; null: an unsupported attribute key)
static int load(js_vm* vm, jsv referrer, jsv spec, jsv type, js_module** out) {
    if (type == JSV_NULL) return js_throw_error(vm, JS_ERR_SYNTAX, "unsupported import attribute");
    if (type != JSV_UNDEF && !js_str_eq(type, js_intern_ascii(vm, "json")) && !js_str_eq(type, js_intern_ascii(vm, "text")) &&
        !js_str_eq(type, js_intern_ascii(vm, "bytes")))
        return js_throw_error_v(vm, JS_ERR_TYPE, "unsupported module type ", type);
    if (!vm->module_resolve || !vm->module_fetch) return js_throw_error(vm, JS_ERR_TYPE, "modules are not supported here");
    jsv url, key, bytes, have;
    if (vm->module_resolve(vm, vm->module_ctx, referrer, spec, &url) < 0) return -1;
    if (js_to_string(vm, url, &url) < 0) return -1;
    key = url;
    if (type != JSV_UNDEF) {  // "<type> <url>": a URL has no space
        jsv sp = lib_str(vm, " ");
        if (sp == JSV_UNDEF || (key = js_str_concat(vm, type, sp)) == JSV_UNDEF || (key = js_str_concat(vm, key, url)) == JSV_UNDEF)
            return lib_oom(vm);
    }
    if (js_to_key(vm, key, &key) < 0) return -1;
    if (js_get(vm, registry(vm), key, registry(vm), &have) < 0) return -1;
    if (jsv_is_obj(have)) {
        *out = M(have);
        return 0;
    }
    if (vm->module_fetch(vm, vm->module_ctx, url, &bytes) < 0) return -1;
    if (!jsv_is_obj(bytes) || A(bytes)->h.cls != JS_CLASS_ARRAY_BUFFER)
        return js_throw_error(vm, JS_ERR_TYPE, "the host fetched no ArrayBuffer");
    return create(vm, url, key, type, bytes, out);
}

// ---- ResolveExport / GetExportedNames ----

typedef struct {
    js_module* mod;  // NULL: not found
    int64_t slot;    // the binding's environment slot; -1: the module's namespace
    bool ambiguous;
} resolution;

static bool same_res(resolution a, resolution b) {
    return a.mod == b.mod && a.slot == b.slot;
}

static resolution resolve_export(js_vm* vm, js_module* m, jsv name, jsv set) {
    resolution none = {0, 0, false};
    if (m->synthetic) {
        if (js_str_eq(name, js_intern_ascii(vm, "default"))) return (resolution) {m, 0, false};
        return none;
    }
    // circular import requests
    js_object* so = A(set);
    for (uint32_t i = 0; i + 1 < so->elen; i += 2)
        if (so->elems[i] == mk_obj(m) && js_str_eq(so->elems[i + 1], name)) return none;
    push(vm, set, mk_obj(m));
    push(vm, set, name);
    js_object* loc = A(field(m, D_LOCALS));
    for (uint32_t i = 0; i + 1 < loc->elen; i += 2)
        if (js_str_eq(loc->elems[i], name)) return (resolution) {m, (int64_t) jsv_num(loc->elems[i + 1]), false};
    js_object* ind = A(field(m, D_INDIRECT));
    for (uint32_t i = 0; i + 2 < ind->elen; i += 3) {
        if (!js_str_eq(ind->elems[i], name)) continue;
        js_module* im = M(A(m->requested)->elems[(uint32_t) jsv_num(ind->elems[i + 1])]);
        if (ind->elems[i + 2] == JSV_NULL) return (resolution) {im, -1, false};
        return resolve_export(vm, im, ind->elems[i + 2], set);
    }
    if (js_str_eq(name, js_intern_ascii(vm, "default"))) return none;
    resolution star = none;
    js_object* st = A(field(m, D_STARS));
    for (uint32_t i = 0; i < st->elen; i++) {
        js_module* im = M(A(m->requested)->elems[(uint32_t) jsv_num(st->elems[i])]);
        resolution r = resolve_export(vm, im, name, set);
        if (r.ambiguous) return r;
        if (!r.mod) continue;
        if (!star.mod) star = r;
        else if (!same_res(star, r)) return (resolution) {0, 0, true};
    }
    return star;
}

static resolution resolve(js_vm* vm, js_module* m, jsv name) {
    jsv set = js_array_new(vm, 0);
    if (set == JSV_UNDEF) return (resolution) {0, 0, false};
    return resolve_export(vm, m, name, set);
}

static bool has_name(jsv list, jsv name) {
    js_object* l = A(list);
    for (uint32_t i = 0; i < l->elen; i++)
        if (js_str_eq(l->elems[i], name)) return true;
    return false;
}

static int exported_names(js_vm* vm, js_module* m, jsv seen, jsv out) {
    for (uint32_t i = 0; i < A(seen)->elen; i++)
        if (A(seen)->elems[i] == mk_obj(m)) return 0;
    if (!push(vm, seen, mk_obj(m))) return lib_oom(vm);
    if (m->synthetic) return push(vm, out, js_intern_ascii(vm, "default")) ? 0 : lib_oom(vm);
    js_object* loc = A(field(m, D_LOCALS));
    for (uint32_t i = 0; i + 1 < loc->elen; i += 2)
        if (!has_name(out, loc->elems[i]) && !push(vm, out, loc->elems[i])) return lib_oom(vm);
    js_object* ind = A(field(m, D_INDIRECT));
    for (uint32_t i = 0; i + 2 < ind->elen; i += 3)
        if (!has_name(out, ind->elems[i]) && !push(vm, out, ind->elems[i])) return lib_oom(vm);
    js_object* st = A(field(m, D_STARS));
    for (uint32_t i = 0; i < st->elen; i++) {
        js_module* im = M(A(m->requested)->elems[(uint32_t) jsv_num(st->elems[i])]);
        jsv names = js_array_new(vm, 0);
        if (names == JSV_UNDEF || exported_names(vm, im, seen, names) < 0) return -1;
        for (uint32_t j = 0; j < A(names)->elen; j++) {
            jsv n = A(names)->elems[j];
            if (js_str_eq(n, js_intern_ascii(vm, "default")) || has_name(out, n)) continue;
            if (!push(vm, out, n)) return lib_oom(vm);
        }
    }
    return 0;
}

// ---- namespace objects ----

static int ns_of(js_vm* vm, js_module* m, jsv* out);

// the binding a resolution names, now
static int binding_value(js_vm* vm, resolution r, jsv name, jsv* out) {
    if (r.slot == -1) return ns_of(vm, r.mod, out);
    if (r.mod->synthetic) {
        *out = r.mod->json;
        return 0;
    }
    if (!r.mod->env) return js_throw_error_v(vm, JS_ERR_REFERENCE, "Cannot access before initialization: ", name);
    jsv v = r.mod->env->slots[r.slot];
    if (v == JSV_UNINIT) return js_throw_error_v(vm, JS_ERR_REFERENCE, "Cannot access before initialization: ", name);
    *out = v;
    return 0;
}

// GetModuleNamespace
static int ns_of(js_vm* vm, js_module* m, jsv* out) {
    if (jsv_is_obj(m->ns)) {
        *out = m->ns;
        return 0;
    }
    jsv all = js_array_new(vm, 0), seen = js_array_new(vm, 0), names = js_array_new(vm, 0);
    if (all == JSV_UNDEF || seen == JSV_UNDEF || names == JSV_UNDEF) return lib_oom(vm);
    if (exported_names(vm, m, seen, all) < 0) return -1;
    for (uint32_t i = 0; i < A(all)->elen; i++) {
        resolution r = resolve(vm, m, A(all)->elems[i]);
        if (r.mod && !r.ambiguous && !push(vm, names, A(all)->elems[i])) return lib_oom(vm);
    }
    // sorted by code units (insertion sort: export lists are short)
    js_object* na = A(names);
    for (uint32_t i = 1; i < na->elen; i++)
        for (uint32_t j = i; j > 0 && js_str_cmp(na->elems[j - 1], na->elems[j]) > 0; j--) {
            jsv t = na->elems[j];
            na->elems[j] = na->elems[j - 1];
            na->elems[j - 1] = t;
        }
    js_namespace* ns = (js_namespace*) js_obj_new(vm, 0, JS_CLASS_NAMESPACE, sizeof(js_namespace));
    if (!ns) return lib_oom(vm);
    ns->module = mk_obj(m);
    ns->names = names;
    if (!js_define_value(vm, &ns->o, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "Module"), 0)) return lib_oom(vm);
    ns->o.h.aux &= ~(uint32_t) JS_O_EXTENSIBLE;
    m->ns = mk_obj(&ns->o);
    *out = m->ns;
    return 0;
}

// the export name a (string) key is, or undefined
static jsv ns_name(js_vm* vm, js_object* o, jsv key) {
    if (jsv_is_sym(key)) return JSV_UNDEF;
    jsv s = key;
    if (jsv_is_num(key)) s = js_num_to_str(vm, jsv_num(key));
    if (s == JSV_UNDEF) return s;
    js_object* na = A(((js_namespace*) o)->names);
    for (uint32_t i = 0; i < na->elen; i++)
        if (js_str_eq(na->elems[i], s)) return na->elems[i];
    return JSV_UNDEF;
}

static int ns_value(js_vm* vm, js_object* o, jsv name, jsv* out) {
    resolution r = resolve(vm, M(((js_namespace*) o)->module), name);
    if (!r.mod) return js_throw_error_v(vm, JS_ERR_REFERENCE, "unresolvable export: ", name);
    return binding_value(vm, r, name, out);
}

// 1 found / 0 / -1; symbols: 2 (the ordinary method applies)
int js_ns_get_own(js_vm* vm, js_object* o, jsv key, js_desc* d) {
    if (jsv_is_sym(key)) return 2;
    jsv name = ns_name(vm, o, key);
    if (name == JSV_UNDEF) return 0;
    if (ns_value(vm, o, name, &d->value) < 0) return -1;
    d->attrs = JS_P_WRITABLE | JS_P_ENUMERABLE;
    d->has = JS_D_VALUE | JS_D_WRITABLE | JS_D_ENUMERABLE | JS_D_CONFIGURABLE;
    d->get = d->set = JSV_UNDEF;
    return 1;
}

int js_ns_define(js_vm* vm, js_object* o, jsv key, const js_desc* d, bool throw) {
    if (jsv_is_sym(key)) return 2;
    js_desc cur;
    int r = js_ns_get_own(vm, o, key, &cur);
    if (r < 0) return -1;
    bool ok = r == 1;
    if (ok && (d->has & JS_D_CONFIGURABLE) && (d->attrs & JS_P_CONFIGURABLE)) ok = false;
    if (ok && (d->has & JS_D_ENUMERABLE) && !(d->attrs & JS_P_ENUMERABLE)) ok = false;
    if (ok && (d->has & (JS_D_GET | JS_D_SET))) ok = false;
    if (ok && (d->has & JS_D_WRITABLE) && !(d->attrs & JS_P_WRITABLE)) ok = false;
    if (ok && (d->has & JS_D_VALUE)) ok = js_same_value(d->value, cur.value);
    if (!ok && throw) return js_throw_error(vm, JS_ERR_TYPE, "Cannot redefine a module namespace property");
    return ok;
}

int js_ns_has(js_vm* vm, js_object* o, jsv key) {
    if (jsv_is_sym(key)) return 2;
    return ns_name(vm, o, key) != JSV_UNDEF;
}

int js_ns_get(js_vm* vm, js_object* o, jsv key, jsv* out) {
    if (jsv_is_sym(key)) return 2;
    jsv name = ns_name(vm, o, key);
    if (name == JSV_UNDEF) {
        *out = JSV_UNDEF;
        return 0;
    }
    return ns_value(vm, o, name, out);
}

int js_ns_delete(js_vm* vm, js_object* o, jsv key, bool strict) {
    if (jsv_is_sym(key)) return 2;
    if (ns_name(vm, o, key) == JSV_UNDEF) return 1;
    return strict ? js_throw_error(vm, JS_ERR_TYPE, "Cannot delete a module namespace property") : 0;
}

// its export names as keys, then (ordinary) its symbols
int js_ns_own_keys(js_vm* vm, js_object* o, jsv arr) {
    js_object* na = A(((js_namespace*) o)->names);
    for (uint32_t i = 0; i < na->elen; i++) {
        jsv k;
        if (js_to_key(vm, na->elems[i], &k) < 0) return -1;
        if (!js_array_push(vm, A(arr), k)) return lib_oom(vm);
    }
    return 0;
}

// ---- linking ----

static int initialize_env(js_vm* vm, js_module* m) {
    if (m->synthetic || m->env) return 0;
    js_object* ind = A(field(m, D_INDIRECT));
    for (uint32_t i = 0; i + 2 < ind->elen; i += 3) {
        resolution r = resolve(vm, m, ind->elems[i]);
        if (!r.mod || r.ambiguous) return js_throw_error_v(vm, JS_ERR_SYNTAX, "unresolvable or ambiguous export: ", ind->elems[i]);
    }
    js_env* env = js_env_new(vm, JS_ENV_DECL, m->init->fenv_size, m->init->fenv_names, vm->global_env);
    if (!env) return lib_oom(vm);
    env->obj = mk_obj(m);  // the module, for its imports and import.meta
    m->imports = js_array_new(vm, 0);
    if (m->imports == JSV_UNDEF) return lib_oom(vm);
    js_object* im = A(field(m, D_IMPORTS));
    for (uint32_t i = 0; i + 2 < im->elen; i += 3) {
        js_module* target = M(A(m->requested)->elems[(uint32_t) jsv_num(im->elems[i])]);
        jsv name = im->elems[i + 1];
        uint32_t slot = (uint32_t) jsv_num(im->elems[i + 2]);
        if (name == JSV_NULL) {  // import * as x
            jsv ns;
            if (ns_of(vm, target, &ns) < 0) return -1;
            env->slots[slot] = ns;
            continue;
        }
        resolution r = resolve(vm, target, name);
        if (!r.mod || r.ambiguous) return js_throw_error_v(vm, JS_ERR_SYNTAX, "The requested module does not provide an export named ", name);
        // import slots in order: the record's list grows with them
        while (A(m->imports)->elen < 2 * slot + 2)
            if (!push(vm, m->imports, JSV_UNDEF)) return lib_oom(vm);
        if (r.slot == -1 || r.mod->synthetic) {
            jsv v;
            if (r.slot == -1 && ns_of(vm, r.mod, &v) < 0) return -1;
            A(m->imports)->elems[2 * slot] = r.slot == -1 ? v : mk_obj(r.mod);
            A(m->imports)->elems[2 * slot + 1] = jsv_from_num(r.slot == -1 ? -1 : -2);  // -2: a JSON module's value
        } else {
            A(m->imports)->elems[2 * slot] = mk_obj(r.mod);
            A(m->imports)->elems[2 * slot + 1] = jsv_from_num((double) r.slot);
        }
    }
    m->env = env;
    jsv out;
    if (js_run_module_code(vm, m->init, env, &out) < 0) {
        m->env = 0;
        return -1;
    }
    return 0;
}

static int inner_link(js_vm* vm, js_module* m, jsv stack, uint32_t* index) {
    if (m->status != MD_UNLINKED || m->synthetic) {
        if (m->synthetic) m->status = MD_EVALUATED;
        return 0;
    }
    m->status = MD_LINKING;
    m->dfs_index = m->dfs_anc = (*index)++;
    if (!push(vm, stack, mk_obj(m))) return lib_oom(vm);
    js_object* rq = A(m->requested);
    for (uint32_t i = 0; i < rq->elen; i++) {
        js_module* r = M(rq->elems[i]);
        if (inner_link(vm, r, stack, index) < 0) return -1;
        if (r->status == MD_LINKING && r->dfs_anc < m->dfs_anc) m->dfs_anc = r->dfs_anc;
    }
    if (initialize_env(vm, m) < 0) return -1;
    if (m->dfs_anc == m->dfs_index) {
        js_object* s = A(stack);
        for (;;) {
            js_module* x = M(s->elems[--s->elen]);
            s->length = s->elen;
            x->status = MD_LINKED;
            if (x == m) break;
        }
    }
    return 0;
}

static int link(js_vm* vm, js_module* m) {
    jsv stack = js_array_new(vm, 0);
    if (stack == JSV_UNDEF) return lib_oom(vm);
    uint32_t index = 0;
    if (inner_link(vm, m, stack, &index) < 0) {
        js_object* s = A(stack);
        for (uint32_t i = 0; i < s->elen; i++) {
            M(s->elems[i])->status = MD_UNLINKED;
            M(s->elems[i])->env = 0;
        }
        return -1;
    }
    return 0;
}

// ---- evaluation (with top-level await) ----

static jsv cycle_root(js_module* m) {
    return jsv_is_obj(m->cycle_root) ? m->cycle_root : mk_obj(m);
}

static int settle_cap(js_vm* vm, js_module* m, bool reject, jsv v) {
    if (!jsv_is_obj(m->cap)) return 0;
    return js_promise_settle(vm, m->cap, reject, v);
}

// ExecuteModule: the body; an async one gets its promise's reactions
static int execute(js_vm* vm, js_module* m) {
    jsv r;
    if (js_run_module_code(vm, m->body, m->env, &r) < 0) return -1;
    if (!m->has_tla) return 0;
    jsv ok = js_native_new(vm, MOD_ASYNC_OK, 0, "", 1), err = js_native_new(vm, MOD_ASYNC_ERR, 0, "", 1);
    if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
    ((js_native*) A(ok))->slots[0] = mk_obj(m);
    ((js_native*) A(err))->slots[0] = mk_obj(m);
    jsv then, args[2] = {ok, err}, ignored;
    if (js_get(vm, r, lib_atom(vm, "then"), r, &then) < 0) return -1;
    return js_call(vm, then, r, 2, args, &ignored);
}

static void set_async(js_vm* vm, js_module* m) {
    m->async_order = ++vm->async_order;
}

static int inner_eval(js_vm* vm, js_module* m, jsv stack, uint32_t* index) {
    if (m->status == MD_EVALUATING_ASYNC || m->status == MD_EVALUATED) {
        if (m->has_error) return js_throw(vm, m->error);
        return 0;
    }
    if (m->status == MD_EVALUATING) return 0;
    m->status = MD_EVALUATING;
    m->dfs_index = m->dfs_anc = (*index)++;
    m->pending = 0;
    if (!push(vm, stack, mk_obj(m))) return lib_oom(vm);
    js_object* rq = A(m->requested);
    for (uint32_t i = 0; i < rq->elen; i++) {
        js_module* r = M(rq->elems[i]);
        if (inner_eval(vm, r, stack, index) < 0) return -1;
        if (r->status == MD_EVALUATING) {
            if (r->dfs_anc < m->dfs_anc) m->dfs_anc = r->dfs_anc;
        } else {
            r = M(cycle_root(r));
            if (r->has_error) return js_throw(vm, r->error);
        }
        if (r->async_order) {
            m->pending++;
            if (!jsv_is_obj(r->async_parents)) r->async_parents = js_array_new(vm, 0);
            if (r->async_parents == JSV_UNDEF || !push(vm, r->async_parents, mk_obj(m))) return lib_oom(vm);
        }
    }
    if (m->pending > 0 || m->has_tla) {
        set_async(vm, m);
        if (m->pending == 0 && execute(vm, m) < 0) return -1;
    } else if (execute(vm, m) < 0) {
        return -1;
    }
    if (m->dfs_anc == m->dfs_index) {
        js_object* s = A(stack);
        for (;;) {
            js_module* x = M(s->elems[--s->elen]);
            s->length = s->elen;
            x->status = x->async_order ? MD_EVALUATING_ASYNC : MD_EVALUATED;
            x->cycle_root = mk_obj(m);
            if (x == m) break;
        }
    }
    return 0;
}

static void async_rejected(js_vm* vm, js_module* m, jsv err) {
    if (m->status == MD_EVALUATED) return;
    m->error = err;
    m->has_error = true;
    m->status = MD_EVALUATED;
    settle_cap(vm, m, true, err);  // before the parents: leaf-to-root order (16.2.1.5.3.5 steps 9-10)
    if (jsv_is_obj(m->async_parents)) {
        js_object* p = A(m->async_parents);
        for (uint32_t i = 0; i < p->elen; i++) async_rejected(vm, M(p->elems[i]), err);
    }
}

// GatherAvailableAncestors
static int gather(js_vm* vm, js_module* m, jsv list) {
    if (!jsv_is_obj(m->async_parents)) return 0;
    js_object* p = A(m->async_parents);
    for (uint32_t i = 0; i < p->elen; i++) {
        js_module* x = M(p->elems[i]);
        bool in = false;
        for (uint32_t j = 0; j < A(list)->elen && !in; j++) in = A(list)->elems[j] == mk_obj(x);
        if (in || M(cycle_root(x))->has_error) continue;
        if (--x->pending == 0) {
            if (!push(vm, list, mk_obj(x))) return lib_oom(vm);
            if (!x->has_tla && gather(vm, x, list) < 0) return -1;
        }
    }
    return 0;
}

static int async_fulfilled(js_vm* vm, js_module* m) {
    if (m->status == MD_EVALUATED) return 0;
    m->async_order = 0;
    m->status = MD_EVALUATED;
    settle_cap(vm, m, false, JSV_UNDEF);
    jsv list = js_array_new(vm, 0);
    if (list == JSV_UNDEF || gather(vm, m, list) < 0) return -1;
    js_object* l = A(list);
    for (uint32_t i = 1; i < l->elen; i++)  // by async evaluation order
        for (uint32_t j = i; j > 0 && M(l->elems[j - 1])->async_order > M(l->elems[j])->async_order; j--) {
            jsv t = l->elems[j];
            l->elems[j] = l->elems[j - 1];
            l->elems[j - 1] = t;
        }
    for (uint32_t i = 0; i < l->elen; i++) {
        js_module* x = M(l->elems[i]);
        if (x->status == MD_EVALUATED) continue;  // errored meanwhile
        if (x->has_tla) {
            if (execute(vm, x) < 0) {
                if (vm->interrupted) return -1;
                async_rejected(vm, x, take_exc(vm));
            }
            continue;
        }
        if (execute(vm, x) < 0) {
            if (vm->interrupted) return -1;
            async_rejected(vm, x, take_exc(vm));
            continue;
        }
        x->async_order = 0;
        x->status = MD_EVALUATED;
        settle_cap(vm, x, false, JSV_UNDEF);
    }
    return 0;
}

// Evaluate(): a promise for the module's evaluation
static int evaluate(js_vm* vm, js_module* m, jsv* out) {
    if (m->status == MD_EVALUATING_ASYNC || m->status == MD_EVALUATED) m = M(cycle_root(m));
    if (jsv_is_obj(m->cap)) {
        *out = m->cap;
        return 0;
    }
    m->cap = js_promise_new(vm);
    if (m->cap == JSV_UNDEF) return lib_oom(vm);
    *out = m->cap;
    if (m->synthetic) return js_promise_settle(vm, m->cap, false, JSV_UNDEF);
    jsv stack = js_array_new(vm, 0);
    if (stack == JSV_UNDEF) return lib_oom(vm);
    uint32_t index = 0;
    if (inner_eval(vm, m, stack, &index) < 0) {
        if (vm->interrupted) return -1;
        jsv e = take_exc(vm);
        js_object* s = A(stack);
        for (uint32_t i = 0; i < s->elen; i++) {
            js_module* x = M(s->elems[i]);
            x->status = MD_EVALUATED;
            x->error = e;
            x->has_error = true;
        }
        if (!m->has_error) {
            m->error = e;
            m->has_error = true;
            m->status = MD_EVALUATED;
        }
        return js_promise_settle(vm, m->cap, true, e);
    }
    if (!m->async_order) return js_promise_settle(vm, m->cap, false, JSV_UNDEF);
    return 0;
}

// ---- entry points ----

// a module graph from its entry: loaded, linked, evaluated; *out its promise
int js_module_run(js_vm* vm, jsv referrer, jsv spec, jsv* out) {
    js_module* m;
    if (vm->nframes == 0) vm->stack_top = (uintptr_t) __builtin_frame_address(0);
    if (js_to_string(vm, spec, &spec) < 0 || load(vm, referrer, spec, JSV_UNDEF, &m) < 0 || link(vm, m) < 0) return -1;
    return evaluate(vm, m, out);
}

// an inline module script: its bytes (an ArrayBuffer) at url, registered
// under key (unique per script: inline modules are not in the module map by
// URL); then like js_module_run
int js_module_run_source(js_vm* vm, jsv url, jsv key, jsv bytes, jsv* out) {
    js_module* m;
    if (vm->nframes == 0) vm->stack_top = (uintptr_t) __builtin_frame_address(0);
    if (js_to_key(vm, key, &key) < 0 || create(vm, url, key, JSV_UNDEF, bytes, &m) < 0 || link(vm, m) < 0) return -1;
    return evaluate(vm, m, out);
}

static js_module* module_at(js_env* env, uint32_t hops) {
    while (hops--) env = env->parent;
    return M(env->obj);
}

// import(): a promise of the namespace, every failure a rejection
// import()'s options: { with: { key: string, ... } }; only the key "type"
// is supported. *type: its value, or undefined
static int import_options(js_vm* vm, jsv opts, jsv* type) {
    *type = JSV_UNDEF;
    if (opts == JSV_UNDEF) return 0;
    if (!jsv_is_obj(opts)) return lib_type_error(vm, "import() options must be an object");
    jsv with, keys;
    if (js_get(vm, opts, lib_atom(vm, "with"), opts, &with) < 0) return -1;
    if (with == JSV_UNDEF) return 0;
    if (!jsv_is_obj(with)) return lib_type_error(vm, "import() options.with must be an object");
    if (js_own_keys(vm, A(with), &keys, JS_KEYS_STRINGS) < 0) return -1;
    bool unsupported = false;
    for (uint32_t i = 0; i < A(keys)->elen; i++) {
        jsv key = A(keys)->elems[i], v;
        js_desc d;
        int r = js_get_own(vm, A(with), key, &d);
        if (r < 0) return -1;
        if (!r || !(d.attrs & JS_P_ENUMERABLE)) continue;
        if (js_get(vm, with, key, with, &v) < 0) return -1;
        if (!jsv_is_str(v)) return lib_type_error(vm, "import attribute values must be strings");
        if (key != lib_atom(vm, "type")) unsupported = true;
        else *type = v;
    }
    if (unsupported) return lib_type_error(vm, "unsupported import attribute");
    return 0;
}

// import(): a promise of the namespace, every failure a rejection. The
// specifier and options are read now; loading, linking and evaluation run in
// a job, as a host's fetch completes later (never inside the evaluation that
// called import())
int js_import_call(js_vm* vm, js_env* env, uint32_t hops, jsv spec, jsv opts, jsv* out) {
    jsv cap = js_promise_new(vm);
    if (cap == JSV_UNDEF) return lib_oom(vm);
    *out = cap;
    jsv referrer = hops == 0xFFFF ? vm->script_url : module_at(env, hops)->url;
    jsv type;
    if (js_to_string(vm, spec, &spec) < 0 || import_options(vm, opts, &type) < 0) {
        if (vm->interrupted) return -1;
        return js_promise_settle(vm, cap, true, take_exc(vm));
    }
    jsv job = js_native_new(vm, MOD_DYN_LOAD, 0, "", 0);
    if (job == JSV_UNDEF) return lib_oom(vm);
    js_native* f = (js_native*) A(job);
    f->slots[0] = referrer;
    f->slots[1] = spec;
    f->slots[2] = type;
    f->slots[3] = cap;
    return js_enqueue_call(vm, job, JSV_UNDEF);
}

// the job: ContinueDynamicImport
static int dyn_load(js_vm* vm, js_native* f) {
    jsv cap = f->slots[3], p;
    js_module* m;
    if (load(vm, f->slots[0], f->slots[1], f->slots[2], &m) < 0 || link(vm, m) < 0 || evaluate(vm, m, &p) < 0) {
        if (vm->interrupted) return -1;
        return js_promise_settle(vm, cap, true, take_exc(vm));
    }
    jsv ok = js_native_new(vm, MOD_DYN_OK, 0, "", 1), err = js_native_new(vm, MOD_DYN_ERR, 0, "", 1);
    if (ok == JSV_UNDEF || err == JSV_UNDEF) return lib_oom(vm);
    ((js_native*) A(ok))->slots[0] = mk_obj(m);
    ((js_native*) A(ok))->slots[1] = cap;
    ((js_native*) A(err))->slots[1] = cap;
    return js_promise_react(vm, p, ok, err);  // PerformPromiseThen: never a then() user code replaced
}

int js_import_meta(js_vm* vm, js_env* env, uint32_t hops, jsv* out) {
    js_module* m = module_at(env, hops);
    if (!jsv_is_obj(m->meta)) {
        js_object* o = js_obj_new(vm, 0, JS_CLASS_OBJECT, sizeof(js_object));
        if (!o) return lib_oom(vm);
        m->meta = mk_obj(o);
        // HostGetImportMetaProperties: the HTML Standard's url
        if (vm->import_meta_url && !js_define_value(vm, o, lib_atom(vm, "url"), m->url, JS_P_DEFAULT))
            return lib_oom(vm);
    }
    *out = m->meta;
    return 0;
}

// an import binding's value (OP_GET_IMPORT)
int js_get_import(js_vm* vm, js_env* env, uint32_t hops, uint32_t idx, jsv name, jsv* out) {
    js_module* m = module_at(env, hops);
    js_object* im = A(m->imports);
    jsv src = im->elems[2 * idx];
    double slot = jsv_num(im->elems[2 * idx + 1]);
    if (slot == -1) {
        *out = src;
        return 0;
    }
    if (slot == -2) {
        *out = M(src)->json;
        return 0;
    }
    js_module* t = M(src);
    jsv v = t->env ? t->env->slots[(uint32_t) slot] : JSV_UNINIT;
    if (v == JSV_UNINIT) return js_throw_error_v(vm, JS_ERR_REFERENCE, "Cannot access before initialization: ", name);
    *out = v;
    return 0;
}

int js_lib_module_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    (void) this_val;
    (void) new_target;
    jsv a0 = ARG(0);
    *out = JSV_UNDEF;
    switch (f->id) {
    case MOD_ASYNC_OK: return async_fulfilled(vm, M(f->slots[0]));
    case MOD_ASYNC_ERR: async_rejected(vm, M(f->slots[0]), a0); return 0;
    case MOD_DYN_OK: {
        jsv ns;
        if (ns_of(vm, M(f->slots[0]), &ns) < 0) {
            if (vm->interrupted) return -1;
            return js_promise_settle(vm, f->slots[1], true, take_exc(vm));
        }
        return js_promise_settle(vm, f->slots[1], false, ns);
    }
    case MOD_DYN_ERR: return js_promise_settle(vm, f->slots[1], true, a0);
    case MOD_DYN_LOAD: return dyn_load(vm, f);
    }
    return lib_type_error(vm, "unknown module function");
}
