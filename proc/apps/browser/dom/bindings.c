// The DOM bindings: window, document, Node and its interfaces, events and
// console, over the parser's tree (html/dom.h).
//
// A node's wrapper is a js_host (kind HK_NODE, ptr = the node) made on
// first use and kept in dom_node.js; every wrapper also goes into
// pj->roots, so a node keeps its identity (and expando properties) for the
// page's life. Strings in the tree are UTF-8; JS strings go in as WTF-8
// (a lone surrogate survives a round trip). Collections (childNodes,
// children, getElementsBy*, querySelectorAll) are static arrays.

#include "dom_js_impl.h"
#include "serialize.h"

#include "../css/selectors.h"
#include "../css/syntax.h"
#include "../html/tokenizer.h"
#include "../html/tree.h"

enum {
    H_CTOR = NF_HOST,  // magic: DP_*
    H_CONSOLE,         // magic: 0 log, 1 info, 2 warn, 3 error, 4 debug
    H_ADD_LISTENER, H_REMOVE_LISTENER, H_DISPATCH,
    // Node
    H_NODE_TYPE, H_NODE_NAME, H_NAV,  // magic: 0 parentNode 1 parentElement 2 firstChild 3 lastChild 4 previousSibling 5 nextSibling
    H_CHILD_NODES, H_OWNER_DOC, H_IS_CONNECTED, H_TEXT_GET, H_TEXT_SET, H_VALUE_GET, H_VALUE_SET,
    H_APPEND_CHILD, H_INSERT_BEFORE, H_REMOVE_CHILD, H_REPLACE_CHILD, H_CLONE, H_CONTAINS, H_HAS_CHILDREN,
    H_GET_ROOT_NODE, H_IS_SAME_NODE, H_COMPARE_POSITION, H_NORMALIZE,
    // ParentNode, ChildNode
    H_CHILDREN, H_EL_NAV,  // magic: 0 firstElementChild 1 lastElementChild 2 previousElementSibling 3 nextElementSibling
    H_CHILD_COUNT, H_APPEND, H_PREPEND, H_REPLACE_CHILDREN, H_QS, H_QSA, H_BY_TAG, H_BY_CLASS, H_BY_ID,
    H_REMOVE, H_BEFORE, H_AFTER, H_REPLACE_WITH,
    // Element
    H_TAG_NAME, H_LOCAL_NAME, H_NS_URI, H_ATTR_REFLECT_GET, H_ATTR_REFLECT_SET,  // magic: 0 id 1 className
    H_GET_ATTR, H_SET_ATTR, H_REMOVE_ATTR, H_HAS_ATTR, H_TOGGLE_ATTR, H_ATTR_NAMES, H_HAS_ATTRS,
    H_INNER_GET, H_INNER_SET, H_OUTER_GET, H_OUTER_SET, H_INSERT_ADJ_HTML, H_INSERT_ADJ_TEXT, H_INSERT_ADJ_EL,
    H_MATCHES, H_CLOSEST, H_TEMPLATE_CONTENT,
    // CharacterData
    H_DATA_GET, H_DATA_SET, H_DATA_LENGTH, H_APPEND_DATA,
    // DocumentType
    H_DT_FIELD,  // magic: 0 name 1 publicId 2 systemId
    // Document
    H_DOC_ELEMENT, H_DOC_HEAD, H_DOC_BODY, H_DOC_TITLE_GET, H_DOC_TITLE_SET, H_DOC_DOCTYPE,
    H_CREATE_ELEMENT, H_CREATE_ELEMENT_NS, H_CREATE_TEXT, H_CREATE_COMMENT, H_CREATE_FRAGMENT,
    H_READY_STATE, H_COMPAT_MODE, H_CURRENT_SCRIPT, H_IMPORT_NODE, H_ADOPT_NODE,
    // Event
    H_EV_GET,  // magic: 0 type 1 target 2 currentTarget 3 bubbles 4 cancelable 5 defaultPrevented 6 eventPhase 7 isTrusted 8 timeStamp
    H_EV_PREVENT, H_EV_STOP, H_EV_STOP_NOW,
};

#define EV_BUBBLES 1
#define EV_CANCELABLE 2
#define EV_CANCELED 4
#define EV_STOP 8
#define EV_STOP_NOW 16
#define EV_DISPATCH 32
#define EV_TRUSTED 64
#define EV_PHASE_SHIFT 8

#define PJ(vm) ((dom_page_js*) (vm)->host_ctx)

static jsv mk_str_utf8(js_vm* vm, const char* s, uint32_t n) {
    return js_str_from_utf8(vm, s ? s : "", s ? n : 0);
}

static uint32_t str_len(jsv s) {
    return ((js_string*) jsv_ptr(s))->len;
}

static uint32_t cstr_len(const char* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static bool bytes_eq(const char* a, uint32_t an, const char* b, uint32_t bn) {
    if (an != bn) return false;
    for (uint32_t i = 0; i < an; i++)
        if (a[i] != b[i]) return false;
    return true;
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char) (c + 32) : c;
}

static char upper(char c) {
    return c >= 'a' && c <= 'z' ? (char) (c - 32) : c;
}

// A JS string as WTF-8 in pj->tmp (valid until the next conversion); NULL
// when out of memory.
static const char* wtf8(dom_page_js* pj, jsv s, uint32_t* len) {
    uint64_t cap = (uint64_t) str_len(s) * 3 + 1;
    if (cap > 0x7FFFFFF0u) return NULL;
    pj->tmp.len = 0;
    if (!hbuf_reserve(&pj->tmp, (uint32_t) cap)) return NULL;
    uint32_t n = js_str_to_wtf8(s, (char*) pj->tmp.p, (uint32_t) cap - 1);
    pj->tmp.p[n] = 0;
    *len = n;
    return (const char*) pj->tmp.p;
}

static int oom(js_vm* vm) {
    return lib_oom(vm);
}

static int arg_string(js_vm* vm, uint32_t argc, const jsv* argv, uint32_t i, jsv* out) {
    return js_to_string(vm, i < argc ? argv[i] : JSV_UNDEF, out);
}

static jsv arg(uint32_t argc, const jsv* argv, uint32_t i) {
    return i < argc ? argv[i] : JSV_UNDEF;
}

