// Browser, phases B1-B4. A window with an address bar, Go / Reload / Stop,
// the page area and a status line; a network thread per load (loader.c:
// HTTP/1.1 and HTTPS, redirects, chunked, gzip/deflate) that then parses
// the body into a DOM (page.c, html/: the HTML Standard's tokenizer and
// tree builder), computes its styles (css/: the UA sheets, <style>,
// <link>ed and @imported sheets loaded the same way, the cascade) and,
// for HTML, lays it out (layout/: blocks, lines, lists, tables). The UI
// thread paints the visible part (layout/paint.c) and scrolls it; a click
// on a link loads its URL, hovering one shows it in the status line.
// Anything not HTML - and any page after Ctrl+U - shows as the raw
// response (view.c); a failed load as an error page.
//
// It listens on the app port "browser" so tests can drive it:
//   load <url>   start loading (as if typed into the address bar)
//   state        "busy", or "done <error name>" ("stopped" after Stop,
//                which keeps the old page on screen)
//   check        "<status> <redirects> <head bytes> <body bytes> <wire body
//                bytes> <SHA-256 of the head> <SHA-256 of the body>", or
//                "error <name>"
//   dom          "<nodes> <quirks> <dump bytes> <SHA-256 of the html5lib
//                tree dump>" of the page's DOM (tools/html_test/
//                html_host_test prints the same for the same body), or
//                "none" / "error toolarge" / "error memory"
//   style        "<viewport w> <h> <elements> <distinct styles> <rules>
//                <dump bytes> <SHA-256 of the computed-style dump>"
//                (tools/css_test/css_host_test prints the same), or
//                "none" / "error memory"
//   js           "<inline scripts> <external> <parsed without error>
//                <dump bytes> <SHA-256 of the scripts' AST dump>"
//                (tools/js_test/js_host_test scripts), or "none" /
//                "error memory"
//   layout       "<viewport w> <h> <dump bytes> <SHA-256 of the geometry
//                dump>" (tools/layout_test/layout_host_test geom), or
//                "none" / "error memory"
//   render       "<width> <height> <SHA-256>" of the whole document
//                painted (layout_host_test render)
//   resize <w> <h> the window to w x h (then the page is styled and laid
//                out again for its new size; state says busy until done)
//   click <x> <y>  a left click at (x, y) in the page area: the URL a link
//                there loads, or "none"
//   url          the final URL (after redirects)
//   timing       ticks: whole load, connecting, TLS, waiting for the
//                first response byte
//   stop         like the Stop button
//   testroots    also trust the test PKI (tools/tls_test) from now on
//   scripts on|off  run pages' scripts (on at start) from the next load
//   jsrun        "<run> <external> <failed> <errors> <modules> <stopped>
//                <dump bytes> <SHA-256>" of the scripts run and the document
//                after them as --dump-dom prints it (dom_host_test jsrun),
//                or "off" when the page was loaded without scripts

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../lib/crypto/hash.h"
#include "../../lib/http/url.h"
#include "../../lib/tls/tls.h"
#include "loader.h"
#include "page.h"
#include "view.h"

#define WINDOW_W 900
#define WINDOW_H 640
#define BAR_FONT GT_FONT_MONO(13)
#define STATUS_H 22

static gt_app g_app;
static gt_app_window* g_window;
static gt_widget* g_bar;      // the address bar (a canvas)
static gt_widget* g_page;     // the page area (a canvas)
static gt_widget* g_status;   // the status line (a canvas)

// ---- the address bar ----

static char g_addr[LOAD_URL_MAX];
static size_t g_addr_len;
static size_t g_cursor;
static size_t g_scroll;  // first character shown
static uint32_t g_bar_w10;  // width of ten characters (the advance isn't a whole pixel)

// ---- loads ----

// The network thread owns g_job while g_busy; g_finished hands it over.
static volatile bool g_busy;
static volatile bool g_finished;
static volatile bool g_cancel;
static int g_worker = -1;  // the network thread's handle (closed once it has exited)
// Restyling the page on screen for a new page area size (also on the
// network thread: a sheet no earlier size needed may have to be loaded).
// The UI leaves g_shown_page alone while g_restyling.
static volatile bool g_restyling;
static volatile bool g_restyled;   // done: the UI thread's turn
static bool g_restyle_wanted;      // the page area no longer matches the layout
static char g_job_url[LOAD_URL_MAX];
static uint32_t g_job_vw, g_job_vh;  // the page area when the load started
static load_result g_job;
static page_dom g_job_page;   // g_job's body as a DOM
static bool g_scripts = true;  // run pages' scripts (the port's `scripts on|off`)
static char g_pending_url[LOAD_URL_MAX];
static bool g_pending;

static load_result g_shown;   // the page on screen
static page_dom g_shown_page;
static bool g_have_page;
static bool g_last_stopped;   // the last load ended with Stop (the old page stays)
static text_view g_view;
static char g_status_text[256];

// ---- the rendered page ----

static bool g_shown_html;      // g_shown is HTML (and laid out, if it fit)
static bool g_raw;             // Ctrl+U: the raw response instead
static int64_t g_doc_y;        // scroll position, px
static layout_painter* g_painter;
static uint32_t* g_frame;      // the page area's pixels
static uint64_t g_frame_bytes;
static const dom_node* g_hover;  // the link under the mouse
static bool g_dragging_bar;

static void barrier(void) {
    __asm__ volatile("" ::: "memory");
}

