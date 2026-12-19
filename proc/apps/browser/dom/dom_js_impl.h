#pragma once
// What bindings.c and runner.c share.

#include "dom_js.h"
#include "../js/js_rt.h"
#include "../js/js_lib.h"
#include "../css/syntax.h"

#pragma GCC visibility push(hidden)

// prototypes (and interface objects) the bindings make
enum {
    DP_EVENT_TARGET, DP_WINDOW, DP_NODE, DP_ELEMENT, DP_HTML_ELEMENT, DP_TEMPLATE, DP_CHARDATA, DP_TEXT,
    DP_COMMENT, DP_PI, DP_DOCUMENT, DP_DOCTYPE, DP_FRAGMENT, DP_EVENT, DP_DOMEXCEPTION, DP_COUNT
};

// js_host.kind
enum { HK_LISTENERS, HK_NODE, HK_EVENT };

#define DOM_SCRIPT_NESTING 32  // deeper inserted scripts don't run (a RangeError)
#define DOM_SEL_CACHE 16       // parsed selectors kept (querySelector & co.)
#define DOM_FLAG_ATTR_CAP 8  // attrs has room for the next power of two (bindings.c made it)

typedef struct {
    const char* text;  // in sel_mem
    uint32_t len;
    void* list;        // css_selector_list
} dom_sel_entry;

struct dom_page_js {
    js_vm* vm;
    dom_document* doc;
    dom_script_host host;
    hbuf* console;
    js_object* proto[DP_COUNT];
    js_object* roots;          // an array: everything the VM must keep (wrappers, prototypes)
    js_host* window;           // window's listeners (in its extra)
    dom_node* current_script;  // document.currentScript
    uint8_t ready;             // 0 loading, 1 interactive, 2 complete
    uint32_t mutations;        // changes made through the bindings
    uint32_t indexed_mut, indexed_count;
    bool indexed;              // dom_node.sib is current for the document
    hbuf scratch;              // css_index_siblings
    hbuf tmp;                  // string conversions
    hbuf out;                  // strings being built (serialization, textContent, console)
    hbuf stack;                // every walk's working list (bindings.c: smark/spush/spop)
    hbuf cps;                  // fragment parsing's input
    uint64_t work;             // native work since the last call returned (charged as steps)
    arena sel_mem;             // the cached selectors
    dom_sel_entry sel[DOM_SEL_CACHE];
    uint32_t sel_next, sel_parses;
    css_lex_scratch lex;
    hbuf deferred, later;      // defer scripts and modules; async and inserted ones (runner.c)
    uint32_t later_pos;
    uint32_t inline_modules;   // their registry keys
    uint32_t depth;            // scripts running inside scripts (inserted ones run at once)
    dom_js_stats st;
};

// bindings.c
bool dom_bind_init(dom_page_js* pj);
bool dom_connected(const dom_page_js* pj, const dom_node* n);
// Fires a plain event: DOMContentLoaded at the document (bubbling to
// window) or load at window.
void dom_fire(dom_page_js* pj, const char* type, bool at_document);
// The pending exception, taken (the VM is cleared of it).
jsv dom_take_exc(js_vm* vm);
void dom_report(dom_page_js* pj, jsv exc);  // "Uncaught ..." on the console
// runner.c
void dom_prepare_script(dom_page_js* pj, dom_node* el, bool from_parser);

#pragma GCC visibility pop
