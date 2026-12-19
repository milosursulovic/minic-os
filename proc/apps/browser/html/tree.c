// HTML tree construction (tree.h), following HTML Standard 13.2.6 rule by
// rule. Parse errors are not reported, only recovered from. The standard's
// sanitizer, streaming, custom elements and declarative shadow roots are
// not used by this browser and are left out.

#include "tree.h"

typedef enum {
    M_INITIAL,
    M_BEFORE_HTML,
    M_BEFORE_HEAD,
    M_IN_HEAD,
    M_IN_HEAD_NOSCRIPT,
    M_AFTER_HEAD,
    M_IN_BODY,
    M_TEXT,
    M_IN_TABLE,
    M_IN_TABLE_TEXT,
    M_IN_CAPTION,
    M_IN_COLUMN_GROUP,
    M_IN_TABLE_BODY,
    M_IN_ROW,
    M_IN_CELL,
    M_IN_TEMPLATE,
    M_AFTER_BODY,
    M_IN_FRAMESET,
    M_AFTER_FRAMESET,
    M_AFTER_AFTER_BODY,
    M_AFTER_AFTER_FRAMESET,
} insertion_mode;

enum { DONE, REPROCESS };

// One token as the tree builder sees it: characters come one at a time.
typedef struct {
    uint8_t type;  // html_token_type (HTML_TOK_CHARS = one character, cp)
    uint32_t cp;
    uint16_t tag;
    const char* name;
    uint32_t name_len;
    const html_attr* attrs;
    uint32_t attr_count;
    bool self_closing;
    const html_token* src;  // comment, PI, doctype
} tk;

typedef struct {
    dom_document* doc;
    html_tokenizer tok;
    hbuf open;            // the stack of open elements (dom_node*)
    hbuf active;          // the list of active formatting elements (NULL = marker)
    hbuf template_modes;  // uint32_t
    hbuf table_chars;     // pending table character tokens (code points)
    hbuf text;            // pending text (UTF-8)
    dom_node* text_parent;
    dom_node* text_ref;
    int mode;
    int original_mode;
    dom_node* head;
    dom_node* form;
    dom_node* context;  // fragment context element (not in any tree)
    bool scripting;
    void (*on_script)(void* ctx, dom_node* script);
    void* script_ctx;
    bool frameset_ok;
    bool foster;
    bool skip_lf;
    bool stopped;
    bool has_selectedcontent;  // a selectedcontent element exists somewhere
    // How many elements of each kind the stack holds (HTML elements by tag,
    // others by a hash of the name), so the scope checks and "is X open?"
    // questions that find nothing cost O(1), not O(depth): a page with
    // 100k nested elements stays linear.
    uint32_t open_tags[TAG_COUNT];
    uint32_t open_other[64];
} parser;

enum { SCOPE_DEFAULT, SCOPE_LIST, SCOPE_BUTTON, SCOPE_TABLE };

static int dispatch(parser* p, tk* t);
static int in_body(parser* p, tk* t);
static int in_head(parser* p, tk* t);
static int in_table(parser* p, tk* t);
static int in_template(parser* p, tk* t);
static int process_in_mode(parser* p, tk* t, int mode);

// ---- small helpers ----

static bool bytes_eq(const char* a, uint32_t alen, const char* b, uint32_t blen) {
    if (alen != blen) {
        return false;
    }
    for (uint32_t i = 0; i < alen; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static uint32_t cstrlen(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static uint8_t ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t) (c + 0x20) : c;
}

static bool ieq(const char* a, uint32_t alen, const char* b) {
    uint32_t blen = cstrlen(b);
    if (alen != blen) {
        return false;
    }
    for (uint32_t i = 0; i < alen; i++) {
        if (ascii_lower((uint8_t) a[i]) != ascii_lower((uint8_t) b[i])) {
            return false;
        }
    }
    return true;
}

static bool istarts(const char* a, uint32_t alen, const char* prefix, uint32_t plen) {
    if (alen < plen) {
        return false;
    }
    for (uint32_t i = 0; i < plen; i++) {
        if (ascii_lower((uint8_t) a[i]) != ascii_lower((uint8_t) prefix[i])) {
            return false;
        }
    }
    return true;
}

static bool is_ws_cp(uint32_t c) {
    return c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ';
}

static bool is_elem(const dom_node* n) {
    return n != NULL && n->type == DOM_ELEMENT;
}

static bool is_h(const dom_node* n, uint16_t tag) {
    return is_elem(n) && n->ns == DOM_NS_HTML && n->tag == tag;
}

static bool is_ns(const dom_node* n, uint8_t ns, uint16_t tag) {
    return is_elem(n) && n->ns == ns && n->tag == tag;
}

// An HTML element whose name is the token's.
static bool same_html_name(const dom_node* n, const tk* t) {
    if (!is_elem(n) || n->ns != DOM_NS_HTML) {
        return false;
    }
    if (t->tag != TAG_UNKNOWN) {
        return n->tag == t->tag;
    }
    return bytes_eq(n->name, n->name_len, t->name, t->name_len);
}

static bool is_heading(const dom_node* n) {
    return is_elem(n) && n->ns == DOM_NS_HTML && n->tag >= TAG_H1 && n->tag <= TAG_H6;
}

static bool tag_in(uint16_t tag, const uint16_t* list, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (list[i] == tag) {
            return true;
        }
    }
    return false;
}

#define TAG_IN(tag, ...) tag_in((tag), (const uint16_t[]){__VA_ARGS__}, sizeof((const uint16_t[]){__VA_ARGS__}) / sizeof(uint16_t))

static bool is_special(const dom_node* n) {
    if (!is_elem(n)) {
        return false;
    }
    if (n->ns == DOM_NS_MATHML) {
        return TAG_IN(n->tag, TAG_MI, TAG_MO, TAG_MN, TAG_MS, TAG_MTEXT, TAG_ANNOTATION_XML);
    }
    if (n->ns == DOM_NS_SVG) {
        return TAG_IN(n->tag, TAG_FOREIGNOBJECT, TAG_DESC, TAG_TITLE);
    }
    return TAG_IN(n->tag, TAG_ADDRESS, TAG_APPLET, TAG_AREA, TAG_ARTICLE, TAG_ASIDE, TAG_BASE, TAG_BASEFONT,
                  TAG_BGSOUND, TAG_BLOCKQUOTE, TAG_BODY, TAG_BR, TAG_BUTTON, TAG_CAPTION, TAG_CENTER, TAG_COL,
                  TAG_COLGROUP, TAG_DD, TAG_DETAILS, TAG_DIR, TAG_DIV, TAG_DL, TAG_DT, TAG_EMBED, TAG_FIELDSET,
                  TAG_FIGCAPTION, TAG_FIGURE, TAG_FOOTER, TAG_FORM, TAG_FRAME, TAG_FRAMESET, TAG_H1, TAG_H2,
                  TAG_H3, TAG_H4, TAG_H5, TAG_H6, TAG_HEAD, TAG_HEADER, TAG_HGROUP, TAG_HR, TAG_HTML,
                  TAG_IFRAME, TAG_IMG, TAG_INPUT, TAG_KEYGEN, TAG_LI, TAG_LINK, TAG_LISTING, TAG_MAIN,
                  TAG_MARQUEE, TAG_MENU, TAG_META, TAG_NAV, TAG_NOEMBED, TAG_NOFRAMES, TAG_NOSCRIPT,
                  TAG_OBJECT, TAG_OL, TAG_P, TAG_PARAM, TAG_PLAINTEXT, TAG_PRE, TAG_SCRIPT, TAG_SEARCH,
                  TAG_SECTION, TAG_SELECT, TAG_SOURCE, TAG_STYLE, TAG_SUMMARY, TAG_TABLE, TAG_TBODY, TAG_TD,
                  TAG_TEMPLATE, TAG_TEXTAREA, TAG_TFOOT, TAG_TH, TAG_THEAD, TAG_TITLE, TAG_TR, TAG_TRACK,
                  TAG_UL, TAG_WBR, TAG_XMP);
}

static bool is_mathml_text_ip(const dom_node* n) {
    return is_elem(n) && n->ns == DOM_NS_MATHML && TAG_IN(n->tag, TAG_MI, TAG_MO, TAG_MN, TAG_MS, TAG_MTEXT);
}

static bool is_html_ip(const dom_node* n) {
    if (!is_elem(n)) {
        return false;
    }
    if (n->ns == DOM_NS_MATHML) {
        return n->tag == TAG_ANNOTATION_XML && (n->flags & DOM_FLAG_HTML_INTEGRATION) != 0;
    }
    return n->ns == DOM_NS_SVG && TAG_IN(n->tag, TAG_FOREIGNOBJECT, TAG_DESC, TAG_TITLE);
}

// ---- the stack of open elements ----

static uint32_t depth(parser* p) {
    return HBUF_PTR_LEN(&p->open);
}

static dom_node* at(parser* p, uint32_t i) {
    return HBUF_PTRS(&p->open, dom_node*)[i];
}

static dom_node* current(parser* p) {
    uint32_t n = depth(p);
    return n ? at(p, n - 1) : NULL;
}

static dom_node* adjusted_current(parser* p) {
    if (p->context != NULL && depth(p) == 1) {
        return p->context;
    }
    return current(p);
}

static uint32_t name_bucket(const char* name, uint32_t len) {
    uint32_t h = 2166136261u;  // FNV-1a
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ (uint8_t) name[i]) * 16777619u;
    }
    return h & 63;
}

static uint32_t* open_counter(parser* p, const dom_node* n) {
    if (n->ns == DOM_NS_HTML && n->tag != TAG_UNKNOWN) {
        return &p->open_tags[n->tag];
    }
    return &p->open_other[name_bucket(n->name, n->name_len)];
}

// Every change to the stack goes through these two.
static void opened(parser* p, dom_node* n) {
    n->flags |= DOM_FLAG_OPEN;
    (*open_counter(p, n))++;
}

static void option_popped(parser* p, dom_node* option);

static void closed(parser* p, dom_node* n) {
    n->flags &= (uint8_t) ~DOM_FLAG_OPEN;
    (*open_counter(p, n))--;
    if (is_h(n, TAG_OPTION)) {
        option_popped(p, n);
    }
}

static bool on_stack(const dom_node* n) {
    return (n->flags & DOM_FLAG_OPEN) != 0;
}

static void push(parser* p, dom_node* n) {
    if (!hbuf_put_ptr(&p->open, n)) {
        p->doc->out_of_memory = true;
        return;
    }
    opened(p, n);
}

static void pop(parser* p) {
    if (p->open.len >= sizeof(void*)) {
        p->open.len -= sizeof(void*);
        closed(p, HBUF_PTRS(&p->open, dom_node*)[depth(p)]);
    }
}

// Puts n where the stack entry at index i is.
static void stack_replace(parser* p, uint32_t i, dom_node* n) {
    dom_node* old = at(p, i);
    HBUF_PTRS(&p->open, dom_node*)[i] = n;
    closed(p, old);
    opened(p, n);
}

static int stack_index(parser* p, const dom_node* n) {
    if (!on_stack(n)) {
        return -1;
    }
    for (int i = (int) depth(p) - 1; i >= 0; i--) {
        if (at(p, (uint32_t) i) == n) {
            return i;
        }
    }
    return -1;
}

static void stack_remove(parser* p, const dom_node* n) {
    int i = stack_index(p, n);
    if (i < 0) {
        return;
    }
    dom_node** s = HBUF_PTRS(&p->open, dom_node*);
    dom_node* removed = s[i];
    for (uint32_t k = (uint32_t) i; k + 1 < depth(p); k++) {
        s[k] = s[k + 1];
    }
    p->open.len -= sizeof(void*);
    closed(p, removed);
}

static void stack_insert(parser* p, uint32_t index, dom_node* n) {
    push(p, n);
    dom_node** s = HBUF_PTRS(&p->open, dom_node*);
    for (uint32_t k = depth(p) - 1; k > index; k--) {
        s[k] = s[k - 1];
    }
    s[index] = n;
}

static void pop_until_tag(parser* p, uint16_t tag) {
    while (depth(p) > 0) {
        dom_node* n = current(p);
        pop(p);
        if (is_h(n, tag)) {
            return;
        }
    }
}

static void pop_until_node(parser* p, const dom_node* node) {
    while (depth(p) > 0) {
        dom_node* n = current(p);
        pop(p);
        if (n == node) {
            return;
        }
    }
}

static bool template_on_stack(parser* p) {
    return p->open_tags[TAG_TEMPLATE] > 0;
}

static bool scope_boundary(const dom_node* n, int kind) {
    if (n->ns == DOM_NS_HTML) {
        if (TAG_IN(n->tag, TAG_HTML, TAG_TABLE, TAG_TEMPLATE)) {
            return true;
        }
        if (kind == SCOPE_TABLE) {
            return false;
        }
        if (TAG_IN(n->tag, TAG_APPLET, TAG_CAPTION, TAG_TD, TAG_TH, TAG_MARQUEE, TAG_OBJECT, TAG_SELECT)) {
            return true;
        }
        return (kind == SCOPE_LIST && (n->tag == TAG_OL || n->tag == TAG_UL))
               || (kind == SCOPE_BUTTON && n->tag == TAG_BUTTON);
    }
    if (kind == SCOPE_TABLE) {
        return false;
    }
    if (n->ns == DOM_NS_MATHML) {
        return TAG_IN(n->tag, TAG_MI, TAG_MO, TAG_MN, TAG_MS, TAG_MTEXT, TAG_ANNOTATION_XML);
    }
    return TAG_IN(n->tag, TAG_FOREIGNOBJECT, TAG_DESC, TAG_TITLE);
}