// ---- text helpers ----

static size_t text_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void text_copy(char* out, size_t cap, const char* s) {
    size_t n = 0;
    while (s[n] && n + 1 < cap) {
        out[n] = s[n];
        n++;
    }
    out[n] = 0;
}

static void text_append(char* out, size_t cap, const char* s) {
    size_t n = text_len(out);
    while (*s && n + 1 < cap) {
        out[n++] = *s++;
    }
    out[n] = 0;
}

static void text_append_dec(char* out, size_t cap, uint64_t v) {
    char digits[21];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    char text[21];
    for (int i = 0; i < n; i++) {
        text[i] = digits[n - 1 - i];
    }
    text[n] = 0;
    text_append(out, cap, text);
}

static bool starts_with(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) {
            return false;
        }
    }
    return true;
}

// ---- drawing ----

static void draw_status(gt_widget* g, void* ctx) {
    (void) ctx;
    int id = g->window->id;
    gt_fill(id, g->r, 0xE9ECF1);
    gt_window_draw_text_ttf(id, g->r.x + 8, g->r.y + 3, 12, 0x30343A, g_status_text);
}

static void set_status(const char* text) {
    text_copy(g_status_text, sizeof(g_status_text), text);
    gt_widget_redraw(g_status);
}

static uint32_t bar_visible_chars(void) {
    if (g_bar_w10 == 0) {
        uint32_t w = 0, h = 0;
        gt_text_measure(BAR_FONT, "MMMMMMMMMM", &w, &h);
        g_bar_w10 = w ? w : 80;
    }
    uint32_t inner = g_bar->r.width > 16 ? g_bar->r.width - 16 : 1;
    uint32_t n = inner * 10 / g_bar_w10;
    return n ? n : 1;
}

static void draw_bar(gt_widget* g, void* ctx) {
    (void) ctx;
    int id = g->window->id;
    bool focused = g->window->focused == g;
    gt_fill(id, g->r, focused ? 0x3875D7 : 0x9AA5B5);
    gt_fill(id, gt_make_rect(g->r.x + 1, g->r.y + 1, g->r.width - 2, g->r.height - 2), 0xFFFFFF);
    uint32_t visible = bar_visible_chars();
    if (g_cursor < g_scroll) {
        g_scroll = g_cursor;
    }
    if (g_cursor > g_scroll + visible) {
        g_scroll = g_cursor - visible;
    }
    char shown[512];
    size_t n = 0;
    for (size_t i = g_scroll; i < g_addr_len && n < visible && n + 1 < sizeof(shown); i++) {
        shown[n++] = g_addr[i];
    }
    shown[n] = 0;
    int32_t ty = g->r.y + ((int32_t) g->r.height - 16) / 2;
    gt_window_draw_text_ttf(id, g->r.x + 8, ty, BAR_FONT, 0x101010, shown);
    if (focused) {
        shown[g_cursor - g_scroll] = 0;  // the text left of the cursor, measured
        uint32_t w = 0, h = 0;
        gt_text_measure(BAR_FONT, shown, &w, &h);
        int32_t cx = g->r.x + 8 + (int32_t) w;
        gt_fill(id, gt_make_rect(cx, g->r.y + 4, 1, g->r.height - 8), 0x101010);
    }
}

static void set_address(const char* url) {
    text_copy(g_addr, sizeof(g_addr), url);
    g_addr_len = text_len(g_addr);
    g_cursor = g_addr_len;
    g_scroll = 0;
    gt_widget_redraw(g_bar);
}

// An error page: what went wrong, in words, where, and the error's name.
static void draw_error_page(int id, gt_rect r) {
    gt_fill(id, r, 0xFFFFFF);
    int32_t x = r.x + 40;
    int32_t y = r.y + 40;
    const char* title = g_shown.error == LOAD_ERR_STOPPED ? "The load was stopped" : "Can't open this page";
    gt_window_draw_text_ttf(id, x, y, 24, 0x1A1A1A, title);
    gt_window_draw_text_ttf(id, x, y + 48, 14, 0x30343A, g_shown.detail);
    char line[LOAD_URL_MAX + 16];
    text_copy(line, sizeof(line), "Address: ");
    text_append(line, sizeof(line), g_shown.url);
    line[120] = 0;  // the page is only so wide
    gt_window_draw_text_ttf(id, x, y + 80, 13, 0x5A6170, line);
    text_copy(line, sizeof(line), "Error: ");
    text_append(line, sizeof(line), load_error_name(g_shown.error));
    gt_window_draw_text_ttf(id, x, y + 102, 13, 0x5A6170, line);
}

static bool rendered(void) {
    return !g_restyling && !g_restyled && g_have_page && g_shown.error == LOAD_OK && g_shown_html && !g_raw && g_shown_page.have_layout
           && g_shown_page.layout_ok;
}

static uint32_t doc_height(void) {
    return (uint32_t) ((g_shown_page.layout.doc_h + 63) / 64);
}

// Clamps the scroll position to the document; true if it changed.
static bool scroll_to(int64_t y, uint32_t h) {
    int64_t max = (int64_t) doc_height() - (int64_t) h;
    y = y > max ? max : y;
    y = y < 0 ? 0 : y;
    bool moved = y != g_doc_y;
    g_doc_y = y;
    return moved;
}