static int dom_exception(js_vm* vm, const char* name, const char* msg) {
    dom_page_js* pj = PJ(vm);
    jsv m = js_str_from_ascii(vm, msg);
    if (m == JSV_UNDEF) return oom(vm);
    jsv e = js_make_error(vm, JS_ERR_ERROR, m);
    if (!jsv_is_obj(e)) return oom(vm);
    OBJ(e)->proto = pj->proto[DP_DOMEXCEPTION];
    jsv n = js_str_from_ascii(vm, name);
    if (n == JSV_UNDEF || !js_define_value(vm, OBJ(e), JS_A(vm, JS_ATOM_NAME), n, JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return oom(vm);
    return js_throw(vm, e);
}

static int illegal(js_vm* vm) {
    return lib_type_error(vm, "Illegal invocation");
}

jsv dom_take_exc(js_vm* vm) {
    jsv e = vm->exc;
    vm->exc = JSV_UNDEF;
    vm->has_exc = false;
    return e;
}

static void console_line(dom_page_js* pj, const char* prefix, const char* s, uint32_t n) {
    if (pj->console == NULL) return;
    hbuf_push(pj->console, prefix, cstr_len(prefix));
    hbuf_push(pj->console, s, n);
    hbuf_putc(pj->console, '\n');
}

void dom_report(dom_page_js* pj, jsv exc) {
    js_vm* vm = pj->vm;
    pj->st.errors++;
    if (vm->interrupted) return;
    jsv s = js_error_to_string_simple(vm, exc);
    if (vm->has_exc) dom_take_exc(vm);
    uint32_t n;
    const char* t = jsv_is_str(s) ? wtf8(pj, s, &n) : NULL;
    if (t == NULL) {
        t = "?";
        n = 1;
    }
    console_line(pj, "error: Uncaught ", t, n);
}

// ---- wrappers ----

static dom_node* node_of(jsv v) {
    if (!jsv_is_obj(v)) return NULL;
    js_object* o = OBJ(v);
    if (o->h.cls != JS_CLASS_HOST || ((js_host*) o)->kind != HK_NODE) return NULL;
    return (dom_node*) ((js_host*) o)->ptr;
}

static bool is_html(const dom_node* n, uint16_t tag) {
    return n != NULL && n->type == DOM_ELEMENT && n->ns == DOM_NS_HTML && n->tag == tag;
}

static int proto_slot(const dom_node* n) {
    switch (n->type) {
    case DOM_DOCUMENT: return DP_DOCUMENT;
    case DOM_DOCTYPE: return DP_DOCTYPE;
    case DOM_TEXT: return DP_TEXT;
    case DOM_COMMENT: return DP_COMMENT;
    case DOM_PI: return DP_PI;
    case DOM_FRAGMENT: return DP_FRAGMENT;
    default:
        if (n->ns != DOM_NS_HTML) return DP_ELEMENT;
        return n->tag == TAG_TEMPLATE ? DP_TEMPLATE : DP_HTML_ELEMENT;
    }
}

static bool root(dom_page_js* pj, jsv v) {
    return js_array_push(pj->vm, pj->roots, v);
}

// The node's wrapper (null for NULL); JSV_UNDEF when out of memory.
static jsv wrap(dom_page_js* pj, dom_node* n) {
    if (n == NULL) return JSV_NULL;
    if (n->js) return n->js;
    js_host* h = (js_host*) js_obj_new(pj->vm, pj->proto[proto_slot(n)], JS_CLASS_HOST, sizeof(js_host));
    if (h == NULL) return JSV_UNDEF;
    h->ptr = n;
    h->kind = HK_NODE;
    h->extra = JSV_UNDEF;
    jsv v = mk_obj(h);
    if (!root(pj, v)) return JSV_UNDEF;
    n->js = v;
    return v;
}

static int ret_node(js_vm* vm, dom_node* n, jsv* out) {
    jsv v = wrap(PJ(vm), n);
    if (v == JSV_UNDEF) return oom(vm);
    *out = v;
    return 0;
}

// ---- tree helpers ----

bool dom_connected(const dom_page_js* pj, const dom_node* n) {
    while (n->parent) n = n->parent;
    return n == pj->doc->root;
}

static dom_node* tree_root(dom_node* n) {
    while (n->parent) n = n->parent;
    return n;
}

// the next node in tree order below top (NULL past it)
static dom_node* next_in(dom_node* n, const dom_node* top) {
    if (n->first) return n->first;
    while (n != top && n->next == NULL) n = n->parent;
    return n == top ? NULL : n->next;
}

static dom_node* skip_children(dom_node* n, const dom_node* top) {
    while (n != top && n->next == NULL) n = n->parent;
    return n == top ? NULL : n->next;
}

// pj->stack: one buffer for every walk's working list (a hbuf is a mapping
// of its own in the browser). Users are nested (a script run from an
// insertion inserts again), always last in, first out: each keeps the
// length it found (its mark), indexes from it and truncates back to it.
static uint32_t smark(dom_page_js* pj) {
    return HBUF_PTR_LEN(&pj->stack);
}

static bool spush(dom_page_js* pj, const void* p) {
    return hbuf_put_ptr(&pj->stack, p);
}

static dom_node* sat(dom_page_js* pj, uint32_t i) {
    return HBUF_PTRS(&pj->stack, dom_node*)[i];
}

static void spop(dom_page_js* pj, uint32_t mark) {
    pj->stack.len = mark * (uint32_t) sizeof(void*);
    pj->stack.failed = false;
}

static bool can_have_children(const dom_node* n) {
    return n->type == DOM_ELEMENT || n->type == DOM_DOCUMENT || n->type == DOM_FRAGMENT;
}

static bool is_char_data(const dom_node* n) {
    return n->type == DOM_TEXT || n->type == DOM_COMMENT || n->type == DOM_PI;
}

static bool set_data(dom_document* d, dom_node* n, const char* s, uint32_t len) {
    char* p = dom_strdup(d, s, len);
    if (p == NULL) return false;
    n->data = p;
    n->data_len = len;
    n->data_cap = len + 1;
    return true;
}

static dom_node* new_text(dom_document* d, const char* s, uint32_t len) {
    dom_node* t = dom_new_node(d, DOM_TEXT);
    if (t == NULL || !set_data(d, t, s, len)) return NULL;
    return t;
}

// A script element's "children changed" / "becomes connected" steps.
static void script_steps(dom_page_js* pj, dom_node* el) {
    if (is_html(el, TAG_SCRIPT) && !(el->flags & DOM_FLAG_SCRIPT_STARTED) && dom_connected(pj, el))
        dom_prepare_script(pj, el, false);
}

// After the nodes on pj->stack from mark were inserted into parent, the
// steps scripts take: the parent's children changed, then every connected
// script among the inserted nodes, in tree order. Pops to mark.
static void after_insert(dom_page_js* pj, dom_node* parent, uint32_t mark) {
    pj->mutations++;
    if (!pj->vm->interrupted) script_steps(pj, parent);
    if (pj->vm->interrupted || !dom_connected(pj, parent)) {
        spop(pj, mark);
        return;
    }
    uint32_t end = smark(pj);
    for (uint32_t i = mark; i < end; i++) {
        dom_node* top = sat(pj, i);
        for (dom_node* d = top; d; d = next_in(d, top)) {
            pj->work++;
            if (is_html(d, TAG_SCRIPT) && !(d->flags & DOM_FLAG_SCRIPT_STARTED)) spush(pj, d);
        }
    }
    for (uint32_t i = end; i < smark(pj) && !pj->vm->interrupted; i++) script_steps(pj, sat(pj, i));
    spop(pj, mark);
}

// Inserts node (a fragment: its children) before ref in parent.
static void insert(dom_page_js* pj, dom_node* parent, dom_node* node, dom_node* ref) {
    uint32_t mark = smark(pj);
    if (node->type == DOM_FRAGMENT) {
        while (node->first) {
            dom_node* c = node->first;
            dom_insert_before(parent, c, ref);
            spush(pj, c);
        }
    } else {
        dom_insert_before(parent, node, ref);
        spush(pj, node);
    }
    after_insert(pj, parent, mark);
}

static void remove_node(dom_page_js* pj, dom_node* n) {
    dom_node* parent = n->parent;
    if (parent == NULL) return;
    dom_remove(n);
    pj->mutations++;
    script_steps(pj, parent);
}

static bool doctype_after(const dom_node* child) {
    for (const dom_node* c = child->next; c; c = c->next)
        if (c->type == DOM_DOCTYPE) return true;
    return false;
}

static bool element_before(const dom_node* child) {
    for (const dom_node* c = child->prev; c; c = c->prev)
        if (c->type == DOM_ELEMENT) return true;
    return false;
}

// "ensure pre-insertion validity" (replace: the replaceChild variant);
// the DOMException's name, or NULL.
static const char* insert_check(dom_page_js* pj, const dom_node* parent, const dom_node* node, const dom_node* child,
                                bool replace) {
    if (!can_have_children(parent)) return "HierarchyRequestError";
    for (const dom_node* a = parent; a; a = a->parent) {
        pj->work++;
        if (a == node) return "HierarchyRequestError";
    }
    if (child && child->parent != parent) return "NotFoundError";
    if (node->type == DOM_DOCUMENT) return "HierarchyRequestError";
    if ((node->type == DOM_TEXT && parent->type == DOM_DOCUMENT) ||
        (node->type == DOM_DOCTYPE && parent->type != DOM_DOCUMENT))
        return "HierarchyRequestError";
    if (parent->type != DOM_DOCUMENT) return NULL;
    bool has_el = false, has_dt = false;
    for (const dom_node* c = parent->first; c; c = c->next) {
        if (replace && c == child) continue;
        if (c->type == DOM_ELEMENT) has_el = true;
        if (c->type == DOM_DOCTYPE) has_dt = true;
    }
    if (node->type == DOM_FRAGMENT || node->type == DOM_ELEMENT) {
        uint32_t els = node->type == DOM_ELEMENT ? 1 : 0;
        if (node->type == DOM_FRAGMENT) {
            for (const dom_node* c = node->first; c; c = c->next) {
                if (c->type == DOM_TEXT) return "HierarchyRequestError";
                if (c->type == DOM_ELEMENT) els++;
            }
            if (els > 1) return "HierarchyRequestError";
        }
        if (els == 1 && (has_el || (child && !replace && child->type == DOM_DOCTYPE) || (child && doctype_after(child))))
            return "HierarchyRequestError";
    } else if (node->type == DOM_DOCTYPE) {
        if (has_dt || (child && element_before(child)) || (!child && has_el)) return "HierarchyRequestError";
    }
    return NULL;
}

// pre-insert: node before child (NULL: at the end)
static int pre_insert(js_vm* vm, dom_node* parent, dom_node* node, dom_node* child) {
    const char* e = insert_check(PJ(vm), parent, node, child, false);
    if (e) return dom_exception(vm, e, "The node can't be inserted here.");
    if (child == node) child = node->next;
    insert(PJ(vm), parent, node, child);
    return vm->interrupted ? -1 : 0;
}

// ---- strings of nodes ----

// textContent of an element or fragment: its descendants' text, in order
static int text_content(js_vm* vm, dom_node* n, jsv* out) {
    dom_page_js* pj = PJ(vm);
    hbuf* b = &pj->out;
    b->len = 0;
    b->failed = false;
    for (dom_node* d = n->first; d; d = next_in(d, n)) {
        pj->work++;
        if (d->type == DOM_TEXT) hbuf_push(b, d->data, d->data_len);
    }
    if (b->failed) return oom(vm);
    pj->work += b->len >> 4;
    *out = mk_str_utf8(vm, (const char*) b->p, b->len);
    return *out == JSV_UNDEF ? oom(vm) : 0;
}

static void remove_children(dom_page_js* pj, dom_node* n) {
    while (n->first) dom_remove(n->first);
    pj->mutations++;
}

// "string replace all" / textContent's setter for elements and fragments
static int replace_all_text(js_vm* vm, dom_node* n, jsv v) {
    dom_page_js* pj = PJ(vm);
    dom_node* t = NULL;
    if (v != JSV_NULL) {
        jsv s;
        if (js_to_string(vm, v, &s) < 0) return -1;
        if (str_len(s)) {
            uint32_t len;
            const char* p = wtf8(pj, s, &len);
            if (p == NULL || (t = new_text(pj->doc, p, len)) == NULL) return oom(vm);
        }
    }
    remove_children(pj, n);
    if (t) {
        insert(pj, n, t, NULL);
    } else {
        script_steps(pj, n);
    }
    return vm->interrupted ? -1 : 0;
}

static jsv qualified_name(js_vm* vm, const dom_node* el, bool html_upper) {
    if (!html_upper || el->ns != DOM_NS_HTML) return mk_str_utf8(vm, el->name, el->name_len);
    hbuf* b = &PJ(vm)->out;
    b->len = 0;
    b->failed = false;
    for (uint32_t i = 0; i < el->name_len; i++) hbuf_putc(b, (uint8_t) upper(el->name[i]));
    return b->failed ? JSV_UNDEF : mk_str_utf8(vm, (const char*) b->p, b->len);
}

// ---- attributes ----

static uint32_t attr_prefix(const dom_attr* a, const char** p) {
    switch (a->ns) {
    case DOM_ATTR_XLINK: *p = "xlink:"; return 6;
    case DOM_ATTR_XML: *p = "xml:"; return 4;
    case DOM_ATTR_XMLNS:
        if (bytes_eq(a->name, a->name_len, "xmlns", 5)) return 0;
        *p = "xmlns:";
        return 6;
    default: return 0;
    }
}

static bool attr_is(const dom_attr* a, const char* q, uint32_t qn) {
    const char* p = "";
    uint32_t pn = attr_prefix(a, &p);
    if (pn + a->name_len != qn) return false;
    return bytes_eq(p, pn, q, pn) && bytes_eq(a->name, a->name_len, q + pn, a->name_len);
}

static int attr_find(dom_page_js* pj, const dom_node* el, const char* q, uint32_t qn) {
    pj->work += el->attr_count;
    for (uint32_t i = 0; i < el->attr_count; i++)
        if (attr_is(&el->attrs[i], q, qn)) return (int) i;
    return -1;
}

static jsv attr_qname(js_vm* vm, const dom_attr* a) {
    const char* p = "";
    uint32_t pn = attr_prefix(a, &p);
    if (pn == 0) return mk_str_utf8(vm, a->name, a->name_len);
    char buf[256];
    if (pn + a->name_len > sizeof buf) return mk_str_utf8(vm, a->name, a->name_len);
    for (uint32_t i = 0; i < pn; i++) buf[i] = p[i];
    for (uint32_t i = 0; i < a->name_len; i++) buf[pn + i] = a->name[i];
    return mk_str_utf8(vm, buf, pn + a->name_len);
}

static uint32_t pow2_at_least(uint32_t n) {
    uint32_t c = 4;
    while (c < n) c *= 2;
    return c;
}

static bool attr_set(dom_page_js* pj, dom_node* el, const char* q, uint32_t qn, const char* v, uint32_t vn) {
    dom_document* d = pj->doc;
    char* value = dom_strdup(d, v, vn);
    if (value == NULL) return false;
    int i = attr_find(pj, el, q, qn);
    if (i >= 0) {
        el->attrs[i].value = value;
        el->attrs[i].value_len = vn;
        return true;
    }
    uint32_t n = el->attr_count;
    uint32_t cap = (el->flags & DOM_FLAG_ATTR_CAP) ? pow2_at_least(n) : n;
    if (n == cap) {
        uint32_t nc = pow2_at_least(n + 1);
        dom_attr* a = (dom_attr*) arena_alloc(&d->mem, (uint64_t) nc * sizeof(dom_attr));
        if (a == NULL) return false;
        for (uint32_t k = 0; k < n; k++) a[k] = el->attrs[k];
        el->attrs = a;
        el->flags |= DOM_FLAG_ATTR_CAP;
    }
    char* name = dom_strdup(d, q, qn);
    if (name == NULL) return false;
    el->attrs[n] = (dom_attr) {name, qn, value, vn, DOM_ATTR_NONE};
    el->attr_count = n + 1;
    return true;
}

static void attr_remove(dom_node* el, int i) {
    for (uint32_t k = (uint32_t) i; k + 1 < el->attr_count; k++) el->attrs[k] = el->attrs[k + 1];
    el->attr_count--;
}

// a name argument lowercased (an HTML element in an HTML document) into tmp
static const char* name_arg(js_vm* vm, dom_node* el, uint32_t argc, const jsv* argv, uint32_t* n) {
    jsv s;
    if (arg_string(vm, argc, argv, 0, &s) < 0) return NULL;
    const char* p = wtf8(PJ(vm), s, n);
    if (p == NULL) {
        oom(vm);
        return NULL;
    }
    if (el->ns == DOM_NS_HTML) {
        char* w = (char*) p;
        for (uint32_t i = 0; i < *n; i++) w[i] = lower(w[i]);
    }
    return p;
}

// a valid attribute / element name (DOM's "valid ... local name", loosely:
// no ASCII whitespace, NUL, /, > or =, not empty)
static bool valid_name(const char* p, uint32_t n, bool element) {
    if (n == 0) return false;
    if (element && !((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z') || (uint8_t) p[0] >= 0x80))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == 0 || c == '/' || c == '>' ||
            (!element && c == '=') || (element && c == '<'))
            return false;
    }
    return true;
}

// ---- fragments (innerHTML and friends) ----

// Parses markup with context as the fragment parsing algorithm's context
// element, into a new fragment; NULL (an exception thrown) on failure.
static dom_node* parse_fragment(js_vm* vm, dom_node* context, jsv markup) {
    dom_page_js* pj = PJ(vm);
    dom_document* d = pj->doc;
    uint32_t len;
    const char* p = wtf8(pj, markup, &len);
    if (p == NULL) {
        oom(vm);
        return NULL;
    }
    uint64_t bytes = ((uint64_t) len + 1) * 4;
    pj->cps.len = 0;
    if (bytes > 0x7FFFFFF0u || !hbuf_reserve(&pj->cps, (uint32_t) bytes)) {
        pj->cps.failed = false;
        oom(vm);
        return NULL;
    }
    uint32_t* cps = HBUF_U32(&pj->cps);
    uint32_t n = html_decode_utf8((const uint8_t*) p, len, cps);
    pj->work += n;
    dom_node* saved = d->root;
    uint8_t quirks = d->quirks;
    dom_node* doc = dom_new_node(d, DOM_DOCUMENT);
    dom_node* frag = dom_new_node(d, DOM_FRAGMENT);
    dom_node* froot = NULL;
    bool ok = false;
    if (doc && frag) {
        d->root = doc;
        html_parse_options o = {0};
        o.scripting = true;
        o.fragment = true;
        o.context_ns = context->ns;
        o.context_name = context->name;
        o.context_name_len = context->name_len;
        ok = html_parse(d, cps, n, &o, &froot) && froot;
        d->root = saved;
        d->quirks = quirks;
    }
    if (!ok) {
        oom(vm);
        return NULL;
    }
    while (froot->first) dom_insert_before(frag, froot->first, NULL);
    return frag;
}

static dom_node* html_body_context(dom_page_js* pj) {
    static const char body[] = "body";
    dom_node* c = dom_new_node(pj->doc, DOM_ELEMENT);
    if (c == NULL) return NULL;
    c->ns = DOM_NS_HTML;
    c->tag = TAG_BODY;
    c->name = dom_strdup(pj->doc, body, 4);
    c->name_len = 4;
    return c->name ? c : NULL;
}

static int serialize(js_vm* vm, dom_node* n, bool outer, jsv* out) {
    dom_page_js* pj = PJ(vm);
    pj->out.len = 0;
    pj->out.failed = false;
    if (!dom_serialize(n, outer, true, &pj->out, &pj->stack)) {
        pj->stack.failed = false;
        return oom(vm);
    }
    pj->work += pj->out.len >> 3;
    *out = mk_str_utf8(vm, (const char*) pj->out.p, pj->out.len);
    return *out == JSV_UNDEF ? oom(vm) : 0;
}

// ---- cloning ----

static dom_node* clone_one(dom_document* d, const dom_node* s) {
    dom_node* c = dom_new_node(d, (dom_type) s->type);
    if (c == NULL) return NULL;
    c->ns = s->ns;
    c->tag = s->tag;
    c->flags = s->flags & (DOM_FLAG_HTML_INTEGRATION | DOM_FLAG_SCRIPT_STARTED);
    if (s->name && (c->name = dom_strdup(d, s->name, s->name_len)) == NULL) return NULL;
    c->name_len = s->name_len;
    if (s->attr_count) {
        c->attrs = (dom_attr*) arena_alloc(&d->mem, (uint64_t) s->attr_count * sizeof(dom_attr));
        if (c->attrs == NULL) return NULL;
        for (uint32_t i = 0; i < s->attr_count; i++) {
            const dom_attr* a = &s->attrs[i];
            char* nm = dom_strdup(d, a->name, a->name_len);
            char* v = dom_strdup(d, a->value, a->value_len);
            if (nm == NULL || v == NULL) return NULL;
            c->attrs[i] = (dom_attr) {nm, a->name_len, v, a->value_len, a->ns};
        }
        c->attr_count = s->attr_count;
    }
    if (s->data && !set_data(d, c, s->data, s->data_len)) return NULL;
    if (s->public_id && (c->public_id = dom_strdup(d, s->public_id, s->public_len)) == NULL) return NULL;
    c->public_len = s->public_len;
    if (s->system_id && (c->system_id = dom_strdup(d, s->system_id, s->system_len)) == NULL) return NULL;
    c->system_len = s->system_len;
    if (s->content && (c->content = dom_new_node(d, DOM_FRAGMENT)) == NULL) return NULL;
    return c;
}

static dom_node* clone_node(dom_page_js* pj, const dom_node* s, bool deep) {
    dom_document* d = pj->doc;
    dom_node* c = clone_one(d, s);
    if (c == NULL || !deep) return c;
    uint32_t mark = smark(pj);
    spush(pj, s);
    spush(pj, c);
    bool ok = true;
    while (ok && smark(pj) > mark) {
        dom_node* dst = sat(pj, smark(pj) - 1);
        const dom_node* src = sat(pj, smark(pj) - 2);
        spop(pj, smark(pj) - 2);
        if (src->content && dst->content) {
            spush(pj, src->content);
            spush(pj, dst->content);
        }
        for (const dom_node* ch = src->first; ch && ok; ch = ch->next) {
            pj->work += 4;
            dom_node* cc = clone_one(d, ch);
            if (cc == NULL) {
                ok = false;
                break;
            }
            dom_insert_before(dst, cc, NULL);
            if (ch->first || ch->content) {
                spush(pj, ch);
                spush(pj, cc);
            }
        }
        if (pj->stack.failed) ok = false;
    }
    spop(pj, mark);
    return ok ? c : NULL;
}

// ---- selectors ----

static void index_siblings(dom_page_js* pj, dom_node* top) {
    dom_document* d = pj->doc;
    uint32_t count;
    if (top == d->root) {
        if (pj->indexed && pj->indexed_mut == pj->mutations && pj->indexed_count == d->node_count) return;
        css_index_siblings(top, &pj->scratch, &count);
        pj->work += count;
        pj->indexed = true;
        pj->indexed_mut = pj->mutations;
        pj->indexed_count = d->node_count;
        return;
    }
    css_index_siblings(top, &pj->scratch, &count);
    pj->work += count;
}

typedef struct {
    arena mem;  // a selector too long to cache: parsed here, freed by sel_end
    bool own;
    css_selector_list* list;
    css_match_ctx ctx;
    uint64_t budget, start;
} selq;

// parses the selector argument (the last DOM_SEL_CACHE are kept); -1 with a
// SyntaxError (or out of memory)
static int sel_begin(js_vm* vm, dom_node* scope, uint32_t argc, const jsv* argv, selq* q) {
    dom_page_js* pj = PJ(vm);
    *q = (selq) {0};
    jsv s;
    if (arg_string(vm, argc, argv, 0, &s) < 0) return -1;
    uint32_t n;
    const char* p = wtf8(pj, s, &n);
    if (p == NULL) return oom(vm);
    for (uint32_t i = 0; i < DOM_SEL_CACHE && !q->list; i++)
        if (pj->sel[i].list && bytes_eq(pj->sel[i].text, pj->sel[i].len, p, n)) q->list = pj->sel[i].list;
    if (q->list == NULL) {
        q->own = n > 256;
        if (!q->own && pj->sel_parses++ == 64) {  // the arena holds what was parsed since it was emptied
            arena_free(&pj->sel_mem);
            for (uint32_t i = 0; i < DOM_SEL_CACHE; i++) pj->sel[i].list = NULL;
            pj->sel_parses = 1;
        }
        arena* mem = q->own ? &q->mem : &pj->sel_mem;
        css_tokens ts;
        if (!css_tokenize(mem, (const uint8_t*) p, n, &ts, &pj->lex)) {
            arena_free(&q->mem);
            return oom(vm);
        }
        pj->work += n;
        css_selector_parse_ctx c = {0};
        q->list = ts.n > 1 ? css_parse_selector_list(mem, &ts, 0, ts.n - 1, &c) : NULL;
        if (q->list == NULL) {
            arena_free(&q->mem);
            return dom_exception(vm, "SyntaxError", "The selector is not valid.");
        }
        if (!q->own) {
            char* text = (char*) arena_alloc(mem, n + 1);
            if (text == NULL) return oom(vm);
            for (uint32_t i = 0; i < n; i++) text[i] = p[i];
            dom_sel_entry* e = &pj->sel[pj->sel_next++ % DOM_SEL_CACHE];
            *e = (dom_sel_entry) {text, n, q->list};
        }
    }
    index_siblings(pj, tree_root(scope));
    q->budget = q->start = CSS_MATCH_BUDGET(pj->doc->node_count);
    q->ctx.quirks = pj->doc->quirks == DOM_QUIRKS;
    q->ctx.scope = scope->type == DOM_ELEMENT ? scope : NULL;
    q->ctx.budget = &q->budget;
    return 0;
}

static void sel_end(dom_page_js* pj, selq* q) {
    pj->work += q->start - q->budget;
    if (q->own) arena_free(&q->mem);
}

static bool sel_match(selq* q, const dom_node* el) {
    for (uint32_t i = 0; i < q->list->n; i++) {
        const css_selector* s = &q->list->s[i];
        if (s->pseudo == 0 && css_match_selector(s, el, &q->ctx)) return true;
    }
    return false;
}

// ---- events ----

// the listener list's holder of a target (window or a node), NULL if none
static js_host* listeners_of(dom_page_js* pj, jsv target) {
    if (jsv_is_obj(target) && OBJ(target) == pj->vm->global) return pj->window;
    if (node_of(target)) return (js_host*) OBJ(target);
    return NULL;
}

// A target's listeners: an array of records [type, callback, capture, once,
// removed] (arrays the bindings made, never seen by scripts: read directly).
// A removed record is marked (a dispatch may hold the list) and the list is
// compacted once half of it is removed (js_host.pad counts them). A target
// holds at most DOM_MAX_LISTENERS: adding one is a scan of the list.
#define DOM_MAX_LISTENERS 16384

static jsv* rec_of(jsv list, uint32_t i) {
    return OBJ(OBJ(list)->elems[i])->elems;
}

static int flatten_capture(js_vm* vm, jsv options, bool* capture, bool* once) {
    *capture = false;
    *once = false;
    if (!jsv_is_obj(options)) {
        *capture = js_to_bool(options);
        return 0;
    }
    jsv v;
    if (js_get(vm, options, lib_atom(vm, "capture"), options, &v) < 0) return -1;
    *capture = js_to_bool(v);
    if (js_get(vm, options, lib_atom(vm, "once"), options, &v) < 0) return -1;
    *once = js_to_bool(v);
    return 0;
}

// the index of the live record matching (type, callback, capture), or -1
static int find_listener(dom_page_js* pj, jsv list, jsv type, jsv cb, bool capture) {
    js_object* l = OBJ(list);
    pj->work += l->elen;
    for (uint32_t i = 0; i < l->elen; i++) {
        jsv* r = rec_of(list, i);
        if (r[1] == cb && r[4] == JSV_FALSE && (r[2] == JSV_TRUE) == capture && js_str_eq(r[0], type)) return (int) i;
    }
    return -1;
}

static int add_listener(js_vm* vm, jsv this_val, uint32_t argc, const jsv* argv) {
    dom_page_js* pj = PJ(vm);
    js_host* h = listeners_of(pj, this_val == JSV_UNDEF ? mk_obj(vm->global) : this_val);
    if (h == NULL) return illegal(vm);
    jsv type, cb = arg(argc, argv, 1);
    if (arg_string(vm, argc, argv, 0, &type) < 0) return -1;
    bool capture, once;
    if (flatten_capture(vm, arg(argc, argv, 2), &capture, &once) < 0) return -1;
    if (!jsv_is_obj(cb)) return 0;
    if (h->extra == JSV_UNDEF) {
        if ((h->extra = js_array_new(vm, 0)) == JSV_UNDEF) return oom(vm);
        h->pad = 0;
    }
    if (find_listener(pj, h->extra, type, cb, capture) >= 0 || OBJ(h->extra)->elen - h->pad >= DOM_MAX_LISTENERS)
        return 0;
    jsv rec[5] = {type, cb, jsv_bool(capture), jsv_bool(once), JSV_FALSE};
    jsv r = lib_array_from_list(vm, rec, 5);
    if (r == JSV_UNDEF || !js_array_push(vm, OBJ(h->extra), r)) return oom(vm);
    return 0;
}

// removes record i
static int drop_listener(js_vm* vm, js_host* h, uint32_t i) {
    rec_of(h->extra, i)[4] = JSV_TRUE;
    js_object* l = OBJ(h->extra);
    if (++h->pad * 2 <= l->elen) return 0;
    jsv fresh = js_array_new(vm, 0);
    if (fresh == JSV_UNDEF) return oom(vm);
    l = OBJ(h->extra);
    for (uint32_t k = 0; k < l->elen; k++)
        if (rec_of(h->extra, k)[4] == JSV_FALSE && !js_array_push(vm, OBJ(fresh), l->elems[k])) return oom(vm);
    h->extra = fresh;
    h->pad = 0;
    return 0;
}

static int remove_listener(js_vm* vm, jsv this_val, uint32_t argc, const jsv* argv) {
    dom_page_js* pj = PJ(vm);
    js_host* h = listeners_of(pj, this_val == JSV_UNDEF ? mk_obj(vm->global) : this_val);
    if (h == NULL) return illegal(vm);
    jsv type, cb = arg(argc, argv, 1);
    if (arg_string(vm, argc, argv, 0, &type) < 0) return -1;
    bool capture, once;
    if (flatten_capture(vm, arg(argc, argv, 2), &capture, &once) < 0) return -1;
    if (h->extra == JSV_UNDEF || !jsv_is_obj(cb)) return 0;
    int i = find_listener(pj, h->extra, type, cb, capture);
    return i >= 0 ? drop_listener(vm, h, (uint32_t) i) : 0;
}

static js_host* event_of(jsv v) {
    if (!jsv_is_obj(v) || OBJ(v)->h.cls != JS_CLASS_HOST || ((js_host*) OBJ(v))->kind != HK_EVENT) return NULL;
    return (js_host*) OBJ(v);
}

static jsv new_event(js_vm* vm, jsv type, uint32_t flags, js_object* proto) {
    js_host* e = (js_host*) js_obj_new(vm, proto, JS_CLASS_HOST, sizeof(js_host));
    if (e == NULL) return JSV_UNDEF;
    e->kind = HK_EVENT;
    e->pad = flags;
    jsv fields[3] = {type, JSV_NULL, JSV_NULL};
    e->extra = lib_array_from_list(vm, fields, 3);
    return e->extra == JSV_UNDEF ? JSV_UNDEF : mk_obj(e);
}

// Runs the listeners of target for ev's phase (capture: the capture ones,
// else the others; both at target). -1 only for an uncatchable stop.
static int invoke(js_vm* vm, jsv ev, js_host* e, jsv target, int phase, bool capture) {
    dom_page_js* pj = PJ(vm);
    js_host* h = listeners_of(pj, target);
    if (h == NULL || h->extra == JSV_UNDEF) return 0;
    jsv snapshot = h->extra;  // compaction replaces the list; added ones are past n
    uint32_t n = OBJ(snapshot)->elen;
    jsv type = OBJ(e->extra)->elems[0];
    e->pad = (e->pad & 0xFF) | ((uint32_t) phase << EV_PHASE_SHIFT);
    OBJ(e->extra)->elems[2] = target;
    for (uint32_t i = 0; i < n; i++) {
        jsv* rec = rec_of(snapshot, i);
        jsv cb = rec[1];
        bool cap = rec[2] == JSV_TRUE;
        if (rec[4] == JSV_TRUE || !js_str_eq(rec[0], type)) continue;
        if (phase == 1 && !cap) continue;
        if (phase == 3 && cap) continue;
        if (phase == 2 && cap != capture) continue;
        if (rec[3] == JSV_TRUE) {
            int k = find_listener(pj, h->extra, rec[0], cb, cap);
            if (k >= 0 && drop_listener(vm, h, (uint32_t) k) < 0) return -1;
        }
        jsv f = cb, self = target, r;
        if (!js_is_callable(cb)) {
            self = cb;
            if (js_get(vm, cb, lib_atom(vm, "handleEvent"), cb, &f) < 0) {
                if (vm->interrupted) return -1;
                dom_report(pj, dom_take_exc(vm));
                continue;
            }
        }
        if (!js_is_callable(f) || js_call(vm, f, self, 1, &ev, &r) < 0) {
            if (vm->interrupted) return -1;
            if (vm->has_exc) {
                dom_report(pj, dom_take_exc(vm));
            } else {
                lib_type_error(vm, "The listener is not callable.");
                dom_report(pj, dom_take_exc(vm));
            }
        }
        if (vm->nframes == 0 && js_run_jobs(vm) < 0) return -1;  // a microtask checkpoint
        if (e->pad & EV_STOP_NOW) break;
    }
    return 0;
}

// dispatches ev at target (a node or window); false when canceled
static int dispatch(js_vm* vm, jsv ev, jsv target, bool* not_canceled) {
    dom_page_js* pj = PJ(vm);
    js_host* e = event_of(ev);
    if (e->pad & EV_DISPATCH) return dom_exception(vm, "InvalidStateError", "The event is already being dispatched.");
    e->pad = (e->pad | EV_DISPATCH) & ~(uint32_t) (EV_STOP | EV_STOP_NOW);
    if (lib_set_index(vm, e->extra, 1, target) < 0) return -1;
    // the path on pj->stack (wrappers are rooted): the target, then its
    // ancestors that have a wrapper (one without has no listeners), then
    // window if the target is in the document
    uint32_t mark = smark(pj);
    dom_node* n = node_of(target);
    spush(pj, (const void*) (uintptr_t) target);
    if (n) {
        for (dom_node* a = n->parent; a; a = a->parent) {
            pj->work++;
            if (a->js) spush(pj, (const void*) (uintptr_t) a->js);
        }
        if (tree_root(n) == pj->doc->root) spush(pj, (const void*) (uintptr_t) mk_obj(vm->global));
    }
    if (pj->stack.failed) {
        spop(pj, mark);
        return oom(vm);
    }
    uint32_t len = smark(pj) - mark;
#define PATH(i) ((jsv) (uintptr_t) sat(pj, mark + (i)))
    int r = 0;
    for (uint32_t i = len - 1; i > 0 && r == 0 && !(e->pad & EV_STOP); i--) r = invoke(vm, ev, e, PATH(i), 1, true);
    if (r == 0 && !(e->pad & EV_STOP)) r = invoke(vm, ev, e, PATH(0), 2, true);
    if (r == 0 && !(e->pad & EV_STOP)) r = invoke(vm, ev, e, PATH(0), 2, false);
    if (e->pad & EV_BUBBLES)
        for (uint32_t i = 1; i < len && r == 0 && !(e->pad & EV_STOP); i++) r = invoke(vm, ev, e, PATH(i), 3, false);
#undef PATH
    spop(pj, mark);
    e->pad &= ~(uint32_t) (EV_DISPATCH | EV_STOP | EV_STOP_NOW | (3u << EV_PHASE_SHIFT));
    if (r == 0 && lib_set_index(vm, e->extra, 2, JSV_NULL) < 0) r = -1;
    *not_canceled = !(e->pad & EV_CANCELED);
    return r;
}

void dom_fire(dom_page_js* pj, const char* type, bool at_document) {
    js_vm* vm = pj->vm;
    if (vm->interrupted) return;
    jsv t = js_str_from_ascii(vm, type);
    jsv ev = t == JSV_UNDEF ? JSV_UNDEF : new_event(vm, t, at_document ? EV_BUBBLES | EV_TRUSTED : EV_TRUSTED,
                                                    pj->proto[DP_EVENT]);
    jsv target = at_document ? wrap(pj, pj->doc->root) : mk_obj(vm->global);
    bool nc;
    if (ev == JSV_UNDEF || target == JSV_UNDEF || dispatch(vm, ev, target, &nc) < 0) {
        if (vm->has_exc) dom_report(pj, dom_take_exc(vm));
    }
}

// ---- nodes-or-strings ----

// "converting nodes into a node": argv's nodes and strings (as Text) as one
// node; NULL with an exception
static dom_node* nodes_to_node(js_vm* vm, uint32_t argc, const jsv* argv) {
    dom_page_js* pj = PJ(vm);
    dom_node* frag = NULL;
    if (argc != 1) {
        frag = dom_new_node(pj->doc, DOM_FRAGMENT);
        if (frag == NULL) {
            oom(vm);
            return NULL;
        }
    }
    for (uint32_t i = 0; i < argc; i++) {
        dom_node* n = node_of(argv[i]);
        if (n == NULL) {
            jsv s;
            if (js_to_string(vm, argv[i], &s) < 0) return NULL;
            uint32_t len;
            const char* p = wtf8(pj, s, &len);
            if (p == NULL || (n = new_text(pj->doc, p, len)) == NULL) {
                oom(vm);
                return NULL;
            }
        }
        if (frag == NULL) return n;
        if (n->type == DOM_DOCUMENT || (n->type == DOM_FRAGMENT && n == frag)) {
            dom_exception(vm, "HierarchyRequestError", "The node can't be inserted here.");
            return NULL;
        }
        if (n->type == DOM_FRAGMENT) {
            while (n->first) dom_insert_before(frag, n->first, NULL);
        } else {
            dom_insert_before(frag, n, NULL);
        }
        pj->mutations++;
    }
    return frag;
}

static bool in_args(const dom_node* n, uint32_t argc, const jsv* argv) {
    for (uint32_t i = 0; i < argc; i++)
        if (node_of(argv[i]) == n) return true;
    return false;
}

// ---- Document helpers ----

static dom_node* document_element(dom_page_js* pj) {
    for (dom_node* c = pj->doc->root->first; c; c = c->next)
        if (c->type == DOM_ELEMENT) return c;
    return NULL;
}

static dom_node* child_html(dom_node* parent, uint16_t tag, uint16_t tag2) {
    if (parent == NULL) return NULL;
    for (dom_node* c = parent->first; c; c = c->next)
        if (is_html(c, tag) || (tag2 && is_html(c, tag2))) return c;
    return NULL;
}

static dom_node* title_element(dom_page_js* pj) {
    dom_node* root = document_element(pj);
    for (dom_node* d = root; d; d = next_in(d, root))
        if (is_html(d, TAG_TITLE)) return d;
    return NULL;
}

static bool is_ascii_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

static dom_node* create_element(dom_page_js* pj, uint8_t ns, const char* name, uint32_t n) {
    dom_document* d = pj->doc;
    dom_node* el = dom_new_node(d, DOM_ELEMENT);
    if (el == NULL || (el->name = dom_strdup(d, name, n)) == NULL) return NULL;
    el->name_len = n;
    el->ns = ns;
    char low[32];
    if (n < sizeof low) {
        for (uint32_t i = 0; i < n; i++) low[i] = lower(name[i]);
        el->tag = html_tag_lookup(low, n);
    } else {
        el->tag = TAG_UNKNOWN;
    }
    if (ns == DOM_NS_HTML && el->tag == TAG_TEMPLATE && (el->content = dom_new_node(d, DOM_FRAGMENT)) == NULL)
        return NULL;
    return el;
}

static int collect(js_vm* vm, dom_node* top, int kind, const char* s, uint32_t n, jsv* out);

static int ns_uri(js_vm* vm, uint8_t ns, jsv* out) {
    static const char html[] = "http://www.w3.org/1999/xhtml";
    static const char svg[] = "http://www.w3.org/2000/svg";
    static const char mathml[] = "http://www.w3.org/1998/Math/MathML";
    const char* u = ns == DOM_NS_SVG ? svg : ns == DOM_NS_MATHML ? mathml : html;
    *out = js_str_from_ascii(vm, u);
    return *out == JSV_UNDEF ? oom(vm) : 0;
}

// ---- the natives ----

#define NODE_THIS(var)                      \
    dom_node* var = node_of(this_val);      \
    if (var == NULL) return illegal(vm)
#define ELEMENT_THIS(var)                                    \
    dom_node* var = node_of(this_val);                       \
    if (var == NULL || var->type != DOM_ELEMENT) return illegal(vm)

static int node_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    dom_page_js* pj = PJ(vm);
    switch (f->id) {
    case H_NODE_TYPE: {
        NODE_THIS(n);
        static const uint8_t types[] = {9, 10, 1, 3, 8, 7, 11};
        *out = jsv_from_num(types[n->type]);
        return 0;
    }
    case H_NODE_NAME: {
        NODE_THIS(n);
        const char* s = NULL;
        switch (n->type) {
        case DOM_DOCUMENT: s = "#document"; break;
        case DOM_TEXT: s = "#text"; break;
        case DOM_COMMENT: s = "#comment"; break;
        case DOM_FRAGMENT: s = "#document-fragment"; break;
        case DOM_ELEMENT: *out = qualified_name(vm, n, true); return *out == JSV_UNDEF ? oom(vm) : 0;
        default: *out = mk_str_utf8(vm, n->name, n->name_len); return *out == JSV_UNDEF ? oom(vm) : 0;
        }
        *out = js_str_from_ascii(vm, s);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    case H_NAV: {
        NODE_THIS(n);
        dom_node* r = NULL;
        switch (f->magic) {
        case 0: r = n->parent; break;
        case 1: r = n->parent && n->parent->type == DOM_ELEMENT ? n->parent : NULL; break;
        case 2: r = n->first; break;
        case 3: r = n->last; break;
        case 4: r = n->prev; break;
        default: r = n->next; break;
        }
        return ret_node(vm, r, out);
    }
    case H_CHILD_NODES:
    case H_CHILDREN: {
        NODE_THIS(n);
        if (f->id == H_CHILDREN && !can_have_children(n)) return illegal(vm);
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) return oom(vm);
        for (dom_node* c = n->first; c; c = c->next) {
            if (f->id == H_CHILDREN && c->type != DOM_ELEMENT) continue;
            jsv w = wrap(pj, c);
            if (w == JSV_UNDEF || !js_array_push(vm, OBJ(a), w)) return oom(vm);
        }
        *out = a;
        return 0;
    }
    case H_OWNER_DOC: {
        NODE_THIS(n);
        return ret_node(vm, n->type == DOM_DOCUMENT ? NULL : pj->doc->root, out);
    }
    case H_IS_CONNECTED: {
        NODE_THIS(n);
        *out = jsv_bool(dom_connected(pj, n));
        return 0;
    }
    case H_TEXT_GET: {
        NODE_THIS(n);
        if (n->type == DOM_ELEMENT || n->type == DOM_FRAGMENT) return text_content(vm, n, out);
        if (is_char_data(n)) {
            *out = mk_str_utf8(vm, n->data, n->data_len);
            return *out == JSV_UNDEF ? oom(vm) : 0;
        }
        *out = JSV_NULL;
        return 0;
    }
    case H_VALUE_GET: {
        NODE_THIS(n);
        if (is_char_data(n)) {
            *out = mk_str_utf8(vm, n->data, n->data_len);
            return *out == JSV_UNDEF ? oom(vm) : 0;
        }
        *out = JSV_NULL;
        return 0;
    }
    case H_TEXT_SET:
    case H_VALUE_SET: {
        NODE_THIS(n);
        jsv v = arg(argc, argv, 0);
        if (f->id == H_TEXT_SET && (n->type == DOM_ELEMENT || n->type == DOM_FRAGMENT)) {
            if (replace_all_text(vm, n, v) < 0) return -1;
        } else if (is_char_data(n)) {
            jsv s = JS_A(vm, JS_ATOM_EMPTY);
            if (v != JSV_NULL && js_to_string(vm, v, &s) < 0) return -1;
            uint32_t len;
            const char* p = wtf8(pj, s, &len);
            if (p == NULL || !set_data(pj->doc, n, p, len)) return oom(vm);
        }
        *out = JSV_UNDEF;
        return 0;
    }
    case H_APPEND_CHILD:
    case H_INSERT_BEFORE: {
        NODE_THIS(parent);
        dom_node* node = node_of(arg(argc, argv, 0));
        if (node == NULL) return lib_type_error(vm, "parameter 1 is not of type 'Node'.");
        dom_node* child = NULL;
        if (f->id == H_INSERT_BEFORE) {
            jsv c = arg(argc, argv, 1);
            if (c != JSV_NULL && (child = node_of(c)) == NULL)
                return lib_type_error(vm, "parameter 2 is not of type 'Node'.");
        }
        if (pre_insert(vm, parent, node, child) < 0) return -1;
        *out = arg(argc, argv, 0);
        return 0;
    }
    case H_REMOVE_CHILD: {
        NODE_THIS(parent);
        dom_node* child = node_of(arg(argc, argv, 0));
        if (child == NULL) return lib_type_error(vm, "parameter 1 is not of type 'Node'.");
        if (child->parent != parent)
            return dom_exception(vm, "NotFoundError", "The node to be removed is not a child of this node.");
        remove_node(pj, child);
        *out = arg(argc, argv, 0);
        return 0;
    }
    case H_REPLACE_CHILD: {
        NODE_THIS(parent);
        dom_node* node = node_of(arg(argc, argv, 0));
        dom_node* child = node_of(arg(argc, argv, 1));
        if (node == NULL || child == NULL) return lib_type_error(vm, "parameter is not of type 'Node'.");
        const char* e = insert_check(pj, parent, node, child, true);
        if (e) return dom_exception(vm, e, "The node can't be inserted here.");
        dom_node* ref = child->next == node ? node->next : child->next;
        if (child != node) {
            dom_remove(child);
            pj->mutations++;
            insert(pj, parent, node, ref);
        }
        *out = arg(argc, argv, 1);
        return vm->interrupted ? -1 : 0;
    }
    case H_CLONE: {
        NODE_THIS(n);
        if (n->type == DOM_DOCUMENT) return dom_exception(vm, "NotSupportedError", "Documents can't be cloned.");
        dom_node* c = clone_node(pj, n, js_to_bool(arg(argc, argv, 0)));
        if (c == NULL) return oom(vm);
        return ret_node(vm, c, out);
    }
    case H_CONTAINS: {
        NODE_THIS(n);
        dom_node* o = node_of(arg(argc, argv, 0));
        bool r = false;
        for (dom_node* a = o; a && !r; a = a->parent, pj->work++) r = a == n;
        *out = jsv_bool(r);
        return 0;
    }
    case H_HAS_CHILDREN: {
        NODE_THIS(n);
        *out = jsv_bool(n->first != NULL);
        return 0;
    }
    case H_GET_ROOT_NODE: {
        NODE_THIS(n);
        return ret_node(vm, tree_root(n), out);
    }
    case H_IS_SAME_NODE: {
        NODE_THIS(n);
        *out = jsv_bool(node_of(arg(argc, argv, 0)) == n);
        return 0;
    }
    case H_COMPARE_POSITION: {
        NODE_THIS(n);
        dom_node* o = node_of(arg(argc, argv, 0));
        if (o == NULL) return lib_type_error(vm, "parameter 1 is not of type 'Node'.");
        uint32_t r = 0;
        if (o != n) {
            if (tree_root(o) != tree_root(n)) {
                r = 1 | 32 | ((uintptr_t) o < (uintptr_t) n ? 2 : 4);
            } else {
                bool o_anc = false, n_anc = false;
                for (dom_node* a = n->parent; a && !o_anc; a = a->parent) o_anc = a == o;
                for (dom_node* a = o->parent; a && !n_anc; a = a->parent) n_anc = a == n;
                if (o_anc) {
                    r = 8 | 2;
                } else if (n_anc) {
                    r = 16 | 4;
                } else {
                    // which comes first in tree order
                    dom_node* top = tree_root(n);
                    r = 4;
                    for (dom_node* d = top; d; d = next_in(d, top)) {
                        pj->work++;
                        if (d == o) {
                            r = 2;
                            break;
                        }
                        if (d == n) break;
                    }
                }
            }
        }
        *out = jsv_from_num(r);
        return 0;
    }
    case H_NORMALIZE: {
        NODE_THIS(n);
        for (dom_node* d = n->first; d;) {
            pj->work++;
            if (d->type == DOM_TEXT) {
                while (d->next && d->next->type == DOM_TEXT) {
                    dom_node* x = d->next;
                    if (!dom_append_data(pj->doc, d, x->data, x->data_len)) return oom(vm);
                    remove_node(pj, x);
                }
                if (d->data_len == 0) {
                    dom_node* x = d;
                    d = skip_children(d, n);
                    remove_node(pj, x);
                    continue;
                }
            }
            d = next_in(d, n);
        }
        *out = JSV_UNDEF;
        return 0;
    }
    }
    return lib_type_error(vm, "unknown host function");
}

static int collect(js_vm* vm, dom_node* top, int kind, const char* s, uint32_t n, jsv* out) {
    dom_page_js* pj = PJ(vm);
    jsv a = js_array_new(vm, 0);
    if (a == JSV_UNDEF) return oom(vm);
    // class names: split once
    hbuf* classes = &pj->out;  // (start, length) pairs
    classes->len = 0;
    classes->failed = false;
    if (kind == 1) {
        for (uint32_t i = 0; i < n;) {
            while (i < n && is_ascii_ws(s[i])) i++;
            uint32_t b = i;
            while (i < n && !is_ascii_ws(s[i])) i++;
            if (i > b) {
                hbuf_put_u32(classes, b);
                hbuf_put_u32(classes, i - b);
            }
        }
        if (classes->failed) return oom(vm);
        if (classes->len == 0) {
            *out = a;
            return 0;
        }
    }
    bool quirks = pj->doc->quirks == DOM_QUIRKS;
    bool all = kind == 0 && n == 1 && s[0] == '*';
    char low[64];
    bool lowered = kind == 0 && n < sizeof low;
    if (lowered)
        for (uint32_t i = 0; i < n; i++) low[i] = lower(s[i]);
    int r = 0;
    for (dom_node* d = top->first; d && r == 0; d = next_in(d, top)) {
        pj->work++;
        if (d->type != DOM_ELEMENT) continue;
        bool m;
        if (kind == 0) {
            m = all || (d->ns == DOM_NS_HTML && lowered ? bytes_eq(d->name, d->name_len, low, n)
                                                         : bytes_eq(d->name, d->name_len, s, n));
        } else if (kind == 1) {
            m = true;
            for (uint32_t k = 0; k < HBUF_U32_LEN(classes) && m; k += 2)
                m = css_has_class(d, s + HBUF_U32(classes)[k], HBUF_U32(classes)[k + 1], quirks);
        } else {
            const dom_attr* id = dom_get_attr(d, "id");
            m = id && bytes_eq(id->value, id->value_len, s, n);
        }
        if (!m) continue;
        jsv w = wrap(pj, d);
        if (w == JSV_UNDEF) r = oom(vm);
        if (kind == 2) {
            *out = w;
            return r;
        }
        if (r == 0 && !js_array_push(vm, OBJ(a), w)) r = oom(vm);
    }
    *out = kind == 2 ? JSV_NULL : a;
    return r;
}

static int parent_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    dom_page_js* pj = PJ(vm);
    NODE_THIS(n);
    switch (f->id) {
    case H_EL_NAV: {
        dom_node* r = NULL;
        switch (f->magic) {
        case 0: r = n->first; break;
        case 1: r = n->last; break;
        case 2: r = n->prev; break;
        default: r = n->next; break;
        }
        while (r && r->type != DOM_ELEMENT) r = f->magic == 0 || f->magic == 3 ? r->next : r->prev;
        return ret_node(vm, r, out);
    }
    case H_CHILD_COUNT: {
        uint32_t c = 0;
        for (dom_node* x = n->first; x; x = x->next) c += x->type == DOM_ELEMENT;
        *out = jsv_from_num(c);
        return 0;
    }
    case H_APPEND:
    case H_PREPEND:
    case H_REPLACE_CHILDREN: {
        dom_node* node = nodes_to_node(vm, argc, argv);
        if (node == NULL) return -1;
        *out = JSV_UNDEF;
        if (f->id == H_REPLACE_CHILDREN) {
            const char* e = insert_check(pj, n, node, NULL, false);
            if (e) return dom_exception(vm, e, "The node can't be inserted here.");
            remove_children(pj, n);
            insert(pj, n, node, NULL);
            return vm->interrupted ? -1 : 0;
        }
        return pre_insert(vm, n, node, f->id == H_PREPEND ? n->first : NULL);
    }
    case H_QS:
    case H_QSA: {
        selq q;
        if (sel_begin(vm, n, argc, argv, &q) < 0) return -1;
        jsv a = JSV_NULL;
        int r = 0;
        if (f->id == H_QSA && (a = js_array_new(vm, 0)) == JSV_UNDEF) r = oom(vm);
        for (dom_node* d = n->first; d && r == 0; d = next_in(d, n)) {
            if (d->type != DOM_ELEMENT || !sel_match(&q, d)) continue;
            jsv w = wrap(pj, d);
            if (w == JSV_UNDEF) {
                r = oom(vm);
            } else if (f->id == H_QS) {
                a = w;
                break;
            } else if (!js_array_push(vm, OBJ(a), w)) {
                r = oom(vm);
            }
        }
        sel_end(pj, &q);
        *out = a;
        return r;
    }
    case H_BY_TAG:
    case H_BY_CLASS:
    case H_BY_ID: {
        jsv s;
        if (arg_string(vm, argc, argv, 0, &s) < 0) return -1;
        uint32_t len;
        const char* p = wtf8(pj, s, &len);
        if (p == NULL) return oom(vm);
        return collect(vm, n, f->id == H_BY_TAG ? 0 : f->id == H_BY_CLASS ? 1 : 2, p, len, out);
    }
    case H_REMOVE:
        *out = JSV_UNDEF;
        remove_node(pj, n);
        return 0;
    case H_BEFORE:
    case H_AFTER:
    case H_REPLACE_WITH: {
        *out = JSV_UNDEF;
        dom_node* parent = n->parent;
        if (parent == NULL) return 0;
        dom_node* prev = n->prev;
        while (prev && in_args(prev, argc, argv)) prev = prev->prev;
        dom_node* next = n->next;
        while (next && in_args(next, argc, argv)) next = next->next;
        dom_node* node = nodes_to_node(vm, argc, argv);
        if (node == NULL) return -1;
        if (f->id == H_BEFORE) return pre_insert(vm, parent, node, prev ? prev->next : parent->first);
        if (f->id == H_AFTER) return pre_insert(vm, parent, node, next);
        if (n->parent == parent) {
            const char* e = insert_check(pj, parent, node, n, true);
            if (e) return dom_exception(vm, e, "The node can't be inserted here.");
            dom_remove(n);
            pj->mutations++;
            insert(pj, parent, node, next);
            return vm->interrupted ? -1 : 0;
        }
        return pre_insert(vm, parent, node, next);
    }
    }
    return lib_type_error(vm, "unknown host function");
}

// insertAdjacent*'s position: 0 beforebegin 1 afterbegin 2 beforeend 3 afterend, -1 a SyntaxError
static int adjacent_position(js_vm* vm, uint32_t argc, const jsv* argv) {
    jsv s;
    if (arg_string(vm, argc, argv, 0, &s) < 0) return -1;
    char b[16];
    uint32_t n = js_str_to_utf8(s, b, sizeof b - 1);
    for (uint32_t i = 0; i < n; i++) b[i] = lower(b[i]);
    static const char names[] = "beforebegin\0afterbegin\0beforeend\0afterend\0";
    const char* m = names;
    for (int i = 0; i < 4; i++) {
        uint32_t l = cstr_len(m);
        if (n == str_len(s) && bytes_eq(b, n, m, l)) return i;
        m += l + 1;
    }
    dom_exception(vm, "SyntaxError", "The value provided is not one of 'beforeBegin', 'afterBegin', 'beforeEnd', or 'afterEnd'.");
    return -1;
}

// "insert adjacent": node at position relative to el; *done false when
// there is no parent for before/after
static int insert_adjacent(js_vm* vm, dom_node* el, int pos, dom_node* node) {
    switch (pos) {
    case 0: return el->parent ? pre_insert(vm, el->parent, node, el) : 0;
    case 1: return pre_insert(vm, el, node, el->first);
    case 2: return pre_insert(vm, el, node, NULL);
    default: return el->parent ? pre_insert(vm, el->parent, node, el->next) : 0;
    }
}

static int element_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    dom_page_js* pj = PJ(vm);
    ELEMENT_THIS(el);
    switch (f->id) {
    case H_TAG_NAME:
    case H_LOCAL_NAME:
        *out = qualified_name(vm, el, f->id == H_TAG_NAME);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    case H_NS_URI:
        return ns_uri(vm, el->ns, out);
    case H_ATTR_REFLECT_GET: {
        const dom_attr* a = dom_get_attr(el, f->magic ? "class" : "id");
        *out = a ? mk_str_utf8(vm, a->value, a->value_len) : JS_A(vm, JS_ATOM_EMPTY);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    case H_ATTR_REFLECT_SET: {
        jsv s;
        if (arg_string(vm, argc, argv, 0, &s) < 0) return -1;
        uint32_t n;
        const char* p = wtf8(pj, s, &n);
        const char* name = f->magic ? "class" : "id";
        if (p == NULL || !attr_set(pj, el, name, cstr_len(name), p, n)) return oom(vm);
        pj->mutations++;
        *out = JSV_UNDEF;
        return 0;
    }
    case H_GET_ATTR:
    case H_HAS_ATTR: {
        uint32_t n;
        const char* q = name_arg(vm, el, argc, argv, &n);
        if (q == NULL) return -1;
        int i = attr_find(pj, el, q, n);
        if (f->id == H_HAS_ATTR) {
            *out = jsv_bool(i >= 0);
            return 0;
        }
        *out = i < 0 ? JSV_NULL : mk_str_utf8(vm, el->attrs[i].value, el->attrs[i].value_len);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    case H_SET_ATTR: {
        jsv v;
        if (arg_string(vm, argc, argv, 1, &v) < 0) return -1;
        uint32_t n;
        const char* q = name_arg(vm, el, argc, argv, &n);
        if (q == NULL) return -1;
        if (!valid_name(q, n, false))
            return dom_exception(vm, "InvalidCharacterError", "The attribute name is not valid.");
        char qb[256];
        if (n >= sizeof qb) return dom_exception(vm, "InvalidCharacterError", "The attribute name is too long.");
        for (uint32_t i = 0; i < n; i++) qb[i] = q[i];
        uint32_t vn;
        const char* vp = wtf8(pj, v, &vn);
        if (vp == NULL || !attr_set(pj, el, qb, n, vp, vn)) return oom(vm);
        pj->mutations++;
        *out = JSV_UNDEF;
        return 0;
    }
    case H_REMOVE_ATTR: {
        uint32_t n;
        const char* q = name_arg(vm, el, argc, argv, &n);
        if (q == NULL) return -1;
        int i = attr_find(pj, el, q, n);
        if (i >= 0) attr_remove(el, i);
        pj->mutations++;
        *out = JSV_UNDEF;
        return 0;
    }
    case H_TOGGLE_ATTR: {
        uint32_t n;
        const char* q = name_arg(vm, el, argc, argv, &n);
        if (q == NULL) return -1;
        if (!valid_name(q, n, false))
            return dom_exception(vm, "InvalidCharacterError", "The attribute name is not valid.");
        int i = attr_find(pj, el, q, n);
        bool has_force = argc > 1 && argv[1] != JSV_UNDEF;
        bool force = has_force && js_to_bool(argv[1]);
        if (i < 0) {
            if (has_force && !force) {
                *out = JSV_FALSE;
                return 0;
            }
            if (!attr_set(pj, el, q, n, "", 0)) return oom(vm);
            *out = JSV_TRUE;
        } else if (!has_force || !force) {
            attr_remove(el, i);
            *out = JSV_FALSE;
        } else {
            *out = JSV_TRUE;
        }
        pj->mutations++;
        return 0;
    }
    case H_ATTR_NAMES: {
        jsv a = js_array_new(vm, 0);
        if (a == JSV_UNDEF) return oom(vm);
        for (uint32_t i = 0; i < el->attr_count; i++) {
            jsv s = attr_qname(vm, &el->attrs[i]);
            if (s == JSV_UNDEF || !js_array_push(vm, OBJ(a), s)) return oom(vm);
        }
        *out = a;
        return 0;
    }
    case H_HAS_ATTRS:
        *out = jsv_bool(el->attr_count > 0);
        return 0;
    case H_INNER_GET:
        return serialize(vm, el, false, out);
    case H_OUTER_GET:
        return serialize(vm, el, true, out);
    case H_INNER_SET: {
        jsv s = JS_A(vm, JS_ATOM_EMPTY);
        if (arg(argc, argv, 0) != JSV_NULL && arg_string(vm, argc, argv, 0, &s) < 0) return -1;
        dom_node* frag = parse_fragment(vm, el, s);
        if (frag == NULL) return -1;
        dom_node* target = el->content ? el->content : el;
        remove_children(pj, target);
        insert(pj, target, frag, NULL);
        *out = JSV_UNDEF;
        return vm->interrupted ? -1 : 0;
    }
    case H_OUTER_SET: {
        jsv s = JS_A(vm, JS_ATOM_EMPTY);
        if (arg(argc, argv, 0) != JSV_NULL && arg_string(vm, argc, argv, 0, &s) < 0) return -1;
        *out = JSV_UNDEF;
        dom_node* parent = el->parent;
        if (parent == NULL) return 0;
        if (parent->type == DOM_DOCUMENT)
            return dom_exception(vm, "NoModificationAllowedError", "The element's parent is the document.");
        dom_node* ctx = parent->type == DOM_FRAGMENT ? html_body_context(pj) : parent;
        if (ctx == NULL) return oom(vm);
        dom_node* frag = parse_fragment(vm, ctx, s);
        if (frag == NULL) return -1;
        dom_node* next = el->next;
        dom_remove(el);
        pj->mutations++;
        insert(pj, parent, frag, next);
        return vm->interrupted ? -1 : 0;
    }
    case H_INSERT_ADJ_HTML: {
        int pos = adjacent_position(vm, argc, argv);
        if (pos < 0) return -1;
        jsv s;
        if (arg_string(vm, argc, argv, 1, &s) < 0) return -1;
        dom_node* ctx = el;
        if (pos == 0 || pos == 3) {
            ctx = el->parent;
            if (ctx == NULL || ctx->type == DOM_DOCUMENT)
                return dom_exception(vm, "NoModificationAllowedError", "The element has no parent.");
            if (ctx->type == DOM_FRAGMENT && (ctx = html_body_context(pj)) == NULL) return oom(vm);
        } else if (is_html(el, TAG_HTML) && (ctx = html_body_context(pj)) == NULL) {
            return oom(vm);
        }
        dom_node* frag = parse_fragment(vm, ctx, s);
        if (frag == NULL) return -1;
        *out = JSV_UNDEF;
        return insert_adjacent(vm, el, pos, frag);
    }
    case H_INSERT_ADJ_TEXT:
    case H_INSERT_ADJ_EL: {
        int pos = adjacent_position(vm, argc, argv);
        if (pos < 0) return -1;
        dom_node* node;
        if (f->id == H_INSERT_ADJ_EL) {
            node = node_of(arg(argc, argv, 1));
            if (node == NULL || node->type != DOM_ELEMENT)
                return lib_type_error(vm, "parameter 2 is not of type 'Element'.");
        } else {
            jsv s;
            if (arg_string(vm, argc, argv, 1, &s) < 0) return -1;
            uint32_t len;
            const char* p = wtf8(pj, s, &len);
            if (p == NULL || (node = new_text(pj->doc, p, len)) == NULL) return oom(vm);
        }
        *out = f->id == H_INSERT_ADJ_EL ? JSV_NULL : JSV_UNDEF;
        if ((pos == 0 || pos == 3) && el->parent == NULL) return 0;
        if (insert_adjacent(vm, el, pos, node) < 0) return -1;
        if (f->id == H_INSERT_ADJ_EL) *out = arg(argc, argv, 1);
        return 0;
    }
    case H_MATCHES:
    case H_CLOSEST: {
        selq q;
        if (sel_begin(vm, el, argc, argv, &q) < 0) return -1;
        if (f->id == H_MATCHES) {
            *out = jsv_bool(sel_match(&q, el));
            sel_end(pj, &q);
            return 0;
        }
        dom_node* r = el;
        while (r && !(r->type == DOM_ELEMENT && sel_match(&q, r))) r = r->parent;
        sel_end(pj, &q);
        return ret_node(vm, r && r->type == DOM_ELEMENT ? r : NULL, out);
    }
    case H_TEMPLATE_CONTENT:
        return ret_node(vm, el->content, out);
    }
    return lib_type_error(vm, "unknown host function");
}

static int document_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    dom_page_js* pj = PJ(vm);
    dom_node* d = node_of(this_val);
    if (d == NULL || d->type != DOM_DOCUMENT) return illegal(vm);
    switch (f->id) {
    case H_DOC_ELEMENT:
        return ret_node(vm, document_element(pj), out);
    case H_DOC_HEAD:
        return ret_node(vm, child_html(is_html(document_element(pj), TAG_HTML) ? document_element(pj) : NULL,
                                       TAG_HEAD, 0), out);
    case H_DOC_BODY:
        return ret_node(vm, child_html(is_html(document_element(pj), TAG_HTML) ? document_element(pj) : NULL,
                                       TAG_BODY, TAG_FRAMESET), out);
    case H_DOC_DOCTYPE: {
        dom_node* r = d->first;
        while (r && r->type != DOM_DOCTYPE) r = r->next;
        return ret_node(vm, r, out);
    }
    case H_DOC_TITLE_GET: {
        dom_node* t = title_element(pj);
        if (t == NULL) {
            *out = JS_A(vm, JS_ATOM_EMPTY);
            return 0;
        }
        // child text, ASCII whitespace stripped and collapsed
        hbuf* b = &pj->out;
        b->len = 0;
        b->failed = false;
        bool space = false;
        for (dom_node* c = t->first; c; c = c->next) {
            if (c->type != DOM_TEXT) continue;
            pj->work += c->data_len >> 3;
            for (uint32_t i = 0; i < c->data_len; i++) {
                if (is_ascii_ws(c->data[i])) {
                    space = b->len > 0;
                    continue;
                }
                if (space) hbuf_putc(b, ' ');
                space = false;
                hbuf_putc(b, (uint8_t) c->data[i]);
            }
        }
        *out = b->failed ? JSV_UNDEF : mk_str_utf8(vm, (const char*) b->p, b->len);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    case H_DOC_TITLE_SET: {
        *out = JSV_UNDEF;
        jsv s;
        if (arg_string(vm, argc, argv, 0, &s) < 0) return -1;
        dom_node* t = title_element(pj);
        if (t == NULL) {
            dom_node* root = document_element(pj);
            dom_node* head = is_html(root, TAG_HTML) ? child_html(root, TAG_HEAD, 0) : NULL;
            if (head == NULL) return 0;
            if ((t = create_element(pj, DOM_NS_HTML, "title", 5)) == NULL) return oom(vm);
            insert(pj, head, t, NULL);
        }
        return replace_all_text(vm, t, s);
    }
    case H_CREATE_ELEMENT:
    case H_CREATE_ELEMENT_NS: {
        uint8_t ns = DOM_NS_HTML;
        uint32_t ni = 0;
        if (f->id == H_CREATE_ELEMENT_NS) {
            ni = 1;
            jsv u = arg(argc, argv, 0);
            char b[48];
            uint32_t n = 0;
            if (u != JSV_NULL && u != JSV_UNDEF) {
                jsv us;
                if (js_to_string(vm, u, &us) < 0) return -1;
                n = js_str_to_utf8(us, b, sizeof b - 1);
                if (n != str_len(us)) n = 0;
            }
            if (bytes_eq(b, n, "http://www.w3.org/2000/svg", 26)) {
                ns = DOM_NS_SVG;
            } else if (bytes_eq(b, n, "http://www.w3.org/1998/Math/MathML", 34)) {
                ns = DOM_NS_MATHML;
            } else if (!bytes_eq(b, n, "http://www.w3.org/1999/xhtml", 28)) {
                return dom_exception(vm, "NotSupportedError", "Only the HTML, SVG and MathML namespaces are supported.");
            }
        }
        jsv s;
        if (arg_string(vm, argc, argv, ni, &s) < 0) return -1;
        uint32_t n;
        const char* p = wtf8(pj, s, &n);
        if (p == NULL) return oom(vm);
        if (!valid_name(p, n, true))
            return dom_exception(vm, "InvalidCharacterError", "The tag name provided is not a valid name.");
        if (ns == DOM_NS_HTML && f->id == H_CREATE_ELEMENT) {
            char* w = (char*) p;
            for (uint32_t i = 0; i < n; i++) w[i] = lower(w[i]);
        }
        dom_node* el = create_element(pj, ns, p, n);
        if (el == NULL) return oom(vm);
        return ret_node(vm, el, out);
    }
    case H_CREATE_TEXT:
    case H_CREATE_COMMENT: {
        jsv s;
        if (arg_string(vm, argc, argv, 0, &s) < 0) return -1;
        uint32_t n;
        const char* p = wtf8(pj, s, &n);
        dom_node* t = p ? new_text(pj->doc, p, n) : NULL;
        if (t == NULL) return oom(vm);
        if (f->id == H_CREATE_COMMENT) t->type = DOM_COMMENT;
        return ret_node(vm, t, out);
    }
    case H_CREATE_FRAGMENT: {
        dom_node* fr = dom_new_node(pj->doc, DOM_FRAGMENT);
        if (fr == NULL) return oom(vm);
        return ret_node(vm, fr, out);
    }
    case H_READY_STATE: {
        static const char states[] = "loading\0interactive\0complete";
        const char* s = states + (pj->ready == 0 ? 0 : pj->ready == 1 ? 8 : 20);
        *out = js_str_from_ascii(vm, s);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    case H_COMPAT_MODE:
        *out = js_str_from_ascii(vm, pj->doc->quirks == DOM_QUIRKS ? "BackCompat" : "CSS1Compat");
        return *out == JSV_UNDEF ? oom(vm) : 0;
    case H_CURRENT_SCRIPT:
        return ret_node(vm, pj->current_script, out);
    case H_IMPORT_NODE:
    case H_ADOPT_NODE: {
        dom_node* n = node_of(arg(argc, argv, 0));
        if (n == NULL) return lib_type_error(vm, "parameter 1 is not of type 'Node'.");
        if (n->type == DOM_DOCUMENT)
            return dom_exception(vm, "NotSupportedError", "Documents can't be imported or adopted.");
        if (f->id == H_ADOPT_NODE) {
            remove_node(pj, n);
            *out = arg(argc, argv, 0);
            return 0;
        }
        dom_node* c = clone_node(pj, n, js_to_bool(arg(argc, argv, 1)));
        if (c == NULL) return oom(vm);
        return ret_node(vm, c, out);
    }
    }
    return lib_type_error(vm, "unknown host function");
}

static int chardata_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    dom_page_js* pj = PJ(vm);
    NODE_THIS(n);
    if (f->id == H_DT_FIELD) {
        if (n->type != DOM_DOCTYPE) return illegal(vm);
        const char* s = f->magic == 0 ? n->name : f->magic == 1 ? n->public_id : n->system_id;
        uint32_t len = f->magic == 0 ? n->name_len : f->magic == 1 ? n->public_len : n->system_len;
        *out = mk_str_utf8(vm, s, len);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    if (!is_char_data(n)) return illegal(vm);
    switch (f->id) {
    case H_DATA_GET:
        *out = mk_str_utf8(vm, n->data, n->data_len);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    case H_DATA_LENGTH: {
        jsv s = mk_str_utf8(vm, n->data, n->data_len);
        if (s == JSV_UNDEF) return oom(vm);
        *out = jsv_from_num(str_len(s));
        return 0;
    }
    case H_DATA_SET:
    case H_APPEND_DATA: {
        jsv s = JS_A(vm, JS_ATOM_EMPTY);
        if (!(f->id == H_DATA_SET && arg(argc, argv, 0) == JSV_NULL) && arg_string(vm, argc, argv, 0, &s) < 0)
            return -1;
        uint32_t len;
        const char* p = wtf8(pj, s, &len);
        if (p == NULL) return oom(vm);
        bool ok = f->id == H_DATA_SET ? set_data(pj->doc, n, p, len) : dom_append_data(pj->doc, n, p, len);
        if (!ok) return oom(vm);
        *out = JSV_UNDEF;
        return 0;
    }
    }
    return lib_type_error(vm, "unknown host function");
}

static int event_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    js_host* e = event_of(this_val);
    if (e == NULL) return illegal(vm);
    (void) argc;
    (void) argv;
    *out = JSV_UNDEF;
    switch (f->id) {
    case H_EV_GET:
        switch (f->magic) {
        case 0:
        case 1:
        case 2:
            return lib_get_index(vm, e->extra, f->magic, out);
        case 3: *out = jsv_bool(e->pad & EV_BUBBLES); return 0;
        case 4: *out = jsv_bool(e->pad & EV_CANCELABLE); return 0;
        case 5: *out = jsv_bool(e->pad & EV_CANCELED); return 0;
        case 6: *out = jsv_from_num((e->pad >> EV_PHASE_SHIFT) & 3); return 0;
        case 7: *out = jsv_bool(e->pad & EV_TRUSTED); return 0;
        default: *out = jsv_from_num(0); return 0;
        }
    case H_EV_PREVENT:
        if (e->pad & EV_CANCELABLE) e->pad |= EV_CANCELED;
        return 0;
    case H_EV_STOP:
        e->pad |= EV_STOP;
        return 0;
    case H_EV_STOP_NOW:
        e->pad |= EV_STOP | EV_STOP_NOW;
        return 0;
    }
    return lib_type_error(vm, "unknown host function");
}

static int console_call(js_vm* vm, js_native* f, uint32_t argc, const jsv* argv, jsv* out) {
    dom_page_js* pj = PJ(vm);
    static const char prefixes[] = "log: \0info: \0warn: \0error: \0debug: ";
    const char* prefix = prefixes;
    for (uint32_t i = 0; i < f->magic; i++) prefix += cstr_len(prefix) + 1;
    // every argument as a string first (toString may log too), then the line
    jsv strs = js_array_new(vm, 0);
    if (strs == JSV_UNDEF) return oom(vm);
    for (uint32_t i = 0; i < argc; i++) {
        jsv s;
        jsv v = argv[i];
        if (jsv_is_sym(v)) {
            s = js_str_from_ascii(vm, "Symbol()");
        } else if (jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_ERROR) {
            s = js_error_to_string_simple(vm, v);
            if (vm->has_exc) return -1;
        } else if (js_to_string(vm, v, &s) < 0) {
            return -1;
        }
        if (s == JSV_UNDEF || !js_array_push(vm, OBJ(strs), s)) return oom(vm);
    }
    hbuf* line = &pj->out;
    line->len = 0;
    line->failed = false;
    for (uint32_t i = 0; i < OBJ(strs)->elen; i++) {
        uint32_t n;
        const char* p = wtf8(pj, OBJ(strs)->elems[i], &n);
        if (p == NULL) return oom(vm);
        if (i) hbuf_putc(line, ' ');
        hbuf_push(line, p, n);
    }
    if (line->failed) return oom(vm);
    console_line(pj, prefix, line->p ? (const char*) line->p : "", line->len);
    *out = JSV_UNDEF;
    return 0;
}

static int ctor_call(js_vm* vm, js_native* f, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    dom_page_js* pj = PJ(vm);
    if (new_target == JSV_UNDEF)
        return lib_type_error(vm, "Failed to construct: Please use the 'new' operator.");
    switch (f->magic) {
    case DP_TEXT:
    case DP_COMMENT: {
        jsv s = JS_A(vm, JS_ATOM_EMPTY);
        if (argc > 0 && argv[0] != JSV_UNDEF && js_to_string(vm, argv[0], &s) < 0) return -1;
        uint32_t n;
        const char* p = wtf8(pj, s, &n);
        dom_node* t = p ? new_text(pj->doc, p, n) : NULL;
        if (t == NULL) return oom(vm);
        if (f->magic == DP_COMMENT) t->type = DOM_COMMENT;
        return ret_node(vm, t, out);
    }
    case DP_FRAGMENT: {
        dom_node* fr = dom_new_node(pj->doc, DOM_FRAGMENT);
        if (fr == NULL) return oom(vm);
        return ret_node(vm, fr, out);
    }
    case DP_EVENT: {
        jsv type;
        if (argc == 0) return lib_type_error(vm, "Failed to construct 'Event': 1 argument required.");
        if (js_to_string(vm, argv[0], &type) < 0) return -1;
        uint32_t flags = 0;
        jsv init = arg(argc, argv, 1);
        if (jsv_is_obj(init)) {
            jsv v;
            if (js_get(vm, init, lib_atom(vm, "bubbles"), init, &v) < 0) return -1;
            if (js_to_bool(v)) flags |= EV_BUBBLES;
            if (js_get(vm, init, lib_atom(vm, "cancelable"), init, &v) < 0) return -1;
            if (js_to_bool(v)) flags |= EV_CANCELABLE;
        }
        js_object* proto;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_OBJECT, &proto) < 0) return -1;
        if (proto == vm->proto[JS_PROTO_OBJECT]) proto = pj->proto[DP_EVENT];
        *out = new_event(vm, type, flags, proto);
        return *out == JSV_UNDEF ? oom(vm) : 0;
    }
    case DP_DOMEXCEPTION: {
        jsv msg = JS_A(vm, JS_ATOM_EMPTY), name;
        if (argc > 0 && argv[0] != JSV_UNDEF && js_to_string(vm, argv[0], &msg) < 0) return -1;
        if (argc > 1 && argv[1] != JSV_UNDEF) {
            if (js_to_string(vm, argv[1], &name) < 0) return -1;
        } else {
            name = js_str_from_ascii(vm, "Error");
        }
        jsv e = js_make_error(vm, JS_ERR_ERROR, msg);
        if (!jsv_is_obj(e) || name == JSV_UNDEF) return oom(vm);
        OBJ(e)->proto = pj->proto[DP_DOMEXCEPTION];
        if (!js_define_value(vm, OBJ(e), JS_A(vm, JS_ATOM_NAME), name, JS_P_WRITABLE | JS_P_CONFIGURABLE))
            return oom(vm);
        *out = e;
        return 0;
    }
    default:
        return lib_type_error(vm, "Illegal constructor");
    }
}

