// A loaded body into a DOM (page.h).

#include "page.h"
#include "../../gui_toolkit.h"
#include "../../lib/crypto/hash.h"
#include "../../lib/http/http.h"
#include "../../lib/http/url.h"
#include "../../lib/image/image.h"
#include "dom/serialize.h"
#include "html/tree.h"
#include "loader.h"

// The HTML code's memory: whole pages straight from the kernel.
void* html_pages_alloc(uint64_t bytes) {
    return (void*) gt_mem_map(bytes == 0 ? 1 : bytes, GT_MEM_READ | GT_MEM_WRITE);
}

void html_pages_free(void* p, uint64_t bytes) {
    gt_mem_unmap((uint64_t) p, bytes == 0 ? 1 : bytes);
}

// ---- scripts ----

typedef struct {
    volatile bool* cancel;
    const char* url;  // the page's
} script_fetch;

static uint32_t cstrlen(const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool copy_z(char* out, uint32_t cap, const char* s, uint32_t len) {
    if (len >= cap) {
        return false;
    }
    for (uint32_t k = 0; k < len; k++) {
        if (s[k] == 0) {
            return false;
        }
        out[k] = s[k];
    }
    out[len] = 0;
    return true;
}

static url_t g_script_base;
static url_t g_script_url;

static bool script_resolve(void* ctx, const char* base, uint32_t base_len, const char* spec, uint32_t len, hbuf* out) {
    script_fetch* f = (script_fetch*) ctx;
    char b[LOAD_URL_MAX];
    char ref[LOAD_URL_MAX];
    char abs[LOAD_URL_MAX];
    if (base == NULL) {
        base = f->url;
        base_len = cstrlen(f->url);
    }
    if (!copy_z(b, sizeof(b), base, base_len) || !copy_z(ref, sizeof(ref), spec, len) || !url_parse(b, &g_script_base)
        || !url_resolve(&g_script_base, ref, &g_script_url)) {
        return false;
    }
    size_t n = url_format(&g_script_url, abs, sizeof(abs));
    return n != 0 && hbuf_push(out, abs, (uint32_t) n);
}

// One load_result per fetch: import() may load a module while a classic
// script's body is still held. The held ones are found again by their body.
#define SCRIPT_LOADS 8
static load_result* g_script_loads[SCRIPT_LOADS];
static const uint8_t g_empty_body[1];

static bool script_fetch_url(void* ctx, const char* url, uint32_t len, const uint8_t** out, uint32_t* out_len) {
    script_fetch* f = (script_fetch*) ctx;
    char u[LOAD_URL_MAX];
    int slot = 0;
    while (slot < SCRIPT_LOADS && g_script_loads[slot] != NULL) {
        slot++;
    }
    if (*f->cancel || slot == SCRIPT_LOADS || !copy_z(u, sizeof(u), url, len)) {
        return false;
    }
    load_result* r = (load_result*) html_pages_alloc(sizeof(load_result));
    if (r == NULL) {
        return false;
    }
    loader_run(u, r, f->cancel);
    if (r->error != LOAD_OK || r->status < 200 || r->status > 299 || r->body.len > PAGE_SCRIPT_MAX) {
        load_result_free(r);
        html_pages_free(r, sizeof(load_result));
        return false;
    }
    if (r->body.len == 0) {  // nothing mapped: the empty body is ours
        load_result_free(r);
        html_pages_free(r, sizeof(load_result));
        *out = g_empty_body;
        *out_len = 0;
        return true;
    }
    g_script_loads[slot] = r;
    *out = r->body.p;
    *out_len = (uint32_t) r->body.len;
    return true;
}

static void script_release(void* ctx, const uint8_t* p, uint32_t len) {
    (void) ctx;
    (void) len;
    for (int k = 0; k < SCRIPT_LOADS; k++) {
        load_result* r = g_script_loads[k];
        if (r != NULL && r->body.p == p) {
            load_result_free(r);
            html_pages_free(r, sizeof(load_result));
            g_script_loads[k] = NULL;
            return;
        }
    }
}

void page_parse(const uint8_t* body, size_t len, page_dom* out, const char* url, bool scripts,
                volatile bool* cancel) {
    uint64_t start = gt_get_ticks();
    out->status = PAGE_NONE;
    out->have_doc = false;
    out->have_jsrun = false;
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
    dom_page_js* pj = NULL;
    script_fetch f = {cancel, url};
    if (scripts) {
        dom_script_host host = {0};
        host.resolve = script_resolve;
        host.fetch = script_fetch_url;
        host.release = script_release;
        host.ctx = &f;
        host.url = url;
        host.url_len = cstrlen(url);
        int64_t now = 0;
        if (loader_unix_now(&now)) {
            host.now = (double) now * 1000.0;
        }
        out->have_jsrun = true;
        out->jsrun_ok = false;
        pj = dom_js_new(&out->doc, &host, NULL);
        if (pj != NULL) {
            opt.scripting = true;
            opt.on_script = dom_js_on_script;
            opt.script_ctx = pj;
        }
    }
    bool ok = html_parse(&out->doc, cps, n, &opt, NULL);
    html_pages_free(cps, cp_bytes);
    out->status = ok ? PAGE_OK : PAGE_MEMORY;
    out->ticks = gt_get_ticks() - start;
    if (pj != NULL) {
        uint64_t js_start = gt_get_ticks();
        dom_js_finish(pj);
        out->jsrun = *dom_js_get_stats(pj);
        dom_js_free(pj);
        hbuf dump = {0};
        out->jsrun_ok = ok && dom_serialize_document(out->doc.root, true, &dump) && !dump.failed;
        out->jsrun_len = dump.len;
        hash_once(HASH_SHA256, dump.p ? dump.p : (const uint8_t*) "", dump.len, out->jsrun_digest);
        hbuf_free(&dump);
        out->jsrun_ticks = gt_get_ticks() - js_start;
    }
}

void page_scripts(page_dom* p) {
    p->have_js = false;
    if (p->status != PAGE_OK) {
        return;
    }
    uint64_t start = gt_get_ticks();
    hbuf dump = {0};
    p->js_ok = js_scripts_dump(p->doc.root, &dump, &p->js) && !dump.failed;
    p->js_dump_len = dump.len;
    hash_once(HASH_SHA256, dump.p ? dump.p : (const uint8_t*) "", dump.len, p->js_digest);
    hbuf_free(&dump);
    p->have_js = true;
    p->js_ticks = gt_get_ticks() - start;
}

// ---- style sheets over the network ----

typedef struct {
    volatile bool* cancel;
    const url_t* doc;  // the page's URL (same origin?)
    bool quirks;
    uint32_t loads;    // over the network
    uint32_t uses;     // every sheet given to the engine (PAGE_SHEETS_MAX)
    page_dom* page;    // its sheet cache
} sheet_fetch;

typedef struct {
    const char* url;    // absolute, as requested
    const char* final;  // where it came from (after redirects); NULL: it failed
    const uint8_t* body;
    uint32_t len;
} page_sheet;

static size_t cstr_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool cstr_eq(const char* a, const char* b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static const page_sheet* cache_find(const page_dom* p, const char* url) {
    const page_sheet* const* all = HBUF_PTRS(&p->sheet_cache, const page_sheet*);
    for (size_t k = 0; k < HBUF_PTR_LEN(&p->sheet_cache); k++) {
        if (cstr_eq(all[k]->url, url)) {
            return all[k];
        }
    }
    return NULL;
}

static char* cache_str(page_dom* p, const char* s) {
    size_t n = cstr_len(s);
    char* out = (char*) arena_alloc(&p->sheet_mem, n + 1);
    for (size_t k = 0; out && k <= n; k++) {
        out[k] = s[k];
    }
    return out;
}

// Remembers a fetch (final NULL: failed); out of memory just means no cache.
static void cache_add(page_dom* p, const char* url, const char* final, const uint8_t* body, uint32_t len) {
    page_sheet* s = (page_sheet*) arena_alloc(&p->sheet_mem, sizeof(page_sheet));
    if (s == NULL || (s->url = cache_str(p, url)) == NULL) {
        return;
    }
    if (final != NULL) {
        uint8_t* copy = (uint8_t*) arena_alloc(&p->sheet_mem, len ? len : 1);
        if (copy == NULL || (s->final = cache_str(p, final)) == NULL) {
            return;
        }
        for (uint32_t k = 0; k < len; k++) {
            copy[k] = body[k];
        }
        s->body = copy;
        s->len = len;
    }
    hbuf_put_ptr(&p->sheet_cache, s);
}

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
    if (url_len >= LOAD_URL_MAX || f->uses >= PAGE_SHEETS_MAX) {
        return false;
    }
    f->uses++;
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
    const page_sheet* hit = cache_find(f->page, abs);
    if (hit != NULL) {
        return hit->final != NULL && hbuf_push(data, hit->body, hit->len)
               && hbuf_push(new_base, hit->final, (uint32_t) cstr_len(hit->final));
    }
    if (*f->cancel) {
        return false;
    }
    f->loads++;
    loader_run(abs, &g_sheet, f->cancel);
    bool ok = g_sheet.error == LOAD_OK && g_sheet.status >= 200 && g_sheet.status <= 299
              && g_sheet.body.len <= PAGE_SHEET_MAX
              && ((f->quirks && same_origin(&g_sheet_url, f->doc)) || is_text_css(&g_sheet));
    if (g_sheet.error != LOAD_ERR_STOPPED) {  // a cancelled load says nothing about the sheet
        cache_add(f->page, abs, ok ? g_sheet.url : NULL, g_sheet.body.p, (uint32_t) g_sheet.body.len);
    }
    if (ok) {
        ok = hbuf_push(data, g_sheet.body.p, (uint32_t) g_sheet.body.len)
             && hbuf_push(new_base, g_sheet.url, (uint32_t) cstr_len(g_sheet.url));
    }
    load_result_free(&g_sheet);
    return ok;
}

static url_t g_doc_url;

static bool resolve_url(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* out);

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
    sheet_fetch f = {cancel, &g_doc_url, p->doc.quirks == DOM_QUIRKS, 0, 0, p};
    p->css.fetch = fetch_sheet;
    p->css.fetch_ctx = &f;
    p->css.resolve = resolve_url;
    p->style_ok = css_add_ua_sheets(&p->css) && css_collect_sheets(&p->css, &p->doc, url)
                  && css_style_document(&p->css, &p->doc, &p->styler);
    p->css.fetch = NULL;  // f is gone after this
    p->css.fetch_ctx = NULL;
    p->sheets = f.loads;
    p->style_ticks = gt_get_ticks() - start;
}