static bool in_scope(parser* p, uint16_t tag, int kind) {
    if (p->open_tags[tag] == 0) {
        return false;
    }
    for (int i = (int) depth(p) - 1; i >= 0; i--) {
        dom_node* n = at(p, (uint32_t) i);
        if (is_h(n, tag)) {
            return true;
        }
        if (scope_boundary(n, kind)) {
            return false;
        }
    }
    return false;
}

static bool node_in_scope(parser* p, const dom_node* node) {
    if (!on_stack(node)) {
        return false;
    }
    for (int i = (int) depth(p) - 1; i >= 0; i--) {
        dom_node* n = at(p, (uint32_t) i);
        if (n == node) {
            return true;
        }
        if (scope_boundary(n, SCOPE_DEFAULT)) {
            return false;
        }
    }
    return false;
}

static bool heading_in_scope(parser* p) {
    uint32_t open = 0;
    for (uint16_t tag = TAG_H1; tag <= TAG_H6; tag++) {
        open += p->open_tags[tag];
    }
    if (open == 0) {
        return false;
    }
    for (int i = (int) depth(p) - 1; i >= 0; i--) {
        dom_node* n = at(p, (uint32_t) i);
        if (is_heading(n)) {
            return true;
        }
        if (scope_boundary(n, SCOPE_DEFAULT)) {
            return false;
        }
    }
    return false;
}

static bool implied_end_tag(const dom_node* n, bool thorough) {
    if (!is_elem(n) || n->ns != DOM_NS_HTML) {
        return false;
    }
    if (TAG_IN(n->tag, TAG_DD, TAG_DT, TAG_LI, TAG_OPTGROUP, TAG_OPTION, TAG_P, TAG_RB, TAG_RP, TAG_RT, TAG_RTC)) {
        return true;
    }
    return thorough
           && TAG_IN(n->tag, TAG_CAPTION, TAG_COLGROUP, TAG_TBODY, TAG_TD, TAG_TFOOT, TAG_TH, TAG_THEAD, TAG_TR);
}

// except: an HTML tag left alone (TAG_UNKNOWN: none).
static void generate_implied_end_tags(parser* p, uint16_t except) {
    while (implied_end_tag(current(p), false) && !(except != TAG_UNKNOWN && is_h(current(p), except))) {
        pop(p);
    }
}

static void generate_all_implied_end_tags(parser* p) {
    while (implied_end_tag(current(p), true)) {
        pop(p);
    }
}

// ---- the list of active formatting elements ----

static uint32_t active_len(parser* p) {
    return HBUF_PTR_LEN(&p->active);
}

static dom_node* active_at(parser* p, uint32_t i) {
    return HBUF_PTRS(&p->active, dom_node*)[i];
}

static int active_index(parser* p, const dom_node* n) {
    for (int i = (int) active_len(p) - 1; i >= 0; i--) {
        if (active_at(p, (uint32_t) i) == n) {
            return i;
        }
    }
    return -1;
}

static void active_remove_at(parser* p, uint32_t i) {
    dom_node** a = HBUF_PTRS(&p->active, dom_node*);
    for (uint32_t k = i; k + 1 < active_len(p); k++) {
        a[k] = a[k + 1];
    }
    p->active.len -= sizeof(void*);
}

static void active_insert_at(parser* p, uint32_t i, dom_node* n) {
    if (!hbuf_put_ptr(&p->active, n)) {
        p->doc->out_of_memory = true;
        return;
    }
    dom_node** a = HBUF_PTRS(&p->active, dom_node*);
    for (uint32_t k = active_len(p) - 1; k > i; k--) {
        a[k] = a[k - 1];
    }
    a[i] = n;
}

static void insert_marker(parser* p) {
    active_insert_at(p, active_len(p), NULL);
}

static void clear_to_last_marker(parser* p) {
    while (active_len(p) > 0) {
        dom_node* n = active_at(p, active_len(p) - 1);
        p->active.len -= sizeof(void*);
        if (n == NULL) {
            return;
        }
    }
}