static int host_call2(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out);

// Every native's work (nodes walked, list entries scanned, bytes made) is
// counted in pj->work and charged to the step budget: a page can't spend
// unbounded time in natives a few instructions call.
static int host_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    dom_page_js* pj = PJ(vm);
    int r = host_call2(vm, f, this_val, argc, argv, new_target, out);
    vm->steps += pj->work >> 3;
    pj->work = 0;
    return r;
}

static int host_call2(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    uint32_t id = f->id;
    *out = JSV_UNDEF;
    if (id == H_CTOR) return ctor_call(vm, f, argc, argv, new_target, out);
    if (id == H_CONSOLE) return console_call(vm, f, argc, argv, out);
    if (id == H_ADD_LISTENER) return add_listener(vm, this_val, argc, argv);
    if (id == H_REMOVE_LISTENER) return remove_listener(vm, this_val, argc, argv);
    if (id == H_DISPATCH) {
        jsv target = this_val == JSV_UNDEF ? mk_obj(vm->global) : this_val;
        if (listeners_of(PJ(vm), target) == NULL) return illegal(vm);
        if (event_of(arg(argc, argv, 0)) == NULL)
            return lib_type_error(vm, "parameter 1 is not of type 'Event'.");
        js_host* e = event_of(argv[0]);
        e->pad &= ~(uint32_t) EV_TRUSTED;
        bool nc;
        if (dispatch(vm, argv[0], target, &nc) < 0) return -1;
        *out = jsv_bool(nc);
        return 0;
    }
    if (id <= H_CHILDREN) return node_call(vm, f, this_val, argc, argv, out);
    if (id < H_TAG_NAME) return parent_call(vm, f, this_val, argc, argv, out);
    if (id < H_DATA_GET) return element_call(vm, f, this_val, argc, argv, out);
    if (id < H_DOC_ELEMENT) return chardata_call(vm, f, this_val, argc, argv, out);
    if (id < H_EV_GET) return document_call(vm, f, this_val, argc, argv, out);
    return event_call(vm, f, this_val, argc, argv, out);
}