// ---- images ----

typedef struct {
    const char* url;   // absolute
    uint32_t len;
    uint32_t hash;
    layout_image img;  // img.px NULL: it failed (not loaded, not an image, too big)
} page_image;

static load_result g_image;  // one image load at a time, on the network thread

static bool html_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

// The absolute URL of an <img>'s src into abs (false: none, or unusable).
static bool image_url(const url_t* base, const dom_node* el, char* abs, size_t cap, url_t* scratch) {
    const dom_attr* a = dom_get_attr(el, "src");
    if (a == NULL) {
        return false;
    }
    uint32_t s = 0, e = a->value_len;
    while (s < e && html_space(a->value[s])) {
        s++;
    }
    while (e > s && html_space(a->value[e - 1])) {
        e--;
    }
    if (s == e || e - s >= LOAD_URL_MAX) {
        return false;
    }
    char ref[LOAD_URL_MAX];
    for (uint32_t k = s; k < e; k++) {
        if (a->value[k] == 0) {
            return false;
        }
        ref[k - s] = a->value[k];
    }
    ref[e - s] = 0;
    return url_resolve(base, ref, scratch) && url_format(scratch, abs, cap) != 0;
}

static uint32_t url_hash(const char* s, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t k = 0; k < len; k++) {
        h = (h ^ (uint8_t) s[k]) * 16777619u;
    }
    return h;
}