static bool same_attrs(const dom_node* a, const dom_node* b) {
    if (a->attr_count != b->attr_count) {
        return false;
    }
    for (uint32_t i = 0; i < a->attr_count; i++) {
        bool found = false;
        for (uint32_t j = 0; j < b->attr_count && !found; j++) {
            found = a->attrs[i].ns == b->attrs[j].ns
                    && bytes_eq(a->attrs[i].name, a->attrs[i].name_len, b->attrs[j].name, b->attrs[j].name_len)
                    && bytes_eq(a->attrs[i].value, a->attrs[i].value_len, b->attrs[j].value, b->attrs[j].value_len);
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

static void push_active(parser* p, dom_node* el) {
    // Noah's Ark: at most three of the same element since the last marker.
    uint32_t count = 0;
    int earliest = -1;
    for (int i = (int) active_len(p) - 1; i >= 0; i--) {
        dom_node* n = active_at(p, (uint32_t) i);
        if (n == NULL) {
            break;
        }
        if (n->ns == el->ns && bytes_eq(n->name, n->name_len, el->name, el->name_len) && same_attrs(n, el)) {
            count++;
            earliest = i;
        }
    }
    if (count >= 3) {
        active_remove_at(p, (uint32_t) earliest);
    }
    active_insert_at(p, active_len(p), el);
}

// ---- creating and inserting nodes ----

typedef struct {
    dom_node* parent;
    dom_node* ref;
} location;

static location appropriate_place(parser* p, dom_node* override) {
    dom_node* target = override != NULL ? override : current(p);
    location loc = {target, NULL};
    if (p->foster && is_elem(target) && target->ns == DOM_NS_HTML
        && TAG_IN(target->tag, TAG_TABLE, TAG_TBODY, TAG_TFOOT, TAG_THEAD, TAG_TR)) {
        int last_template = -1;
        int last_table = -1;
        for (int i = (int) depth(p) - 1; i >= 0; i--) {
            if (last_template < 0 && is_h(at(p, (uint32_t) i), TAG_TEMPLATE)) {
                last_template = i;
            }
            if (last_table < 0 && is_h(at(p, (uint32_t) i), TAG_TABLE)) {
                last_table = i;
            }
        }
        if (last_template >= 0 && (last_table < 0 || last_template > last_table)) {
            loc.parent = at(p, (uint32_t) last_template);
        } else if (last_table < 0) {
            loc.parent = at(p, 0);
            return loc;
        } else {
            dom_node* table = at(p, (uint32_t) last_table);
            if (table->parent != NULL) {
                loc.parent = table->parent;
                loc.ref = table;
            } else {
                loc.parent = at(p, (uint32_t) last_table - 1);
            }
        }
    }
    if (is_h(loc.parent, TAG_TEMPLATE) && loc.parent->content != NULL) {
        loc.parent = loc.parent->content;
        loc.ref = NULL;
    }
    return loc;
}

static void flush_text(parser* p) {
    if (p->text.len == 0) {
        return;
    }
    dom_node* parent = p->text_parent;
    dom_node* ref = p->text_ref;
    dom_node* prev = ref != NULL ? ref->prev : parent->last;
    if (prev != NULL && prev->type == DOM_TEXT) {
        dom_append_data(p->doc, prev, (const char*) p->text.p, p->text.len);
    } else {
        dom_node* t = dom_new_node(p->doc, DOM_TEXT);
        if (t != NULL && dom_append_data(p->doc, t, (const char*) p->text.p, p->text.len)) {
            dom_insert_before(parent, t, ref);
        }
    }
    p->text.len = 0;
}

static void insert_char(parser* p, uint32_t c) {
    location loc = appropriate_place(p, NULL);
    if (p->text.len > 0 && (loc.parent != p->text_parent || loc.ref != p->text_ref)) {
        flush_text(p);
    }
    if (loc.parent->type == DOM_DOCUMENT) {
        return;
    }
    p->text_parent = loc.parent;
    p->text_ref = loc.ref;
    if (!hbuf_put_utf8(&p->text, c)) {
        p->doc->out_of_memory = true;
    }
}

static void insert_node_at(parser* p, dom_node* n, location loc) {
    (void) p;
    if (loc.parent->type == DOM_DOCUMENT && n->type == DOM_ELEMENT) {
        for (dom_node* c = loc.parent->first; c != NULL; c = c->next) {
            if (c->type == DOM_ELEMENT) {
                return;  // a document has one element
            }
        }
    }
    dom_insert_before(loc.parent, n, loc.ref);
}

static void insert_comment(parser* p, const tk* t, dom_node* parent) {
    location loc = parent != NULL ? (location){parent, NULL} : appropriate_place(p, NULL);
    dom_node* c = dom_new_node(p->doc, DOM_COMMENT);
    if (c == NULL) {
        return;
    }
    if (dom_append_data(p->doc, c, t->src->data, t->src->data_len)) {
        insert_node_at(p, c, loc);
    }
}

static void insert_pi(parser* p, const tk* t, dom_node* parent) {
    location loc = parent != NULL ? (location){parent, NULL} : appropriate_place(p, NULL);
    dom_node* n = dom_new_node(p->doc, DOM_PI);
    if (n == NULL) {
        return;
    }
    n->name = dom_strdup(p->doc, t->src->name, t->src->name_len);
    n->name_len = t->src->name_len;
    if (n->name != NULL && dom_append_data(p->doc, n, t->src->data, t->src->data_len)) {
        insert_node_at(p, n, loc);
    }
}

// SVG's mixed-case names, as the parser lowercases them: "lowercase\0Proper\0".
static const char g_svg_tag_case[] =
    "altglyph\0altGlyph\0altglyphdef\0altGlyphDef\0altglyphitem\0altGlyphItem\0animatecolor\0animateColor\0"
    "animatemotion\0animateMotion\0animatetransform\0animateTransform\0clippath\0clipPath\0"
    "feblend\0feBlend\0fecolormatrix\0feColorMatrix\0fecomponenttransfer\0feComponentTransfer\0"
    "fecomposite\0feComposite\0feconvolvematrix\0feConvolveMatrix\0fediffuselighting\0feDiffuseLighting\0"
    "fedisplacementmap\0feDisplacementMap\0fedistantlight\0feDistantLight\0fedropshadow\0feDropShadow\0"
    "feflood\0feFlood\0fefunca\0feFuncA\0fefuncb\0feFuncB\0fefuncg\0feFuncG\0fefuncr\0feFuncR\0"
    "fegaussianblur\0feGaussianBlur\0feimage\0feImage\0femerge\0feMerge\0femergenode\0feMergeNode\0"
    "femorphology\0feMorphology\0feoffset\0feOffset\0fepointlight\0fePointLight\0"
    "fespecularlighting\0feSpecularLighting\0fespotlight\0feSpotLight\0fetile\0feTile\0"
    "feturbulence\0feTurbulence\0foreignobject\0foreignObject\0glyphref\0glyphRef\0"
    "lineargradient\0linearGradient\0radialgradient\0radialGradient\0textpath\0textPath\0";

static const char g_svg_attr_case[] =
    "attributename\0attributeName\0attributetype\0attributeType\0basefrequency\0baseFrequency\0"
    "baseprofile\0baseProfile\0calcmode\0calcMode\0clippathunits\0clipPathUnits\0"
    "diffuseconstant\0diffuseConstant\0edgemode\0edgeMode\0filterunits\0filterUnits\0glyphref\0glyphRef\0"
    "gradienttransform\0gradientTransform\0gradientunits\0gradientUnits\0kernelmatrix\0kernelMatrix\0"
    "kernelunitlength\0kernelUnitLength\0keypoints\0keyPoints\0keysplines\0keySplines\0keytimes\0keyTimes\0"
    "lengthadjust\0lengthAdjust\0limitingconeangle\0limitingConeAngle\0markerheight\0markerHeight\0"
    "markerunits\0markerUnits\0markerwidth\0markerWidth\0maskcontentunits\0maskContentUnits\0"
    "maskunits\0maskUnits\0numoctaves\0numOctaves\0pathlength\0pathLength\0"
    "patterncontentunits\0patternContentUnits\0patterntransform\0patternTransform\0"
    "patternunits\0patternUnits\0pointsatx\0pointsAtX\0pointsaty\0pointsAtY\0pointsatz\0pointsAtZ\0"
    "preservealpha\0preserveAlpha\0preserveaspectratio\0preserveAspectRatio\0"
    "primitiveunits\0primitiveUnits\0refx\0refX\0refy\0refY\0repeatcount\0repeatCount\0"
    "repeatdur\0repeatDur\0requiredextensions\0requiredExtensions\0requiredfeatures\0requiredFeatures\0"
    "specularconstant\0specularConstant\0specularexponent\0specularExponent\0spreadmethod\0spreadMethod\0"
    "startoffset\0startOffset\0stddeviation\0stdDeviation\0stitchtiles\0stitchTiles\0"
    "surfacescale\0surfaceScale\0systemlanguage\0systemLanguage\0tablevalues\0tableValues\0"
    "targetx\0targetX\0targety\0targetY\0textlength\0textLength\0viewbox\0viewBox\0viewtarget\0viewTarget\0"
    "xchannelselector\0xChannelSelector\0ychannelselector\0yChannelSelector\0zoomandpan\0zoomAndPan\0";

// The proper-case form of name from a "lower\0Proper\0" table, or NULL.
static const char* case_fix(const char* table, uint32_t table_len, const char* name, uint32_t len) {
    uint32_t i = 0;
    while (i < table_len) {
        const char* lower = table + i;
        uint32_t ll = cstrlen(lower);
        const char* proper = lower + ll + 1;
        uint32_t pl = cstrlen(proper);
        if (bytes_eq(lower, ll, name, len)) {
            return proper;
        }
        i += ll + 1 + pl + 1;
    }
    return NULL;
}

static bool attr_named(const html_attr* a, const char* name) {
    return bytes_eq(a->name, a->name_len, name, cstrlen(name));
}

// Creates an element for a token (13.2.6.1) in namespace ns, with the
// attribute and name adjustments that namespace gets.
static dom_node* create_element(parser* p, const tk* t, uint8_t ns) {
    dom_document* d = p->doc;
    dom_node* el = dom_new_node(d, DOM_ELEMENT);
    if (el == NULL) {
        return NULL;
    }
    el->ns = ns;
    el->tag = t->tag;
    const char* name = t->name;
    uint32_t name_len = t->name_len;
    if (ns == DOM_NS_SVG) {
        const char* fixed = case_fix(g_svg_tag_case, sizeof(g_svg_tag_case) - 1, name, name_len);
        if (fixed != NULL) {
            name = fixed;
            name_len = cstrlen(fixed);
        }
    }
    el->name = dom_strdup(d, name, name_len);
    el->name_len = name_len;
    if (t->attr_count > 0) {
        el->attrs = (dom_attr*) arena_alloc(&d->mem, sizeof(dom_attr) * t->attr_count);
        if (el->attrs == NULL) {
            d->out_of_memory = true;
            return NULL;
        }
    }
    for (uint32_t i = 0; i < t->attr_count; i++) {
        const html_attr* a = &t->attrs[i];
        dom_attr* o = &el->attrs[el->attr_count++];
        const char* an = a->name;
        uint32_t al = a->name_len;
        o->ns = DOM_ATTR_NONE;
        if (ns == DOM_NS_MATHML && attr_named(a, "definitionurl")) {
            an = "definitionURL";
        } else if (ns == DOM_NS_SVG) {
            const char* fixed = case_fix(g_svg_attr_case, sizeof(g_svg_attr_case) - 1, an, al);
            if (fixed != NULL) {
                an = fixed;
                al = cstrlen(fixed);
            }
        }
        if (ns != DOM_NS_HTML) {
            if (istarts(an, al, "xlink:", 6)
                && (attr_named(a, "xlink:actuate") || attr_named(a, "xlink:arcrole") || attr_named(a, "xlink:href")
                    || attr_named(a, "xlink:role") || attr_named(a, "xlink:show") || attr_named(a, "xlink:title")
                    || attr_named(a, "xlink:type"))) {
                o->ns = DOM_ATTR_XLINK;
                an += 6;
                al -= 6;
            } else if (attr_named(a, "xml:lang") || attr_named(a, "xml:space")) {
                o->ns = DOM_ATTR_XML;
                an += 4;
                al -= 4;
            } else if (attr_named(a, "xmlns")) {
                o->ns = DOM_ATTR_XMLNS;
            } else if (attr_named(a, "xmlns:xlink")) {
                o->ns = DOM_ATTR_XMLNS;
                an += 6;
                al -= 6;
            }
        }
        if (an == a->name || o->ns != DOM_ATTR_NONE) {
            al = an == a->name ? a->name_len : al;
        } else {
            al = cstrlen(an);
        }
        o->name = dom_strdup(d, an, al);
        o->name_len = al;
        o->value = dom_strdup(d, a->value, a->value_len);
        o->value_len = a->value_len;
        if (ns == DOM_NS_MATHML && el->tag == TAG_ANNOTATION_XML && attr_named(a, "encoding")
            && (ieq(a->value, a->value_len, "text/html") || ieq(a->value, a->value_len, "application/xhtml+xml"))) {
            el->flags |= DOM_FLAG_HTML_INTEGRATION;
        }
    }
    if (ns == DOM_NS_HTML && el->tag == TAG_TEMPLATE) {
        el->content = dom_new_node(d, DOM_FRAGMENT);
    }
    if (ns == DOM_NS_HTML && bytes_eq(name, name_len, "selectedcontent", 15)) {
        p->has_selectedcontent = true;
    }
    return d->out_of_memory ? NULL : el;
}

// A shallow copy of src (attribute arrays and names are never changed
// after creation, so they are shared).
static dom_node* clone_shallow(parser* p, const dom_node* src) {
    dom_node* n = dom_new_node(p->doc, (dom_type) src->type);
    if (n == NULL) {
        return NULL;
    }
    n->ns = src->ns;
    n->tag = src->tag;
    n->flags = src->flags & (uint8_t) ~DOM_FLAG_OPEN;
    n->name = src->name;
    n->name_len = src->name_len;
    n->attrs = src->attrs;
    n->attr_count = src->attr_count;
    if (src->data_len > 0 && !dom_append_data(p->doc, n, src->data, src->data_len)) {
        return NULL;
    }
    return n;
}

// ---- customizable select: an option's content shown in selectedcontent ----

static bool is_named(const dom_node* n, const char* name) {
    return is_elem(n) && n->ns == DOM_NS_HTML && bytes_eq(n->name, n->name_len, name, cstrlen(name));
}

// The next node after n in tree order within root.
static dom_node* tree_next(dom_node* n, const dom_node* root) {
    if (n->first != NULL) {
        return n->first;
    }
    while (n != root && n->next == NULL) {
        n = n->parent;
    }
    return n == root ? NULL : n->next;
}

static dom_node* nearest_select(dom_node* option) {
    for (dom_node* a = option->parent; a != NULL; a = a->parent) {
        if (is_h(a, TAG_SELECT)) {
            return a;
        }
        if (is_named(a, "datalist") || is_h(a, TAG_HR) || is_h(a, TAG_OPTION)) {
            return NULL;
        }
    }
    return NULL;
}

// Appends deep copies of src's children to dst, walking the tree without
// recursion (the depth of a page is not bounded).
static void clone_children(parser* p, const dom_node* src, dom_node* dst) {
    const dom_node* s = src->first;
    dom_node* parent = dst;  // the copy of s->parent
    while (s != NULL) {
        dom_node* c = clone_shallow(p, s);
        if (c == NULL) {
            return;
        }
        dom_insert_before(parent, c, NULL);
        if (s->first != NULL) {
            parent = c;
            s = s->first;
            continue;
        }
        while (s->next == NULL) {
            s = s->parent;
            parent = parent->parent;
            if (s == src) {
                return;
            }
        }
        s = s->next;
    }
}

// "Maybe clone an option into selectedcontent", run whenever an option is
// popped off the stack of open elements: a selected option's children are
// copied into its select's first selectedcontent. The selected option is
// the last one with a selected attribute, else the first one. The cheap
// questions come first: most pages have no selectedcontent at all, and an
// option that is neither first nor marked selected is never the one. On a
// real page the walks below stop after a few nodes; a select built to make
// every pop walk all of it gives up after OPTION_SCAN_BUDGET nodes (the
// copy is skipped) instead of going quadratic.
#define OPTION_SCAN_BUDGET 2048

static void option_popped(parser* p, dom_node* option) {
    if (!p->has_selectedcontent) {
        return;
    }
    dom_node* select = nearest_select(option);
    if (select == NULL || dom_get_attr(select, "multiple") != NULL) {
        return;
    }
    bool marked = dom_get_attr(option, "selected") != NULL;
    dom_node* target = NULL;
    uint32_t budget = OPTION_SCAN_BUDGET;
    for (dom_node* n = select->first; n != NULL; n = tree_next(n, select)) {
        if (n == option || (marked && target != NULL)) {
            break;
        }
        if (--budget == 0) {
            return;
        }
        if (target == NULL && is_named(n, "selectedcontent")) {
            target = n;
        }
        if (is_h(n, TAG_OPTION) && nearest_select(n) == select) {
            // option isn't the first one: it must carry selected, and a
            // marked earlier option only matters if option isn't marked.
            if (!marked) {
                return;
            }
        }
    }
    // Later options: one marked selected wins over this one.
    for (dom_node* n = tree_next(option, select); n != NULL; n = tree_next(n, select)) {
        if (--budget == 0) {
            return;
        }
        if (target == NULL && is_named(n, "selectedcontent")) {
            target = n;
        }
        if (is_h(n, TAG_OPTION) && nearest_select(n) == select && dom_get_attr(n, "selected") != NULL) {
            return;
        }
    }
    if (target == NULL) {
        return;
    }
    flush_text(p);
    while (target->first != NULL) {
        dom_remove(target->first);
    }
    clone_children(p, option, target);
}

static dom_node* insert_foreign(parser* p, const tk* t, uint8_t ns) {
    flush_text(p);
    location loc = appropriate_place(p, NULL);
    dom_node* el = create_element(p, t, ns);
    if (el == NULL) {
        return NULL;
    }
    insert_node_at(p, el, loc);
    push(p, el);
    return el;
}

static dom_node* insert_html(parser* p, const tk* t) {
    return insert_foreign(p, t, DOM_NS_HTML);
}

static tk fake_tag(uint16_t tag) {
    tk t;
    uint8_t* b = (uint8_t*) &t;
    for (uint32_t i = 0; i < sizeof(t); i++) {
        b[i] = 0;
    }
    t.type = HTML_TOK_START;
    t.tag = tag;
    t.name = html_tag_name(tag);
    t.name_len = cstrlen(t.name);
    return t;
}

static dom_node* insert_fake(parser* p, uint16_t tag) {
    tk t = fake_tag(tag);
    return insert_html(p, &t);
}

static void reconstruct_active(parser* p) {
    uint32_t n = active_len(p);
    if (n == 0) {
        return;
    }
    dom_node* last = active_at(p, n - 1);
    if (last == NULL || on_stack(last)) {
        return;
    }
    uint32_t i = n - 1;
    // Rewind to the entry after the last marker or open element.
    while (i > 0) {
        dom_node* e = active_at(p, i - 1);
        if (e == NULL || on_stack(e)) {
            break;
        }
        i--;
    }
    // Create: reopen every entry from i on.
    for (; i < active_len(p); i++) {
        dom_node* entry = active_at(p, i);
        flush_text(p);
        location loc = appropriate_place(p, NULL);
        dom_node* el = clone_shallow(p, entry);
        if (el == NULL) {
            return;
        }
        insert_node_at(p, el, loc);
        push(p, el);
        HBUF_PTRS(&p->active, dom_node*)[i] = el;
    }
}

static void close_p(parser* p) {
    generate_implied_end_tags(p, TAG_P);
    pop_until_tag(p, TAG_P);
}

static void close_p_if_in_button_scope(parser* p) {
    if (in_scope(p, TAG_P, SCOPE_BUTTON)) {
        close_p(p);
    }
}

static void set_tokenizer(parser* p, html_tokenizer_state s) {
    html_tokenizer_set_state(&p->tok, s);
}

static void generic_text_element(parser* p, const tk* t, html_tokenizer_state s) {
    insert_html(p, t);
    set_tokenizer(p, s);
    p->original_mode = p->mode;
    p->mode = M_TEXT;
}

static void add_missing_attrs(parser* p, dom_node* el, const tk* t) {
    for (uint32_t i = 0; i < t->attr_count; i++) {
        const html_attr* a = &t->attrs[i];
        bool present = false;
        for (uint32_t j = 0; j < el->attr_count && !present; j++) {
            present = el->attrs[j].ns == DOM_ATTR_NONE
                      && bytes_eq(el->attrs[j].name, el->attrs[j].name_len, a->name, a->name_len);
        }
        if (present) {
            continue;
        }
        dom_attr* grown = (dom_attr*) arena_alloc(&p->doc->mem, sizeof(dom_attr) * (el->attr_count + 1));
        if (grown == NULL) {
            p->doc->out_of_memory = true;
            return;
        }
        for (uint32_t j = 0; j < el->attr_count; j++) {
            grown[j] = el->attrs[j];
        }
        dom_attr* o = &grown[el->attr_count];
        o->name = dom_strdup(p->doc, a->name, a->name_len);
        o->name_len = a->name_len;
        o->value = dom_strdup(p->doc, a->value, a->value_len);
        o->value_len = a->value_len;
        o->ns = DOM_ATTR_NONE;
        el->attrs = grown;
        el->attr_count++;
    }
}

static const html_attr* token_attr(const tk* t, const char* name) {
    for (uint32_t i = 0; i < t->attr_count; i++) {
        if (attr_named(&t->attrs[i], name)) {
            return &t->attrs[i];
        }
    }
    return NULL;
}

static void reset_insertion_mode(parser* p) {
    for (int i = (int) depth(p) - 1; i >= 0; i--) {
        bool last = i == 0;
        dom_node* node = at(p, (uint32_t) i);
        if (last && p->context != NULL) {
            node = p->context;
        }
        if (node->ns == DOM_NS_HTML) {
            switch (node->tag) {
            case TAG_TD:
            case TAG_TH:
                if (!last) {
                    p->mode = M_IN_CELL;
                    return;
                }
                break;
            case TAG_TR:
                p->mode = M_IN_ROW;
                return;
            case TAG_TBODY:
            case TAG_THEAD:
            case TAG_TFOOT:
                p->mode = M_IN_TABLE_BODY;
                return;
            case TAG_CAPTION:
                p->mode = M_IN_CAPTION;
                return;
            case TAG_COLGROUP:
                p->mode = M_IN_COLUMN_GROUP;
                return;
            case TAG_TABLE:
                p->mode = M_IN_TABLE;
                return;
            case TAG_TEMPLATE:
                p->mode = (int) HBUF_U32(&p->template_modes)[HBUF_U32_LEN(&p->template_modes) - 1];
                return;
            case TAG_HEAD:
                if (!last) {
                    p->mode = M_IN_HEAD;
                    return;
                }
                break;
            case TAG_BODY:
                p->mode = M_IN_BODY;
                return;
            case TAG_FRAMESET:
                p->mode = M_IN_FRAMESET;
                return;
            case TAG_HTML:
                p->mode = p->head == NULL ? M_BEFORE_HEAD : M_AFTER_HEAD;
                return;
            default:
                break;
            }
        }
        if (last) {
            p->mode = M_IN_BODY;
            return;
        }
    }
    p->mode = M_IN_BODY;
}

static void push_template_mode(parser* p, int mode) {
    if (!hbuf_put_u32(&p->template_modes, (uint32_t) mode)) {
        p->doc->out_of_memory = true;
    }
}

static void pop_template_mode(parser* p) {
    if (p->template_modes.len >= 4) {
        p->template_modes.len -= 4;
    }
}

// ---- the adoption agency algorithm ----

static void any_other_end_tag(parser* p, const tk* t) {
    uint32_t open = t->tag != TAG_UNKNOWN ? p->open_tags[t->tag] : p->open_other[name_bucket(t->name, t->name_len)];
    if (open == 0) {
        return;  // nothing of that name is open
    }
    for (int i = (int) depth(p) - 1; i >= 0; i--) {
        dom_node* node = at(p, (uint32_t) i);
        if (same_html_name(node, t)) {
            // (An unknown name is never an implied-end-tag element.)
            generate_implied_end_tags(p, t->tag);
            pop_until_node(p, node);
            return;
        }
        if (is_special(node)) {
            return;
        }
    }
}

static void adoption_agency(parser* p, const tk* t) {
    dom_node* cur = current(p);
    if (same_html_name(cur, t) && active_index(p, cur) < 0) {
        pop(p);
        return;
    }
    for (int outer = 0; outer < 8; outer++) {
        int fe_index = -1;
        for (int i = (int) active_len(p) - 1; i >= 0; i--) {
            dom_node* e = active_at(p, (uint32_t) i);
            if (e == NULL) {
                break;
            }
            if (same_html_name(e, t)) {
                fe_index = i;
                break;
            }
        }
        if (fe_index < 0) {
            any_other_end_tag(p, t);
            return;
        }
        dom_node* fe = active_at(p, (uint32_t) fe_index);
        int fe_stack = stack_index(p, fe);
        if (fe_stack < 0) {
            active_remove_at(p, (uint32_t) fe_index);
            return;
        }
        if (!node_in_scope(p, fe)) {
            return;
        }
        dom_node* furthest = NULL;
        for (uint32_t i = (uint32_t) fe_stack + 1; i < depth(p); i++) {
            if (is_special(at(p, i))) {
                furthest = at(p, i);
                break;
            }
        }
        if (furthest == NULL) {
            pop_until_node(p, fe);
            active_remove_at(p, (uint32_t) fe_index);
            return;
        }
        dom_node* common = at(p, (uint32_t) fe_stack - 1);
        int bookmark = fe_index;
        dom_node* last = furthest;
        int node_i = stack_index(p, furthest);
        for (int inner = 1;; inner++) {
            node_i--;
            dom_node* node = at(p, (uint32_t) node_i);
            if (node == fe) {
                break;
            }
            int ai = active_index(p, node);
            if (inner > 3 && ai >= 0) {
                active_remove_at(p, (uint32_t) ai);
                if (ai < bookmark) {
                    bookmark--;
                }
                ai = -1;
            }
            if (ai < 0) {
                stack_remove(p, node);
                continue;
            }
            dom_node* el = clone_shallow(p, node);
            if (el == NULL) {
                return;
            }
            HBUF_PTRS(&p->active, dom_node*)[ai] = el;
            stack_replace(p, (uint32_t) node_i, el);
            node = el;
            if (last == furthest) {
                bookmark = ai + 1;
            }
            dom_insert_before(node, last, NULL);
            last = node;
        }
        location loc = appropriate_place(p, common);
        insert_node_at(p, last, loc);
        dom_node* el = clone_shallow(p, fe);
        if (el == NULL) {
            return;
        }
        while (furthest->first != NULL) {
            dom_insert_before(el, furthest->first, NULL);
        }
        dom_insert_before(furthest, el, NULL);
        int fi = active_index(p, fe);
        if (fi >= 0) {
            active_remove_at(p, (uint32_t) fi);
            if (fi < bookmark) {
                bookmark--;
            }
        }
        if (bookmark > (int) active_len(p)) {
            bookmark = (int) active_len(p);
        }
        active_insert_at(p, (uint32_t) bookmark, el);
        stack_remove(p, fe);
        int fb = stack_index(p, furthest);
        stack_insert(p, (uint32_t) fb + 1, el);
    }
}

// ---- insertion modes ----

static bool is_start(const tk* t, uint16_t tag) {
    return t->type == HTML_TOK_START && t->tag == tag;
}

static bool is_end(const tk* t, uint16_t tag) {
    return t->type == HTML_TOK_END && t->tag == tag;
}

static bool is_ws_char(const tk* t) {
    return t->type == HTML_TOK_CHARS && is_ws_cp(t->cp);
}

static const char g_quirks_public_prefixes[] =
    "+//silmaril//dtd html pro v0r11 19970101//\0"
    "-//as//dtd html 3.0 aswedit + extensions//\0"
    "-//advasoft ltd//dtd html 3.0 aswedit + extensions//\0"
    "-//ietf//dtd html 2.0 level 1//\0-//ietf//dtd html 2.0 level 2//\0"
    "-//ietf//dtd html 2.0 strict level 1//\0-//ietf//dtd html 2.0 strict level 2//\0"
    "-//ietf//dtd html 2.0 strict//\0-//ietf//dtd html 2.0//\0-//ietf//dtd html 2.1e//\0"
    "-//ietf//dtd html 3.0//\0-//ietf//dtd html 3.2 final//\0-//ietf//dtd html 3.2//\0"
    "-//ietf//dtd html 3//\0-//ietf//dtd html level 0//\0-//ietf//dtd html level 1//\0"
    "-//ietf//dtd html level 2//\0-//ietf//dtd html level 3//\0-//ietf//dtd html strict level 0//\0"
    "-//ietf//dtd html strict level 1//\0-//ietf//dtd html strict level 2//\0"
    "-//ietf//dtd html strict level 3//\0-//ietf//dtd html strict//\0-//ietf//dtd html//\0"
    "-//metrius//dtd metrius presentational//\0"
    "-//microsoft//dtd internet explorer 2.0 html strict//\0-//microsoft//dtd internet explorer 2.0 html//\0"
    "-//microsoft//dtd internet explorer 2.0 tables//\0-//microsoft//dtd internet explorer 3.0 html strict//\0"
    "-//microsoft//dtd internet explorer 3.0 html//\0-//microsoft//dtd internet explorer 3.0 tables//\0"
    "-//netscape comm. corp.//dtd html//\0-//netscape comm. corp.//dtd strict html//\0"
    "-//o'reilly and associates//dtd html 2.0//\0-//o'reilly and associates//dtd html extended 1.0//\0"
    "-//o'reilly and associates//dtd html extended relaxed 1.0//\0"
    "-//sq//dtd html 2.0 hotmetal + extensions//\0"
    "-//softquad software//dtd hotmetal pro 6.0::19990601::extensions to html 4.0//\0"
    "-//softquad//dtd hotmetal pro 4.0::19971010::extensions to html 4.0//\0"
    "-//spyglass//dtd html 2.0 extended//\0-//sun microsystems corp.//dtd hotjava html//\0"
    "-//sun microsystems corp.//dtd hotjava strict html//\0-//w3c//dtd html 3 1995-03-24//\0"
    "-//w3c//dtd html 3.2 draft//\0-//w3c//dtd html 3.2 final//\0-//w3c//dtd html 3.2//\0"
    "-//w3c//dtd html 3.2s draft//\0-//w3c//dtd html 4.0 frameset//\0-//w3c//dtd html 4.0 transitional//\0"
    "-//w3c//dtd html experimental 19960712//\0-//w3c//dtd html experimental 970421//\0"
    "-//w3c//dtd w3 html//\0-//w3o//dtd w3 html 3.0//\0-//webtechs//dtd mozilla html 2.0//\0"
    "-//webtechs//dtd mozilla html//\0";

static bool public_starts_with_any(const html_token* d, const char* list, uint32_t list_len) {
    uint32_t i = 0;
    while (i < list_len) {
        uint32_t n = cstrlen(list + i);
        if (istarts(d->public_id, d->public_len, list + i, n)) {
            return true;
        }
        i += n + 1;
    }
    return false;
}

static uint8_t doctype_quirks(const html_token* d) {
    const char* pub = d->public_id;
    uint32_t pl = d->public_len;
    bool sys_missing = !d->has_system;
    if (d->force_quirks || !d->has_name || !bytes_eq(d->name, d->name_len, "html", 4)) {
        return DOM_QUIRKS;
    }
    if (d->has_public
        && (ieq(pub, pl, "-//W3O//DTD W3 HTML Strict 3.0//EN//") || ieq(pub, pl, "-/W3C/DTD HTML 4.0 Transitional/EN")
            || ieq(pub, pl, "HTML"))) {
        return DOM_QUIRKS;
    }
    if (d->has_system && ieq(d->system_id, d->system_len, "http://www.ibm.com/data/dtd/v11/ibmxhtml1-transitional.dtd")) {
        return DOM_QUIRKS;
    }
    if (d->has_public) {
        if (public_starts_with_any(d, g_quirks_public_prefixes, sizeof(g_quirks_public_prefixes) - 1)) {
            return DOM_QUIRKS;
        }
        bool html401 = istarts(pub, pl, "-//W3C//DTD HTML 4.01 Frameset//", 32)
                       || istarts(pub, pl, "-//W3C//DTD HTML 4.01 Transitional//", 36);
        if (sys_missing && html401) {
            return DOM_QUIRKS;
        }
        if (istarts(pub, pl, "-//W3C//DTD XHTML 1.0 Frameset//", 32)
            || istarts(pub, pl, "-//W3C//DTD XHTML 1.0 Transitional//", 36)) {
            return DOM_LIMITED_QUIRKS;
        }
        if (!sys_missing && html401) {
            return DOM_LIMITED_QUIRKS;
        }
    }
    return DOM_NO_QUIRKS;
}

static int initial(parser* p, tk* t) {
    if (is_ws_char(t)) {
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, p->doc->root);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, p->doc->root);
        return DONE;
    }
    if (t->type == HTML_TOK_DOCTYPE) {
        const html_token* d = t->src;
        dom_node* n = dom_new_node(p->doc, DOM_DOCTYPE);
        if (n != NULL) {
            n->name = dom_strdup(p->doc, d->has_name ? d->name : "", d->has_name ? d->name_len : 0);
            n->name_len = d->has_name ? d->name_len : 0;
            n->public_id = dom_strdup(p->doc, d->has_public ? d->public_id : "", d->has_public ? d->public_len : 0);
            n->public_len = d->has_public ? d->public_len : 0;
            n->system_id = dom_strdup(p->doc, d->has_system ? d->system_id : "", d->has_system ? d->system_len : 0);
            n->system_len = d->has_system ? d->system_len : 0;
            dom_insert_before(p->doc->root, n, NULL);
        }
        p->doc->quirks = doctype_quirks(d);
        p->mode = M_BEFORE_HTML;
        return DONE;
    }
    p->doc->quirks = DOM_QUIRKS;
    p->mode = M_BEFORE_HTML;
    return REPROCESS;
}

static int before_html(parser* p, tk* t) {
    if (t->type == HTML_TOK_DOCTYPE || is_ws_char(t)) {
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, p->doc->root);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, p->doc->root);
        return DONE;
    }
    if (is_start(t, TAG_HTML)) {
        dom_node* el = create_element(p, t, DOM_NS_HTML);
        if (el != NULL) {
            insert_node_at(p, el, (location){p->doc->root, NULL});
            push(p, el);
        }
        p->mode = M_BEFORE_HEAD;
        return DONE;
    }
    if (t->type == HTML_TOK_END && !TAG_IN(t->tag, TAG_HEAD, TAG_BODY, TAG_HTML, TAG_BR)) {
        return DONE;
    }
    tk html = fake_tag(TAG_HTML);
    dom_node* el = create_element(p, &html, DOM_NS_HTML);
    if (el != NULL) {
        insert_node_at(p, el, (location){p->doc->root, NULL});
        push(p, el);
    }
    p->mode = M_BEFORE_HEAD;
    return REPROCESS;
}

