#pragma once
// JavaScript on a page: the DOM bindings (bindings.c) and the script runner
// (runner.c). One VM per page, made before the parse; the parser calls
// dom_js_on_script at every parser-inserted script's end tag, the scripts
// run there (and may change the tree), dom_js_finish runs what was deferred
// and fires DOMContentLoaded and load.

#include "../html/dom.h"

#pragma GCC visibility push(hidden)

typedef struct dom_page_js dom_page_js;

typedef struct {
    // Resolves spec (UTF-8) against base (NULL: the document's URL) and
    // appends the absolute URL to out; false when it isn't a valid URL.
    bool (*resolve)(void* ctx, const char* base, uint32_t base_len, const char* spec, uint32_t len, hbuf* out);
    // An absolute URL's bytes, held until release; false when they can't
    // be had.
    bool (*fetch)(void* ctx, const char* url, uint32_t len, const uint8_t** out, uint32_t* out_len);
    void (*release)(void* ctx, const uint8_t* p, uint32_t len);
    void* ctx;
    const char* url;      // the document's URL
    uint32_t url_len;
    uint64_t step_limit;  // instructions for the whole page (0: DOM_JS_STEPS)
    double now;           // Date.now()'s clock, ms since the epoch (fixed for the page)
} dom_script_host;

#define DOM_JS_STEPS 200000000ull

typedef struct {
    uint32_t run;       // scripts executed
    uint32_t external;  // of them fetched
    uint32_t failed;    // external scripts that couldn't be fetched
    uint32_t errors;    // uncaught exceptions
    uint32_t modules;   // of them module scripts
    bool stopped;       // the step limit or memory ended the page's scripts
} dom_js_stats;

// NULL when out of memory. console (may be NULL) gets console.* and
// uncaught errors, one line each.
dom_page_js* dom_js_new(dom_document* doc, const dom_script_host* host, hbuf* console);
// html_parse_options.on_script with script_ctx = the dom_page_js.
void dom_js_on_script(void* ctx, dom_node* script);
// After the parse: deferred and async scripts, DOMContentLoaded, load.
void dom_js_finish(dom_page_js* pj);
const dom_js_stats* dom_js_get_stats(const dom_page_js* pj);
// Frees the VM; the tree stays (every node's js is cleared).
void dom_js_free(dom_page_js* pj);

#pragma GCC visibility pop