// The hash first: a page may ask for its few URLs from 100k elements.
static page_image* image_find(const page_dom* p, const char* url, uint32_t len) {
    uint32_t h = url_hash(url, len);
    page_image* const* all = HBUF_PTRS(&p->image_cache, page_image*);
    for (size_t k = 0; k < HBUF_PTR_LEN(&p->image_cache); k++) {
        const page_image* e = all[k];
        if (e->hash == h && e->len == len) {
            uint32_t i = 0;
            while (i < len && e->url[i] == url[i]) {
                i++;
            }
            if (i == len) {
                return all[k];
            }
        }
    }
    return NULL;
}

// Decodes body into the page's image memory; false leaves img empty.
static bool image_decode_into(page_dom* p, const uint8_t* body, size_t len, layout_image* img) {
    image_info info;
    if (len > 0xFFFFFFFFu || !image_parse(body, (uint32_t) len, &info)) {
        return false;
    }
    uint64_t pixels = image_pixels(&info);
    if (pixels > PAGE_IMAGE_PIXELS || p->image_pixels + pixels > PAGE_PIXELS) {
        return false;
    }
    uint64_t scratch_size = image_scratch_size(&info);
    uint8_t* scratch = (uint8_t*) html_pages_alloc(scratch_size);
    uint32_t* px = (uint32_t*) arena_alloc(&p->image_mem, pixels * 4);
    bool ok = scratch != NULL && px != NULL && image_decode(body, (uint32_t) len, &info, scratch, px);
    if (scratch != NULL) {
        html_pages_free(scratch, scratch_size);
    }
    p->image_pixels += px != NULL ? pixels : 0;  // the arena keeps a failed decode's pixels too
    if (ok) {
        *img = (layout_image){info.width, info.height, px};
    }
    return ok;
}

