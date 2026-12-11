#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "html/dom.h"

#pragma GCC visibility push(hidden)

// A loaded body parsed into a DOM (html/): decoded as UTF-8 (the only
// encoding so far), tokenized and tree-built. Runs on the network thread
// right after the load; the UI thread takes the finished page.

#define PAGE_PARSE_MAX ((16u << 20) - 4096)  // code points must fit one 64MB mapping

typedef enum {
    PAGE_NONE,       // nothing parsed (no body yet)
    PAGE_OK,
    PAGE_TOO_LARGE,  // body past PAGE_PARSE_MAX
    PAGE_MEMORY,     // ran out of memory: doc holds what was built
} page_status;

typedef struct {
    page_status status;
    dom_document doc;
    bool have_doc;  // doc is initialized (free it)
    uint64_t ticks; // decoding + parsing
} page_dom;

void page_parse(const uint8_t* body, size_t len, page_dom* out);
void page_free(page_dom* p);

// "<nodes> <quirks> <dump bytes> <SHA-256 of the html5lib-format dump>",
// the browser port's `dom` answer; tools/html_test/html_host_test prints
// the same counts and dump for the same body on the host.
void page_describe(const page_dom* p, char* out, size_t cap);

#pragma GCC visibility pop