static int before_head(parser* p, tk* t) {
    if (is_ws_char(t) || t->type == HTML_TOK_DOCTYPE) {
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, NULL);
        return DONE;
    }
    if (is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (is_start(t, TAG_HEAD)) {
        p->head = insert_html(p, t);
        p->mode = M_IN_HEAD;
        return DONE;
    }
    if (t->type == HTML_TOK_END && !TAG_IN(t->tag, TAG_HEAD, TAG_BODY, TAG_HTML, TAG_BR)) {
        return DONE;
    }
    p->head = insert_fake(p, TAG_HEAD);
    p->mode = M_IN_HEAD;
    return REPROCESS;
}

static int in_head(parser* p, tk* t) {
    if (is_ws_char(t)) {
        insert_char(p, t->cp);
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_DOCTYPE) {
        return DONE;
    }
    if (t->type == HTML_TOK_START) {
        switch (t->tag) {
        case TAG_HTML:
            return in_body(p, t);
        case TAG_BASE:
        case TAG_BASEFONT:
        case TAG_BGSOUND:
        case TAG_LINK:
        case TAG_META:
            insert_html(p, t);
            pop(p);
            return DONE;
        case TAG_TITLE:
            generic_text_element(p, t, HTML_STATE_RCDATA);
            return DONE;
        case TAG_NOSCRIPT:
            if (p->scripting) {
                generic_text_element(p, t, HTML_STATE_RAWTEXT);
            } else {
                insert_html(p, t);
                p->mode = M_IN_HEAD_NOSCRIPT;
            }
            return DONE;
        case TAG_NOFRAMES:
        case TAG_STYLE:
            generic_text_element(p, t, HTML_STATE_RAWTEXT);
            return DONE;
        case TAG_SCRIPT:
            insert_html(p, t);
            if (current(p) != NULL) {
                // the parser document is set; fragment parsing marks it already started
                current(p)->flags |= p->context != NULL ? DOM_FLAG_SCRIPT_STARTED : DOM_FLAG_PARSER_SCRIPT;
            }
            set_tokenizer(p, HTML_STATE_SCRIPT_DATA);
            p->original_mode = p->mode;
            p->mode = M_TEXT;
            return DONE;
        case TAG_TEMPLATE:
            insert_marker(p);
            p->frameset_ok = false;
            p->mode = M_IN_TEMPLATE;
            push_template_mode(p, M_IN_TEMPLATE);
            insert_html(p, t);
            return DONE;
        case TAG_HEAD:
            return DONE;
        default:
            break;
        }
    } else if (t->type == HTML_TOK_END) {
        if (t->tag == TAG_HEAD) {
            pop(p);
            p->mode = M_AFTER_HEAD;
            return DONE;
        }
        if (t->tag == TAG_TEMPLATE) {
            if (!template_on_stack(p)) {
                return DONE;
            }
            generate_all_implied_end_tags(p);
            pop_until_tag(p, TAG_TEMPLATE);
            clear_to_last_marker(p);
            pop_template_mode(p);
            reset_insertion_mode(p);
            return DONE;
        }
        if (!TAG_IN(t->tag, TAG_BODY, TAG_HTML, TAG_BR)) {
            return DONE;
        }
    }
    pop(p);  // the head element
    p->mode = M_AFTER_HEAD;
    return REPROCESS;
}