static url_t g_image_url;

// Loads the image at absolute URL abs (len bytes) into the cache, unless
// it is there already or the cache is full.
static void image_load(page_dom* p, const char* abs, uint32_t len, volatile bool* cancel) {
    if (len == 0 || len >= LOAD_URL_MAX || image_find(p, abs, len) != NULL
        || HBUF_PTR_LEN(&p->image_cache) >= PAGE_IMAGES_MAX) {
        return;
    }
    char url[LOAD_URL_MAX];
    for (uint32_t k = 0; k < len; k++) {
        if (abs[k] == 0) {
            return;
        }
        url[k] = abs[k];
    }
    url[len] = 0;
    p->images++;
    loader_run(url, &g_image, cancel);
    page_image* e = (page_image*) arena_alloc(&p->sheet_mem, sizeof(page_image));
    if (g_image.error != LOAD_ERR_STOPPED && e != NULL && (e->url = cache_str(p, url)) != NULL) {
        e->len = len;
        e->hash = url_hash(url, len);
        e->img = (layout_image){0};
        if (g_image.error == LOAD_OK && g_image.status >= 200 && g_image.status <= 299
            && image_decode_into(p, g_image.body.p, g_image.body.len, &e->img)) {
            p->images_shown++;
        }
        hbuf_put_ptr(&p->image_cache, e);
    }
    load_result_free(&g_image);
}

// css_resolve_fn: url against base (a sheet's or the page's URL).
static bool resolve_url(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* out) {
    (void) ctx;
    char ref[LOAD_URL_MAX];
    char abs[LOAD_URL_MAX];
    if (url_len >= LOAD_URL_MAX) {
        return false;
    }
    for (uint32_t k = 0; k < url_len; k++) {
        if (url[k] == 0) {
            return false;
        }
        ref[k] = url[k];
    }
    ref[url_len] = 0;
    size_t n;
    if (!url_parse(base, &g_sheet_base) || !url_resolve(&g_sheet_base, ref, &g_sheet_url)
        || (n = url_format(&g_sheet_url, abs, sizeof(abs))) == 0) {
        return false;
    }
    return hbuf_push(out, abs, (uint32_t) n);
}

void page_images(page_dom* p, const char* url, volatile bool* cancel) {
    uint64_t start = gt_get_ticks();
    if (p->status != PAGE_OK || !url_parse(url, &p->image_base)) {
        return;
    }
    p->have_images = true;
    // Elements in document order, without recursion (templates' contents
    // are not in the tree): each <img>, then its background layers (their
    // URLs already absolute, see resolve_url).
    dom_node* n = p->doc.root;
    const void* last_style = NULL;
    while (n != NULL && !*cancel) {
        if (n->type == DOM_ELEMENT && n->ns == DOM_NS_HTML && n->tag == TAG_IMG) {
            char abs[LOAD_URL_MAX];
            if (image_url(&p->image_base, n, abs, sizeof(abs), &g_image_url)) {
                image_load(p, abs, (uint32_t) cstr_len(abs), cancel);
            }
        }
        if (n->type == DOM_ELEMENT && n->style != NULL && n->style != last_style) {
            last_style = n->style;
            const css_value* v = &((const css_style*) n->style)->v[P_BACKGROUND_IMAGE];
            const css_value* it = (const css_value*) v->u.p;
            for (uint32_t k = 0; v->type == CV_LIST && k < v->n; k++) {
                if (it[k].type == CV_URL) {
                    image_load(p, (const char*) it[k].u.p, it[k].n, cancel);
                }
            }
        }
        if (n->first != NULL) {
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL) {
            n = n->parent;
        }
        n = n != NULL ? n->next : NULL;
    }
    p->image_ticks = gt_get_ticks() - start;
}

