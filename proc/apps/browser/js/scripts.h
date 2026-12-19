#pragma once
// A page's scripts through the JavaScript front end: which <script>
// elements a browser would run, parsed, their ASTs dumped.

#include <stdbool.h>
#include <stdint.h>

#include "../html/dom.h"

#pragma GCC visibility push(hidden)

typedef struct {
    uint32_t scripts;   // inline scripts parsed
    uint32_t external;  // scripts with src (not fetched yet)
    uint32_t ok;        // inline scripts without a SyntaxError
} js_page_scripts;

// Every HTML <script> in root's tree (tree order; template contents are
// not in it) that the HTML Standard's "prepare the script element" would
// run: classic or module by its type / language (a JavaScript MIME type
// essence match, or "module"; anything else is a data block), not a
// classic one with nomodule, and not empty. Each inline one is parsed (as a
// script or a module) and appended to out as "classic ok\n<js_dump>\n" or
// "module error <line>:<col> <message>\n". False when out of memory.
// A script element's type: from its type / language attributes.
enum { KIND_NONE, KIND_CLASSIC, KIND_MODULE };
int js_script_kind(const dom_node* el);

bool js_scripts_dump(const dom_node* root, hbuf* out, js_page_scripts* st);

#pragma GCC visibility pop