// ---- setup ----

static bool method(dom_page_js* pj, int slot, const char* name, uint32_t id, uint32_t length, uint32_t magic) {
    js_vm* vm = pj->vm;
    jsv f = js_native_new(vm, id, magic, name, length);
    jsv k = lib_atom(vm, name);
    return f != JSV_UNDEF && k != JSV_UNDEF && js_define_value(vm, pj->proto[slot], k, f, JS_P_DEFAULT);
}

static bool attr(dom_page_js* pj, int slot, const char* name, uint32_t get, uint32_t set, uint32_t magic) {
    js_vm* vm = pj->vm;
    jsv k = lib_atom(vm, name);
    jsv g = js_native_new(vm, get, magic, name, 0);
    jsv s = set ? js_native_new(vm, set, magic, name, 1) : JSV_UNDEF;
    return k != JSV_UNDEF && g != JSV_UNDEF && (!set || s != JSV_UNDEF) &&
           js_define_accessor(vm, pj->proto[slot], k, g, s, JS_P_ENUMERABLE | JS_P_CONFIGURABLE);
}

static bool interface(dom_page_js* pj, int slot, int parent, const char* name, uint32_t length) {
    js_vm* vm = pj->vm;
    js_object* proto = js_obj_new(vm, parent < 0 ? vm->proto[JS_PROTO_OBJECT] : pj->proto[parent], JS_CLASS_OBJECT,
                                  sizeof(js_object));
    if (proto == NULL || !root(pj, mk_obj(proto))) return false;
    pj->proto[slot] = proto;
    jsv c = js_native_new(vm, H_CTOR, (uint32_t) slot, name, length);
    if (c == JSV_UNDEF) return false;
    js_object* co = OBJ(c);
    co->h.aux |= JS_O_CONSTRUCTOR;
    if (parent >= 0) {
        jsv pc = js_get_simple(vm, mk_obj(pj->proto[parent]), JS_A(vm, JS_ATOM_CONSTRUCTOR));
        if (jsv_is_obj(pc)) co->proto = OBJ(pc);
    }
    jsv tag = js_str_from_ascii(vm, name);
    return tag != JSV_UNDEF && js_define_value(vm, co, JS_A(vm, JS_ATOM_PROTOTYPE), mk_obj(proto), 0) &&
           js_define_value(vm, proto, JS_A(vm, JS_ATOM_CONSTRUCTOR), c, JS_P_WRITABLE | JS_P_CONFIGURABLE) &&
           js_define_value(vm, proto, vm->sym[JS_SYM_TO_STRING_TAG], tag, JS_P_CONFIGURABLE) &&
           lib_val(vm, vm->global, name, c, JS_P_WRITABLE | JS_P_CONFIGURABLE);
}

