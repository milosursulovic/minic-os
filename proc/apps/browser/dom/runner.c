// Running a page's scripts: the HTML Standard's "prepare the script
// element" and "execute the script element" for classic and module
// scripts, the end of the parse (deferred scripts, DOMContentLoaded, async
// scripts, load). Everything is synchronous: an external script is fetched
// when it runs (a parser-blocking one at its end tag), a module graph is
// loaded through the VM's module hooks; async and dynamically inserted
// scripts run in order after the parse, before load. Module specifiers are
// URLs or start with /, ./ or ../ (no import maps).

#include "dom_js_impl.h"
#include "../js/scripts.h"

static double page_now(void* ctx) {
    return ((dom_page_js*) ctx)->host.now;
}

// a JS string as WTF-8 into b (from its start)
static bool to_wtf8(jsv s, hbuf* b) {
    uint64_t cap = (uint64_t) ((js_string*) jsv_ptr(s))->len * 3 + 1;
    b->len = 0;
    if (cap > 0x7FFFFFF0u || !hbuf_reserve(b, (uint32_t) cap)) return false;
    b->len = js_str_to_wtf8(s, (char*) b->p, (uint32_t) cap);
    return true;
}

static bool url_like(const char* s, uint32_t n) {
    if (n && s[0] == '/') return true;
    if (n >= 2 && s[0] == '.' && s[1] == '/') return true;
    if (n >= 3 && s[0] == '.' && s[1] == '.' && s[2] == '/') return true;
    // an absolute URL: scheme ":"
    uint32_t i = 0;
    while (i < n && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
                     (i && ((s[i] >= '0' && s[i] <= '9') || s[i] == '+' || s[i] == '-' || s[i] == '.'))))
        i++;
    return i > 0 && i < n && s[i] == ':';
}

// "resolve a module specifier" against the referrer's URL
static int mod_resolve(js_vm* vm, void* ctx, jsv referrer, jsv spec, jsv* url) {
    dom_page_js* pj = (dom_page_js*) ctx;
    hbuf base = {0}, sp = {0}, out = {0};
    int r = -1;
    if (!to_wtf8(spec, &sp) || (jsv_is_str(referrer) && !to_wtf8(referrer, &base))) {
        r = lib_oom(vm);
    } else if (!url_like((const char*) sp.p, sp.len) || pj->host.resolve == NULL ||
               !pj->host.resolve(pj->host.ctx, jsv_is_str(referrer) ? (const char*) base.p : NULL, base.len,
                                 (const char*) sp.p, sp.len, &out) ||
               out.failed) {
        r = js_throw_error_v(vm, JS_ERR_TYPE, "Failed to resolve module specifier ", spec);
    } else if ((*url = js_str_from_utf8(vm, (const char*) out.p, out.len)) == JSV_UNDEF) {
        r = lib_oom(vm);
    } else {
        r = 0;
    }
    hbuf_free(&base);
    hbuf_free(&sp);
    hbuf_free(&out);
    return r;
}

static int mod_fetch(js_vm* vm, void* ctx, jsv url, jsv* bytes) {
    dom_page_js* pj = (dom_page_js*) ctx;
    hbuf u = {0};
    if (!to_wtf8(url, &u)) return lib_oom(vm);
    const uint8_t* body = NULL;
    uint32_t len = 0;
    bool ok = pj->host.fetch && pj->host.fetch(pj->host.ctx, (const char*) u.p, u.len, &body, &len);
    hbuf_free(&u);
    if (!ok) return js_throw_error_v(vm, JS_ERR_TYPE, "Failed to fetch module ", url);
    pj->st.external++;
    *bytes = js_array_buffer_from(vm, body, len);
    if (pj->host.release) pj->host.release(pj->host.ctx, body, len);
    return *bytes == JSV_UNDEF ? lib_oom(vm) : 0;
}