static int in_head_noscript(parser* p, tk* t) {
    if (t->type == HTML_TOK_DOCTYPE) {
        return DONE;
    }
    if (is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (is_end(t, TAG_NOSCRIPT)) {
        pop(p);
        p->mode = M_IN_HEAD;
        return DONE;
    }
    if (is_ws_char(t) || t->type == HTML_TOK_COMMENT || t->type == HTML_TOK_PI
        || (t->type == HTML_TOK_START
            && TAG_IN(t->tag, TAG_BASEFONT, TAG_BGSOUND, TAG_LINK, TAG_META, TAG_NOFRAMES, TAG_STYLE))) {
        return in_head(p, t);
    }
    if ((t->type == HTML_TOK_START && TAG_IN(t->tag, TAG_HEAD, TAG_NOSCRIPT))
        || (t->type == HTML_TOK_END && t->tag != TAG_BR)) {
        return DONE;
    }
    pop(p);
    p->mode = M_IN_HEAD;
    return REPROCESS;
}

static int after_head(parser* p, tk* t) {
    if (is_ws_char(t)) {
        insert_char(p, t->cp);
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_DOCTYPE) {
        return DONE;
    }
    if (t->type == HTML_TOK_START) {
        switch (t->tag) {
        case TAG_HTML:
            return in_body(p, t);
        case TAG_BODY:
            insert_html(p, t);
            p->frameset_ok = false;
            p->mode = M_IN_BODY;
            return DONE;
        case TAG_FRAMESET:
            insert_html(p, t);
            p->mode = M_IN_FRAMESET;
            return DONE;
        case TAG_BASE:
        case TAG_BASEFONT:
        case TAG_BGSOUND:
        case TAG_LINK:
        case TAG_META:
        case TAG_NOFRAMES:
        case TAG_SCRIPT:
        case TAG_STYLE:
        case TAG_TEMPLATE:
        case TAG_TITLE: {
            dom_node* head = p->head;
            push(p, head);
            int r = in_head(p, t);
            stack_remove(p, head);
            return r;
        }
        case TAG_HEAD:
            return DONE;
        default:
            break;
        }
    } else if (t->type == HTML_TOK_END) {
        if (t->tag == TAG_TEMPLATE) {
            return in_head(p, t);
        }
        if (!TAG_IN(t->tag, TAG_BODY, TAG_HTML, TAG_BR)) {
            return DONE;
        }
    }
    insert_fake(p, TAG_BODY);
    p->frameset_ok = true;
    p->mode = M_IN_BODY;
    return REPROCESS;
}

static int in_body_start(parser* p, tk* t) {
    switch (t->tag) {
    case TAG_HTML:
        if (!template_on_stack(p) && depth(p) > 0) {
            add_missing_attrs(p, at(p, 0), t);
        }
        return DONE;
    case TAG_BASE:
    case TAG_BASEFONT:
    case TAG_BGSOUND:
    case TAG_LINK:
    case TAG_META:
    case TAG_NOFRAMES:
    case TAG_SCRIPT:
    case TAG_STYLE:
    case TAG_TEMPLATE:
    case TAG_TITLE:
        return in_head(p, t);
    case TAG_BODY:
        if (depth(p) < 2 || !is_h(at(p, 1), TAG_BODY) || template_on_stack(p)) {
            return DONE;
        }
        p->frameset_ok = false;
        add_missing_attrs(p, at(p, 1), t);
        return DONE;
    case TAG_FRAMESET:
        if (depth(p) < 2 || !is_h(at(p, 1), TAG_BODY) || !p->frameset_ok) {
            return DONE;
        }
        dom_remove(at(p, 1));
        while (depth(p) > 1) {
            pop(p);
        }
        insert_html(p, t);
        p->mode = M_IN_FRAMESET;
        return DONE;
    case TAG_ADDRESS:
    case TAG_ARTICLE:
    case TAG_ASIDE:
    case TAG_BLOCKQUOTE:
    case TAG_CENTER:
    case TAG_DETAILS:
    case TAG_DIALOG:
    case TAG_DIR:
    case TAG_DIV:
    case TAG_DL:
    case TAG_FIELDSET:
    case TAG_FIGCAPTION:
    case TAG_FIGURE:
    case TAG_FOOTER:
    case TAG_HEADER:
    case TAG_HGROUP:
    case TAG_MAIN:
    case TAG_MENU:
    case TAG_NAV:
    case TAG_OL:
    case TAG_P:
    case TAG_SEARCH:
    case TAG_SECTION:
    case TAG_SUMMARY:
    case TAG_UL:
        close_p_if_in_button_scope(p);
        insert_html(p, t);
        return DONE;
    case TAG_H1:
    case TAG_H2:
    case TAG_H3:
    case TAG_H4:
    case TAG_H5:
    case TAG_H6:
        close_p_if_in_button_scope(p);
        if (is_heading(current(p))) {
            pop(p);
        }
        insert_html(p, t);
        return DONE;
    case TAG_PRE:
    case TAG_LISTING:
        close_p_if_in_button_scope(p);
        insert_html(p, t);
        p->skip_lf = true;
        p->frameset_ok = false;
        return DONE;
    case TAG_FORM:
        if (p->form != NULL && !template_on_stack(p)) {
            return DONE;
        }
        close_p_if_in_button_scope(p);
        {
            dom_node* el = insert_html(p, t);
            if (!template_on_stack(p)) {
                p->form = el;
            }
        }
        return DONE;
    case TAG_LI:
    case TAG_DD:
    case TAG_DT:
        p->frameset_ok = false;
        for (int i = (int) depth(p) - 1; i >= 0; i--) {
            dom_node* node = at(p, (uint32_t) i);
            uint16_t match = TAG_UNKNOWN;
            if (t->tag == TAG_LI && is_h(node, TAG_LI)) {
                match = TAG_LI;
            } else if (t->tag != TAG_LI && (is_h(node, TAG_DD) || is_h(node, TAG_DT))) {
                match = node->tag;
            }
            if (match != TAG_UNKNOWN) {
                generate_implied_end_tags(p, match);
                pop_until_tag(p, match);
                break;
            }
            if (is_special(node) && !is_h(node, TAG_ADDRESS) && !is_h(node, TAG_DIV) && !is_h(node, TAG_P)) {
                break;
            }
        }
        close_p_if_in_button_scope(p);
        insert_html(p, t);
        return DONE;
    case TAG_PLAINTEXT:
        close_p_if_in_button_scope(p);
        insert_html(p, t);
        set_tokenizer(p, HTML_STATE_PLAINTEXT);
        return DONE;
    case TAG_BUTTON:
        if (in_scope(p, TAG_BUTTON, SCOPE_DEFAULT)) {
            generate_implied_end_tags(p, TAG_UNKNOWN);
            pop_until_tag(p, TAG_BUTTON);
        }
        reconstruct_active(p);
        insert_html(p, t);
        p->frameset_ok = false;
        return DONE;
    case TAG_A:
        for (int i = (int) active_len(p) - 1; i >= 0; i--) {
            dom_node* e = active_at(p, (uint32_t) i);
            if (e == NULL) {
                break;
            }
            if (is_h(e, TAG_A)) {
                adoption_agency(p, t);
                int ai = active_index(p, e);
                if (ai >= 0) {
                    active_remove_at(p, (uint32_t) ai);
                }
                stack_remove(p, e);
                break;
            }
        }
        reconstruct_active(p);
        push_active(p, insert_html(p, t));
        return DONE;
    case TAG_B:
    case TAG_BIG:
    case TAG_CODE:
    case TAG_EM:
    case TAG_FONT:
    case TAG_I:
    case TAG_S:
    case TAG_SMALL:
    case TAG_STRIKE:
    case TAG_STRONG:
    case TAG_TT:
    case TAG_U: {
        reconstruct_active(p);
        dom_node* el = insert_html(p, t);
        if (el != NULL) {
            push_active(p, el);
        }
        return DONE;
    }
    case TAG_NOBR: {
        reconstruct_active(p);
        if (in_scope(p, TAG_NOBR, SCOPE_DEFAULT)) {
            adoption_agency(p, t);
            reconstruct_active(p);
        }
        dom_node* el = insert_html(p, t);
        if (el != NULL) {
            push_active(p, el);
        }
        return DONE;
    }
    case TAG_APPLET:
    case TAG_MARQUEE:
    case TAG_OBJECT:
        reconstruct_active(p);
        insert_html(p, t);
        insert_marker(p);
        p->frameset_ok = false;
        return DONE;
    case TAG_TABLE:
        if (p->doc->quirks != DOM_QUIRKS) {
            close_p_if_in_button_scope(p);
        }
        insert_html(p, t);
        p->frameset_ok = false;
        p->mode = M_IN_TABLE;
        return DONE;
    case TAG_AREA:
    case TAG_BR:
    case TAG_EMBED:
    case TAG_IMG:
    case TAG_KEYGEN:
    case TAG_WBR:
        reconstruct_active(p);
        insert_html(p, t);
        pop(p);
        p->frameset_ok = false;
        return DONE;
    case TAG_INPUT: {
        if (is_h(p->context, TAG_SELECT)) {
            return DONE;
        }
        if (in_scope(p, TAG_SELECT, SCOPE_DEFAULT)) {
            pop_until_tag(p, TAG_SELECT);
        }
        reconstruct_active(p);
        insert_html(p, t);
        pop(p);
        const html_attr* type = token_attr(t, "type");
        if (type == NULL || !ieq(type->value, type->value_len, "hidden")) {
            p->frameset_ok = false;
        }
        return DONE;
    }
    case TAG_PARAM:
    case TAG_SOURCE:
    case TAG_TRACK:
        insert_html(p, t);
        pop(p);
        return DONE;
    case TAG_HR:
        close_p_if_in_button_scope(p);
        if (in_scope(p, TAG_SELECT, SCOPE_DEFAULT)) {
            generate_implied_end_tags(p, TAG_UNKNOWN);
        }
        insert_html(p, t);
        pop(p);
        p->frameset_ok = false;
        return DONE;
    case TAG_IMAGE:
        t->tag = TAG_IMG;
        t->name = "img";
        t->name_len = 3;
        return REPROCESS;
    case TAG_TEXTAREA:
        insert_html(p, t);
        p->skip_lf = true;
        set_tokenizer(p, HTML_STATE_RCDATA);
        p->original_mode = p->mode;
        p->frameset_ok = false;
        p->mode = M_TEXT;
        return DONE;
    case TAG_XMP:
        close_p_if_in_button_scope(p);
        reconstruct_active(p);
        p->frameset_ok = false;
        generic_text_element(p, t, HTML_STATE_RAWTEXT);
        return DONE;
    case TAG_IFRAME:
        p->frameset_ok = false;
        generic_text_element(p, t, HTML_STATE_RAWTEXT);
        return DONE;
    case TAG_NOEMBED:
        generic_text_element(p, t, HTML_STATE_RAWTEXT);
        return DONE;
    case TAG_NOSCRIPT:
        if (p->scripting) {
            generic_text_element(p, t, HTML_STATE_RAWTEXT);
            return DONE;
        }
        break;
    case TAG_SELECT:
        if (is_h(p->context, TAG_SELECT)) {
            return DONE;
        }
        if (in_scope(p, TAG_SELECT, SCOPE_DEFAULT)) {
            pop_until_tag(p, TAG_SELECT);
            return DONE;
        }
        reconstruct_active(p);
        insert_html(p, t);
        p->frameset_ok = false;
        return DONE;
    case TAG_OPTION:
        if (in_scope(p, TAG_SELECT, SCOPE_DEFAULT)) {
            generate_implied_end_tags(p, TAG_OPTGROUP);
        } else if (is_h(current(p), TAG_OPTION)) {
            pop(p);
        }
        reconstruct_active(p);
        insert_html(p, t);
        return DONE;
    case TAG_OPTGROUP:
        if (in_scope(p, TAG_SELECT, SCOPE_DEFAULT)) {
            generate_implied_end_tags(p, TAG_UNKNOWN);
        } else if (is_h(current(p), TAG_OPTION)) {
            pop(p);
        }
        reconstruct_active(p);
        insert_html(p, t);
        return DONE;
    case TAG_RB:
    case TAG_RTC:
        if (in_scope(p, TAG_RUBY, SCOPE_DEFAULT)) {
            generate_implied_end_tags(p, TAG_UNKNOWN);
        }
        insert_html(p, t);
        return DONE;
    case TAG_RP:
    case TAG_RT:
        if (in_scope(p, TAG_RUBY, SCOPE_DEFAULT)) {
            generate_implied_end_tags(p, TAG_RTC);
        }
        insert_html(p, t);
        return DONE;
    case TAG_MATH:
    case TAG_SVG:
        reconstruct_active(p);
        insert_foreign(p, t, t->tag == TAG_MATH ? DOM_NS_MATHML : DOM_NS_SVG);
        if (t->self_closing) {
            pop(p);
        }
        return DONE;
    case TAG_CAPTION:
    case TAG_COL:
    case TAG_COLGROUP:
    case TAG_FRAME:
    case TAG_HEAD:
    case TAG_TBODY:
    case TAG_TD:
    case TAG_TFOOT:
    case TAG_TH:
    case TAG_THEAD:
    case TAG_TR:
        return DONE;
    default:
        break;
    }
    reconstruct_active(p);
    insert_html(p, t);
    return DONE;
}

static int in_body_end(parser* p, tk* t) {
    switch (t->tag) {
    case TAG_TEMPLATE:
        return in_head(p, t);
    case TAG_BODY:
        if (in_scope(p, TAG_BODY, SCOPE_DEFAULT)) {
            p->mode = M_AFTER_BODY;
        }
        return DONE;
    case TAG_HTML:
        if (!in_scope(p, TAG_BODY, SCOPE_DEFAULT)) {
            return DONE;
        }
        p->mode = M_AFTER_BODY;
        return REPROCESS;
    case TAG_ADDRESS:
    case TAG_ARTICLE:
    case TAG_ASIDE:
    case TAG_BLOCKQUOTE:
    case TAG_BUTTON:
    case TAG_CENTER:
    case TAG_DETAILS:
    case TAG_DIALOG:
    case TAG_DIR:
    case TAG_DIV:
    case TAG_DL:
    case TAG_FIELDSET:
    case TAG_FIGCAPTION:
    case TAG_FIGURE:
    case TAG_FOOTER:
    case TAG_HEADER:
    case TAG_HGROUP:
    case TAG_LISTING:
    case TAG_MAIN:
    case TAG_MENU:
    case TAG_NAV:
    case TAG_OL:
    case TAG_PRE:
    case TAG_SEARCH:
    case TAG_SECTION:
    case TAG_SELECT:
    case TAG_SUMMARY:
    case TAG_UL:
        if (!in_scope(p, t->tag, SCOPE_DEFAULT)) {
            return DONE;
        }
        generate_implied_end_tags(p, TAG_UNKNOWN);
        pop_until_tag(p, t->tag);
        return DONE;
    case TAG_FORM:
        if (!template_on_stack(p)) {
            dom_node* node = p->form;
            p->form = NULL;
            if (node == NULL || !node_in_scope(p, node)) {
                return DONE;
            }
            generate_implied_end_tags(p, TAG_UNKNOWN);
            stack_remove(p, node);
        } else {
            if (!in_scope(p, TAG_FORM, SCOPE_DEFAULT)) {
                return DONE;
            }
            generate_implied_end_tags(p, TAG_UNKNOWN);
            pop_until_tag(p, TAG_FORM);
        }
        return DONE;
    case TAG_P:
        if (!in_scope(p, TAG_P, SCOPE_BUTTON)) {
            insert_fake(p, TAG_P);
        }
        close_p(p);
        return DONE;
    case TAG_LI:
        if (!in_scope(p, TAG_LI, SCOPE_LIST)) {
            return DONE;
        }
        generate_implied_end_tags(p, TAG_LI);
        pop_until_tag(p, TAG_LI);
        return DONE;
    case TAG_DD:
    case TAG_DT:
        if (!in_scope(p, t->tag, SCOPE_DEFAULT)) {
            return DONE;
        }
        generate_implied_end_tags(p, t->tag);
        pop_until_tag(p, t->tag);
        return DONE;
    case TAG_H1:
    case TAG_H2:
    case TAG_H3:
    case TAG_H4:
    case TAG_H5:
    case TAG_H6:
        if (!heading_in_scope(p)) {
            return DONE;
        }
        generate_implied_end_tags(p, TAG_UNKNOWN);
        while (depth(p) > 0) {
            dom_node* n = current(p);
            pop(p);
            if (is_heading(n)) {
                break;
            }
        }
        return DONE;
    case TAG_A:
    case TAG_B:
    case TAG_BIG:
    case TAG_CODE:
    case TAG_EM:
    case TAG_FONT:
    case TAG_I:
    case TAG_NOBR:
    case TAG_S:
    case TAG_SMALL:
    case TAG_STRIKE:
    case TAG_STRONG:
    case TAG_TT:
    case TAG_U:
        adoption_agency(p, t);
        return DONE;
    case TAG_APPLET:
    case TAG_MARQUEE:
    case TAG_OBJECT:
        if (!in_scope(p, t->tag, SCOPE_DEFAULT)) {
            return DONE;
        }
        generate_implied_end_tags(p, TAG_UNKNOWN);
        pop_until_tag(p, t->tag);
        clear_to_last_marker(p);
        return DONE;
    case TAG_BR: {
        tk br = fake_tag(TAG_BR);
        return in_body_start(p, &br);
    }
    default:
        any_other_end_tag(p, t);
        return DONE;
    }
}

static int in_body(parser* p, tk* t) {
    switch (t->type) {
    case HTML_TOK_CHARS:
        if (t->cp == 0) {
            return DONE;
        }
        reconstruct_active(p);
        insert_char(p, t->cp);
        if (!is_ws_cp(t->cp)) {
            p->frameset_ok = false;
        }
        return DONE;
    case HTML_TOK_COMMENT:
        insert_comment(p, t, NULL);
        return DONE;
    case HTML_TOK_PI:
        insert_pi(p, t, NULL);
        return DONE;
    case HTML_TOK_DOCTYPE:
        return DONE;
    case HTML_TOK_START:
        return in_body_start(p, t);
    case HTML_TOK_END:
        return in_body_end(p, t);
    case HTML_TOK_EOF:
        if (HBUF_U32_LEN(&p->template_modes) > 0) {
            return in_template(p, t);
        }
        p->stopped = true;
        return DONE;
    }
    return DONE;
}

static int text_mode(parser* p, tk* t) {
    if (t->type == HTML_TOK_CHARS) {
        insert_char(p, t->cp);
        return DONE;
    }
    if (t->type == HTML_TOK_EOF) {
        dom_node* el = current(p);
        if (el != NULL && el->type == DOM_ELEMENT && el->ns == DOM_NS_HTML && el->tag == TAG_SCRIPT) {
            el->flags |= DOM_FLAG_SCRIPT_STARTED;
        }
        pop(p);
        p->mode = p->original_mode;
        return REPROCESS;
    }
    if (t->type == HTML_TOK_END) {
        dom_node* el = current(p);
        pop(p);
        p->mode = p->original_mode;
        if (p->on_script != NULL && p->context == NULL && el != NULL && el->type == DOM_ELEMENT && el->ns == DOM_NS_HTML
            && el->tag == TAG_SCRIPT) {
            p->on_script(p->script_ctx, el);
        }
    }
    return DONE;
}

static void clear_until(parser* p, uint16_t a, uint16_t b, uint16_t c) {
    while (depth(p) > 0) {
        dom_node* n = current(p);
        if (is_h(n, a) || is_h(n, b) || is_h(n, c) || is_h(n, TAG_TEMPLATE) || is_h(n, TAG_HTML)) {
            return;
        }
        pop(p);
    }
}

static int in_table_anything_else(parser* p, tk* t) {
    p->foster = true;
    int r = in_body(p, t);
    p->foster = false;
    return r;
}

static int in_table(parser* p, tk* t) {
    switch (t->type) {
    case HTML_TOK_CHARS: {
        dom_node* c = current(p);
        if (is_elem(c) && c->ns == DOM_NS_HTML
            && TAG_IN(c->tag, TAG_TABLE, TAG_TBODY, TAG_TEMPLATE, TAG_TFOOT, TAG_THEAD, TAG_TR)) {
            p->table_chars.len = 0;
            p->original_mode = p->mode;
            p->mode = M_IN_TABLE_TEXT;
            return REPROCESS;
        }
        return in_table_anything_else(p, t);
    }
    case HTML_TOK_COMMENT:
        insert_comment(p, t, NULL);
        return DONE;
    case HTML_TOK_PI:
        insert_pi(p, t, NULL);
        return DONE;
    case HTML_TOK_DOCTYPE:
        return DONE;
    case HTML_TOK_START:
        switch (t->tag) {
        case TAG_CAPTION:
            clear_until(p, TAG_TABLE, TAG_TABLE, TAG_TABLE);
            insert_marker(p);
            insert_html(p, t);
            p->mode = M_IN_CAPTION;
            return DONE;
        case TAG_COLGROUP:
            clear_until(p, TAG_TABLE, TAG_TABLE, TAG_TABLE);
            insert_html(p, t);
            p->mode = M_IN_COLUMN_GROUP;
            return DONE;
        case TAG_COL:
            clear_until(p, TAG_TABLE, TAG_TABLE, TAG_TABLE);
            insert_fake(p, TAG_COLGROUP);
            p->mode = M_IN_COLUMN_GROUP;
            return REPROCESS;
        case TAG_TBODY:
        case TAG_TFOOT:
        case TAG_THEAD:
            clear_until(p, TAG_TABLE, TAG_TABLE, TAG_TABLE);
            insert_html(p, t);
            p->mode = M_IN_TABLE_BODY;
            return DONE;
        case TAG_TD:
        case TAG_TH:
        case TAG_TR:
            clear_until(p, TAG_TABLE, TAG_TABLE, TAG_TABLE);
            insert_fake(p, TAG_TBODY);
            p->mode = M_IN_TABLE_BODY;
            return REPROCESS;
        case TAG_TABLE:
            if (!in_scope(p, TAG_TABLE, SCOPE_TABLE)) {
                return DONE;
            }
            pop_until_tag(p, TAG_TABLE);
            reset_insertion_mode(p);
            return REPROCESS;
        case TAG_STYLE:
        case TAG_SCRIPT:
        case TAG_TEMPLATE:
            return in_head(p, t);
        case TAG_INPUT: {
            const html_attr* type = token_attr(t, "type");
            if (type == NULL || !ieq(type->value, type->value_len, "hidden")) {
                break;
            }
            insert_html(p, t);
            pop(p);
            return DONE;
        }
        case TAG_FORM:
            if (p->form != NULL || template_on_stack(p)) {
                return DONE;
            }
            p->form = insert_html(p, t);
            pop(p);
            return DONE;
        default:
            break;
        }
        break;
    case HTML_TOK_END:
        switch (t->tag) {
        case TAG_TABLE:
            if (!in_scope(p, TAG_TABLE, SCOPE_TABLE)) {
                return DONE;
            }
            pop_until_tag(p, TAG_TABLE);
            reset_insertion_mode(p);
            return DONE;
        case TAG_BODY:
        case TAG_CAPTION:
        case TAG_COL:
        case TAG_COLGROUP:
        case TAG_HTML:
        case TAG_TBODY:
        case TAG_TD:
        case TAG_TFOOT:
        case TAG_TH:
        case TAG_THEAD:
        case TAG_TR:
            return DONE;
        case TAG_TEMPLATE:
            return in_head(p, t);
        default:
            break;
        }
        break;
    case HTML_TOK_EOF:
        return in_body(p, t);
    }
    return in_table_anything_else(p, t);
}

static int in_table_text(parser* p, tk* t) {
    if (t->type == HTML_TOK_CHARS) {
        if (t->cp != 0 && !hbuf_put_u32(&p->table_chars, t->cp)) {
            p->doc->out_of_memory = true;
        }
        return DONE;
    }
    uint32_t n = HBUF_U32_LEN(&p->table_chars);
    bool all_ws = true;
    for (uint32_t i = 0; i < n && all_ws; i++) {
        all_ws = is_ws_cp(HBUF_U32(&p->table_chars)[i]);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = HBUF_U32(&p->table_chars)[i];
        if (all_ws) {
            insert_char(p, c);
        } else {
            tk ch = {0};
            ch.type = HTML_TOK_CHARS;
            ch.cp = c;
            in_table_anything_else(p, &ch);
        }
    }
    p->table_chars.len = 0;
    flush_text(p);
    p->mode = p->original_mode;
    return REPROCESS;
}

static bool close_caption(parser* p) {
    if (!in_scope(p, TAG_CAPTION, SCOPE_TABLE)) {
        return false;
    }
    generate_implied_end_tags(p, TAG_UNKNOWN);
    pop_until_tag(p, TAG_CAPTION);
    clear_to_last_marker(p);
    p->mode = M_IN_TABLE;
    return true;
}

static int in_caption(parser* p, tk* t) {
    if (is_end(t, TAG_CAPTION)) {
        close_caption(p);
        return DONE;
    }
    if ((t->type == HTML_TOK_START
         && TAG_IN(t->tag, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_TBODY, TAG_TD, TAG_TFOOT, TAG_TH, TAG_THEAD, TAG_TR))
        || is_end(t, TAG_TABLE)) {
        return close_caption(p) ? REPROCESS : DONE;
    }
    if (t->type == HTML_TOK_END
        && TAG_IN(t->tag, TAG_BODY, TAG_COL, TAG_COLGROUP, TAG_HTML, TAG_TBODY, TAG_TD, TAG_TFOOT, TAG_TH, TAG_THEAD,
                  TAG_TR)) {
        return DONE;
    }
    return in_body(p, t);
}

static int in_column_group(parser* p, tk* t) {
    if (is_ws_char(t)) {
        insert_char(p, t->cp);
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_DOCTYPE) {
        return DONE;
    }
    if (is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (is_start(t, TAG_COL)) {
        insert_html(p, t);
        pop(p);
        return DONE;
    }
    if (is_end(t, TAG_COLGROUP)) {
        if (is_h(current(p), TAG_COLGROUP)) {
            pop(p);
            p->mode = M_IN_TABLE;
        }
        return DONE;
    }
    if (is_end(t, TAG_COL)) {
        return DONE;
    }
    if (is_start(t, TAG_TEMPLATE) || is_end(t, TAG_TEMPLATE)) {
        return in_head(p, t);
    }
    if (t->type == HTML_TOK_EOF) {
        return in_body(p, t);
    }
    if (!is_h(current(p), TAG_COLGROUP)) {
        return DONE;
    }
    pop(p);
    p->mode = M_IN_TABLE;
    return REPROCESS;
}

static int in_table_body(parser* p, tk* t) {
    if (is_start(t, TAG_TR)) {
        clear_until(p, TAG_TBODY, TAG_TFOOT, TAG_THEAD);
        insert_html(p, t);
        p->mode = M_IN_ROW;
        return DONE;
    }
    if (is_start(t, TAG_TH) || is_start(t, TAG_TD)) {
        clear_until(p, TAG_TBODY, TAG_TFOOT, TAG_THEAD);
        insert_fake(p, TAG_TR);
        p->mode = M_IN_ROW;
        return REPROCESS;
    }
    if (t->type == HTML_TOK_END && TAG_IN(t->tag, TAG_TBODY, TAG_TFOOT, TAG_THEAD)) {
        if (!in_scope(p, t->tag, SCOPE_TABLE)) {
            return DONE;
        }
        clear_until(p, TAG_TBODY, TAG_TFOOT, TAG_THEAD);
        pop(p);
        p->mode = M_IN_TABLE;
        return DONE;
    }
    if ((t->type == HTML_TOK_START
         && TAG_IN(t->tag, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_TBODY, TAG_TFOOT, TAG_THEAD))
        || is_end(t, TAG_TABLE)) {
        if (!in_scope(p, TAG_TBODY, SCOPE_TABLE) && !in_scope(p, TAG_THEAD, SCOPE_TABLE)
            && !in_scope(p, TAG_TFOOT, SCOPE_TABLE)) {
            return DONE;
        }
        clear_until(p, TAG_TBODY, TAG_TFOOT, TAG_THEAD);
        pop(p);
        p->mode = M_IN_TABLE;
        return REPROCESS;
    }
    if (t->type == HTML_TOK_END
        && TAG_IN(t->tag, TAG_BODY, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_HTML, TAG_TD, TAG_TH, TAG_TR)) {
        return DONE;
    }
    return in_table(p, t);
}

static bool close_row(parser* p) {
    if (!in_scope(p, TAG_TR, SCOPE_TABLE)) {
        return false;
    }
    clear_until(p, TAG_TR, TAG_TR, TAG_TR);
    pop(p);
    p->mode = M_IN_TABLE_BODY;
    return true;
}

static int in_row(parser* p, tk* t) {
    if (is_start(t, TAG_TH) || is_start(t, TAG_TD)) {
        clear_until(p, TAG_TR, TAG_TR, TAG_TR);
        insert_html(p, t);
        p->mode = M_IN_CELL;
        insert_marker(p);
        return DONE;
    }
    if (is_end(t, TAG_TR)) {
        close_row(p);
        return DONE;
    }
    if ((t->type == HTML_TOK_START
         && TAG_IN(t->tag, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_TBODY, TAG_TFOOT, TAG_THEAD, TAG_TR))
        || is_end(t, TAG_TABLE)) {
        return close_row(p) ? REPROCESS : DONE;
    }
    if (t->type == HTML_TOK_END && TAG_IN(t->tag, TAG_TBODY, TAG_TFOOT, TAG_THEAD)) {
        if (!in_scope(p, t->tag, SCOPE_TABLE) || !in_scope(p, TAG_TR, SCOPE_TABLE)) {
            return DONE;
        }
        close_row(p);
        return REPROCESS;
    }
    if (t->type == HTML_TOK_END && TAG_IN(t->tag, TAG_BODY, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_HTML, TAG_TD, TAG_TH)) {
        return DONE;
    }
    return in_table(p, t);
}

static void close_cell(parser* p) {
    generate_implied_end_tags(p, TAG_UNKNOWN);
    while (depth(p) > 0) {
        dom_node* n = current(p);
        pop(p);
        if (is_h(n, TAG_TD) || is_h(n, TAG_TH)) {
            break;
        }
    }
    clear_to_last_marker(p);
    p->mode = M_IN_ROW;
}

static int in_cell(parser* p, tk* t) {
    if (is_end(t, TAG_TD) || is_end(t, TAG_TH)) {
        if (!in_scope(p, t->tag, SCOPE_TABLE)) {
            return DONE;
        }
        generate_implied_end_tags(p, TAG_UNKNOWN);
        pop_until_tag(p, t->tag);
        clear_to_last_marker(p);
        p->mode = M_IN_ROW;
        return DONE;
    }
    if (t->type == HTML_TOK_START
        && TAG_IN(t->tag, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_TBODY, TAG_TD, TAG_TFOOT, TAG_TH, TAG_THEAD, TAG_TR)) {
        if (!in_scope(p, TAG_TD, SCOPE_TABLE) && !in_scope(p, TAG_TH, SCOPE_TABLE)) {
            return DONE;  // only in the fragment case
        }
        close_cell(p);
        return REPROCESS;
    }
    if (t->type == HTML_TOK_END && TAG_IN(t->tag, TAG_BODY, TAG_CAPTION, TAG_COL, TAG_COLGROUP, TAG_HTML)) {
        return DONE;
    }
    if (t->type == HTML_TOK_END && TAG_IN(t->tag, TAG_TABLE, TAG_TBODY, TAG_TFOOT, TAG_THEAD, TAG_TR)) {
        if (!in_scope(p, t->tag, SCOPE_TABLE)) {
            return DONE;
        }
        close_cell(p);
        return REPROCESS;
    }
    return in_body(p, t);
}

static int in_template(parser* p, tk* t) {
    switch (t->type) {
    case HTML_TOK_CHARS:
    case HTML_TOK_COMMENT:
    case HTML_TOK_PI:
    case HTML_TOK_DOCTYPE:
        return in_body(p, t);
    case HTML_TOK_START: {
        int next;
        switch (t->tag) {
        case TAG_BASE:
        case TAG_BASEFONT:
        case TAG_BGSOUND:
        case TAG_LINK:
        case TAG_META:
        case TAG_NOFRAMES:
        case TAG_SCRIPT:
        case TAG_STYLE:
        case TAG_TEMPLATE:
        case TAG_TITLE:
            return in_head(p, t);
        case TAG_CAPTION:
        case TAG_COLGROUP:
        case TAG_TBODY:
        case TAG_TFOOT:
        case TAG_THEAD:
            next = M_IN_TABLE;
            break;
        case TAG_COL:
            next = M_IN_COLUMN_GROUP;
            break;
        case TAG_TR:
            next = M_IN_TABLE_BODY;
            break;
        case TAG_TD:
        case TAG_TH:
            next = M_IN_ROW;
            break;
        default:
            next = M_IN_BODY;
            break;
        }
        pop_template_mode(p);
        push_template_mode(p, next);
        p->mode = next;
        return REPROCESS;
    }
    case HTML_TOK_END:
        if (t->tag == TAG_TEMPLATE) {
            return in_head(p, t);
        }
        return DONE;
    case HTML_TOK_EOF:
        if (!template_on_stack(p)) {
            p->stopped = true;
            return DONE;
        }
        pop_until_tag(p, TAG_TEMPLATE);
        clear_to_last_marker(p);
        pop_template_mode(p);
        reset_insertion_mode(p);
        return REPROCESS;
    }
    return DONE;
}

static int after_body(parser* p, tk* t) {
    if (is_ws_char(t) || is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, at(p, 0));
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, at(p, 0));
        return DONE;
    }
    if (t->type == HTML_TOK_DOCTYPE) {
        return DONE;
    }
    if (is_end(t, TAG_HTML)) {
        if (p->context == NULL) {
            p->mode = M_AFTER_AFTER_BODY;
        }
        return DONE;
    }
    if (t->type == HTML_TOK_EOF) {
        p->stopped = true;
        return DONE;
    }
    p->mode = M_IN_BODY;
    return REPROCESS;
}

