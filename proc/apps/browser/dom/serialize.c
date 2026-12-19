// HTML fragment serialization (serialize.h).

#include "serialize.h"

static bool put(hbuf* b, const char* s, uint32_t n) {
    return hbuf_push(b, s, n);
}

static bool puts_(hbuf* b, const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return hbuf_push(b, s, n);
}

// "escaping a string": & and U+00A0 always, " in attribute mode, < and >
// in both (the current standard escapes them in attribute values too)
static bool escape(hbuf* b, const char* s, uint32_t n, bool attr) {
    uint32_t run = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char* rep = NULL;
        uint32_t skip = 1;
        uint8_t c = (uint8_t) s[i];
        if (c == '&') {
            rep = "&amp;";
        } else if (c == '<') {
            rep = "&lt;";
        } else if (c == '>') {
            rep = "&gt;";
        } else if (c == '"' && attr) {
            rep = "&quot;";
        } else if (c == 0xC2 && i + 1 < n && (uint8_t) s[i + 1] == 0xA0) {
            rep = "&nbsp;";
            skip = 2;
        }
        if (rep == NULL) {
            continue;
        }
        if (!put(b, s + run, i - run) || !puts_(b, rep)) {
            return false;
        }
        i += skip - 1;
        run = i + 1;
    }
    return put(b, s + run, n - run);
}

static bool is_html(const dom_node* n, uint16_t tag) {
    return n->type == DOM_ELEMENT && n->ns == DOM_NS_HTML && n->tag == tag;
}

static bool serializes_as_void(const dom_node* n) {
    if (n->type != DOM_ELEMENT || n->ns != DOM_NS_HTML) {
        return false;
    }
    switch (n->tag) {
    case TAG_AREA: case TAG_BASE: case TAG_BASEFONT: case TAG_BGSOUND: case TAG_BR: case TAG_COL: case TAG_EMBED:
    case TAG_FRAME: case TAG_HR: case TAG_IMG: case TAG_INPUT: case TAG_KEYGEN: case TAG_LINK: case TAG_META:
    case TAG_PARAM: case TAG_SOURCE: case TAG_TRACK: case TAG_WBR:
        return true;
    default:
        return false;
    }
}

// text inside these is written as it is
static bool raw_text_parent(const dom_node* p, bool scripting) {
    if (p == NULL || p->type != DOM_ELEMENT || p->ns != DOM_NS_HTML) {
        return false;
    }
    switch (p->tag) {
    case TAG_STYLE: case TAG_SCRIPT: case TAG_XMP: case TAG_IFRAME: case TAG_NOEMBED: case TAG_NOFRAMES:
    case TAG_PLAINTEXT:
        return true;
    case TAG_NOSCRIPT:
        return scripting;
    default:
        return false;
    }
}

static bool open_tag(hbuf* b, const dom_node* n) {
    if (!put(b, "<", 1) || !put(b, n->name, n->name_len)) {
        return false;
    }
    for (uint32_t i = 0; i < n->attr_count; i++) {
        const dom_attr* a = &n->attrs[i];
        bool ok = put(b, " ", 1);
        if (a->ns == DOM_ATTR_XML) {
            ok = ok && put(b, "xml:", 4);
        } else if (a->ns == DOM_ATTR_XLINK) {
            ok = ok && put(b, "xlink:", 6);
        } else if (a->ns == DOM_ATTR_XMLNS && !(a->name_len == 5 && a->name[0] == 'x' && a->name[1] == 'm' &&
                                               a->name[2] == 'l' && a->name[3] == 'n' && a->name[4] == 's')) {
            ok = ok && put(b, "xmlns:", 6);
        }
        ok = ok && put(b, a->name, a->name_len) && put(b, "=\"", 2) && escape(b, a->value, a->value_len, true) &&
             put(b, "\"", 1);
        if (!ok) {
            return false;
        }
    }
    return put(b, ">", 1);
}

// one node without its children; parent decides text escaping
static bool node_start(hbuf* b, const dom_node* n, const dom_node* parent, bool scripting) {
    switch (n->type) {
    case DOM_ELEMENT:
        return open_tag(b, n);
    case DOM_TEXT:
        if (raw_text_parent(parent, scripting)) {
            return put(b, n->data, n->data_len);
        }
        return escape(b, n->data, n->data_len, false);
    case DOM_COMMENT:
        return put(b, "<!--", 4) && put(b, n->data, n->data_len) && put(b, "-->", 3);
    case DOM_PI:
        return put(b, "<?", 2) && put(b, n->name, n->name_len) && put(b, " ", 1) && put(b, n->data, n->data_len) &&
               put(b, ">", 1);
    case DOM_DOCTYPE:
        return put(b, "<!DOCTYPE ", 10) && put(b, n->name, n->name_len) && put(b, ">", 1);
    default:
        return true;
    }
}

// the children serialization descends into: a template's contents
static const dom_node* kids(const dom_node* n) {
    if (is_html(n, TAG_TEMPLATE)) {
        return n->content != NULL ? n->content->first : NULL;
    }
    return n->type == DOM_ELEMENT ? n->first : NULL;
}

bool dom_serialize(const dom_node* node, bool outer, bool scripting, hbuf* out, hbuf* scratch) {
    // The walk keeps a stack of the elements it is inside (templates'
    // contents have no parent pointer back to their template).
    hbuf own = {0};
    hbuf* stack = scratch ? scratch : &own;
    uint32_t base = stack->len;
    bool ok = true;
    const dom_node* n;
    const dom_node* parent;
    if (outer) {
        n = node;
        parent = node->parent;
    } else {
        n = (node->type == DOM_DOCUMENT || node->type == DOM_FRAGMENT) ? node->first : kids(node);
        parent = node;
    }
    const dom_node* stop = outer ? node : NULL;  // the outer node: finish after it
    while (ok && n != NULL) {
        ok = node_start(out, n, parent, scripting);
        const dom_node* k = kids(n);
        if (ok && n->type == DOM_ELEMENT && !serializes_as_void(n) && k != NULL) {
            ok = hbuf_put_ptr(stack, parent) && hbuf_put_ptr(stack, n);
            parent = n;
            n = k;
            continue;
        }
        if (ok && n->type == DOM_ELEMENT && !serializes_as_void(n)) {
            ok = put(out, "</", 2) && put(out, n->name, n->name_len) && put(out, ">", 1);
        }
        // up until a node with a next sibling
        for (;;) {
            if (n == stop) {
                n = NULL;
                break;
            }
            if (n->next != NULL) {
                n = n->next;
                break;
            }
            if (stack->len == base) {
                n = NULL;
                break;
            }
            const dom_node* el = HBUF_PTRS(stack, const dom_node*)[HBUF_PTR_LEN(stack) - 1];
            parent = HBUF_PTRS(stack, const dom_node*)[HBUF_PTR_LEN(stack) - 2];
            stack->len -= 2 * sizeof(void*);
            ok = ok && put(out, "</", 2) && put(out, el->name, el->name_len) && put(out, ">", 1);
            n = el;
        }
    }
    stack->len = base;
    hbuf_free(&own);
    return ok && !out->failed && !stack->failed;
}

bool dom_serialize_document(const dom_node* doc, bool scripting, hbuf* out) {
    for (const dom_node* n = doc->first; n != NULL; n = n->next) {
        if (!dom_serialize(n, true, scripting, out, NULL)) {
            return false;
        }
        if (n->type == DOM_DOCTYPE && !put(out, "\n", 1)) {
            return false;
        }
    }
    return put(out, "\n", 1);
}