// layout_image_fn
static const layout_image* image_of(void* ctx, const dom_node* el, const char* url, uint32_t url_len) {
    page_dom* p = (page_dom*) ctx;
    char abs[LOAD_URL_MAX];
    url_t scratch;
    if (!p->have_images) {
        return NULL;
    }
    if (el != NULL) {
        if (!image_url(&p->image_base, el, abs, sizeof(abs), &scratch)) {
            return NULL;
        }
        url = abs;
        url_len = (uint32_t) cstr_len(abs);
    }
    const page_image* e = image_find(p, url, url_len);
    return e != NULL && e->img.px != NULL ? &e->img : NULL;
}

// ---- layout ----

static layout_fonts g_fonts;
static volatile bool g_fonts_loaded;

static void load_font(int face, char* path) {
    uint32_t size = 0;
    bool is_dir = true;
    uint8_t uid, mode;
    if (!gt_vfs_stat(path, &size, &is_dir, &uid, &mode) || is_dir || size == 0 || size > (16u << 20)) {
        return;
    }
    uint8_t* data = (uint8_t*) html_pages_alloc(size);
    if (data == NULL) {
        return;
    }
    // The font points into data for good.
    g_fonts.ok[face] = gt_vfs_read(path, data, size) == (int) size && ttf_init(&g_fonts.face[face], data, size);
}

// The file of each face (LF_*), in face order.
static const char g_face_files[LF_COUNT][32] = {
    "DejaVuSans.ttf",     "DejaVuSans-Bold.ttf",     "DejaVuSans-Oblique.ttf",     "DejaVuSans-BoldOblique.ttf",
    "DejaVuSansMono.ttf", "DejaVuSansMono-Bold.ttf", "DejaVuSansMono-Oblique.ttf", "DejaVuSansMono-BoldOblique.ttf"};

const layout_fonts* page_fonts(void) {
    if (!g_fonts_loaded) {
        for (int face = 0; face < LF_COUNT; face++) {
            char path[64] = "/ext2/fonts/";
            uint32_t n = 12;
            for (uint32_t k = 0; g_face_files[face][k] && n + 1 < sizeof(path); k++) {
                path[n++] = g_face_files[face][k];
            }
            path[n] = 0;
            load_font(face, path);
        }
        __asm__ volatile("" ::: "memory");
        g_fonts_loaded = true;
    }
    return &g_fonts;
}

bool page_is_html(uint8_t* head, size_t len) {
    http_head h;
    if (head == NULL || !http_parse_head(head, len, &h)) {
        return false;
    }
    const http_field* f = http_find(&h, "content-type");
    if (f == NULL) {
        return true;
    }
    size_t n = 0;
    while (n < f->value_len && f->value[n] != ';' && f->value[n] != ' ' && f->value[n] != '\t') {
        n++;
    }
    return (n == 9 && ieq_prefix(f->value, n, "text/html"))
           || (n == 21 && ieq_prefix(f->value, n, "application/xhtml+xml"));
}

void page_layout(page_dom* p, uint32_t vw, uint32_t vh) {
    uint64_t start = gt_get_ticks();
    if (p->have_layout) {
        layout_free(&p->layout, &p->doc);
        p->have_layout = false;
    }
    p->layout_ok = false;
    if (!p->have_style || !p->style_ok) {
        return;
    }
    p->have_layout = true;
    p->layout_ok = layout_document(&p->layout, &p->doc, page_fonts(), vw, vh, image_of, p);
    p->layout_ticks = gt_get_ticks() - start;
}

void page_restyle(page_dom* p, const char* url, uint32_t vw, uint32_t vh, volatile bool* cancel) {
    if (p->have_layout) {
        layout_free(&p->layout, &p->doc);  // its boxes point at the styles
        p->have_layout = false;
        p->layout_ok = false;
    }
    if (p->have_style) {
        css_styler_free(&p->styler);
        css_engine_free(&p->css);
        p->have_style = false;
    }
    page_style(p, url, vw, vh, cancel);
    page_images(p, url, cancel);  // a new viewport may match new @media backgrounds (the rest are cached)
    page_layout(p, vw, vh);
}