dom_page_js* dom_js_new(dom_document* doc, const dom_script_host* host, hbuf* console) {
    dom_page_js* pj = (dom_page_js*) html_pages_alloc(sizeof(dom_page_js));
    js_vm* vm = (js_vm*) html_pages_alloc(sizeof(js_vm));
    if (pj == NULL || vm == NULL) {
        if (pj) html_pages_free(pj, sizeof(dom_page_js));
        if (vm) html_pages_free(vm, sizeof(js_vm));
        return NULL;
    }
    uint8_t* z = (uint8_t*) pj;
    for (size_t i = 0; i < sizeof(dom_page_js); i++) z[i] = 0;
    z = (uint8_t*) vm;
    for (size_t i = 0; i < sizeof(js_vm); i++) z[i] = 0;
    pj->doc = doc;
    pj->host = *host;
    pj->console = console;
    pj->vm = vm;
    if (!js_vm_init(vm)) {
        html_pages_free(vm, sizeof(js_vm));
        html_pages_free(pj, sizeof(dom_page_js));
        return NULL;
    }
    vm->now = page_now;
    vm->now_ctx = pj;
    vm->step_limit = host->step_limit ? host->step_limit : DOM_JS_STEPS;
    vm->module_resolve = mod_resolve;
    vm->module_fetch = mod_fetch;
    vm->module_ctx = pj;
    vm->import_meta_url = true;
    vm->no_gc++;  // nothing below is rooted until the roots array is
    vm->script_url = js_str_from_utf8(vm, host->url ? host->url : "", host->url ? host->url_len : 0);
    bool ok = vm->script_url != JSV_UNDEF && dom_bind_init(pj);
    vm->no_gc--;
    if (!ok) {
        dom_js_free(pj);
        return NULL;
    }
    return pj;
}

void dom_js_free(dom_page_js* pj) {
    if (pj == NULL) return;
    js_vm* vm = pj->vm;
    if (pj->roots) {
        // every wrapper is in the roots: no node keeps a dangling value
        double n = 0;
        if (lib_length(vm, mk_obj(pj->roots), &n) == 0) {
            for (uint32_t i = 0; i < (uint32_t) n; i++) {
                jsv v;
                if (lib_get_index(vm, mk_obj(pj->roots), i, &v) < 0) break;
                if (jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_HOST && ((js_host*) OBJ(v))->kind == HK_NODE)
                    ((dom_node*) ((js_host*) OBJ(v))->ptr)->js = 0;
            }
        }
    }
    js_vm_free(vm);
    html_pages_free(vm, sizeof(js_vm));
    hbuf_free(&pj->scratch);
    hbuf_free(&pj->tmp);
    hbuf_free(&pj->out);
    hbuf_free(&pj->stack);
    hbuf_free(&pj->cps);
    arena_free(&pj->sel_mem);
    css_lex_scratch_free(&pj->lex);
    hbuf_free(&pj->deferred);
    hbuf_free(&pj->later);
    html_pages_free(pj, sizeof(dom_page_js));
}

const dom_js_stats* dom_js_get_stats(const dom_page_js* pj) {
    return &pj->st;
}

// after a script's run failed: an uncatchable stop ends every script of
// the page, anything else is reported
static void failed(dom_page_js* pj, jsv exc) {
    js_vm* vm = pj->vm;
    if (vm->interrupted || vm->out_of_memory) {
        pj->st.stopped = true;
        vm->interrupted = true;
    } else {
        dom_report(pj, exc);
    }
}

// "execute the script element" for a classic script with this source
static void execute(dom_page_js* pj, dom_node* el, const uint8_t* src, uint32_t len) {
    js_vm* vm = pj->vm;
    if (vm->interrupted) return;
    if (pj->depth >= DOM_SCRIPT_NESTING) {  // scripts inserting scripts: each one deeper on the C stack
        js_throw_error(vm, JS_ERR_RANGE, "Maximum script nesting depth exceeded");
        dom_report(pj, dom_take_exc(vm));
        return;
    }
    dom_node* saved = pj->current_script;
    pj->current_script = el;
    pj->st.run++;
    bool top = vm->nframes == 0;
    pj->depth++;
    js_result r = js_eval_script(vm, src, len, false);
    pj->depth--;
    pj->current_script = saved;
    if (r.ok && top && js_run_jobs(vm) < 0) {
        r.ok = false;
        r.value = dom_take_exc(vm);
    }
    if (!r.ok) failed(pj, r.value);
}

