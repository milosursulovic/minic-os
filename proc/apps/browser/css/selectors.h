#pragma once
// Selectors Level 4: parsing a selector list from tokens, specificity,
// and matching against the DOM (html/dom.h).

#include "../html/dom.h"
#include "syntax.h"

#pragma GCC visibility push(hidden)

typedef enum {
    SS_TYPE,       // name (lowercase in lname)
    SS_UNIVERSAL,
    SS_ID,
    SS_CLASS,
    SS_ATTR,
    SS_PSEUDO,     // pseudo-class without arguments (pc)
    SS_NTH,        // :nth-*(An+B [of S])
    SS_NOT,
    SS_IS,         // :is() / :where() (where: zero specificity) / &
    SS_HAS,
    SS_LANG,
    SS_DIR,
    SS_HEADING,    // :heading / :heading(levels): mask of levels in a
    SS_ANCHOR,     // internal: the subject of a :has() relative selector
} simple_kind;

typedef enum {
    ATTR_EXISTS,
    ATTR_EQ,
    ATTR_INCLUDES,  // ~=
    ATTR_DASH,      // |=
    ATTR_PREFIX,    // ^=
    ATTR_SUFFIX,    // $=
    ATTR_SUBSTR,    // *=
} attr_op;

typedef enum {
    PC_ROOT, PC_EMPTY, PC_FIRST_CHILD, PC_LAST_CHILD, PC_ONLY_CHILD, PC_FIRST_OF_TYPE, PC_LAST_OF_TYPE,
    PC_ONLY_OF_TYPE, PC_LINK, PC_ANY_LINK, PC_VISITED, PC_HOVER, PC_ACTIVE, PC_FOCUS, PC_FOCUS_VISIBLE,
    PC_FOCUS_WITHIN, PC_TARGET, PC_CHECKED, PC_DISABLED, PC_ENABLED, PC_REQUIRED, PC_OPTIONAL, PC_READ_ONLY,
    PC_READ_WRITE, PC_PLACEHOLDER_SHOWN, PC_DEFAULT, PC_INDETERMINATE, PC_DEFINED, PC_SCOPE, PC_VALID,
    PC_INVALID, PC_IN_RANGE, PC_OUT_OF_RANGE, PC_NEVER,  // states this browser never has (autofill, modal...)
    PC_OPEN,
} pseudo_class;

typedef enum {
    PE_NONE,
    PE_BEFORE,
    PE_AFTER,
    PE_FIRST_LINE,
    PE_FIRST_LETTER,
    PE_MARKER,
    PE_PLACEHOLDER,
    PE_SELECTION,
    PE_BACKDROP,
    PE_OTHER,  // a valid pseudo-element this browser doesn't render
} pseudo_element;

typedef struct css_selector_list css_selector_list;

typedef struct {
    uint8_t kind;
    uint8_t op;       // attr_op; SS_IS: 1 = :where; SS_NTH: bit 0 last, bit 1 of-type
    uint8_t ci;       // SS_ATTR: 0 default, 1 "i", 2 "s"
    uint8_t ns;       // SS_TYPE/UNIVERSAL: 0 any namespace, 1 HTML only (the default namespace), 2 SVG, 3 MathML
    uint16_t pc;      // pseudo_class
    const char* name; // as written (SS_TYPE keeps case for SVG), attribute name lowercased
    uint32_t name_len;
    const char* value;
    uint32_t value_len;
    int32_t a, b;     // SS_NTH
    css_selector_list* sub;
} css_simple;

typedef enum { COMB_DESCENDANT, COMB_CHILD, COMB_NEXT, COMB_SUBSEQUENT } combinator;

typedef struct {
    uint32_t n;
    css_simple* s;
    uint8_t comb;  // the combinator to the compound on the LEFT (ignored for the first)
} css_compound;

typedef struct {
    uint32_t n;            // compounds, left to right
    css_compound* c;
    uint32_t specificity;  // (a << 20) | (b << 10) | c
    uint8_t pseudo;        // pseudo_element of the subject
    uint8_t relative;      // :has() argument: the leading combinator + 1 (0 = not relative)
} css_selector;

struct css_selector_list {
    uint32_t n;
    css_selector* s;
};

typedef struct {
    uint8_t default_ns;  // 0 none (any), 1 HTML (an @namespace for XHTML), 2 other
    const css_selector_list* parent;  // for &: the enclosing style rule's selectors (NULL at top level)
    hbuf* scratch;  // reused working memory (NULL: one of its own per call)
} css_selector_parse_ctx;

// Parses [i, end) as a <selector-list> (forgiving = false: one bad
// selector invalidates the list). NULL if invalid or out of memory.
css_selector_list* css_parse_selector_list(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end,
                                           const css_selector_parse_ctx* ctx);

typedef struct {
    bool quirks;               // class/id match case-insensitively
    const dom_node* scope;     // :scope (the root element when NULL)
    const dom_node* has_subject;
    // Work left (one unit per compound tried, :has() candidate and
    // "of S" sibling): what hostile selectors may still cost after the
    // pruning, quadratic at worst. At zero nothing matches any more.
    uint64_t* budget;
} css_match_ctx;

// The match budget for a document of n elements (see css_match_ctx): a
// large real page needs well under 100 units per element.
#define CSS_MATCH_BUDGET(n) ((4ull << 20) + 256ull * (n))

// Element sibling positions (dom_node.sib) for every element under root,
// in linear time; scratch is reused working memory; *elements counts them.
// :nth-*() without "of S" reads them, so call this after the tree
// changes, before matching.
bool css_index_siblings(dom_node* root, hbuf* scratch, uint32_t* elements);

bool css_match_selector(const css_selector* s, const dom_node* el, const css_match_ctx* ctx);

// Bits for "this element's own stuff" used by the rule index.
bool css_has_class(const dom_node* el, const char* cls, uint32_t len, bool quirks);

#pragma GCC visibility pop
