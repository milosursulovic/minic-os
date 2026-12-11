// DOM nodes in an arena, and the html5lib-format dump (dom.h).

#include "dom.h"

bool dom_document_init(dom_document* d) {
    uint8_t* p = (uint8_t*) d;
    for (uint32_t i = 0; i < sizeof(*d); i++) {
        p[i] = 0;
    }
    d->root = dom_new_node(d, DOM_DOCUMENT);
    return d->root != NULL;
}

void dom_document_free(dom_document* d) {
    arena_free(&d->mem);
    d->root = NULL;
}

dom_node* dom_new_node(dom_document* d, dom_type type) {
    dom_node* n = (dom_node*) arena_alloc(&d->mem, sizeof(dom_node));
    if (n == NULL) {
        d->out_of_memory = true;
        return NULL;
    }
    n->type = (uint8_t) type;
    d->node_count++;
    return n;
}

char* dom_strdup(dom_document* d, const char* s, uint32_t len) {
    char* p = (char*) arena_alloc(&d->mem, (uint64_t) len + 1);
    if (p == NULL) {
        d->out_of_memory = true;
        return NULL;
    }
    for (uint32_t i = 0; i < len; i++) {
        p[i] = s[i];
    }
    p[len] = '\0';
    return p;
}

void dom_remove(dom_node* node) {
    dom_node* parent = node->parent;
    if (parent == NULL) {
        return;
    }
    if (node->prev != NULL) {
        node->prev->next = node->next;
    } else {
        parent->first = node->next;
    }
    if (node->next != NULL) {
        node->next->prev = node->prev;
    } else {
        parent->last = node->prev;
    }
    node->parent = NULL;
    node->prev = NULL;
    node->next = NULL;
}

void dom_insert_before(dom_node* parent, dom_node* node, dom_node* ref) {
    dom_remove(node);
    node->parent = parent;
    if (ref == NULL) {
        node->prev = parent->last;
        if (parent->last != NULL) {
            parent->last->next = node;
        } else {
            parent->first = node;
        }
        parent->last = node;
        return;
    }
    node->next = ref;
    node->prev = ref->prev;
    if (ref->prev != NULL) {
        ref->prev->next = node;
    } else {
        parent->first = node;
    }
    ref->prev = node;
}

bool dom_append_data(dom_document* d, dom_node* node, const char* data, uint32_t len) {
    uint64_t need = (uint64_t) node->data_len + len + 1;
    if (need > 0x7FFFFFFFu) {
        d->out_of_memory = true;
        return false;
    }
    if (need > node->data_cap) {
        uint64_t cap = node->data_cap ? node->data_cap : 16;
        while (cap < need) {
            cap *= 2;
        }
        char* p = (char*) arena_grow(&d->mem, node->data, node->data_cap, cap);
        if (p == NULL) {
            d->out_of_memory = true;
            return false;
        }
        node->data = p;
        node->data_cap = (uint32_t) cap;
    }
    for (uint32_t i = 0; i < len; i++) {
        node->data[node->data_len + i] = data[i];
    }
    node->data_len += len;
    node->data[node->data_len] = '\0';
    return true;
}

static bool str_eq(const char* a, uint32_t alen, const char* b) {
    uint32_t i = 0;
    for (; i < alen; i++) {
        if (b[i] != a[i] || b[i] == '\0') {
            return false;
        }
    }
    return b[i] == '\0';
}

const dom_attr* dom_get_attr(const dom_node* element, const char* name) {
    for (uint32_t i = 0; i < element->attr_count; i++) {
        const dom_attr* a = &element->attrs[i];
        if (a->ns == DOM_ATTR_NONE && str_eq(a->name, a->name_len, name)) {
            return a;
        }
    }
    return NULL;
}

// ---- dump ----

static bool put(hbuf* b, const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return hbuf_push(b, s, n);
}

static bool line_start(hbuf* out, uint32_t depth) {
    bool ok = put(out, "| ");
    for (uint32_t i = 0; i < depth; i++) {
        ok = ok && put(out, "  ");
    }
    return ok;
}

static const char* attr_prefix(uint8_t ns) {
    switch (ns) {
    case DOM_ATTR_XLINK:
        return "xlink ";
    case DOM_ATTR_XML:
        return "xml ";
    case DOM_ATTR_XMLNS:
        return "xmlns ";
    default:
        return "";
    }
}

