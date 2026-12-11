// A loaded body into a DOM (page.h).

#include "page.h"
#include "../../gui_toolkit.h"
#include "../../lib/crypto/hash.h"
#include "../../lib/http/http.h"
#include "../../lib/http/url.h"
#include "html/tree.h"
#include "loader.h"

// The HTML code's memory: whole pages straight from the kernel.
void* html_pages_alloc(uint64_t bytes) {
    return (void*) gt_mem_map(bytes == 0 ? 1 : bytes, GT_MEM_READ | GT_MEM_WRITE);
}

void html_pages_free(void* p, uint64_t bytes) {
    gt_mem_unmap((uint64_t) p, bytes == 0 ? 1 : bytes);
}

void page_parse(const uint8_t* body, size_t len, page_dom* out) {
    uint64_t start = gt_get_ticks();
    out->status = PAGE_NONE;
    out->have_doc = false;
    if (len > PAGE_PARSE_MAX) {
        out->status = PAGE_TOO_LARGE;
        return;
    }
    uint64_t cp_bytes = ((uint64_t) len + 1) * 4;
    uint32_t* cps = (uint32_t*) html_pages_alloc(cp_bytes);
    if (cps == NULL || !dom_document_init(&out->doc)) {
        if (cps != NULL) {
            html_pages_free(cps, cp_bytes);
        }
        out->status = PAGE_MEMORY;
        return;
    }
    out->have_doc = true;
    uint32_t n = html_decode_utf8(body, (uint32_t) len, cps);
    html_parse_options opt = {0};
    bool ok = html_parse(&out->doc, cps, n, &opt, NULL);
    html_pages_free(cps, cp_bytes);
    out->status = ok ? PAGE_OK : PAGE_MEMORY;
    out->ticks = gt_get_ticks() - start;
}

// ---- style sheets over the network ----

typedef struct {
    volatile bool* cancel;
    const url_t* doc;  // the page's URL (same origin?)
    bool quirks;
    uint32_t loads;
} sheet_fetch;

static load_result g_sheet;  // one sheet load at a time, on the network thread
static url_t g_sheet_base;
static url_t g_sheet_url;

static bool ieq_prefix(const char* s, size_t len, const char* prefix) {
    size_t k = 0;
    for (; prefix[k]; k++) {
        char c = k < len ? s[k] : 0;
        c = c >= 'A' && c <= 'Z' ? (char) (c + 32) : c;
        if (c != prefix[k]) {
            return false;
        }
    }
    return true;
}

// Is the response's Content-Type text/css (any parameters)?
static bool is_text_css(load_result* r) {
    http_head h;
    if (r->head.p == NULL || !http_parse_head(r->head.p, r->head.len, &h)) {
        return false;
    }
    const http_field* f = http_find(&h, "content-type");
    if (f == NULL || !ieq_prefix(f->value, f->value_len, "text/css")) {
        return false;
    }
    char next = f->value_len > 8 ? f->value[8] : ';';
    return next == ';' || next == ' ' || next == '\t';
}

static bool same_origin(const url_t* a, const url_t* b) {
    if (a->https != b->https || a->port != b->port) {
        return false;
    }
    for (size_t k = 0;; k++) {
        if (a->host[k] != b->host[k]) {
            return false;
        }
        if (a->host[k] == 0) {
            return true;
        }
    }
}

// css_fetch_fn: url resolved against base (a sheet's or the page's URL).
static bool fetch_sheet(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* data, hbuf* new_base) {
    sheet_fetch* f = (sheet_fetch*) ctx;
    if (*f->cancel || f->loads >= PAGE_SHEETS_MAX || url_len >= LOAD_URL_MAX) {
        return false;
    }
    char ref[LOAD_URL_MAX];
    for (uint32_t k = 0; k < url_len; k++) {
        if (url[k] == 0) {
            return false;
        }
        ref[k] = url[k];
    }
    ref[url_len] = 0;
    char abs[LOAD_URL_MAX];
    if (!url_parse(base, &g_sheet_base) || !url_resolve(&g_sheet_base, ref, &g_sheet_url)
        || url_format(&g_sheet_url, abs, sizeof(abs)) == 0) {
        return false;
    }
    f->loads++;
    loader_run(abs, &g_sheet, f->cancel);
    bool ok = g_sheet.error == LOAD_OK && g_sheet.status >= 200 && g_sheet.status <= 299
              && g_sheet.body.len <= PAGE_SHEET_MAX
              && ((f->quirks && same_origin(&g_sheet_url, f->doc)) || is_text_css(&g_sheet));
    if (ok) {
        size_t n = 0;
        while (g_sheet.url[n]) {
            n++;
        }
        ok = hbuf_push(data, g_sheet.body.p, (uint32_t) g_sheet.body.len) && hbuf_push(new_base, g_sheet.url, (uint32_t) n);
    }
    load_result_free(&g_sheet);
    return ok;
}

