#pragma once
// The cascade: which declarations apply to each element (the rule index,
// selector matching, origins, layers, importance, specificity, order),
// presentational hints, custom properties and var(), and the computed
// style of every element of a document (hash-consed: elements with the
// same style share one). Also the stylesheet collection (<style>, <link>)
// and the computed-style dump the tests compare with a real browser.

#include "sheet.h"

#pragma GCC visibility push(hidden)

typedef struct {
    const char* name;  // "--x"
    uint32_t len;
    const css_token* t;  // the value (var() already substituted); NULL: guaranteed-invalid
    uint32_t n;
} css_custom_entry;

// An element's custom properties (Chromium's two levels): its own
// entries, then a flat base map shared with relatives - so an element that
// sets one property doesn't copy the 1500 its :root defines. A name's
// value: the own entry; else a registered non-inheriting property's
// initial value; else the base's entry; else a registered initial value;
// else guaranteed-invalid.
struct css_custom {
    uint32_t n;
    css_custom_entry* e;
    uint32_t* idx;               // own entries by name: slot -> entry + 1 (mask + 1 slots)
    uint32_t mask;
    const css_custom* base;      // NULL, or a map whose base is NULL
    bool noninh;                 // an own entry is a registered non-inheriting property
};

typedef struct {
    css_engine* e;
    arena mem;            // computed styles, custom properties, inline-style tokens
    hbuf cands;           // working memory, reused for every element
    hbuf decls;
    hbuf toks;
    hbuf text;
    hbuf customs;
    hbuf cidx;            // the customs' name index
    css_lex_scratch lex;  // style attributes and hints, one element after another
    css_style** table;    // hash-cons buckets
    uint32_t buckets;
    uint32_t styles;      // distinct computed styles
    uint32_t elements;    // elements styled
    uint64_t budget;      // selector match work left (0: spent, see css_match_ctx)
    uint64_t budget_total;
    uint32_t* anc;        // the ancestor filter's counters (cascade.c)
    bool out_of_memory;
} css_styler;

// Adds the document's <style> sheets and <link rel=stylesheet>s (through
// e->fetch, relative to base), in tree order.
bool css_collect_sheets(css_engine* e, const dom_document* doc, const char* base);
// Computes every element's style (node->style). e must be finished.
bool css_style_document(css_engine* e, dom_document* doc, css_styler* out);
void css_styler_free(css_styler* s);

// One line per element and dumped property: "<index> <name> <prop>: <value>",
// after a "viewport <w> <h>" line; elements in tree order. With a flush
// callback the dump streams: whenever out holds 64KB or more (and at the
// end) its bytes go to flush and out is emptied, so a page of 20k elements
// (~50MB of dump) never sits in memory. False if out ran out of memory.
typedef void (*css_dump_flush)(void* ctx, const uint8_t* data, uint32_t len);
bool css_dump_styles(const dom_document* doc, float vw, float vh, hbuf* out, css_dump_flush flush, void* ctx);

#pragma GCC visibility pop
