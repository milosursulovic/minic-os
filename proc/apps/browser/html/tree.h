#pragma once
// HTML tree construction (HTML Standard 13.2.6) and fragment parsing
// (13.4): every insertion mode, the adoption agency algorithm, foster
// parenting, templates, foreign content (SVG, MathML) and quirks mode
// from the doctype. "scripting" decides how noscript parses; on_script, when
// set, is called at a parser-inserted HTML script's end tag (the text mode's
// "</script>"), with the tree as built so far - the embedder prepares and
// runs it there, and may change the tree. Fragment parsing never calls it.

#include "dom.h"
#include "tokenizer.h"

#pragma GCC visibility push(hidden)

typedef struct {
    bool scripting;
    void (*on_script)(void* ctx, dom_node* script);
    void* script_ctx;
    // Fragment parsing: the context element's namespace and local name.
    bool fragment;
    uint8_t context_ns;
    const char* context_name;
    uint32_t context_name_len;
} html_parse_options;

// Parses in[0..len) (code points, newlines normalized) into doc, which the
// caller has initialized. For a fragment, *fragment_root is the html
// element whose children are the result. False if memory ran out (doc
// then holds what was built so far).
bool html_parse(dom_document* doc, const uint32_t* in, uint32_t len, const html_parse_options* opt,
                dom_node** fragment_root);

#pragma GCC visibility pop
