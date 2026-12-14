// The AST as S-expressions: what the host test's selfcheck compares and
// what the browser port's `js` answer hashes. Iterative - a 1M-term `a+b+...`
// chain is a 1M-deep left spine, far past any thread's stack - and with
// fixed-size name tables, no pointer tables (ring3 images carry no
// relocations).

#include "js_int.h"

static const char node_names[JN_COUNT][16] = {
    [JN_PROGRAM] = "program", [JN_EMPTY] = "empty", [JN_BLOCK] = "block", [JN_EXPR_STMT] = "expr",
    [JN_VAR] = "var", [JN_DECLARATOR] = "decl", [JN_IF] = "if", [JN_FOR] = "for", [JN_FOR_IN] = "for-in",
    [JN_FOR_OF] = "for-of", [JN_WHILE] = "while", [JN_DO_WHILE] = "do", [JN_CONTINUE] = "continue",
    [JN_BREAK] = "break", [JN_RETURN] = "return", [JN_WITH] = "with", [JN_SWITCH] = "switch", [JN_CASE] = "case",
    [JN_LABELED] = "label", [JN_THROW] = "throw", [JN_TRY] = "try", [JN_DEBUGGER] = "debugger",
    [JN_FUNCTION] = "fn", [JN_CLASS] = "class", [JN_CLASS_ELEM] = "elem", [JN_IMPORT] = "import",
    [JN_IMPORT_SPEC] = "ispec", [JN_EXPORT_NAMED] = "export", [JN_EXPORT_DEFAULT] = "export-default",
    [JN_EXPORT_ALL] = "export-all", [JN_EXPORT_SPEC] = "espec", [JN_ATTRIBUTE] = "attr", [JN_IDENT] = "id",
    [JN_PRIVATE_NAME] = "#", [JN_NUMBER] = "num", [JN_BIGINT] = "bigint", [JN_STRING] = "str",
    [JN_TEMPLATE] = "tpl", [JN_TEMPLATE_ELEM] = "q", [JN_TAGGED] = "tagged", [JN_REGEXP] = "re", [JN_NULL] = "null",
    [JN_TRUE] = "true", [JN_FALSE] = "false", [JN_THIS] = "this", [JN_SUPER] = "super", [JN_ARRAY] = "array",
    [JN_HOLE] = "hole", [JN_OBJECT] = "obj", [JN_PROPERTY] = "prop", [JN_SPREAD] = "spread", [JN_UNARY] = "unary",
    [JN_UPDATE] = "update", [JN_BINARY] = "bin", [JN_LOGICAL] = "logic", [JN_ASSIGN] = "assign", [JN_CONDITIONAL] = "cond",
    [JN_CALL] = "call", [JN_NEW] = "new", [JN_MEMBER] = "member", [JN_CHAIN] = "chain", [JN_SEQUENCE] = "seq",
    [JN_YIELD] = "yield", [JN_AWAIT] = "await", [JN_META] = "meta", [JN_IMPORT_CALL] = "import()",
    [JN_ARRAY_PATTERN] = "apat", [JN_OBJECT_PATTERN] = "opat", [JN_ASSIGN_PATTERN] = "default", [JN_REST] = "rest",
};

static const char op_names[JT_DELETE + 1][12] = {
    [JT_INC] = "++", [JT_DEC] = "--", [JT_NOT] = "!", [JT_TILDE] = "~", [JT_COALESCE] = "??", [JT_OR] = "||",
    [JT_AND] = "&&", [JT_BITOR] = "|", [JT_BITXOR] = "^", [JT_BITAND] = "&", [JT_EQ] = "==", [JT_NE] = "!=",
    [JT_SEQ] = "===", [JT_SNE] = "!==", [JT_LT] = "<", [JT_GT] = ">", [JT_LE] = "<=", [JT_GE] = ">=",
    [JT_SHL] = "<<", [JT_SAR] = ">>", [JT_SHR] = ">>>", [JT_PLUS] = "+", [JT_MINUS] = "-", [JT_STAR] = "*",
    [JT_SLASH] = "/", [JT_PERCENT] = "%", [JT_EXP] = "**", [JT_ASSIGN] = "=", [JT_ADD_ASSIGN] = "+=",
    [JT_SUB_ASSIGN] = "-=", [JT_MUL_ASSIGN] = "*=", [JT_DIV_ASSIGN] = "/=", [JT_MOD_ASSIGN] = "%=",
    [JT_EXP_ASSIGN] = "**=", [JT_SHL_ASSIGN] = "<<=", [JT_SAR_ASSIGN] = ">>=", [JT_SHR_ASSIGN] = ">>>=",
    [JT_AND_ASSIGN] = "&=", [JT_OR_ASSIGN] = "|=", [JT_XOR_ASSIGN] = "^=", [JT_LAND_ASSIGN] = "&&=",
    [JT_LOR_ASSIGN] = "||=", [JT_COALESCE_ASSIGN] = "?\?=", [JT_IN] = "in", [JT_INSTANCEOF] = "instanceof",
    [JT_TYPEOF] = "typeof", [JT_VOID] = "void", [JT_DELETE] = "delete",
};

static const char var_kinds[5][12] = {"var", "let", "const", "using", "await-using"};
static const char elem_kinds[7][16] = {"method", "get", "set", "field", "accessor", "static-block", "constructor"};