static bool constants(dom_page_js* pj, const char* name, uint32_t first, const char* names) {
    js_vm* vm = pj->vm;
    jsv c = js_get_simple(vm, mk_obj(vm->global), lib_atom(vm, name));
    if (!jsv_is_obj(c)) return false;
    uint32_t v = first;
    for (const char* p = names; *p; p += cstr_len(p) + 1, v++) {
        if (*p == '-') continue;
        if (!lib_val(vm, OBJ(c), p, jsv_from_num(v), JS_P_ENUMERABLE) ||
            !lib_val(vm, OBJ(js_get_simple(vm, c, JS_A(vm, JS_ATOM_PROTOTYPE))), p, jsv_from_num(v), JS_P_ENUMERABLE))
            return false;
    }
    return true;
}

bool dom_bind_init(dom_page_js* pj) {
    js_vm* vm = pj->vm;
    vm->host_call = host_call;
    vm->host_ctx = pj;
    jsv roots = js_array_new(vm, 0);
    if (roots == JSV_UNDEF) return false;
    pj->roots = OBJ(roots);
    vm->host_roots = roots;
    pj->window = (js_host*) js_obj_new(vm, NULL, JS_CLASS_HOST, sizeof(js_host));
    if (pj->window == NULL || !root(pj, mk_obj(pj->window))) return false;
    pj->window->kind = HK_LISTENERS;
    pj->window->extra = JSV_UNDEF;

    bool ok = interface(pj, DP_EVENT_TARGET, -1, "EventTarget", 0) &&
              interface(pj, DP_WINDOW, DP_EVENT_TARGET, "Window", 0) &&
              interface(pj, DP_NODE, DP_EVENT_TARGET, "Node", 0) &&
              interface(pj, DP_ELEMENT, DP_NODE, "Element", 0) &&
              interface(pj, DP_HTML_ELEMENT, DP_ELEMENT, "HTMLElement", 0) &&
              interface(pj, DP_TEMPLATE, DP_HTML_ELEMENT, "HTMLTemplateElement", 0) &&
              interface(pj, DP_CHARDATA, DP_NODE, "CharacterData", 0) &&
              interface(pj, DP_TEXT, DP_CHARDATA, "Text", 0) &&
              interface(pj, DP_COMMENT, DP_CHARDATA, "Comment", 0) &&
              interface(pj, DP_PI, DP_CHARDATA, "ProcessingInstruction", 0) &&
              interface(pj, DP_DOCUMENT, DP_NODE, "Document", 0) &&
              interface(pj, DP_DOCTYPE, DP_NODE, "DocumentType", 0) &&
              interface(pj, DP_FRAGMENT, DP_NODE, "DocumentFragment", 0) &&
              interface(pj, DP_EVENT, -1, "Event", 1) &&
              interface(pj, DP_DOMEXCEPTION, -1, "DOMException", 0);
    if (!ok) return false;
    pj->proto[DP_DOMEXCEPTION]->proto = vm->proto[JS_PROTO_ERROR];
    // HTMLDocument is Document here
    jsv dc = js_get_simple(vm, mk_obj(pj->proto[DP_DOCUMENT]), JS_A(vm, JS_ATOM_CONSTRUCTOR));
    ok = lib_val(vm, vm->global, "HTMLDocument", dc, JS_P_WRITABLE | JS_P_CONFIGURABLE);

    // EventTarget
    ok = ok && method(pj, DP_EVENT_TARGET, "addEventListener", H_ADD_LISTENER, 2, 0) &&
         method(pj, DP_EVENT_TARGET, "removeEventListener", H_REMOVE_LISTENER, 2, 0) &&
         method(pj, DP_EVENT_TARGET, "dispatchEvent", H_DISPATCH, 1, 0);
    // Node
    static const char nav[] = "parentNode\0parentElement\0firstChild\0lastChild\0previousSibling\0nextSibling";
    const char* p = nav;
    for (uint32_t i = 0; i < 6 && ok; i++, p += cstr_len(p) + 1) ok = attr(pj, DP_NODE, p, H_NAV, 0, i);
    ok = ok && attr(pj, DP_NODE, "nodeType", H_NODE_TYPE, 0, 0) && attr(pj, DP_NODE, "nodeName", H_NODE_NAME, 0, 0) &&
         attr(pj, DP_NODE, "childNodes", H_CHILD_NODES, 0, 0) &&
         attr(pj, DP_NODE, "ownerDocument", H_OWNER_DOC, 0, 0) &&
         attr(pj, DP_NODE, "isConnected", H_IS_CONNECTED, 0, 0) &&
         attr(pj, DP_NODE, "textContent", H_TEXT_GET, H_TEXT_SET, 0) &&
         attr(pj, DP_NODE, "nodeValue", H_VALUE_GET, H_VALUE_SET, 0) &&
         method(pj, DP_NODE, "appendChild", H_APPEND_CHILD, 1, 0) &&
         method(pj, DP_NODE, "insertBefore", H_INSERT_BEFORE, 2, 0) &&
         method(pj, DP_NODE, "removeChild", H_REMOVE_CHILD, 1, 0) &&
         method(pj, DP_NODE, "replaceChild", H_REPLACE_CHILD, 2, 0) &&
         method(pj, DP_NODE, "cloneNode", H_CLONE, 0, 0) && method(pj, DP_NODE, "contains", H_CONTAINS, 1, 0) &&
         method(pj, DP_NODE, "hasChildNodes", H_HAS_CHILDREN, 0, 0) &&
         method(pj, DP_NODE, "getRootNode", H_GET_ROOT_NODE, 0, 0) &&
         method(pj, DP_NODE, "isSameNode", H_IS_SAME_NODE, 1, 0) &&
         method(pj, DP_NODE, "compareDocumentPosition", H_COMPARE_POSITION, 1, 0) &&
         method(pj, DP_NODE, "normalize", H_NORMALIZE, 0, 0) &&
         constants(pj, "Node", 1,
                   "ELEMENT_NODE\0ATTRIBUTE_NODE\0TEXT_NODE\0CDATA_SECTION_NODE\0-\0-\0PROCESSING_INSTRUCTION_NODE\0"
                   "COMMENT_NODE\0DOCUMENT_NODE\0DOCUMENT_TYPE_NODE\0DOCUMENT_FRAGMENT_NODE\0");
    // ParentNode on Element, Document, DocumentFragment; ChildNode on Element, CharacterData, DocumentType
    static const int parents[3] = {DP_ELEMENT, DP_DOCUMENT, DP_FRAGMENT};
    for (int i = 0; i < 3 && ok; i++) {
        int s = parents[i];
        ok = attr(pj, s, "children", H_CHILDREN, 0, 0) && attr(pj, s, "firstElementChild", H_EL_NAV, 0, 0) &&
             attr(pj, s, "lastElementChild", H_EL_NAV, 0, 1) &&
             attr(pj, s, "childElementCount", H_CHILD_COUNT, 0, 0) && method(pj, s, "append", H_APPEND, 0, 0) &&
             method(pj, s, "prepend", H_PREPEND, 0, 0) &&
             method(pj, s, "replaceChildren", H_REPLACE_CHILDREN, 0, 0) &&
             method(pj, s, "querySelector", H_QS, 1, 0) && method(pj, s, "querySelectorAll", H_QSA, 1, 0);
        if (ok && s != DP_ELEMENT) ok = method(pj, s, "getElementById", H_BY_ID, 1, 0);
        if (ok && s != DP_FRAGMENT)
            ok = method(pj, s, "getElementsByTagName", H_BY_TAG, 1, 0) &&
                 method(pj, s, "getElementsByClassName", H_BY_CLASS, 1, 0);
    }
    static const int children[3] = {DP_ELEMENT, DP_CHARDATA, DP_DOCTYPE};
    for (int i = 0; i < 3 && ok; i++) {
        int s = children[i];
        ok = method(pj, s, "remove", H_REMOVE, 0, 0) && method(pj, s, "before", H_BEFORE, 0, 0) &&
             method(pj, s, "after", H_AFTER, 0, 0) && method(pj, s, "replaceWith", H_REPLACE_WITH, 0, 0);
        if (ok && s != DP_DOCTYPE)
            ok = attr(pj, s, "previousElementSibling", H_EL_NAV, 0, 2) &&
                 attr(pj, s, "nextElementSibling", H_EL_NAV, 0, 3);
    }
    // Element
    ok = ok && attr(pj, DP_ELEMENT, "tagName", H_TAG_NAME, 0, 0) &&
         attr(pj, DP_ELEMENT, "localName", H_LOCAL_NAME, 0, 0) &&
         attr(pj, DP_ELEMENT, "namespaceURI", H_NS_URI, 0, 0) &&
         attr(pj, DP_ELEMENT, "id", H_ATTR_REFLECT_GET, H_ATTR_REFLECT_SET, 0) &&
         attr(pj, DP_ELEMENT, "className", H_ATTR_REFLECT_GET, H_ATTR_REFLECT_SET, 1) &&
         method(pj, DP_ELEMENT, "getAttribute", H_GET_ATTR, 1, 0) &&
         method(pj, DP_ELEMENT, "setAttribute", H_SET_ATTR, 2, 0) &&
         method(pj, DP_ELEMENT, "removeAttribute", H_REMOVE_ATTR, 1, 0) &&
         method(pj, DP_ELEMENT, "hasAttribute", H_HAS_ATTR, 1, 0) &&
         method(pj, DP_ELEMENT, "toggleAttribute", H_TOGGLE_ATTR, 1, 0) &&
         method(pj, DP_ELEMENT, "getAttributeNames", H_ATTR_NAMES, 0, 0) &&
         method(pj, DP_ELEMENT, "hasAttributes", H_HAS_ATTRS, 0, 0) &&
         attr(pj, DP_ELEMENT, "innerHTML", H_INNER_GET, H_INNER_SET, 0) &&
         attr(pj, DP_ELEMENT, "outerHTML", H_OUTER_GET, H_OUTER_SET, 0) &&
         method(pj, DP_ELEMENT, "insertAdjacentHTML", H_INSERT_ADJ_HTML, 2, 0) &&
         method(pj, DP_ELEMENT, "insertAdjacentText", H_INSERT_ADJ_TEXT, 2, 0) &&
         method(pj, DP_ELEMENT, "insertAdjacentElement", H_INSERT_ADJ_EL, 2, 0) &&
         method(pj, DP_ELEMENT, "matches", H_MATCHES, 1, 0) &&
         method(pj, DP_ELEMENT, "webkitMatchesSelector", H_MATCHES, 1, 0) &&
         method(pj, DP_ELEMENT, "closest", H_CLOSEST, 1, 0) &&
         attr(pj, DP_TEMPLATE, "content", H_TEMPLATE_CONTENT, 0, 0);
    // CharacterData, DocumentType
    ok = ok && attr(pj, DP_CHARDATA, "data", H_DATA_GET, H_DATA_SET, 0) &&
         attr(pj, DP_CHARDATA, "length", H_DATA_LENGTH, 0, 0) &&
         method(pj, DP_CHARDATA, "appendData", H_APPEND_DATA, 1, 0) &&
         attr(pj, DP_PI, "target", H_DT_FIELD, 0, 0) && attr(pj, DP_DOCTYPE, "name", H_DT_FIELD, 0, 0) &&
         attr(pj, DP_DOCTYPE, "publicId", H_DT_FIELD, 0, 1) && attr(pj, DP_DOCTYPE, "systemId", H_DT_FIELD, 0, 2);
    // Document
    ok = ok && attr(pj, DP_DOCUMENT, "documentElement", H_DOC_ELEMENT, 0, 0) &&
         attr(pj, DP_DOCUMENT, "head", H_DOC_HEAD, 0, 0) && attr(pj, DP_DOCUMENT, "body", H_DOC_BODY, 0, 0) &&
         attr(pj, DP_DOCUMENT, "doctype", H_DOC_DOCTYPE, 0, 0) &&
         attr(pj, DP_DOCUMENT, "title", H_DOC_TITLE_GET, H_DOC_TITLE_SET, 0) &&
         attr(pj, DP_DOCUMENT, "readyState", H_READY_STATE, 0, 0) &&
         attr(pj, DP_DOCUMENT, "compatMode", H_COMPAT_MODE, 0, 0) &&
         attr(pj, DP_DOCUMENT, "currentScript", H_CURRENT_SCRIPT, 0, 0) &&
         method(pj, DP_DOCUMENT, "createElement", H_CREATE_ELEMENT, 1, 0) &&
         method(pj, DP_DOCUMENT, "createElementNS", H_CREATE_ELEMENT_NS, 2, 0) &&
         method(pj, DP_DOCUMENT, "createTextNode", H_CREATE_TEXT, 1, 0) &&
         method(pj, DP_DOCUMENT, "createComment", H_CREATE_COMMENT, 1, 0) &&
         method(pj, DP_DOCUMENT, "createDocumentFragment", H_CREATE_FRAGMENT, 0, 0) &&
         method(pj, DP_DOCUMENT, "importNode", H_IMPORT_NODE, 1, 0) &&
         method(pj, DP_DOCUMENT, "adoptNode", H_ADOPT_NODE, 1, 0);
    // Event
    static const char ev[] = "type\0target\0currentTarget\0bubbles\0cancelable\0defaultPrevented\0eventPhase\0"
                             "isTrusted\0timeStamp";
    p = ev;
    for (uint32_t i = 0; i < 9 && ok; i++, p += cstr_len(p) + 1) ok = attr(pj, DP_EVENT, p, H_EV_GET, 0, i);
    ok = ok && attr(pj, DP_EVENT, "srcElement", H_EV_GET, 0, 1) &&
         method(pj, DP_EVENT, "preventDefault", H_EV_PREVENT, 0, 0) &&
         method(pj, DP_EVENT, "stopPropagation", H_EV_STOP, 0, 0) &&
         method(pj, DP_EVENT, "stopImmediatePropagation", H_EV_STOP_NOW, 0, 0) &&
         constants(pj, "Event", 0, "NONE\0CAPTURING_PHASE\0AT_TARGET\0BUBBLING_PHASE\0");
    if (!ok) return false;

    // window: the global object, its prototype Window.prototype
    js_object* g = vm->global;
    g->proto = pj->proto[DP_WINDOW];
    jsv gv = mk_obj(g);
    jsv doc = wrap(pj, pj->doc->root);
    js_object* console = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (doc == JSV_UNDEF || console == NULL) return false;
    static const char levels[] = "log\0info\0warn\0error\0debug";
    p = levels;
    for (uint32_t i = 0; i < 5 && ok; i++, p += cstr_len(p) + 1) {
        jsv fn = js_native_new(vm, H_CONSOLE, i, p, 0);
        ok = fn != JSV_UNDEF && lib_val(vm, console, p, fn, JS_P_DEFAULT);
    }
    return ok && lib_val(vm, g, "window", gv, JS_P_ENUMERABLE) && lib_val(vm, g, "self", gv, JS_P_DEFAULT) &&
           lib_val(vm, g, "document", doc, JS_P_ENUMERABLE) &&
           lib_val(vm, g, "console", mk_obj(console), JS_P_WRITABLE | JS_P_CONFIGURABLE);
}