// a module script: its graph loaded, linked and evaluated; a rejected
// evaluation is reported once the jobs ran
static void run_module(dom_page_js* pj, dom_node* el) {
    js_vm* vm = pj->vm;
    if (vm->interrupted) return;
    if (pj->depth >= DOM_SCRIPT_NESTING) {
        js_throw_error(vm, JS_ERR_RANGE, "Maximum script nesting depth exceeded");
        dom_report(pj, dom_take_exc(vm));
        return;
    }
    pj->st.run++;
    pj->st.modules++;
    dom_node* saved = pj->current_script;
    pj->current_script = NULL;  // currentScript is null in modules
    bool top = vm->nframes == 0;
    const dom_attr* src = dom_get_attr(el, "src");
    jsv promise = JSV_UNDEF;
    int r;
    pj->depth++;
    if (src) {
        // src is a URL (against the document), not a module specifier
        hbuf url = {0};
        if (!pj->host.resolve || !pj->host.resolve(pj->host.ctx, NULL, 0, src->value, src->value_len, &url) ||
            url.failed) {
            hbuf_free(&url);
            pj->current_script = saved;
            pj->depth--;
            pj->st.failed++;
            return;
        }
        jsv spec = js_str_from_utf8(vm, (const char*) url.p, url.len);
        hbuf_free(&url);
        r = spec == JSV_UNDEF ? lib_oom(vm) : js_module_run(vm, vm->script_url, spec, &promise);
    } else {
        hbuf text = {0};
        for (const dom_node* c = el->first; c; c = c->next)
            if (c->type == DOM_TEXT) hbuf_push(&text, c->data, c->data_len);
        // inline modules are not in the module map: a key no URL has
        char k[24] = "inline ", d[12];
        uint32_t n = ++pj->inline_modules, nd = 0;
        do d[nd++] = (char) ('0' + n % 10); while (n /= 10);
        for (uint32_t j = 0; j < nd; j++) k[7 + j] = d[nd - 1 - j];
        k[7 + nd] = 0;
        jsv bytes = text.failed ? JSV_UNDEF : js_array_buffer_from(vm, text.p ? text.p : (const uint8_t*) "", text.len);
        jsv key = js_str_from_ascii(vm, k);
        hbuf_free(&text);
        r = bytes == JSV_UNDEF || key == JSV_UNDEF ? lib_oom(vm)
                                                   : js_module_run_source(vm, vm->script_url, key, bytes, &promise);
    }
    pj->current_script = saved;
    pj->depth--;
    if (r < 0) {
        failed(pj, dom_take_exc(vm));
        return;
    }
    if (top && js_run_jobs(vm) < 0) {
        failed(pj, dom_take_exc(vm));
        return;
    }
    js_promise* p = (js_promise*) jsv_ptr(promise);
    if (p->state == JS_PROMISE_REJECTED) failed(pj, p->result);
}

static void run_external(dom_page_js* pj, dom_node* el) {
    const dom_attr* a = dom_get_attr(el, "src");
    const uint8_t* body = NULL;
    uint32_t len = 0;
    hbuf url = {0};
    bool ok = a && a->value_len && pj->host.resolve && pj->host.fetch &&
              pj->host.resolve(pj->host.ctx, NULL, 0, a->value, a->value_len, &url) && !url.failed &&
              pj->host.fetch(pj->host.ctx, (const char*) url.p, url.len, &body, &len);
    hbuf_free(&url);
    if (!ok) {
        pj->st.failed++;
        return;
    }
    pj->st.external++;
    // a UTF-8 BOM is not part of the script
    uint32_t skip = len >= 3 && body[0] == 0xEF && body[1] == 0xBB && body[2] == 0xBF ? 3 : 0;
    execute(pj, el, body + skip, len - skip);
    if (pj->host.release) pj->host.release(pj->host.ctx, body, len);
}