static bool scrollbar_drag(int32_t y, uint32_t h) {
    uint32_t dh = doc_height();
    if (dh <= h || h == 0) {
        return false;
    }
    return scroll_to((int64_t) (y < 0 ? 0 : y) * (dh - h) / h, h);
}

// Paints the visible part of the document, then the scroll bar.
static void draw_rendered(int id, gt_rect r) {
    page_dom* p = &g_shown_page;
    uint32_t w = r.width > VIEW_SCROLLBAR_W ? r.width - VIEW_SCROLLBAR_W : 1;
    uint32_t h = r.height ? r.height : 1;
    if (p->layout.vw != w || p->layout.vh != h) {
        // Resized: styled and laid out again on the network thread (on_tick);
        // until then the old layout, at the new size.
        g_restyle_wanted = true;
    }
    scroll_to(g_doc_y, h);
    uint64_t need = (uint64_t) w * h * 4;
    if (need > g_frame_bytes) {
        if (g_frame) {
            html_pages_free(g_frame, g_frame_bytes);
        }
        g_frame = (uint32_t*) html_pages_alloc(need);
        g_frame_bytes = g_frame ? need : 0;
    }
    if (g_painter == NULL) {
        g_painter = layout_painter_new(page_fonts());
    }
    if (g_frame == NULL || g_painter == NULL) {
        gt_fill(id, r, 0xFFFFFF);
        gt_window_draw_text_ttf(id, r.x + 40, r.y + 40, 14, 0x5A6170, "Out of memory painting the page.");
        return;
    }
    layout_paint(g_painter, &p->layout, g_frame, w, h, 0, (int32_t) g_doc_y, (int32_t) g_doc_y);
    gt_window_blit(id, r.x, r.y, w, h, g_frame);
    int32_t bx = r.x + (int32_t) w;
    gt_fill(id, gt_make_rect(bx, r.y, VIEW_SCROLLBAR_W, h), 0xEEF0F3);
    uint32_t dh = doc_height();
    if (dh > h) {
        uint32_t thumb = (uint32_t) ((uint64_t) h * h / dh);
        thumb = thumb < 20 ? 20 : thumb;
        uint32_t ty = (uint32_t) ((uint64_t) g_doc_y * (h - thumb) / (dh - h));
        gt_fill(id, gt_make_rect(bx + 2, r.y + (int32_t) ty, VIEW_SCROLLBAR_W - 4, thumb), 0xA9B4C2);
    }
}

static void draw_page(gt_widget* g, void* ctx) {
    (void) ctx;
    int id = g->window->id;
    if (g_restyling || g_restyled) {
        gt_fill(id, g->r, 0xFFFFFF);  // the network thread owns the page for now
        return;
    }
    if (g_have_page && g_shown.error != LOAD_OK) {
        draw_error_page(id, g->r);
        return;
    }
    if (!g_have_page) {
        gt_fill(id, g->r, 0xFFFFFF);
        gt_window_draw_text_ttf(id, g->r.x + 40, g->r.y + 40, 14, 0x5A6170,
                                "Type an address (http:// or https://) and press Enter.");
        return;
    }
    if (rendered()) {
        draw_rendered(id, g->r);
        return;
    }
    view_draw(&g_view, id, g->r.x, g->r.y, g->r.width, g->r.height);
}

// ---- navigation ----

static const char* tls_name(uint16_t version) {
    return version == TLS_VERSION_13 ? "TLS 1.3" : version == TLS_VERSION_12 ? "TLS 1.2" : "";
}

static void status_for_page(void) {
    char s[256] = "";
    if (g_shown.error != LOAD_OK) {
        text_copy(s, sizeof(s), "Error: ");
        text_append(s, sizeof(s), g_shown.detail);
    } else {
        text_append_dec(s, sizeof(s), (uint64_t) g_shown.status);
        text_append(s, sizeof(s), "  -  ");
        text_append_dec(s, sizeof(s), g_shown.body.len);
        text_append(s, sizeof(s), " bytes");
        if (g_shown.wire_body_len != g_shown.body.len) {
            text_append(s, sizeof(s), " (");
            text_append_dec(s, sizeof(s), g_shown.wire_body_len);
            text_append(s, sizeof(s), " compressed)");
        }
        if (g_shown.redirects) {
            text_append(s, sizeof(s), "  -  ");
            text_append_dec(s, sizeof(s), (uint64_t) g_shown.redirects);
            text_append(s, sizeof(s), g_shown.redirects == 1 ? " redirect" : " redirects");
        }
        if (g_shown.https) {
            text_append(s, sizeof(s), "  -  ");
            text_append(s, sizeof(s), tls_name(g_shown.tls_version));
        }
        if (g_view.cut) {
            text_append(s, sizeof(s), "  -  only the first 8 MB shown");
        }
        if (g_shown_page.status == PAGE_OK) {
            text_append(s, sizeof(s), "  -  ");
            text_append_dec(s, sizeof(s), g_shown_page.doc.node_count);
            text_append(s, sizeof(s), " DOM nodes");
        } else if (g_shown_page.status == PAGE_TOO_LARGE) {
            text_append(s, sizeof(s), "  -  too large to parse");
        } else if (g_shown_page.status == PAGE_MEMORY) {
            text_append(s, sizeof(s), "  -  out of memory parsing");
        }
    }
    text_append(s, sizeof(s), "  -  ");
    text_append_dec(s, sizeof(s), g_shown.ticks / 100);
    text_append(s, sizeof(s), ".");
    uint64_t hundredths = g_shown.ticks % 100;
    text_append(s, sizeof(s), hundredths < 10 ? "0" : "");
    text_append_dec(s, sizeof(s), hundredths);
    text_append(s, sizeof(s), " s");
    set_status(s);
}