static const struct {
    uint16_t f;
    char s[12];
} flag_names[] = {
    {JF_PAREN, " paren"}, {JF_COMPUTED, " computed"}, {JF_SHORTHAND, " shorthand"}, {JF_METHOD, " method"},
    {JF_OPTIONAL, " ?."}, {JF_PREFIX, " prefix"}, {JF_DELEGATE, " *"}, {JF_ASYNC, " async"},
    {JF_GENERATOR, " gen"}, {JF_ARROW, " arrow"}, {JF_STRICT, " strict"}, {JF_EXPR_BODY, " expr-body"},
    {JF_STATIC, " static"}, {JF_AWAIT, " await"}, {JF_DIRECTIVE, " directive"},
};

static void out(hbuf* b, const char* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    hbuf_push(b, s, n);
}

static void out_str(hbuf* b, const js_str* s) {
    static const char hex[] = "0123456789abcdef";
    hbuf_putc(b, '"');
    for (uint32_t i = 0; s && i < s->len; i++) {
        uint16_t u = s->u[i];
        if (u >= 32 && u < 127 && u != '"' && u != '\\') {
            hbuf_putc(b, (uint8_t) u);
        } else {
            char e[7] = {'\\', 'u', hex[u >> 12], hex[(u >> 8) & 15], hex[(u >> 4) & 15], hex[u & 15], 0};
            out(b, e);
        }
    }
    hbuf_putc(b, '"');
}

// "(name attrs flags" - everything before the children.
static void head(hbuf* b, const js_node* n, const uint8_t* src) {
    hbuf_putc(b, '(');
    out(b, n->type < JN_COUNT && node_names[n->type][0] ? node_names[n->type] : "?");
    switch (n->type) {
    case JN_IDENT: case JN_PRIVATE_NAME: case JN_LABELED: case JN_BREAK: case JN_CONTINUE:
        if (n->v.atom) {
            hbuf_putc(b, ' ');
            out(b, n->v.atom->s);
        }
        break;
    case JN_NUMBER: case JN_BIGINT:
        hbuf_putc(b, ' ');
        hbuf_push(b, src + n->v.raw.s, n->v.raw.e - n->v.raw.s);
        break;
    case JN_STRING: hbuf_putc(b, ' '); out_str(b, n->v.str); break;
    case JN_TEMPLATE_ELEM:
        hbuf_putc(b, ' ');
        if (n->v.tpl.cooked) out_str(b, n->v.tpl.cooked);
        else out(b, "undefined");
        hbuf_putc(b, ' ');
        out_str(b, n->v.tpl.raw);
        break;
    case JN_REGEXP: hbuf_putc(b, ' '); out_str(b, n->v.re.body); hbuf_putc(b, ' '); out_str(b, n->v.re.flags); break;
    case JN_UNARY: case JN_UPDATE: case JN_BINARY: case JN_LOGICAL: case JN_ASSIGN:
        hbuf_putc(b, ' ');
        out(b, n->op <= JT_DELETE && op_names[n->op][0] ? op_names[n->op] : "?");
        break;
    case JN_VAR: hbuf_putc(b, ' '); out(b, n->op < 5 ? var_kinds[n->op] : "?"); break;
    case JN_META: out(b, n->op == JK_TARGET ? " new.target" : " import.meta"); break;
    case JN_PROPERTY: if (n->op) out(b, n->op == JP_GET ? " get" : " set"); break;
    case JN_CLASS_ELEM: hbuf_putc(b, ' '); out(b, n->op < 7 ? elem_kinds[n->op] : "?"); break;
    }
    for (uint32_t i = 0; i < sizeof flag_names / sizeof *flag_names; i++)
        if (n->flags & flag_names[i].f) out(b, flag_names[i].s);
}

static const js_node* kid(const js_node* n, int i) {
    return i == 0 ? n->a : i == 1 ? n->b : i == 2 ? n->c : n->d;
}

typedef struct {
    const js_node* n;
    const js_node* c;  // the list element being dumped (a child with siblings), or NULL
    int8_t i;          // the next child to start
    int8_t last;       // the last non-NULL child
    uint8_t started;
} frame;

static bool push(hbuf* st, const js_node* n) {
    frame f = {n, 0, 0, -1, 0};
    return hbuf_push(st, &f, sizeof f);
}

// One node and its subtree: "(name ... child child [list elements])", a
// NULL child as "_".
static bool dump_node(hbuf* b, hbuf* st, const js_node* root, const uint8_t* src) {
    st->len = 0;
    if (!push(st, root)) return false;
    while (st->len) {
        frame* f = (frame*) (st->p + st->len) - 1;
        if (!f->started) {
            f->started = 1;
            if (!f->n) {
                hbuf_putc(b, '_');
                st->len -= sizeof(frame);
                continue;
            }
            head(b, f->n, src);
            f->last = 3;
            while (f->last >= 0 && !kid(f->n, f->last)) f->last--;
        } else if (f->c) {  // back from a list element
            f->c = f->c->next;
            if (f->c) {
                hbuf_putc(b, ' ');
                if (!push(st, f->c)) return false;
                continue;
            }
            hbuf_putc(b, ']');
        }
        if (f->i > f->last) {
            hbuf_putc(b, ')');
            st->len -= sizeof(frame);
            continue;
        }
        const js_node* k = kid(f->n, f->i++);
        hbuf_putc(b, ' ');
        if (k && k->next) {
            hbuf_putc(b, '[');
            f->c = k;
        } else {
            f->c = 0;
        }
        if (!push(st, k)) return false;
    }
    return true;
}

bool js_dump(const js_program* prog, const uint8_t* src, hbuf* out) {
    hbuf st = {0};
    bool ok = true;
    for (const js_node* c = prog->root ? prog->root->a : 0; c && ok; c = c->next) {
        if (c != prog->root->a) hbuf_putc(out, ' ');
        ok = dump_node(out, &st, c, src);
    }
    hbuf_free(&st);
    return ok && !out->failed;
}