// Byte order of "prefix local" names, as the test format sorts them.
static int attr_cmp(const dom_attr* a, const dom_attr* b) {
    const char* pa = attr_prefix(a->ns);
    const char* pb = attr_prefix(b->ns);
    uint32_t i = 0;
    uint32_t j = 0;
    uint32_t na = 0;
    uint32_t nb = 0;
    while (pa[na] != '\0') {
        na++;
    }
    while (pb[nb] != '\0') {
        nb++;
    }
    uint32_t la = na + a->name_len;
    uint32_t lb = nb + b->name_len;
    while (i < la && j < lb) {
        uint8_t ca = (uint8_t) (i < na ? pa[i] : a->name[i - na]);
        uint8_t cb = (uint8_t) (j < nb ? pb[j] : b->name[j - nb]);
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
        i++;
        j++;
    }
    return (la > lb) - (la < lb);
}

// One line (or block of lines) of the dump, kept on an explicit stack so
// a deeply nested document can't overflow the call stack.
typedef struct {
    const dom_node* n;
    uint32_t depth;
    bool content_line;  // the "content" line before a template's contents
} dump_item;

static bool push_item(hbuf* stack, const dom_node* n, uint32_t depth, bool content_line) {
    dump_item it = {n, depth, content_line};
    return hbuf_push(stack, &it, sizeof(it));
}

// Pushes n's children last-to-first, so the first is popped first.
static bool push_children(hbuf* stack, const dom_node* n, uint32_t depth) {
    for (const dom_node* c = n->last; c != NULL; c = c->prev) {
        if (!push_item(stack, c, depth, false)) {
            return false;
        }
    }
    return true;
}

static bool dump_node(const dom_node* n, uint32_t depth, hbuf* out, hbuf* stack) {
    bool ok = line_start(out, depth);
    switch (n->type) {
    case DOM_DOCTYPE:
        ok = ok && put(out, "<!DOCTYPE ") && hbuf_push(out, n->name, n->name_len);
        if (n->public_len > 0 || n->system_len > 0) {
            ok = ok && put(out, " \"") && hbuf_push(out, n->public_id, n->public_len) && put(out, "\" \"")
                 && hbuf_push(out, n->system_id, n->system_len) && put(out, "\"");
        }
        return ok && put(out, ">\n");
    case DOM_TEXT:
        return ok && put(out, "\"") && hbuf_push(out, n->data, n->data_len) && put(out, "\"\n");
    case DOM_COMMENT:
        return ok && put(out, "<!-- ") && hbuf_push(out, n->data, n->data_len) && put(out, " -->\n");
    case DOM_PI:
        return ok && put(out, "<?") && hbuf_push(out, n->name, n->name_len) && put(out, " ")
               && hbuf_push(out, n->data, n->data_len) && put(out, ">\n");
    case DOM_ELEMENT:
        break;
    default:
        return push_children(stack, n, depth);
    }
    ok = ok && put(out, "<");
    if (n->ns == DOM_NS_SVG) {
        ok = ok && put(out, "svg ");
    } else if (n->ns == DOM_NS_MATHML) {
        ok = ok && put(out, "math ");
    }
    ok = ok && hbuf_push(out, n->name, n->name_len) && put(out, ">\n");
    // Attributes in sorted order: a selection pass per attribute (elements
    // have few).
    const dom_attr* prev = NULL;
    for (uint32_t k = 0; k < n->attr_count && ok; k++) {
        const dom_attr* best = NULL;
        for (uint32_t i = 0; i < n->attr_count; i++) {
            const dom_attr* a = &n->attrs[i];
            if ((prev == NULL || attr_cmp(a, prev) > 0) && (best == NULL || attr_cmp(a, best) < 0)) {
                best = a;
            }
        }
        if (best == NULL) {
            break;
        }
        ok = line_start(out, depth + 1) && put(out, attr_prefix(best->ns)) && hbuf_push(out, best->name, best->name_len)
             && put(out, "=\"") && hbuf_push(out, best->value, best->value_len) && put(out, "\"\n");
        prev = best;
    }
    // Children go below the template contents, which go below "content".
    ok = ok && push_children(stack, n, depth + 1);
    if (n->content != NULL) {
        ok = ok && push_children(stack, n->content, depth + 2) && push_item(stack, n->content, depth + 1, true);
    }
    return ok;
}

bool dom_dump(const dom_node* root, hbuf* out) {
    hbuf stack = {0};
    bool ok = push_children(&stack, root, 0);
    while (ok && stack.len > 0) {
        stack.len -= sizeof(dump_item);
        dump_item it;
        const uint8_t* src = stack.p + stack.len;
        uint8_t* dst = (uint8_t*) &it;
        for (uint32_t i = 0; i < sizeof(it); i++) {
            dst[i] = src[i];
        }
        if (it.content_line) {
            ok = line_start(out, it.depth) && put(out, "content\n");
        } else {
            ok = dump_node(it.n, it.depth, out, &stack);
        }
    }
    hbuf_free(&stack);
    return ok;
}