static void set_title_for(const char* url) {
    char title[48] = "";
    const char* host = url;
    if (starts_with(host, "https://")) {
        host += 8;
    } else if (starts_with(host, "http://")) {
        host += 7;
    }
    size_t n = 0;
    while (host[n] && host[n] != '/' && n < 30) {
        title[n] = host[n];
        n++;
    }
    title[n] = 0;
    text_append(title, sizeof(title), n ? " - Browser" : "Browser");
    gt_app_window_set_title(g_window, title);
}

static void worker_entry(void) {
    loader_run(g_job_url, &g_job, &g_cancel);
    if (g_job.error == LOAD_OK && !g_cancel) {
        page_parse(g_job.body.p, g_job.body.len, &g_job_page, g_job.url,
                   g_scripts && page_is_html(g_job.head.p, g_job.head.len), &g_cancel);
        page_scripts(&g_job_page);
        page_style(&g_job_page, g_job.url, g_job_vw, g_job_vh, &g_cancel);
        if (!g_cancel && page_is_html(g_job.head.p, g_job.head.len)) {
            page_images(&g_job_page, g_job.url, &g_cancel);
            page_layout(&g_job_page, g_job_vw, g_job_vh);
        }
    }
    barrier();
    g_finished = true;
    barrier();
    g_busy = false;
    gt_thread_exit();
}

static void restyle_entry(void) {
    page_restyle(&g_shown_page, g_shown.url, g_job_vw, g_job_vh, &g_cancel);
    barrier();
    g_restyled = true;
    barrier();
    g_busy = false;
    gt_thread_exit();
}

// The page area's viewport: its width less the scroll bar.
static void page_viewport(uint32_t* vw, uint32_t* vh) {
    *vw = g_page->r.width > VIEW_SCROLLBAR_W ? g_page->r.width - VIEW_SCROLLBAR_W : WINDOW_W;
    *vh = g_page->r.height ? g_page->r.height : WINDOW_H;
}

static void close_worker(void) {
    // Every thread handle counts against the process's 64: wait for the
    // worker to exit (it is about to), then close it.
    if (g_worker >= 0) {
        gt_thread_join(g_worker);
        gt_handle_close(g_worker);
        g_worker = -1;
    }
}

// ---- links ----

static bool attr_is(const dom_attr* a, const char* s) {
    size_t n = text_len(s);
    if (a->value_len != n) {
        return false;
    }
    for (size_t k = 0; k < n; k++) {
        if (a->value[k] != s[k]) {
            return false;
        }
    }
    return true;
}

// The <a href> (or <area href>) at or around node.
static const dom_node* link_of(const dom_node* n) {
    for (; n; n = n->parent) {
        if (n->type == DOM_ELEMENT && n->ns == DOM_NS_HTML && (n->tag == TAG_A || n->tag == TAG_AREA)
            && dom_get_attr(n, "href") != NULL) {
            return n;
        }
    }
    return NULL;
}

static url_t g_link_base;
static url_t g_link_url;

// link's href resolved against the page's URL; false unless http(s).
static bool link_url(const dom_node* link, char* out, size_t cap) {
    const dom_attr* a = dom_get_attr(link, "href");
    char ref[LOAD_URL_MAX];
    size_t s = 0, e = a->value_len;
    while (s < e && (a->value[s] == ' ' || a->value[s] == '\t' || a->value[s] == '\n' || a->value[s] == '\r'
                     || a->value[s] == '\f')) {
        s++;
    }
    while (e > s && (a->value[e - 1] == ' ' || a->value[e - 1] == '\t' || a->value[e - 1] == '\n'
                     || a->value[e - 1] == '\r' || a->value[e - 1] == '\f')) {
        e--;
    }
    if (e - s >= sizeof(ref)) {
        return false;
    }
    for (size_t k = s; k < e; k++) {
        if (a->value[k] == 0) {
            return false;
        }
        ref[k - s] = a->value[k];
    }
    ref[e - s] = 0;
    return url_parse(g_shown.url, &g_link_base) && url_resolve(&g_link_base, ref, &g_link_url)
           && url_format(&g_link_url, out, cap) != 0;
}

// The element whose id is name (the first in tree order), for "#name".
static const dom_node* element_by_id(const char* name) {
    const dom_node* n = g_shown_page.doc.root;
    while (n) {
        if (n->type == DOM_ELEMENT) {
            const dom_attr* a = dom_get_attr(n, "id");
            if (a && attr_is(a, name)) {
                return n;
            }
        }
        if (n->first) {
            n = n->first;
            continue;
        }
        while (n && !n->next) {
            n = n->parent;
        }
        n = n ? n->next : NULL;
    }
    return NULL;
}

static void navigate(const char* typed);