static void run_inline(dom_page_js* pj, dom_node* el) {
    hbuf src = {0};
    for (const dom_node* c = el->first; c; c = c->next)
        if (c->type == DOM_TEXT) hbuf_push(&src, c->data, c->data_len);
    if (src.failed) {
        pj->st.stopped = true;
        pj->vm->interrupted = true;
    } else {
        execute(pj, el, src.p ? src.p : (const uint8_t*) "", src.len);
    }
    hbuf_free(&src);
}

void dom_prepare_script(dom_page_js* pj, dom_node* el, bool from_parser) {
    if (el->flags & DOM_FLAG_SCRIPT_STARTED) return;
    bool parser_inserted = (el->flags & DOM_FLAG_PARSER_SCRIPT) != 0;
    if (parser_inserted && !from_parser) return;  // its end tag hasn't been seen yet
    el->flags &= (uint8_t) ~DOM_FLAG_PARSER_SCRIPT;
    const dom_attr* src = dom_get_attr(el, "src");
    if (src == NULL) {
        bool empty = true;
        for (const dom_node* c = el->first; c && empty; c = c->next) empty = !(c->type == DOM_TEXT && c->data_len);
        if (empty) return;
    }
    if (!dom_connected(pj, el)) return;
    int kind = js_script_kind(el);
    if (kind == KIND_NONE) return;
    el->flags |= DOM_FLAG_SCRIPT_STARTED;
    if (kind == KIND_CLASSIC && dom_get_attr(el, "nomodule")) return;
    if (src != NULL && src->value_len == 0) {
        pj->st.failed++;  // an error event
        return;
    }
    // the lists hold the element, bit 0 set for a module script
    const void* item = (const void*) ((uintptr_t) el | (kind == KIND_MODULE));
    bool async = dom_get_attr(el, "async") != NULL;
    if (kind == KIND_MODULE) {
        hbuf_put_ptr(parser_inserted && !async ? &pj->deferred : &pj->later, item);
    } else if (src == NULL) {
        run_inline(pj, el);
    } else if (parser_inserted && !async) {
        if (dom_get_attr(el, "defer")) {
            hbuf_put_ptr(&pj->deferred, item);
        } else {
            run_external(pj, el);  // parser-blocking
        }
    } else {
        hbuf_put_ptr(&pj->later, item);
    }
}

static void run_item(dom_page_js* pj, uintptr_t item) {
    dom_node* el = (dom_node*) (item & ~(uintptr_t) 1);
    if (item & 1) {
        run_module(pj, el);
    } else {
        run_external(pj, el);
    }
}

void dom_js_on_script(void* ctx, dom_node* script) {
    dom_prepare_script((dom_page_js*) ctx, script, true);
}

static void run_later(dom_page_js* pj) {
    // new ones may be added while these run
    while (pj->later_pos < HBUF_PTR_LEN(&pj->later) && !pj->vm->interrupted)
        run_item(pj, HBUF_PTRS(&pj->later, uintptr_t)[pj->later_pos++]);
}

void dom_js_finish(dom_page_js* pj) {
    js_vm* vm = pj->vm;
    // the C stack is scanned from here down while the events run
    if (vm->nframes == 0) vm->stack_top = (uintptr_t) __builtin_frame_address(0);
    pj->ready = 1;
    for (uint32_t i = 0; i < HBUF_PTR_LEN(&pj->deferred) && !vm->interrupted; i++)
        run_item(pj, HBUF_PTRS(&pj->deferred, uintptr_t)[i]);
    dom_fire(pj, "DOMContentLoaded", true);
    run_later(pj);
    pj->ready = 2;
    dom_fire(pj, "load", false);
    run_later(pj);
    if (!vm->interrupted && js_run_jobs(vm) < 0) dom_take_exc(vm);
    if (vm->interrupted || vm->out_of_memory) pj->st.stopped = true;
}
