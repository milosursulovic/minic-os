#pragma once
// Style sheets: CSS Syntax 5's rule and declaration parsing over the token
// array, the at-rules that matter for computed style (@media, @supports,
// @layer, @import, @namespace, @property; the rest are skipped), CSS
// Nesting, and the engine that holds every rule of a document's sheets.

#include "props.h"
#include "selectors.h"

#pragma GCC visibility push(hidden)

enum {
    ORIGIN_UA,
    ORIGIN_HINTS,   // the HTML Standard's presentational-hint rules: author level, before every author rule
    ORIGIN_AUTHOR,
};

typedef struct {
    const css_selector_list* sel;
    const css_decl* d;
    uint32_t nd;
    uint32_t order;   // source order across every sheet
    uint16_t layer;   // index into the engine's layers (0 = unlayered)
    uint8_t origin;
} css_rule;

typedef struct {
    const char* name;  // full dotted name ("a.b"); anonymous layers get a unique one
    uint32_t len;
    int32_t parent;    // index, -1 for the top level
    uint32_t rank;     // cascade order (higher wins for normal declarations); set by css_engine_finish
} css_layer;

typedef struct {
    const char* name;  // "--x"
    uint32_t len;
    bool inherits;
    const css_token* initial;  // tokens of initial-value (none: guaranteed-invalid)
    uint32_t ninitial;
} css_registered;

// Loads an @import'ed or <link>ed sheet: url is resolved against base by
// the callee, the body goes into data (the caller frees it), the URL it
// came from into new_base. False if it can't be loaded.
typedef bool (*css_fetch_fn)(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* data,
                             hbuf* new_base);

// Resolves a url() against base (a sheet's or the document's URL) into
// out. False if it can't be resolved.
typedef bool (*css_resolve_fn)(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* out);

typedef struct {
    arena mem;        // rules, selectors, declarations, tokens: everything lives here
    hbuf rules;       // css_rule
    hbuf layers;      // css_layer
    hbuf registered;  // css_registered
    hbuf scratch;     // parsing working memory
    uint32_t order;
    uint32_t anon_layers;
    uint32_t imports;
    float vw, vh;     // the viewport, for @media
    bool quirks;
    bool finished;
    bool out_of_memory;
    css_fetch_fn fetch;
    void* fetch_ctx;
    // background-image url()s are resolved when parsed, against the sheet's
    // URL, or doc_base (css_collect_sheets) for style attributes, hints
    // and var() substitutions. NULL: they stay as written.
    css_resolve_fn resolve;
    void* resolve_ctx;
    const char* doc_base;
    // The rule index (css_engine_finish).
    struct css_index* index;
    // The registrations in effect (the last per name), indexed by name
    // (css_engine_finish): slot -> index into registered + 1.
    uint32_t* reg_idx;
    uint32_t reg_mask;
    uint32_t* reg_eff;      // indices into registered, in order
    uint32_t nreg_eff;
    bool reg_noninherited;  // some registration in effect doesn't inherit
} css_engine;

bool css_engine_init(css_engine* e, float vw, float vh, bool quirks);
void css_engine_free(css_engine* e);
// Parses a sheet's bytes (UTF-8) and adds its rules. media: the <style>/
// <link> media attribute (NULL: all); base: where relative @import URLs
// resolve.
bool css_add_sheet(css_engine* e, const uint8_t* text, uint32_t len, uint8_t origin, const char* base,
                   const char* media, uint32_t media_len);
// The UA sheet (and the quirks additions) plus the presentational-hint rules.
bool css_add_ua_sheets(css_engine* e);
// Parses a style attribute's declarations into out (css_decl), from mem.
bool css_parse_inline_style(css_engine* e, arena* mem, const char* text, uint32_t len, hbuf* out,
                            css_lex_scratch* scratch);
// Resolves v's url()s (the value of longhand prop) against base in place,
// with e->resolve, copying the results into mem; one that doesn't resolve
// becomes empty (it loads nothing).
void css_resolve_urls(const css_engine* e, arena* mem, const char* base, uint16_t prop, css_value* v);
// Layer ranks and the rule index; call once every sheet is in.
bool css_engine_finish(css_engine* e);

// A media query list (an attribute value or an @media prelude) against
// the engine's viewport.
bool css_media_matches(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end);
bool css_media_text_matches(css_engine* e, const char* text, uint32_t len);

const css_registered* css_find_registered(const css_engine* e, const char* name, uint32_t len);

#pragma GCC visibility pop
