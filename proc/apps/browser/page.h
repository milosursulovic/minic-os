#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "css/cascade.h"
#include "html/dom.h"
#include "dom/dom_js.h"
#include "js/scripts.h"
#include "layout/layout.h"
#include "../../lib/http/url.h"

#pragma GCC visibility push(hidden)

// A loaded body parsed into a DOM (html/): decoded as UTF-8 (the only
// encoding so far), tokenized and tree-built, then styled (css/). Runs on
// the network thread right after the load; the UI thread takes the
// finished page.

#define PAGE_PARSE_MAX ((16u << 20) - 4096)  // code points must fit one 64MB mapping

typedef enum {
    PAGE_NONE,       // nothing parsed (no body yet)
    PAGE_OK,
    PAGE_TOO_LARGE,  // body past PAGE_PARSE_MAX
    PAGE_MEMORY,     // ran out of memory: doc holds what was built
} page_status;

#define PAGE_SHEET_MAX (8u << 20)  // a bigger style sheet is ignored
#define PAGE_SHEETS_MAX 128        // <link>ed and @imported sheets per page (loaded or from the cache)
#define PAGE_IMAGES_MAX 256        // distinct image URLs per page
#define PAGE_IMAGE_PIXELS (4u << 20)   // a bigger image is not shown (16MB decoded)
#define PAGE_PIXELS (8u << 20)         // all of a page's images together
#define PAGE_SCRIPT_MAX (8u << 20)     // a bigger script (or module) is not run

typedef struct {
    page_status status;
    dom_document doc;
    bool have_doc;  // doc is initialized (free it)
    uint64_t ticks; // decoding + parsing
    // The computed styles (page_style): every element's node->style.
    bool have_style;     // css and styler are initialized (free them)
    bool style_ok;       // false: ran out of memory
    css_engine css;
    css_styler styler;
    uint32_t vw, vh;     // the viewport styled for (@media, vw/vh units)
    uint32_t sheets;     // style sheets loaded over the network
    uint64_t style_ticks;
    // Every sheet fetched for this page, by absolute URL (failures too), so
    // styling again at another viewport (page_restyle) needs the network
    // only for sheets no earlier viewport asked for.
    arena sheet_mem;
    hbuf sheet_cache;    // page_sheet*
    // Every <img> image, by absolute URL (failures too), decoded
    // (page_images); restyling reuses them.
    url_t image_base;    // what <img src> resolves against
    bool have_images;
    arena image_mem;
    hbuf image_cache;    // page_image*
    uint32_t images;     // loaded over the network
    uint32_t images_shown;  // decoded
    uint64_t image_pixels;
    uint64_t image_ticks;
    // The layout (page_layout): HTML pages only.
    bool have_layout;    // layout is set up (free it)
    bool layout_ok;      // false: ran out of memory
    layout_tree layout;
    uint64_t layout_ticks;
    // The scripts (page_scripts): parsed, not run yet.
    bool have_js;
    bool js_ok;          // false: ran out of memory
    js_page_scripts js;
    uint32_t js_dump_len;
    uint8_t js_digest[32];  // SHA-256 of js_scripts_dump()
    uint64_t js_ticks;
    // The scripts run (page_parse with scripts): what dom_js counted, and
    // the document after them as Chrome's --dump-dom prints it.
    bool have_jsrun;
    bool jsrun_ok;       // false: ran out of memory
    dom_js_stats jsrun;
    uint32_t jsrun_len;
    uint8_t jsrun_digest[32];
    uint64_t jsrun_ticks;
} page_dom;

// Decodes and parses body. With scripts (an HTML response), the page's
// scripts run as the parser reaches them (dom/: classic and module
// scripts, external ones and modules fetched through the loader relative
// to url, the page's final URL, 2xx and at most PAGE_SCRIPT_MAX), then the
// deferred and async ones, DOMContentLoaded and load; the VM is freed
// afterwards. cancel stops the fetches.
void page_parse(const uint8_t* body, size_t len, page_dom* out, const char* url, bool scripts,
                volatile bool* cancel);
