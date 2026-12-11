#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "css/cascade.h"
#include "html/dom.h"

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
#define PAGE_SHEETS_MAX 128        // <link>ed and @imported sheets loaded per page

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
} page_dom;

void page_parse(const uint8_t* body, size_t len, page_dom* out);
// Computes p's styles: the UA sheets, <style> and <link rel=stylesheet>
// (with @import), sheets loaded through the loader relative to url (the
// page's final URL) - 2xx, and text/css unless a same-origin sheet of a
// quirks-mode page (the HTML Standard's rule). cancel stops sheet loads.
void page_style(page_dom* p, const char* url, uint32_t vw, uint32_t vh, volatile bool* cancel);
void page_free(page_dom* p);

// "<nodes> <quirks> <dump bytes> <SHA-256 of the html5lib-format dump>",
// the browser port's `dom` answer; tools/html_test/html_host_test prints
// the same counts and dump for the same body on the host.
void page_describe(const page_dom* p, char* out, size_t cap);

// "<vw> <vh> <elements> <styles> <rules> <dump bytes> <SHA-256 of
// css_dump_styles()>", the port's `style` answer, or "none" / "error
// memory"; tools/css_test/css_host_test prints the same for the same page.
void page_describe_style(const page_dom* p, char* out, size_t cap);

#pragma GCC visibility pop