static url_t g_doc_url;

void page_style(page_dom* p, const char* url, uint32_t vw, uint32_t vh, volatile bool* cancel) {
    uint64_t start = gt_get_ticks();
    p->have_style = false;
    p->style_ok = false;
    p->sheets = 0;
    if (p->status != PAGE_OK || !url_parse(url, &g_doc_url)) {
        return;
    }
    p->vw = vw;
    p->vh = vh;
    if (!css_engine_init(&p->css, (float) vw, (float) vh, p->doc.quirks == DOM_QUIRKS)) {
        return;
    }
    p->have_style = true;
    sheet_fetch f = {cancel, &g_doc_url, p->doc.quirks == DOM_QUIRKS, 0};
    p->css.fetch = fetch_sheet;
    p->css.fetch_ctx = &f;
    p->style_ok = css_add_ua_sheets(&p->css) && css_collect_sheets(&p->css, &p->doc, url)
                  && css_style_document(&p->css, &p->doc, &p->styler);
    p->css.fetch = NULL;  // f is gone after this
    p->css.fetch_ctx = NULL;
    p->sheets = f.loads;
    p->style_ticks = gt_get_ticks() - start;
}

void page_free(page_dom* p) {
    if (p->have_style) {
        css_styler_free(&p->styler);
        css_engine_free(&p->css);
    }
    p->have_style = false;
    if (p->have_doc) {
        dom_document_free(&p->doc);
    }
    p->have_doc = false;
    p->status = PAGE_NONE;
}

static void append(char* out, size_t cap, const char* s) {
    size_t n = 0;
    while (out[n]) {
        n++;
    }
    while (*s && n + 1 < cap) {
        out[n++] = *s++;
    }
    out[n] = 0;
}

static void append_dec(char* out, size_t cap, uint64_t v) {
    char tmp[24];
    int i = 23;
    tmp[i] = 0;
    do {
        tmp[--i] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    append(out, cap, tmp + i);
}

static void append_digest(char* out, size_t cap, const uint8_t* digest) {
    static const char hex[] = "0123456789abcdef";
    char h[65];
    for (int i = 0; i < 32; i++) {
        h[2 * i] = hex[digest[i] >> 4];
        h[2 * i + 1] = hex[digest[i] & 15];
    }
    h[64] = 0;
    append(out, cap, h);
}

static void append_sha256(char* out, size_t cap, const uint8_t* data, size_t len) {
    uint8_t digest[32];
    hash_once(HASH_SHA256, data ? data : (const uint8_t*) "", len, digest);
    append_digest(out, cap, digest);
}

typedef struct {
    hash_ctx h;
    uint64_t len;
} dump_hash;

static void hash_dump(void* ctx, const uint8_t* data, uint32_t len) {
    dump_hash* d = (dump_hash*) ctx;
    hash_update(&d->h, data, len);
    d->len += len;
}

void page_describe_style(const page_dom* p, char* out, size_t cap) {
    out[0] = 0;
    if (!p->have_style) {
        append(out, cap, "none");
        return;
    }
    // The dump streams through SHA-256 64KB at a time: a big page's dump is
    // tens of MB.
    dump_hash d;
    hash_init(&d.h, HASH_SHA256);
    d.len = 0;
    hbuf dump = {0};
    bool ok = p->style_ok && css_dump_styles(&p->doc, (float) p->vw, (float) p->vh, &dump, hash_dump, &d);
    hbuf_free(&dump);
    if (!ok) {
        append(out, cap, "error memory");
        return;
    }
    uint64_t v[6] = {p->vw, p->vh, p->styler.elements, p->styler.styles, p->css.rules.len / sizeof(css_rule), d.len};
    for (int k = 0; k < 6; k++) {
        append_dec(out, cap, v[k]);
        append(out, cap, " ");
    }
    uint8_t digest[32];
    hash_final(&d.h, digest);
    append_digest(out, cap, digest);
}

void page_describe(const page_dom* p, char* out, size_t cap) {
    out[0] = 0;
    if (p->status == PAGE_NONE || p->status == PAGE_TOO_LARGE) {
        append(out, cap, p->status == PAGE_NONE ? "none" : "error toolarge");
        return;
    }
    hbuf dump = {0};
    bool dumped = dom_dump(p->doc.root, &dump);
    if (p->status == PAGE_MEMORY || !dumped) {
        append(out, cap, "error memory");
        hbuf_free(&dump);
        return;
    }
    append_dec(out, cap, p->doc.node_count);
    append(out, cap, " ");
    append_dec(out, cap, p->doc.quirks);
    append(out, cap, " ");
    append_dec(out, cap, dump.len);
    append(out, cap, " ");
    append_sha256(out, cap, dump.p, dump.len);
    hbuf_free(&dump);
}