// A left click at (x, y) in the page area. Returns the URL loaded, or
// NULL (no link there, not http(s), or a fragment of this page: scrolled).
static const char* click_at(int32_t x, int32_t y) {
    static char url[LOAD_URL_MAX];
    if (!rendered() || x < 0 || y < 0) {
        return NULL;
    }
    const dom_node* link = link_of(layout_hit(&g_shown_page.layout, x, (int32_t) (y + g_doc_y)));
    if (link == NULL) {
        return NULL;
    }
    const dom_attr* a = dom_get_attr(link, "href");
    if (a->value_len > 0 && a->value[0] == '#' && a->value_len < 256) {
        // Same document: scroll to the target ("#" / "#top": the top).
        char name[256];
        for (uint32_t k = 1; k < a->value_len; k++) {
            name[k - 1] = a->value[k];
        }
        name[a->value_len - 1] = 0;
        const dom_node* target = name[0] ? element_by_id(name) : NULL;
        int32_t top = 0;
        if (target == NULL || !layout_node_top(target, &top)) {
            top = 0;
        }
        if (scroll_to(top, g_page->r.height)) {
            gt_widget_redraw(g_page);
        }
        return NULL;
    }
    if (!link_url(link, url, sizeof(url))) {
        return NULL;
    }
    navigate(url);
    return url;
}

// The status line follows the link under the mouse.
static void track_hover(void) {
    int32_t mx, my;
    uint8_t buttons;
    const dom_node* link = NULL;
    if (rendered() && gt_mouse_local(g_window->id, &mx, &my, &buttons) && gt_mouse_over(g_window->id)) {
        int32_t x = mx - g_page->r.x, y = my - g_page->r.y;
        if (x >= 0 && y >= 0 && x < (int32_t) g_page->r.width - VIEW_SCROLLBAR_W && y < (int32_t) g_page->r.height) {
            link = link_of(layout_hit(&g_shown_page.layout, x, (int32_t) (y + g_doc_y)));
        }
    }
    if (link == g_hover) {
        return;
    }
    g_hover = link;
    char url[LOAD_URL_MAX];
    if (link && link_url(link, url, sizeof(url))) {
        set_status(url);
    } else {
        status_for_page();
    }
}

// Queue a load; it starts once any running one has stopped.
static void navigate(const char* typed) {
    // An address without a scheme gets https://, like other browsers.
    char url[LOAD_URL_MAX];
    while (*typed == ' ') {
        typed++;
    }
    bool has_scheme = false;
    for (const char* p = typed; *p && *p != '/'; p++) {
        if (p[0] == ':' && p[1] == '/' && p[2] == '/') {
            has_scheme = true;
            break;
        }
    }
    text_copy(url, sizeof(url), has_scheme ? "" : "https://");
    text_append(url, sizeof(url), typed);
    text_copy(g_pending_url, sizeof(g_pending_url), url);
    g_pending = true;
    if (g_busy) {
        g_cancel = true;
    }
    set_address(url);
    set_status("Loading...");
}

static void stop(void) {
    g_pending = false;
    if (g_busy) {
        g_cancel = true;
    }
}

// The UI thread's side of the hand-over, every couple of ticks.
static void on_tick(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_finished) {
        barrier();
        g_finished = false;
        close_worker();
        if (g_pending || g_job.error == LOAD_ERR_STOPPED) {
            // Superseded or stopped: keep the page on screen.
            load_result_free(&g_job);
            page_free(&g_job_page);
            if (!g_pending) {
                g_last_stopped = true;
                set_status("Stopped.");
                if (g_have_page) {
                    set_address(g_shown.url);
                }
            }
        } else {
            view_clear(&g_view);
            load_result_free(&g_shown);
            page_free(&g_shown_page);
            g_shown = g_job;
            g_shown_page = g_job_page;
            g_shown_page.styler.e = &g_shown_page.css;  // moved with the page
            g_job_page = (page_dom){0};  // all of it moved to g_shown_page
            g_job.head.p = NULL;
            g_job.head.cap = 0;
            g_job.head.len = 0;
            g_job.body.p = NULL;
            g_job.body.cap = 0;
            g_job.body.len = 0;
            g_have_page = true;
            g_last_stopped = false;
            g_shown_html = g_shown.error == LOAD_OK && page_is_html(g_shown.head.p, g_shown.head.len);
            g_doc_y = 0;
            g_hover = NULL;
            if (g_shown.error == LOAD_OK) {
                view_set(&g_view, g_shown.head.p, g_shown.head.len, g_shown.body.p, g_shown.body.len);
            }
            set_address(g_shown.url);
            set_title_for(g_shown.url);
            status_for_page();
            gt_widget_redraw(g_page);
        }
    }
    if (g_restyled) {
        barrier();
        close_worker();
        g_restyled = false;
        g_restyling = false;
        g_hover = NULL;
        // Cancelled (a new load, Stop): sheets may be missing. If this page
        // stays, it is styled again (a viewport of 0 never matches).
        if (g_cancel) {
            g_shown_page.layout.vw = 0;
            g_restyle_wanted = true;
        }
        gt_widget_redraw(g_page);
    }
    if (g_pending && !g_busy && !g_finished && !g_restyling) {
        text_copy(g_job_url, sizeof(g_job_url), g_pending_url);
        page_viewport(&g_job_vw, &g_job_vh);
        g_pending = false;
        g_cancel = false;
        g_busy = true;
        barrier();
        g_worker = gt_thread_create((uint64_t) &worker_entry);
        if (g_worker < 0) {
            g_busy = false;
            set_status("Couldn't start the network thread.");
        }
    } else if (g_restyle_wanted && !g_busy && !g_finished && !g_restyling) {
        uint32_t vw, vh;
        page_viewport(&vw, &vh);
        g_restyle_wanted = false;
        if (g_have_page && g_shown_html && g_shown.error == LOAD_OK && g_shown_page.have_style
            && (g_shown_page.layout.vw != vw || g_shown_page.layout.vh != vh)) {
            g_job_vw = vw;
            g_job_vh = vh;
            g_cancel = false;
            g_restyling = true;
            g_busy = true;
            barrier();
            g_worker = gt_thread_create((uint64_t) &restyle_entry);
            if (g_worker < 0) {
                g_busy = false;
                g_restyling = false;
            }
        }
    } else if (g_busy && !g_restyling) {
        static uint64_t last;
        uint64_t now = gt_get_ticks();
        if (now - last >= 20) {
            last = now;
            char s[64] = "Loading... ";
            text_append_dec(s, sizeof(s), loader_progress());
            text_append(s, sizeof(s), " bytes");
            set_status(s);
        }
    } else if (!g_pending) {
        track_hover();
    }
}

