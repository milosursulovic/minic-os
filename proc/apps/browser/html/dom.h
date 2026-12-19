#pragma once
// The DOM the HTML parser builds: documents, doctypes, elements (with
// namespace, attributes and, for template, a contents fragment), text,
// comments and processing instructions. Every node and string lives in
// the document's arena; dom_document_free() releases it all at once.

#include "html_mem.h"
#include "tags.h"

#pragma GCC visibility push(hidden)

typedef enum {
    DOM_DOCUMENT,
    DOM_DOCTYPE,
    DOM_ELEMENT,
    DOM_TEXT,
    DOM_COMMENT,
    DOM_PI,
    DOM_FRAGMENT,
} dom_type;

typedef enum {
    DOM_NS_HTML,
    DOM_NS_SVG,
    DOM_NS_MATHML,
} dom_ns;

typedef enum {
    DOM_ATTR_NONE,
    DOM_ATTR_XLINK,
    DOM_ATTR_XML,
    DOM_ATTR_XMLNS,
} dom_attr_ns;

typedef enum {
    DOM_NO_QUIRKS,
    DOM_QUIRKS,
    DOM_LIMITED_QUIRKS,
} dom_quirks;

typedef struct {
    char* name;  // local name (the part after "xlink:" etc. when ns is set)
    uint32_t name_len;
    char* value;
    uint32_t value_len;
    uint8_t ns;  // dom_attr_ns
} dom_attr;

#define DOM_FLAG_HTML_INTEGRATION 1  // a MathML annotation-xml with encoding text/html or application/xhtml+xml
#define DOM_FLAG_SCRIPT_STARTED 2      // a script's "already started" (dom/runner.c)
#define DOM_FLAG_PARSER_SCRIPT 4       // a script the parser inserted ("parser document" set)
#define DOM_FLAG_OPEN 0x80             // on the parser's stack of open elements (tree.c only)

typedef struct dom_node dom_node;
struct dom_node {
    uint8_t type;   // dom_type
    uint8_t ns;     // dom_ns, elements
    uint8_t flags;
    uint16_t tag;   // html_tag of the (lowercased) local name, TAG_UNKNOWN if none
    dom_node* parent;
    dom_node* first;
    dom_node* last;
    dom_node* prev;
    dom_node* next;
    // Element: local name. Doctype: name. PI: target.
    char* name;
    uint32_t name_len;
    dom_attr* attrs;
    uint32_t attr_count;
    // Text, comment, PI: data (UTF-8, NUL-terminated).
    char* data;
    uint32_t data_len;
    uint32_t data_cap;
    // Doctype
    char* public_id;
    uint32_t public_len;
    char* system_id;
    uint32_t system_len;
    // Template: its contents.
    dom_node* content;
    // Element: its computed style (css/cascade.c), NULL until styled.
    const void* style;
    // Element: 1-based position among its element siblings - from the
    // first, from the last, of its type from the first, of its type from
    // the last - for :nth-*(); set by css_index_siblings().
    uint32_t sib[4];
    // Element, text: its layout box (layout/), NULL if it has none.
    void* box;
    // Its JavaScript wrapper (a js value, dom/bindings.c), 0 if none yet.
    uint64_t js;
};

typedef struct {
    arena mem;
    dom_node* root;       // the Document node
    uint8_t quirks;       // dom_quirks
    bool out_of_memory;   // the parse stopped early; the tree is what was built
    uint32_t node_count;
} dom_document;

bool dom_document_init(dom_document* d);  // false when out of memory
void dom_document_free(dom_document* d);

dom_node* dom_new_node(dom_document* d, dom_type type);
char* dom_strdup(dom_document* d, const char* s, uint32_t len);  // NUL-terminated copy
// Inserts node into parent before ref (NULL: at the end); node is removed
// from where it was first.
void dom_insert_before(dom_node* parent, dom_node* node, dom_node* ref);
void dom_remove(dom_node* node);
// Appends UTF-8 data to a text or comment node.
bool dom_append_data(dom_document* d, dom_node* node, const char* data, uint32_t len);
const dom_attr* dom_get_attr(const dom_node* element, const char* name);

// The tree below root in html5lib's tree-construction test format ("| "
// lines, two spaces of indent per level, attributes sorted). With
// children_only, root itself isn't printed (a document or a fragment's
// result).
bool dom_dump(const dom_node* root, hbuf* out);

#pragma GCC visibility pop