static int in_frameset(parser* p, tk* t) {
    if (is_ws_char(t)) {
        insert_char(p, t->cp);
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, NULL);
        return DONE;
    }
    if (is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (is_start(t, TAG_FRAMESET)) {
        insert_html(p, t);
        return DONE;
    }
    if (is_end(t, TAG_FRAMESET)) {
        if (depth(p) <= 1) {
            return DONE;
        }
        pop(p);
        if (p->context == NULL && !is_h(current(p), TAG_FRAMESET)) {
            p->mode = M_AFTER_FRAMESET;
        }
        return DONE;
    }
    if (is_start(t, TAG_FRAME)) {
        insert_html(p, t);
        pop(p);
        return DONE;
    }
    if (is_start(t, TAG_NOFRAMES)) {
        return in_head(p, t);
    }
    if (t->type == HTML_TOK_EOF) {
        p->stopped = true;
    }
    return DONE;
}

static int after_frameset(parser* p, tk* t) {
    if (is_ws_char(t)) {
        insert_char(p, t->cp);
        return DONE;
    }
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, NULL);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, NULL);
        return DONE;
    }
    if (is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (is_end(t, TAG_HTML)) {
        p->mode = M_AFTER_AFTER_FRAMESET;
        return DONE;
    }
    if (is_start(t, TAG_NOFRAMES)) {
        return in_head(p, t);
    }
    if (t->type == HTML_TOK_EOF) {
        p->stopped = true;
    }
    return DONE;
}