// ---- input ----

static void on_go(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    navigate(g_addr);
}

static void on_reload(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    if (g_have_page) {
        navigate(g_shown.url);
    } else if (g_addr_len) {
        navigate(g_addr);
    }
}

static void on_stop(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    stop();
}

static void focus(gt_widget* g) {
    gt_widget* old = g_window->focused;
    g_window->focused = g;
    if (old == g_bar || g == g_bar) {
        gt_widget_redraw(g_bar);
    }
}

static void bar_event(gt_widget* g, const gt_input_event_t* e, void* ctx) {
    (void) ctx;
    if (e->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    bool ext = (e->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0 || e->ascii == 0;
    if (e->ascii == '\n') {
        navigate(g_addr);
        focus(g_page);
        return;
    }
    if (e->ascii == 27) {
        stop();
        return;
    }
    if (e->ascii == 0x08) {
        if (g_cursor > 0) {
            for (size_t i = g_cursor - 1; i < g_addr_len; i++) {
                g_addr[i] = g_addr[i + 1];
            }
            g_addr_len--;
            g_cursor--;
        }
    } else if (e->ascii >= 0x20 && e->ascii < 0x7F && !(e->modifiers & GT_INPUT_MODIFIER_CTRL)) {
        if (g_addr_len + 1 < sizeof(g_addr)) {
            for (size_t i = g_addr_len + 1; i > g_cursor; i--) {
                g_addr[i] = g_addr[i - 1];
            }
            g_addr[g_cursor++] = e->ascii;
            g_addr_len++;
        }
    } else if (ext && e->scancode == GT_KEY_LEFT) {
        if (g_cursor > 0) {
            g_cursor--;
        }
    } else if (ext && e->scancode == GT_KEY_RIGHT) {
        if (g_cursor < g_addr_len) {
            g_cursor++;
        }
    } else if (ext && e->scancode == GT_KEY_HOME) {
        g_cursor = 0;
    } else if (ext && e->scancode == GT_KEY_END) {
        g_cursor = g_addr_len;
    } else if (ext && e->scancode == GT_KEY_DELETE) {
        if (g_cursor < g_addr_len) {
            for (size_t i = g_cursor; i < g_addr_len; i++) {
                g_addr[i] = g_addr[i + 1];
            }
            g_addr_len--;
        }
    } else {
        return;
    }
    gt_widget_redraw(g);
}

static void bar_press(gt_widget* g, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) y;
    (void) buttons;
    (void) ctx;
    bar_visible_chars();  // measures the character width
    size_t pos = g_scroll + (size_t) (x > 8 ? ((uint32_t) (x - 8) * 10 + g_bar_w10 / 2) / g_bar_w10 : 0);
    g_cursor = pos > g_addr_len ? g_addr_len : pos;
    focus(g);
    gt_widget_redraw(g);
}

// Scrolling the rendered page: wheel, arrows, Page Up/Down, Home/End, space.
static bool page_scroll_key(const gt_input_event_t* e, uint32_t h) {
    int64_t page = h > 60 ? (int64_t) h - 40 : 20;
    if (e->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        return scroll_to(g_doc_y + (int64_t) e->wheel_delta * 60, h);
    }
    switch (e->scancode) {
    case GT_KEY_UP: return scroll_to(g_doc_y - 40, h);
    case GT_KEY_DOWN: return scroll_to(g_doc_y + 40, h);
    case GT_KEY_PAGE_UP: return scroll_to(g_doc_y - page, h);
    case GT_KEY_PAGE_DOWN: return scroll_to(g_doc_y + page, h);
    case GT_KEY_HOME: return scroll_to(0, h);
    case GT_KEY_END: return scroll_to(doc_height(), h);
    default: return e->ascii == ' ' && scroll_to(g_doc_y + page, h);
    }
}

static void page_event(gt_widget* g, const gt_input_event_t* e, void* ctx) {
    (void) ctx;
    if (!g_have_page || g_shown.error != LOAD_OK) {
        return;
    }
    if (e->type == GT_INPUT_EVENT_KEY_DOWN && (e->modifiers & GT_INPUT_MODIFIER_CTRL)
        && (e->ascii == 'u' || e->ascii == 'U' || e->ascii == 0x15)) {
        g_raw = !g_raw;
        g_hover = NULL;
        gt_widget_redraw(g);
        return;
    }
    if (rendered() && !(e->type == GT_INPUT_EVENT_KEY_DOWN && (e->ascii == 27 || (e->modifiers & GT_INPUT_MODIFIER_CTRL)))) {
        if (page_scroll_key(e, g->r.height)) {
            g_hover = NULL;
            gt_widget_redraw(g);
        }
        return;
    }
    uint32_t h = g->r.height;
    int64_t page = (int64_t) view_page_rows(h);
    bool moved = false;
    if (e->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        moved = view_scroll(&g_view, (int64_t) e->wheel_delta * 3, h);
    } else if (e->type == GT_INPUT_EVENT_KEY_DOWN) {
        if (e->ascii == 27) {
            stop();
            return;
        }
        if ((e->modifiers & GT_INPUT_MODIFIER_CTRL) && (e->ascii == 'l' || e->ascii == 'L')) {
            focus(g_bar);
            return;
        }
        switch (e->scancode) {
        case GT_KEY_UP: moved = view_scroll(&g_view, -1, h); break;
        case GT_KEY_DOWN: moved = view_scroll(&g_view, 1, h); break;
        case GT_KEY_PAGE_UP: moved = view_scroll(&g_view, -page, h); break;
        case GT_KEY_PAGE_DOWN: moved = view_scroll(&g_view, page, h); break;
        case GT_KEY_HOME: moved = view_scroll_to(&g_view, 0, h); break;
        case GT_KEY_END: moved = view_scroll(&g_view, (int64_t) g_view.row_count, h); break;
        default:
            if (e->ascii == ' ') {
                moved = view_scroll(&g_view, page, h);
            }
            break;
        }
    }
    if (moved) {
        gt_widget_redraw(g);
    }
}

static void page_press(gt_widget* g, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) ctx;
    focus(g);
    g_dragging_bar = x >= (int32_t) g->r.width - VIEW_SCROLLBAR_W;
    if (rendered()) {
        if (g_dragging_bar) {
            if (scrollbar_drag(y, g->r.height)) {
                gt_widget_redraw(g);
            }
        } else if (buttons & 1) {
            click_at(x, y);
        }
        return;
    }
    if (g_dragging_bar && g_have_page && g_shown.error == LOAD_OK && view_scrollbar_drag(&g_view, y, g->r.height)) {
        gt_widget_redraw(g);
    }
}