// Computes p's styles: the UA sheets, <style> and <link rel=stylesheet>
// (with @import), sheets loaded through the loader relative to url (the
// page's final URL) - 2xx, and text/css unless a same-origin sheet of a
// quirks-mode page (the HTML Standard's rule). cancel stops sheet loads.
void page_style(page_dom* p, const char* url, uint32_t vw, uint32_t vh, volatile bool* cancel);
// Loads and decodes the images of p's <img src> elements (resolved
// against url, the page's final URL), one at a time, in document order:
// 2xx responses, PNG/JPEG/GIF by signature (never by Content-Type, as
// browsers sniff images), first frame, EXIF orientation applied, within
// PAGE_IMAGE_PIXELS / PAGE_PIXELS. cancel stops it.
void page_images(page_dom* p, const char* url, volatile bool* cancel);
// Lays the styled page out for a viewport vw x vh (again, after a
// resize), with the images page_images() loaded. The fonts (page_fonts) load on first use.
void page_layout(page_dom* p, uint32_t vw, uint32_t vh);
// Styles and lays the page out again for another viewport (@media, vw/vh
// units, percentages): a new cascade over the same sheets, from the cache.
void page_restyle(page_dom* p, const char* url, uint32_t vw, uint32_t vh, volatile bool* cancel);
void page_free(page_dom* p);
// Parses the page's scripts (js/scripts.h: inline classic and module
// scripts, as the HTML Standard picks them) and keeps the counts and the
// SHA-256 of their AST dump.
void page_scripts(page_dom* p);
// DejaVu Sans and DejaVu Sans Mono from /ext2/fonts, read once (the first
// layout, on the network thread; afterwards read-only).
const layout_fonts* page_fonts(void);
// Is the response (its header block) HTML: Content-Type text/html or
// application/xhtml+xml, or none at all?
bool page_is_html(uint8_t* head, size_t len);

// "<nodes> <quirks> <dump bytes> <SHA-256 of the html5lib-format dump>",
// the browser port's `dom` answer; tools/html_test/html_host_test prints
// the same counts and dump for the same body on the host.
void page_describe(const page_dom* p, char* out, size_t cap);

// "<vw> <vh> <elements> <styles> <rules> <dump bytes> <SHA-256 of
// css_dump_styles()>", the port's `style` answer, or "none" / "error
// memory"; tools/css_test/css_host_test prints the same for the same page.
void page_describe_style(const page_dom* p, char* out, size_t cap);

// "<vw> <vh> <dump bytes> <SHA-256 of layout_dump()>", the port's
// `layout` answer, or "none" / "error memory";
// tools/layout_test/layout_host_test geom prints the same dump.
void page_describe_layout(const page_dom* p, char* out, size_t cap);
// "<scripts> <external> <ok> <dump bytes> <SHA-256 of js_scripts_dump()>",
// the port's `js` answer, or "none" / "error memory"; tools/js_test/
// js_host_test scripts prints the same dump and counts for the same page.
void page_describe_js(const page_dom* p, char* out, size_t cap);
// "<run> <external> <failed> <errors> <modules> <stopped> <dump bytes>
// <SHA-256 of the document as --dump-dom prints it>", the port's `jsrun`
// answer, or "off" (parsed without scripts) / "none" / "error memory";
// tools/dom_test/dom_host_test jsrun prints the same.
void page_describe_jsrun(const page_dom* p, char* out, size_t cap);
// "<width> <height> <SHA-256>" of the whole document painted (RGB bytes,
// row by row), the port's `render` answer; layout_host_test render prints
// the same.
void page_describe_render(const page_dom* p, layout_painter* painter, char* out, size_t cap);

#pragma GCC visibility pop