static int after_after(parser* p, tk* t, bool frameset) {
    if (t->type == HTML_TOK_COMMENT) {
        insert_comment(p, t, p->doc->root);
        return DONE;
    }
    if (t->type == HTML_TOK_PI) {
        insert_pi(p, t, p->doc->root);
        return DONE;
    }
    if (t->type == HTML_TOK_DOCTYPE || is_ws_char(t) || is_start(t, TAG_HTML)) {
        return in_body(p, t);
    }
    if (t->type == HTML_TOK_EOF) {
        p->stopped = true;
        return DONE;
    }
    if (frameset) {
        if (is_start(t, TAG_NOFRAMES)) {
            return in_head(p, t);
        }
        return DONE;
    }
    p->mode = M_IN_BODY;
    return REPROCESS;
}

static int process_in_mode(parser* p, tk* t, int mode) {
    switch (mode) {
    case M_INITIAL:
        return initial(p, t);
    case M_BEFORE_HTML:
        return before_html(p, t);
    case M_BEFORE_HEAD:
        return before_head(p, t);
    case M_IN_HEAD:
        return in_head(p, t);
    case M_IN_HEAD_NOSCRIPT:
        return in_head_noscript(p, t);
    case M_AFTER_HEAD:
        return after_head(p, t);
    case M_IN_BODY:
        return in_body(p, t);
    case M_TEXT:
        return text_mode(p, t);
    case M_IN_TABLE:
        return in_table(p, t);
    case M_IN_TABLE_TEXT:
        return in_table_text(p, t);
    case M_IN_CAPTION:
        return in_caption(p, t);
    case M_IN_COLUMN_GROUP:
        return in_column_group(p, t);
    case M_IN_TABLE_BODY:
        return in_table_body(p, t);
    case M_IN_ROW:
        return in_row(p, t);
    case M_IN_CELL:
        return in_cell(p, t);
    case M_IN_TEMPLATE:
        return in_template(p, t);
    case M_AFTER_BODY:
        return after_body(p, t);
    case M_IN_FRAMESET:
        return in_frameset(p, t);
    case M_AFTER_FRAMESET:
        return after_frameset(p, t);
    case M_AFTER_AFTER_BODY:
        return after_after(p, t, false);
    case M_AFTER_AFTER_FRAMESET:
        return after_after(p, t, true);
    }
    return DONE;
}