static void page_drag(gt_widget* g, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) x;
    (void) buttons;
    (void) ctx;
    if (g_dragging_bar && rendered()) {
        if (scrollbar_drag(y, g->r.height)) {
            gt_widget_redraw(g);
        }
        return;
    }
    if (g_dragging_bar && g_have_page && g_shown.error == LOAD_OK && view_scrollbar_drag(&g_view, y, g->r.height)) {
        gt_widget_redraw(g);
    }
}

// ---- the test port ----

static void hex_digest(const uint8_t* data, size_t len, char* out) {
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    hash_once(HASH_SHA256, data ? data : (const uint8_t*) "", len, digest);
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 15];
    }
    out[64] = 0;
}

static bool loading(void) {
    return g_busy || g_pending || g_finished || g_restyling || g_restyled || g_restyle_wanted;
}

static void reply_text(uint8_t* reply, uint32_t* reply_len, const char* text) {
    uint32_t n = 0;
    while (text[n] && n < *reply_len) {
        reply[n] = (uint8_t) text[n];
        n++;
    }
    *reply_len = n;
}

static void on_message(gt_app* app, const uint8_t* msg, uint32_t len, int sender, uint8_t* reply,
                       uint32_t* reply_len) {
    (void) app;
    (void) sender;
    char text[GT_APP_MSG_MAX + 1];
    uint32_t n = len < GT_APP_MSG_MAX ? len : GT_APP_MSG_MAX;
    for (uint32_t i = 0; i < n; i++) {
        text[i] = (char) msg[i];
    }
    text[n] = 0;
    static char out[GT_APP_MSG_MAX];
    out[0] = 0;
    if (starts_with(text, "load ")) {
        navigate(text + 5);
        text_copy(out, sizeof(out), "ok");
    } else if (starts_with(text, "state")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else {
            text_copy(out, sizeof(out), "done ");
            text_append(out, sizeof(out),
                        g_last_stopped ? "stopped" : g_have_page ? load_error_name(g_shown.error) : "none");
        }
    } else if (starts_with(text, "check")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (g_last_stopped) {
            text_copy(out, sizeof(out), "error stopped");
        } else if (!g_have_page) {
            text_copy(out, sizeof(out), "none");
        } else if (g_shown.error != LOAD_OK) {
            text_copy(out, sizeof(out), "error ");
            text_append(out, sizeof(out), load_error_name(g_shown.error));
        } else {
            char digest[65];
            text_append_dec(out, sizeof(out), (uint64_t) g_shown.status);
            text_append(out, sizeof(out), " ");
            text_append_dec(out, sizeof(out), (uint64_t) g_shown.redirects);
            text_append(out, sizeof(out), " ");
            text_append_dec(out, sizeof(out), g_shown.head.len);
            text_append(out, sizeof(out), " ");
            text_append_dec(out, sizeof(out), g_shown.body.len);
            text_append(out, sizeof(out), " ");
            text_append_dec(out, sizeof(out), g_shown.wire_body_len);
            text_append(out, sizeof(out), " ");
            hex_digest(g_shown.head.p, g_shown.head.len, digest);
            text_append(out, sizeof(out), digest);
            text_append(out, sizeof(out), " ");
            hex_digest(g_shown.body.p, g_shown.body.len, digest);
            text_append(out, sizeof(out), digest);
        }
    } else if (starts_with(text, "timing")) {
        // ticks: total connect tls wait
        text_append_dec(out, sizeof(out), g_shown.ticks);
        text_append(out, sizeof(out), " ");
        text_append_dec(out, sizeof(out), g_shown.ticks_connect);
        text_append(out, sizeof(out), " ");
        text_append_dec(out, sizeof(out), g_shown.ticks_tls);
        text_append(out, sizeof(out), " ");
        text_append_dec(out, sizeof(out), g_shown.ticks_wait);
    } else if (starts_with(text, "dom")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (!g_have_page || g_last_stopped) {
            text_copy(out, sizeof(out), "none");
        } else {
            page_describe(&g_shown_page, out, sizeof(out));
        }
    } else if (starts_with(text, "style")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (!g_have_page || g_last_stopped) {
            text_copy(out, sizeof(out), "none");
        } else {
            page_describe_style(&g_shown_page, out, sizeof(out));
        }
    } else if (starts_with(text, "jsrun")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (!g_have_page || g_last_stopped) {
            text_copy(out, sizeof(out), "none");
        } else {
            page_describe_jsrun(&g_shown_page, out, sizeof(out));
        }
    } else if (starts_with(text, "scripts ")) {
        g_scripts = starts_with(text + 8, "on");
        text_copy(out, sizeof(out), g_scripts ? "on" : "off");
    } else if (starts_with(text, "js")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (!g_have_page || g_last_stopped) {
            text_copy(out, sizeof(out), "none");
        } else {
            page_describe_js(&g_shown_page, out, sizeof(out));
        }
    } else if (starts_with(text, "layout")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (!g_have_page || g_last_stopped) {
            text_copy(out, sizeof(out), "none");
        } else {
            page_describe_layout(&g_shown_page, out, sizeof(out));
        }
    } else if (starts_with(text, "render")) {
        if (loading()) {
            text_copy(out, sizeof(out), "busy");
        } else if (!g_have_page || g_last_stopped) {
            text_copy(out, sizeof(out), "none");
        } else {
            if (g_painter == NULL && g_shown_page.have_layout) {
                g_painter = layout_painter_new(page_fonts());
            }
            page_describe_render(&g_shown_page, g_painter, out, sizeof(out));
        }
    } else if (starts_with(text, "resize ")) {
        const char* s = text + 7;
        uint32_t v[2] = {0, 0};
        for (int k = 0; k < 2; k++) {
            while (*s == ' ') {
                s++;
            }
            while (*s >= '0' && *s <= '9' && v[k] < 100000) {
                v[k] = v[k] * 10 + (uint32_t) (*s++ - '0');
            }
        }
        int32_t bx, by;
        uint32_t bw, bh;
        if (gt_window_set_bounds(g_window->id, 40, 40, v[0], v[1]) && gt_window_query(g_window->id, &bx, &by, &bw, &bh)) {
            gt_app_window_layout(g_window, bw, bh);  // now, so the restyle is already wanted
            text_copy(out, sizeof(out), "ok");
        } else {
            text_copy(out, sizeof(out), "error");
        }
    } else if (starts_with(text, "click ")) {
        const char* s = text + 6;
        int32_t v[2] = {0, 0};
        for (int k = 0; k < 2; k++) {
            while (*s == ' ') {
                s++;
            }
            while (*s >= '0' && *s <= '9' && v[k] < 100000) {
                v[k] = v[k] * 10 + (*s++ - '0');
            }
        }
        const char* url = loading() ? NULL : click_at(v[0], v[1]);
        text_copy(out, sizeof(out), url ? url : "none");
    } else if (starts_with(text, "url")) {
        text_copy(out, sizeof(out), g_have_page ? g_shown.url : "");
    } else if (starts_with(text, "stop")) {
        stop();
        text_copy(out, sizeof(out), "ok");
    } else if (starts_with(text, "testroots")) {
        loader_use_test_roots();
        text_copy(out, sizeof(out), "ok");
    } else {
        text_copy(out, sizeof(out), "unknown");
    }
    reply_text(reply, reply_len, out);
}

