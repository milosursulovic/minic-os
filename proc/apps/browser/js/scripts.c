#include "scripts.h"

#include "js.h"
#include "../html/tags.h"

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + 32) : c;
}

static bool eq_ci(const uint8_t* s, uint32_t n, const char* lit) {
    uint32_t i = 0;
    for (; i < n && lit[i]; i++)
        if (lower(s[i]) != (uint8_t) lit[i]) return false;
    return i == n && !lit[i];
}

static bool is_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

// The HTML Standard's JavaScript MIME type essences, NUL-separated.
static const char js_mimes[] =
    "application/ecmascript\0application/javascript\0application/x-ecmascript\0"
    "application/x-javascript\0text/ecmascript\0text/javascript\0text/javascript1.0\0"
    "text/javascript1.1\0text/javascript1.2\0text/javascript1.3\0text/javascript1.4\0"
    "text/javascript1.5\0text/jscript\0text/livescript\0text/x-ecmascript\0text/x-javascript\0";

enum { KIND_NONE, KIND_CLASSIC, KIND_MODULE };

static int script_kind(const dom_node* el) {
    const dom_attr* type = dom_get_attr(el, "type");
    const dom_attr* lang = dom_get_attr(el, "language");
    if (type ? type->value_len == 0 : (lang == 0 || lang->value_len == 0)) return KIND_CLASSIC;
    uint8_t t[64];
    uint32_t n = 0;
    const uint8_t* v = (const uint8_t*) (type ? type->value : lang->value);
    uint32_t len = type ? type->value_len : lang->value_len;
    if (!type) {
        for (const char* p = "text/"; *p; p++) t[n++] = (uint8_t) *p;
    }
    while (len && is_ws(*v)) v++, len--;
    while (len && is_ws(v[len - 1])) len--;
    if (n + len > sizeof t) return KIND_NONE;  // longer than any type that runs
    for (uint32_t i = 0; i < len; i++) t[n++] = v[i];
    for (const char* m = js_mimes; *m;) {
        if (eq_ci(t, n, m)) return KIND_CLASSIC;
        while (*m) m++;
        m++;
    }
    return eq_ci(t, n, "module") ? KIND_MODULE : KIND_NONE;
}

static void put(hbuf* b, const char* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    hbuf_push(b, s, n);
}

static void put_dec(hbuf* b, uint32_t v) {
    char tmp[12];
    int i = 11;
    tmp[i] = 0;
    do {
        tmp[--i] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    put(b, tmp + i);
}

static bool one_script(const dom_node* el, int kind, hbuf* src, hbuf* out, js_page_scripts* st) {
    src->len = 0;
    for (const dom_node* c = el->first; c; c = c->next)
        if (c->type == DOM_TEXT) hbuf_push(src, c->data, c->data_len);
    if (src->failed) return false;
    if (src->len == 0) return true;
    st->scripts++;
    js_program prog;
    bool parsed = js_parse(src->p, src->len, kind == KIND_MODULE ? JS_PARSE_MODULE : 0, &prog);
    put(out, kind == KIND_MODULE ? "module " : "classic ");
    if (parsed) {
        st->ok++;
        put(out, "ok\n");
        js_dump(&prog, src->p, out);
    } else {
        put(out, "error ");
        put_dec(out, prog.err_line);
        hbuf_putc(out, ':');
        put_dec(out, prog.err_col);
        hbuf_putc(out, ' ');
        put(out, prog.err);
    }
    hbuf_putc(out, '\n');
    js_program_free(&prog);
    return !out->failed;
}

bool js_scripts_dump(const dom_node* root, hbuf* out, js_page_scripts* st) {
    *st = (js_page_scripts) {0};
    hbuf src = {0};
    bool ok = true;
    const dom_node* n = root;
    while (n && ok) {
        if (n->type == DOM_ELEMENT && n->ns == DOM_NS_HTML && n->tag == TAG_SCRIPT) {
            int kind = script_kind(n);
            if (kind == KIND_CLASSIC && dom_get_attr(n, "nomodule")) kind = KIND_NONE;
            if (kind != KIND_NONE) {
                if (dom_get_attr(n, "src")) st->external++;
                else ok = one_script(n, kind, &src, out, st);
            }
        }
        // Tree order without recursion.
        if (n->first) {
            n = n->first;
            continue;
        }
        while (n && n != root && !n->next) n = n->parent;
        n = n && n != root ? n->next : 0;
    }
    hbuf_free(&src);
    return ok;
}