// ---- foreign content (13.2.6.5) ----

static bool breaks_out_of_foreign(const tk* t) {
    if (t->type == HTML_TOK_END) {
        return t->tag == TAG_BR || t->tag == TAG_P;
    }
    if (t->tag == TAG_FONT) {
        return token_attr(t, "color") != NULL || token_attr(t, "face") != NULL || token_attr(t, "size") != NULL;
    }
    return TAG_IN(t->tag, TAG_B, TAG_BIG, TAG_BLOCKQUOTE, TAG_BODY, TAG_BR, TAG_CENTER, TAG_CODE, TAG_DD, TAG_DIV,
                  TAG_DL, TAG_DT, TAG_EM, TAG_EMBED, TAG_H1, TAG_H2, TAG_H3, TAG_H4, TAG_H5, TAG_H6, TAG_HEAD,
                  TAG_HR, TAG_I, TAG_IMG, TAG_LI, TAG_LISTING, TAG_MENU, TAG_META, TAG_NOBR, TAG_OL, TAG_P,
                  TAG_PRE, TAG_RUBY, TAG_S, TAG_SMALL, TAG_SPAN, TAG_STRONG, TAG_STRIKE, TAG_SUB, TAG_SUP,
                  TAG_TABLE, TAG_TT, TAG_U, TAG_UL, TAG_VAR);
}

static bool name_lower_eq(const dom_node* n, const tk* t) {
    if (n->name_len != t->name_len) {
        return false;
    }
    for (uint32_t i = 0; i < t->name_len; i++) {
        if (ascii_lower((uint8_t) n->name[i]) != (uint8_t) t->name[i]) {
            return false;
        }
    }
    return true;
}

static int foreign_content(parser* p, tk* t) {
    switch (t->type) {
    case HTML_TOK_CHARS:
        if (t->cp == 0) {
            insert_char(p, 0xFFFD);
        } else {
            insert_char(p, t->cp);
            if (!is_ws_cp(t->cp)) {
                p->frameset_ok = false;
            }
        }
        return DONE;
    case HTML_TOK_COMMENT:
        insert_comment(p, t, NULL);
        return DONE;
    case HTML_TOK_PI:
        insert_pi(p, t, NULL);
        return DONE;
    case HTML_TOK_DOCTYPE:
        return DONE;
    case HTML_TOK_START:
        if (breaks_out_of_foreign(t)) {
            while (depth(p) > 1) {
                dom_node* c = current(p);
                if (is_mathml_text_ip(c) || is_html_ip(c) || c->ns == DOM_NS_HTML) {
                    break;
                }
                pop(p);
            }
            return process_in_mode(p, t, p->mode);
        }
        {
            dom_node* acn = adjusted_current(p);
            insert_foreign(p, t, acn->ns);
            if (t->self_closing) {
                pop(p);
            }
        }
        return DONE;
    case HTML_TOK_END: {
        if (t->type == HTML_TOK_END && breaks_out_of_foreign(t)) {
            while (depth(p) > 1) {
                dom_node* c = current(p);
                if (is_mathml_text_ip(c) || is_html_ip(c) || c->ns == DOM_NS_HTML) {
                    break;
                }
                pop(p);
            }
            return process_in_mode(p, t, p->mode);
        }
        dom_node* cur = current(p);
        if (t->tag == TAG_SCRIPT && is_ns(cur, DOM_NS_SVG, TAG_SCRIPT)) {
            pop(p);
            return DONE;
        }
        for (int i = (int) depth(p) - 1; i >= 0; i--) {
            dom_node* node = at(p, (uint32_t) i);
            if (i == 0) {
                return DONE;  // the fragment case
            }
            if (name_lower_eq(node, t)) {
                pop_until_node(p, node);
                return DONE;
            }
            dom_node* above = at(p, (uint32_t) i - 1);
            if (above->ns == DOM_NS_HTML) {
                return process_in_mode(p, t, p->mode);
            }
        }
        return DONE;
    }
    case HTML_TOK_EOF:
        return process_in_mode(p, t, p->mode);
    }
    return DONE;
}

// The tree construction dispatcher.
static int dispatch(parser* p, tk* t) {
    dom_node* acn = adjusted_current(p);
    bool html = depth(p) == 0 || acn == NULL || acn->ns == DOM_NS_HTML || t->type == HTML_TOK_EOF;
    if (!html && is_mathml_text_ip(acn)) {
        html = (t->type == HTML_TOK_START && t->tag != TAG_MGLYPH && t->tag != TAG_MALIGNMARK)
               || t->type == HTML_TOK_CHARS;
    }
    if (!html && is_ns(acn, DOM_NS_MATHML, TAG_ANNOTATION_XML) && is_start(t, TAG_SVG)) {
        html = true;
    }
    if (!html && is_html_ip(acn) && (t->type == HTML_TOK_START || t->type == HTML_TOK_CHARS)) {
        html = true;
    }
    return html ? process_in_mode(p, t, p->mode) : foreign_content(p, t);
}

static void process(parser* p, tk* t) {
    if (p->skip_lf) {
        p->skip_lf = false;
        if (t->type == HTML_TOK_CHARS && t->cp == '\n') {
            return;
        }
    }
    for (int guard = 0; guard < 64 && !p->stopped; guard++) {
        if (dispatch(p, t) != REPROCESS) {
            return;
        }
    }
}

// ---- driver ----

static void parser_free(parser* p) {
    html_tokenizer_free(&p->tok);
    hbuf_free(&p->open);
    hbuf_free(&p->active);
    hbuf_free(&p->template_modes);
    hbuf_free(&p->table_chars);
    hbuf_free(&p->text);
}

bool html_parse(dom_document* doc, const uint32_t* in, uint32_t len, const html_parse_options* opt,
                dom_node** fragment_root) {
    parser p;
    uint8_t* b = (uint8_t*) &p;
    for (uint32_t i = 0; i < sizeof(p); i++) {
        b[i] = 0;
    }
    p.doc = doc;
    p.scripting = opt != NULL && opt->scripting;
    if (opt != NULL && !opt->fragment) {
        p.on_script = opt->on_script;
        p.script_ctx = opt->script_ctx;
    }
    p.frameset_ok = true;
    p.mode = M_INITIAL;
    html_tokenizer_init(&p.tok, in, len);
    if (fragment_root != NULL) {
        *fragment_root = NULL;
    }
    if (opt != NULL && opt->fragment) {
        // 13.4: a context element outside any tree, an html root.
        dom_node* ctx = dom_new_node(doc, DOM_ELEMENT);
        dom_node* root = dom_new_node(doc, DOM_ELEMENT);
        if (ctx == NULL || root == NULL) {
            parser_free(&p);
            return false;
        }
        ctx->ns = opt->context_ns;
        ctx->name = dom_strdup(doc, opt->context_name, opt->context_name_len);
        ctx->name_len = opt->context_name_len;
        char lower[16];
        uint32_t ll = opt->context_name_len < 15 ? opt->context_name_len : 15;
        for (uint32_t i = 0; i < ll; i++) {
            lower[i] = (char) ascii_lower((uint8_t) opt->context_name[i]);
        }
        ctx->tag = opt->context_name_len < 16 ? html_tag_lookup(lower, ll) : TAG_UNKNOWN;
        p.context = ctx;
        if (ctx->ns == DOM_NS_HTML) {
            switch (ctx->tag) {
            case TAG_TITLE:
            case TAG_TEXTAREA:
                set_tokenizer(&p, HTML_STATE_RCDATA);
                break;
            case TAG_STYLE:
            case TAG_XMP:
            case TAG_IFRAME:
            case TAG_NOEMBED:
            case TAG_NOFRAMES:
                set_tokenizer(&p, HTML_STATE_RAWTEXT);
                break;
            case TAG_SCRIPT:
                set_tokenizer(&p, HTML_STATE_SCRIPT_DATA);
                break;
            case TAG_NOSCRIPT:
                if (p.scripting) {
                    set_tokenizer(&p, HTML_STATE_RAWTEXT);
                }
                break;
            case TAG_PLAINTEXT:
                set_tokenizer(&p, HTML_STATE_PLAINTEXT);
                break;
            default:
                break;
            }
        }
        root->ns = DOM_NS_HTML;
        root->tag = TAG_HTML;
        root->name = dom_strdup(doc, "html", 4);
        root->name_len = 4;
        dom_insert_before(doc->root, root, NULL);
        push(&p, root);
        if (is_h(ctx, TAG_TEMPLATE)) {
            push_template_mode(&p, M_IN_TEMPLATE);
        }
        reset_insertion_mode(&p);
        if (fragment_root != NULL) {
            *fragment_root = root;
        }
    }
    while (!p.stopped && !doc->out_of_memory) {
        const html_token* k = html_tokenizer_next(&p.tok);
        if (k->type == HTML_TOK_CHARS) {
            tk ch = {0};
            ch.type = HTML_TOK_CHARS;
            for (uint32_t i = 0; i < k->char_count && !p.stopped; i++) {
                ch.cp = k->chars[i];
                process(&p, &ch);
            }
        } else {
            tk t = {0};
            t.type = (uint8_t) k->type;
            t.src = k;
            if (k->type == HTML_TOK_START || k->type == HTML_TOK_END) {
                t.name = k->name;
                t.name_len = k->name_len;
                t.tag = html_tag_lookup(k->name, k->name_len);
                t.attrs = k->attrs;
                t.attr_count = k->attr_count;
                t.self_closing = k->self_closing;
            }
            flush_text(&p);
            process(&p, &t);
            if (k->type == HTML_TOK_EOF) {
                break;
            }
        }
        dom_node* acn = adjusted_current(&p);
        p.tok.foreign_content = acn != NULL && acn->ns != DOM_NS_HTML;
        if (p.tok.out_of_memory) {
            doc->out_of_memory = true;
        }
    }
    flush_text(&p);
    while (depth(&p) > 0) {
        pop(&p);  // stop parsing: pop everything (an open option still gets cloned)
    }
    parser_free(&p);
    return !doc->out_of_memory;
}