__attribute__((section(".text.start"))) void _start(void) {
    gt_app_init(&g_app, "browser");
    gt_app_on_message(&g_app, on_message);
    g_window = gt_app_window_create(&g_app, "Browser", WINDOW_W, WINDOW_H);
    if (g_window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(g_window, GT_ICON_BROWSER);
    gt_widget* root = gt_app_window_root(g_window);
    gt_widget_set_padding(root, 0);

    gt_widget* toolbar = gt_row(root);
    gt_widget_set_padding(toolbar, 6);
    g_bar = gt_canvas(toolbar, draw_bar, bar_event, bar_press, NULL, NULL);
    g_bar->fixed_height = 26;  // stays stretched across the row
    gt_button(toolbar, "Go", on_go, NULL);
    gt_button(toolbar, "Reload", on_reload, NULL);
    gt_button(toolbar, "Stop", on_stop, NULL);
    toolbar->fixed_height = 42;

    g_page = gt_canvas(root, draw_page, page_event, page_press, page_drag, NULL);
    g_status = gt_canvas(root, draw_status, NULL, NULL, NULL, NULL);
    gt_widget_set_height(g_status, STATUS_H);
    g_window->focused = g_bar;
    text_copy(g_status_text, sizeof(g_status_text), "Ready.");

    gt_app_add_timer(&g_app, 2, on_tick, NULL);
    gt_app_window_show(g_window);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);
}