void page_free(page_dom* p) {
    hbuf_free(&p->sheet_cache);
    arena_free(&p->sheet_mem);
    hbuf_free(&p->image_cache);
    arena_free(&p->image_mem);
    p->have_images = false;
    p->images = p->images_shown = 0;
    p->image_pixels = 0;
    if (p->have_layout) {
        layout_free(&p->layout, &p->doc);
    }
    p->have_layout = false;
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

void page_describe_layout(const page_dom* p, char* out, size_t cap) {
    out[0] = 0;
    if (!p->have_layout) {
        append(out, cap, "none");
        return;
    }
    dump_hash d;
    hash_init(&d.h, HASH_SHA256);
    d.len = 0;
    hbuf dump = {0};
    bool ok = p->layout_ok && layout_dump(&p->layout, &p->doc, &dump, hash_dump, &d);
    hbuf_free(&dump);
    if (!ok) {
        append(out, cap, "error memory");
        return;
    }
    uint64_t v[3] = {p->layout.vw, p->layout.vh, d.len};
    for (int k = 0; k < 3; k++) {
        append_dec(out, cap, v[k]);
        append(out, cap, " ");
    }
    uint8_t digest[32];
    hash_final(&d.h, digest);
    append_digest(out, cap, digest);
}

#define RENDER_STRIP 64

void page_describe_render(const page_dom* p, layout_painter* painter, char* out, size_t cap) {
    out[0] = 0;
    if (!p->have_layout || !p->layout_ok || painter == NULL) {
        append(out, cap, p->have_layout ? "error memory" : "none");
        return;
    }
    uint32_t w = (uint32_t) ((p->layout.doc_w + 63) / 64), h = (uint32_t) ((p->layout.doc_h + 63) / 64);
    uint64_t px_bytes = (uint64_t) w * RENDER_STRIP * 4;
    uint32_t* px = (uint32_t*) html_pages_alloc(px_bytes);
    uint8_t* rgb = (uint8_t*) html_pages_alloc((uint64_t) w * 3);
    if (px == NULL || rgb == NULL) {
        append(out, cap, "error memory");
    } else {
        hash_ctx hc;
        hash_init(&hc, HASH_SHA256);
        for (uint32_t y = 0; y < h; y += RENDER_STRIP) {
            uint32_t rows = h - y < RENDER_STRIP ? h - y : RENDER_STRIP;
            layout_paint(painter, &p->layout, px, w, rows, 0, (int32_t) y, 0);
            for (uint32_t r = 0; r < rows; r++) {
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = px[(uint64_t) r * w + x];
                    rgb[x * 3] = (uint8_t) (c >> 16);
                    rgb[x * 3 + 1] = (uint8_t) (c >> 8);
                    rgb[x * 3 + 2] = (uint8_t) c;
                }
                hash_update(&hc, rgb, w * 3);
            }
        }
        append_dec(out, cap, w);
        append(out, cap, " ");
        append_dec(out, cap, h);
        append(out, cap, " ");
        uint8_t digest[32];
        hash_final(&hc, digest);
        append_digest(out, cap, digest);
    }
    if (px) {
        html_pages_free(px, px_bytes);
    }
    if (rgb) {
        html_pages_free(rgb, (uint64_t) w * 3);
    }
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

void page_describe_jsrun(const page_dom* p, char* out, size_t cap) {
    out[0] = 0;
    if (p->status == PAGE_NONE) {
        append(out, cap, "none");
        return;
    }
    if (!p->have_jsrun) {
        append(out, cap, "off");
        return;
    }
    if (!p->jsrun_ok) {
        append(out, cap, "error memory");
        return;
    }
    const dom_js_stats* st = &p->jsrun;
    append_dec(out, cap, st->run);
    append(out, cap, " ");
    append_dec(out, cap, st->external);
    append(out, cap, " ");
    append_dec(out, cap, st->failed);
    append(out, cap, " ");
    append_dec(out, cap, st->errors);
    append(out, cap, " ");
    append_dec(out, cap, st->modules);
    append(out, cap, " ");
    append_dec(out, cap, st->stopped);
    append(out, cap, " ");
    append_dec(out, cap, p->jsrun_len);
    append(out, cap, " ");
    append_digest(out, cap, p->jsrun_digest);
}

void page_describe_js(const page_dom* p, char* out, size_t cap) {
    out[0] = 0;
    if (!p->have_js) {
        append(out, cap, "none");
        return;
    }
    if (!p->js_ok) {
        append(out, cap, "error memory");
        return;
    }
    append_dec(out, cap, p->js.scripts);
    append(out, cap, " ");
    append_dec(out, cap, p->js.external);
    append(out, cap, " ");
    append_dec(out, cap, p->js.ok);
    append(out, cap, " ");
    append_dec(out, cap, p->js_dump_len);
    append(out, cap, " ");
    append_digest(out, cap, p->js_digest);
}
