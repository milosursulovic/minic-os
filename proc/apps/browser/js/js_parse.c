// The ECMAScript parser: scripts and modules to the AST of js.h, with every
// early error of ECMA-262 (Annex B's relaxations in sloppy scripts:
// labelled and if-body function declarations, duplicate block functions,
// `var` redeclaring a simple catch parameter, legacy octal, HTML comments).
//
// Recursive descent; cover grammars (arrow parameters, destructuring
// assignment, async arrow heads) are parsed as expressions and converted,
// with the errors that only count in one reading kept aside until it is
// known (js_derr). Declarations go into one hash over (scope, name); labels
// mark their atoms, so nothing is quadratic in the number of names.

#include "js_int.h"

#define MAX_DEPTH 1500

// scope flags
#define SC_TOP           0x001
#define SC_FUNCTION      0x002
#define SC_ASYNC         0x004
#define SC_GENERATOR     0x008
#define SC_ARROW         0x010
#define SC_SIMPLE_CATCH  0x020
#define SC_SUPER         0x040
#define SC_DIRECT_SUPER  0x080
#define SC_STATIC_BLOCK  0x100
#define SC_FIELD_INIT    0x200
#define SC_VAR (SC_TOP | SC_FUNCTION | SC_STATIC_BLOCK)

struct js_scope {
    uint32_t flags;
    uint32_t id;
    js_scope* up;
};

struct js_class_ctx {
    js_class_ctx* up;
    uint32_t id;
    hbuf used;  // js_node* private names referenced
};

// declaration flags in a scope
#define D_VAR   1  // a var-scoped name declared in or through this scope
#define D_LEX   2  // a lexical declaration
#define D_FUNC  4  // a sloppy plain function declaration in a block
#define D_CATCH 8  // a simple catch parameter
#define D_ANY   (D_VAR | D_LEX | D_FUNC | D_CATCH)

// private name flags
#define PN_PLAIN 1
#define PN_IGET  2
#define PN_ISET  4
#define PN_SGET  8
#define PN_SSET  16

enum { BIND_NONE, BIND_VAR, BIND_LEXICAL, BIND_FUNCTION, BIND_SIMPLE_CATCH, BIND_OUTSIDE };

// statement contexts
#define CTX_IF    1
#define CTX_LABEL 2
#define CTX_OTHER 4

// function parse flags
#define FN_STATEMENT 1
#define FN_HANGING   2
#define FN_NULLABLE  4

// Errors that only count in one reading of a cover grammar (positions + 1).
typedef struct {
    uint32_t shorthand_assign;  // {a = 1}: only in a pattern
    uint32_t trailing_comma;    // [...a,]: never in a pattern
    uint32_t paren_assign;      // ([a]) = 1
    uint32_t paren_bind;        // ((a)) => 1
    uint32_t double_proto;      // {__proto__: 1, __proto__: 2}: only in a pattern
} js_derr;

typedef struct {
    js_node* head;
    js_node* tail;
    uint32_t count;
} nlist;

static void push(nlist* l, js_node* n) {
    if (!n) return;
    n->next = 0;
    if (l->tail) l->tail->next = n;
    else l->head = n;
    l->tail = n;
    l->count++;
}

// ---- tokens ----

static void next(js_parser* p) {
    jl_next(p);
}

static bool at(js_parser* p, int t) {
    return p->tok.type == t;
}

static void error_at(js_parser* p, uint32_t pos, const char* msg) {
    jl_error(p, pos, msg);
}

static void unexpected(js_parser* p) {
    if (p->tok.type == JT_EOF && !p->failed) error_at(p, p->tok.pos, "unexpected end of input");
    else error_at(p, p->tok.pos, "unexpected token");
}

static bool eat(js_parser* p, int t) {
    if (p->tok.type != t) return false;
    next(p);
    return true;
}

static void expect(js_parser* p, int t) {
    if (!eat(p, t)) unexpected(p);
}

// A keyword or contextual word written without escapes.
static bool is_kw(js_parser* p, int kw) {
    return p->tok.type == JT_NAME && p->tok.atom->kw == kw && !p->tok.escaped;
}

static bool eat_kw(js_parser* p, int kw) {
    if (!is_kw(p, kw)) return false;
    next(p);
    return true;
}

static void expect_kw(js_parser* p, int kw) {
    if (!eat_kw(p, kw)) unexpected(p);
}

static bool can_insert_semicolon(js_parser* p) {
    return p->tok.type == JT_EOF || p->tok.type == JT_RBRACE || p->tok.nl_before;
}

static void semicolon(js_parser* p) {
    if (!eat(p, JT_SEMI) && !can_insert_semicolon(p)) unexpected(p);
}

typedef struct {
    uint32_t pos, prev_end;
    bool line_start;
    js_token tok;
} lexsave;

static void save(js_parser* p, lexsave* s) {
    s->pos = p->pos;
    s->prev_end = p->prev_end;
    s->line_start = p->line_start;
    s->tok = p->tok;
}

static void restore(js_parser* p, lexsave* s) {
    if (p->failed) return;
    p->pos = s->pos;
    p->prev_end = s->prev_end;
    p->line_start = s->line_start;
    p->tok = s->tok;
}

// The token after the current one.
static js_token peek(js_parser* p) {
    lexsave s;
    save(p, &s);
    next(p);
    js_token t = p->tok;
    restore(p, &s);
    return t;
}

static bool tok_is_kw(const js_token* t, int kw) {
    return t->type == JT_NAME && t->atom->kw == kw && !t->escaped;
}

// ---- nodes ----

static js_node* node(js_parser* p, int type, uint32_t pos) {
    js_node* n = jl_alloc(p, sizeof(js_node));
    if (!n) {
        static js_node dummy;  // keeps callers simple after out of memory; never kept
        dummy = (js_node) {0};
        return &dummy;
    }
    n->type = (uint8_t) type;
    n->pos = pos;
    n->end = pos;
    return n;
}

static js_node* finish(js_parser* p, js_node* n) {
    n->end = p->prev_end;
    return n;
}

static bool atom_is(js_atom* a, int kw) {
    return a && a->kw == kw;
}

// ---- scopes and declarations ----

static void enter_scope(js_parser* p, js_scope* s, uint32_t flags) {
    s->flags = flags;
    s->id = ++p->next_scope_id;
    s->up = p->scope;
    p->scope = s;
}

static void exit_scope(js_parser* p) {
    p->scope = p->scope->up;
}

static js_scope* var_scope(js_parser* p) {
    js_scope* s = p->scope;
    while (s && !(s->flags & (SC_VAR | SC_FIELD_INIT))) s = s->up;
    return s;
}

static js_scope* this_scope(js_parser* p) {
    js_scope* s = p->scope;
    while (s && (!(s->flags & (SC_VAR | SC_FIELD_INIT)) || (s->flags & SC_ARROW))) s = s->up;
    return s;
}

static bool in_function(js_parser* p) {
    js_scope* s = var_scope(p);
    return s && (s->flags & SC_FUNCTION);
}

static bool in_generator(js_parser* p) {
    js_scope* s = var_scope(p);
    return s && (s->flags & SC_GENERATOR);
}

static bool in_async(js_parser* p) {
    js_scope* s = var_scope(p);
    return s && (s->flags & SC_ASYNC);
}

static bool in_static_block(js_parser* p) {
    js_scope* s = var_scope(p);
    return s && (s->flags & SC_STATIC_BLOCK);
}

static bool can_await(js_parser* p) {
    for (js_scope* s = p->scope; s; s = s->up) {
        if (s->flags & (SC_STATIC_BLOCK | SC_FIELD_INIT)) return false;
        if (s->flags & SC_FUNCTION) return (s->flags & SC_ASYNC) != 0;
    }
    return p->module;
}

static bool allow_super(js_parser* p) {
    js_scope* s = this_scope(p);
    if (s && (s->flags & SC_TOP)) return p->eval_super;
    return s && (s->flags & SC_SUPER);
}

static bool allow_direct_super(js_parser* p) {
    js_scope* s = this_scope(p);
    return s && (s->flags & SC_DIRECT_SUPER);
}

static bool allow_new_target(js_parser* p) {
    for (js_scope* s = p->scope; s; s = s->up)
        if ((s->flags & (SC_STATIC_BLOCK | SC_FIELD_INIT)) || ((s->flags & SC_FUNCTION) && !(s->flags & SC_ARROW))) return true;
    return p->eval_new_target;
}

static bool functions_as_var(js_parser* p, js_scope* s) {
    return (s->flags & (SC_FUNCTION | SC_STATIC_BLOCK)) || (!p->module && (s->flags & SC_TOP));
}

static uint32_t decl_hash(uint32_t id, js_atom* a) {
    return (a->hash ^ (id * 0x9E3779B1u)) * 0x85EBCA6Bu;
}

// The declaration flags of atom in scope id; with add, creates the entry.
static js_decl* decl_find(js_parser* p, uint32_t id, js_atom* a, bool add) {
    if (add && (p->decl_count + 1) * 2 > p->decl_cap) {
        uint32_t ncap = p->decl_cap ? p->decl_cap * 2 : 256;
        js_decl* nd = jl_alloc(p, (uint64_t) ncap * sizeof(js_decl));
        if (!nd) return 0;
        for (uint32_t i = 0; i < p->decl_cap; i++) {
            js_decl* d = &p->decls[i];
            if (!d->atom) continue;
            uint32_t j = decl_hash(d->scope, d->atom) & (ncap - 1);
            while (nd[j].atom) j = (j + 1) & (ncap - 1);
            nd[j] = *d;
        }
        p->decls = nd;  // the old table stays in the arena
        p->decl_cap = ncap;
    }
    if (!p->decl_cap) return 0;
    uint32_t j = decl_hash(id, a) & (p->decl_cap - 1);
    for (;;) {
        js_decl* d = &p->decls[j];
        if (!d->atom) break;
        if (d->atom == a && d->scope == id) return d;
        j = (j + 1) & (p->decl_cap - 1);
    }
    if (!add) return 0;
    js_decl* d = &p->decls[j];
    d->atom = a;
    d->scope = id;
    d->flags = 0;
    p->decl_count++;
    return d;
}

static uint32_t decl_flags(js_parser* p, js_scope* s, js_atom* a) {
    js_decl* d = decl_find(p, s->id, a, false);
    return d ? d->flags : 0;
}

static void decl_add(js_parser* p, js_scope* s, js_atom* a, uint32_t f) {
    js_decl* d = decl_find(p, s->id, a, true);
    if (d) d->flags |= f;
}

static void declare(js_parser* p, js_atom* a, int kind, uint32_t pos) {
    js_scope* s = p->scope;
    bool redeclared = false;
    if (kind == BIND_LEXICAL) {
        redeclared = (decl_flags(p, s, a) & D_ANY) != 0;
        decl_add(p, s, a, D_LEX);
    } else if (kind == BIND_SIMPLE_CATCH) {
        decl_add(p, s, a, D_CATCH);
    } else if (kind == BIND_FUNCTION) {
        uint32_t f = decl_flags(p, s, a);
        redeclared = functions_as_var(p, s) ? (f & (D_LEX | D_CATCH)) != 0 : (f & (D_LEX | D_VAR | D_CATCH)) != 0;
        decl_add(p, s, a, D_FUNC);
    } else if (kind == BIND_VAR) {
        for (; s; s = s->up) {
            uint32_t f = decl_flags(p, s, a);
            if ((f & D_LEX) || (!functions_as_var(p, s) && (f & D_FUNC))) redeclared = true;
            decl_add(p, s, a, D_VAR);
            if (s->flags & SC_VAR) break;
        }
    }
    if (redeclared) error_at(p, pos, "identifier has already been declared");
}

// ---- identifiers ----

static bool is_strict_reserved(int kw) {
    return kw == JK_YIELD || (kw >= JK_LET && kw <= JK_PUBLIC);
}

static bool is_reserved(int kw) {
    return kw >= JK_BREAK && kw <= JK_WITH;
}

static void check_unreserved(js_parser* p, js_atom* a, uint32_t pos) {
    int kw = a->kw;
    if (!kw) return;
    if (kw == JK_YIELD && in_generator(p)) error_at(p, pos, "cannot use 'yield' as an identifier inside a generator");
    else if (kw == JK_AWAIT && in_async(p)) error_at(p, pos, "cannot use 'await' as an identifier inside an async function");
    else if (kw == JK_ARGUMENTS && this_scope(p) &&
             ((this_scope(p)->flags & SC_FIELD_INIT) || ((this_scope(p)->flags & SC_TOP) && p->eval_no_args)))
        error_at(p, pos, "cannot use 'arguments' in a class field initializer");
    else if ((kw == JK_ARGUMENTS || kw == JK_AWAIT) && in_static_block(p))
        error_at(p, pos, "cannot use 'arguments' or 'await' in a class static block");
    else if (is_reserved(kw)) error_at(p, pos, "unexpected reserved word");
    else if (kw == JK_AWAIT && p->module) error_at(p, pos, "cannot use 'await' as an identifier in a module");
    else if (p->strict && is_strict_reserved(kw)) error_at(p, pos, "unexpected strict mode reserved word");
}

// An identifier reference or binding identifier.
static js_node* parse_ident(js_parser* p) {
    if (!at(p, JT_NAME)) {
        unexpected(p);
        js_node* n = node(p, JN_IDENT, p->tok.pos);
        n->v.atom = p->kw_atoms[JK_OF];  // a stand-in: the parse has failed already
        return n;
    }
    js_node* n = node(p, JN_IDENT, p->tok.pos);
    n->v.atom = p->tok.atom;
    next(p);
    finish(p, n);
    check_unreserved(p, n->v.atom, n->pos);
    if (atom_is(n->v.atom, JK_AWAIT) && !p->await_ident_pos) p->await_ident_pos = n->pos + 1;
    return n;
}

// An IdentifierName (property names, member names): any name, keywords too.
static js_node* parse_ident_name(js_parser* p) {
    js_node* n = node(p, JN_IDENT, p->tok.pos);
    n->v.atom = p->kw_atoms[JK_OF];
    if (!at(p, JT_NAME)) {
        unexpected(p);
        return n;
    }
    n->v.atom = p->tok.atom;
    next(p);
    return finish(p, n);
}

// ---- private names ----

static js_node* parse_private_name(js_parser* p) {
    js_node* n = node(p, JN_PRIVATE_NAME, p->tok.pos);
    n->v.atom = p->tok.atom;
    expect(p, JT_PRIVATE);
    finish(p, n);
    if (!p->cls) error_at(p, n->pos, "private name used outside a class");
    else hbuf_put_ptr(&p->cls->used, n);
    return n;
}

static void declare_private(js_parser* p, js_node* key, int kind, bool is_static) {
    js_decl* d = decl_find(p, p->cls->id, key->v.atom, true);
    if (!d) return;
    uint32_t want = kind == JC_GET ? (is_static ? PN_SGET : PN_IGET)
                  : kind == JC_SET ? (is_static ? PN_SSET : PN_ISET) : PN_PLAIN;
    uint32_t have = d->flags;
    if (!have) d->flags = want;
    else if ((have == PN_IGET && want == PN_ISET) || (have == PN_ISET && want == PN_IGET) ||
             (have == PN_SGET && want == PN_SSET) || (have == PN_SSET && want == PN_SGET))
        d->flags = PN_PLAIN;
    else error_at(p, key->pos, "private name has already been declared");
}

static void exit_class(js_parser* p, js_class_ctx* c) {
    js_node** used = HBUF_PTRS(&c->used, js_node*);
    uint32_t n = HBUF_PTR_LEN(&c->used);
    for (uint32_t i = 0; i < n && !p->failed; i++) {
        if (decl_find(p, c->id, used[i]->v.atom, false)) continue;
        if (c->up) hbuf_put_ptr(&c->up->used, used[i]);
        else error_at(p, used[i]->pos, "undeclared private name");
    }
    if (c->used.failed || (c->up && c->up->used.failed)) error_at(p, p->tok.pos, "out of memory");
    hbuf_free(&c->used);
    p->cls = c->up;
}

// ---- labels ----

static bool push_label(js_parser* p, js_atom* a, uint32_t pos) {
    if (a->label > p->label_base) {
        error_at(p, pos, "label has already been declared");
        return false;
    }
    if (p->label_count == p->label_cap) {
        uint32_t ncap = p->label_cap ? p->label_cap * 2 : 16;
        js_label* nl = jl_alloc(p, (uint64_t) ncap * sizeof(js_label));
        if (!nl) return false;
        for (uint32_t i = 0; i < p->label_count; i++) nl[i] = p->labels[i];
        p->labels = nl;
        p->label_cap = ncap;
    }
    js_label* l = &p->labels[p->label_count++];
    l->atom = a;
    l->prev_mark = a->label;
    l->loop = false;
    a->label = p->label_count;
    return true;
}

static void pop_label(js_parser* p) {
    js_label* l = &p->labels[--p->label_count];
    l->atom->label = l->prev_mark;
}

// Saved per function (and static block / field initializer): labels,
// loops and switches don't cross them.
typedef struct {
    uint32_t label_base, in_loop, in_switch;
} fnsave;

static void enter_fn_labels(js_parser* p, fnsave* s) {
    s->label_base = p->label_base;
    s->in_loop = p->in_loop;
    s->in_switch = p->in_switch;
    p->label_base = p->label_count;
    p->in_loop = p->in_switch = 0;
}

static void exit_fn_labels(js_parser* p, fnsave* s) {
    p->label_base = s->label_base;
    p->in_loop = s->in_loop;
    p->in_switch = s->in_switch;
}

// ---- patterns ----

static void check_pattern_errors(js_parser* p, js_derr* d, bool is_assign) {
    if (!d) return;
    if (d->trailing_comma) error_at(p, d->trailing_comma - 1, "comma is not permitted after the rest element");
    uint32_t parens = is_assign ? d->paren_assign : d->paren_bind;
    if (parens) error_at(p, parens - 1, is_assign ? "invalid assignment target" : "invalid destructuring target");
}

// With and_throw false: whether there are errors (without raising them).
static bool check_expression_errors(js_parser* p, js_derr* d, bool and_throw) {
    if (!d) return false;
    if (!and_throw) return d->shorthand_assign || d->double_proto;
    if (d->shorthand_assign) error_at(p, d->shorthand_assign - 1, "invalid shorthand property initializer");
    if (d->double_proto) error_at(p, d->double_proto - 1, "duplicate __proto__ property");
    return false;
}

// Annex B (web compatibility): in sloppy code a call may be the target of
// `=`, a compound (not logical) assignment, ++/-- and a for-in/of head - a
// ReferenceError at run time, not a SyntaxError.
static bool web_call_target(js_parser* p, js_node* e) {
    return e->type == JN_CALL && !p->strict;
}

static void check_lval_simple(js_parser* p, js_node* e, int bind) {
    if (p->failed) return;
    bool is_bind = bind != BIND_NONE;
    switch (e->type) {
    case JN_IDENT: {
        int kw = e->v.atom->kw;
        if (p->strict && (kw == JK_EVAL || kw == JK_ARGUMENTS || is_strict_reserved(kw)))
            error_at(p, e->pos, is_bind ? "invalid binding in strict mode" : "invalid assignment target in strict mode");
        if (is_bind) {
            if (bind == BIND_LEXICAL && kw == JK_LET) error_at(p, e->pos, "let is disallowed as a lexically bound name");
            if (bind != BIND_OUTSIDE) declare(p, e->v.atom, bind, e->pos);
        }
        break;
    }
    case JN_CHAIN:
        error_at(p, e->pos, "optional chaining cannot appear in left-hand side");
        break;
    case JN_MEMBER:
        if (is_bind) error_at(p, e->pos, "invalid binding target");
        break;
    default:
        error_at(p, e->pos, is_bind ? "invalid binding target" : "invalid assignment target");
    }
}

static void check_lval_pattern(js_parser* p, js_node* e, int bind);

static void check_lval_inner(js_parser* p, js_node* e, int bind) {
    switch (e->type) {
    case JN_PROPERTY: check_lval_inner(p, e->b, bind); break;
    case JN_ASSIGN_PATTERN: check_lval_pattern(p, e->a, bind); break;
    case JN_REST: check_lval_pattern(p, e->a, bind); break;
    default: check_lval_pattern(p, e, bind);
    }
}

static void check_lval_pattern(js_parser* p, js_node* e, int bind) {
    if (p->failed) return;
    if (e->type == JN_OBJECT_PATTERN) {
        for (js_node* c = e->a; c; c = c->next) check_lval_inner(p, c, bind);
    } else if (e->type == JN_ARRAY_PATTERN) {
        for (js_node* c = e->a; c; c = c->next)
            if (c->type != JN_HOLE) check_lval_inner(p, c, bind);
    } else {
        check_lval_simple(p, e, bind);
    }
}

static void to_assignable(js_parser* p, js_node* n, bool binding, js_derr* d);

static void to_assignable_list(js_parser* p, js_node* list, bool binding) {
    for (js_node* c = list; c; c = c->next)
        if (c->type != JN_HOLE) to_assignable(p, c, binding, 0);
}

static void to_assignable(js_parser* p, js_node* n, bool binding, js_derr* d) {
    if (p->failed) return;
    if ((n->flags & JF_PAREN) && n->type != JN_IDENT && n->type != JN_MEMBER) {
        error_at(p, n->pos, "invalid assignment target");
        return;
    }
    if (binding && (n->flags & JF_PAREN)) {
        error_at(p, n->pos, "invalid destructuring target");
        return;
    }
    switch (n->type) {
    case JN_IDENT:
        if (in_async(p) && atom_is(n->v.atom, JK_AWAIT)) error_at(p, n->pos, "cannot use 'await' as an identifier inside an async function");
        break;
    case JN_OBJECT_PATTERN: case JN_ARRAY_PATTERN: case JN_ASSIGN_PATTERN: case JN_REST:
        break;
    case JN_OBJECT:
        n->type = JN_OBJECT_PATTERN;
        check_pattern_errors(p, d, true);
        for (js_node* prop = n->a; prop; prop = prop->next) {
            if (prop->type == JN_SPREAD) {
                prop->type = JN_REST;
                to_assignable(p, prop->a, binding, 0);
                if (prop->a->type == JN_ARRAY_PATTERN || prop->a->type == JN_OBJECT_PATTERN)
                    error_at(p, prop->a->pos, "invalid rest element");
            } else if (prop->type == JN_REST) {
                // from a binding pattern already
            } else {
                if (prop->op != JP_INIT || (prop->flags & JF_METHOD)) {
                    error_at(p, prop->a->pos, "invalid destructuring target");
                    return;
                }
                to_assignable(p, prop->b, binding, 0);
            }
        }
        break;
    case JN_ARRAY:
        n->type = JN_ARRAY_PATTERN;
        check_pattern_errors(p, d, true);
        for (js_node* c = n->a; c; c = c->next) {
            if (c->type == JN_HOLE) continue;
            if (c->type == JN_SPREAD) {
                c->type = JN_REST;
                to_assignable(p, c->a, binding, 0);
                if (c->a->type == JN_ASSIGN_PATTERN) error_at(p, c->a->pos, "rest elements cannot have a default value");
            } else {
                to_assignable(p, c, binding, 0);
            }
        }
        break;
    case JN_SPREAD:
        n->type = JN_REST;
        to_assignable(p, n->a, binding, 0);
        if (n->a->type == JN_ASSIGN_PATTERN) error_at(p, n->a->pos, "rest elements cannot have a default value");
        break;
    case JN_ASSIGN:
        if (n->op != JT_ASSIGN) {
            error_at(p, n->pos, "invalid destructuring target");
            return;
        }
        n->type = JN_ASSIGN_PATTERN;
        to_assignable(p, n->a, binding, 0);
        break;
    case JN_CHAIN:
        error_at(p, n->pos, "optional chaining cannot appear in left-hand side");
        return;
    case JN_MEMBER:
        if (!binding) break;
        // fall through
    default:
        error_at(p, n->pos, "invalid assignment target");
        return;
    }
    if (n->type != JN_OBJECT_PATTERN && n->type != JN_ARRAY_PATTERN) check_pattern_errors(p, d, true);
}

// The bound names of a pattern, in order (for parameters).
typedef void (*name_fn)(js_parser* p, js_node* id, void* ctx);

static void bound_names(js_parser* p, js_node* e, name_fn fn, void* ctx) {
    // patterns nest at most MAX_DEPTH deep (the parser's limit), so recursion is bounded
    if (!e || p->failed) return;
    switch (e->type) {
    case JN_IDENT: fn(p, e, ctx); break;
    case JN_OBJECT_PATTERN:
        for (js_node* c = e->a; c; c = c->next) bound_names(p, c->type == JN_PROPERTY ? c->b : c, fn, ctx);
        break;
    case JN_ARRAY_PATTERN:
        for (js_node* c = e->a; c; c = c->next) bound_names(p, c, fn, ctx);
        break;
    case JN_ASSIGN_PATTERN: bound_names(p, e->a, fn, ctx); break;
    case JN_REST: bound_names(p, e->a, fn, ctx); break;
    default: break;
    }
}

static bool is_simple_params(js_node* params) {
    for (js_node* c = params; c; c = c->next)
        if (c->type != JN_IDENT) return false;
    return true;
}

// ---- expressions ----

static js_node* parse_maybe_assign(js_parser* p, int for_init, js_derr* d);
static js_node* parse_maybe_unary(js_parser* p, js_derr* d, bool saw_unary, bool inc_dec, int for_init);
static js_node* parse_expr_atom(js_parser* p, js_derr* d, int for_init, bool for_new);
static js_node* parse_subscripts(js_parser* p, js_node* base, uint32_t start, bool no_calls, int for_init);
static js_node* parse_function(js_parser* p, js_node* n, int fl, bool is_async, int for_init, int ctx);
static js_node* parse_class(js_parser* p, bool statement, bool nullable);
static js_node* parse_method(js_parser* p, bool is_gen, bool is_async, bool direct_super);
static js_node* parse_arrow(js_parser* p, js_node* n, js_node* params, bool is_async, int for_init);
static js_node* parse_binding_atom(js_parser* p);
static js_node* parse_binding_list(js_parser* p, int close, bool allow_empty, bool allow_trailing);
static js_node* parse_template(js_parser* p, bool tagged);
static js_node* parse_obj(js_parser* p, bool is_pattern, js_derr* d);

static bool too_deep(js_parser* p) {
    if (p->depth > MAX_DEPTH) {
        error_at(p, p->tok.pos, "too deeply nested");
        return true;
    }
    return false;
}

static bool is_arrow(js_node* n) {
    return n->type == JN_FUNCTION && (n->flags & JF_ARROW) && !(n->flags & JF_PAREN);
}

static js_node* parse_expression(js_parser* p, int for_init, js_derr* d) {
    uint32_t start = p->tok.pos;
    js_node* e = parse_maybe_assign(p, for_init, d);
    if (!at(p, JT_COMMA)) return e;
    js_node* seq = node(p, JN_SEQUENCE, start);
    nlist l = {0};
    push(&l, e);
    while (eat(p, JT_COMMA) && !p->failed) push(&l, parse_maybe_assign(p, for_init, d));
    seq->a = l.head;
    return finish(p, seq);
}

static void check_yield_await_in_params(js_parser* p) {
    if (p->yield_pos && (!p->await_pos || p->yield_pos < p->await_pos))
        error_at(p, p->yield_pos - 1, "yield expression cannot be a default value");
    if (p->await_pos) error_at(p, p->await_pos - 1, "await expression cannot be a default value");
}

static bool starts_expr(js_parser* p) {
    switch (p->tok.type) {
    case JT_NAME:
        return !(is_kw(p, JK_IN) || is_kw(p, JK_INSTANCEOF));
    case JT_PRIVATE: case JT_NUM: case JT_BIGINT: case JT_STRING: case JT_TEMPLATE:
    case JT_LBRACE: case JT_LPAREN: case JT_LBRACKET: case JT_PLUS: case JT_MINUS:
    case JT_NOT: case JT_TILDE: case JT_INC: case JT_DEC: case JT_SLASH: case JT_DIV_ASSIGN:
        return true;
    }
    return false;
}

static js_node* parse_yield(js_parser* p, int for_init) {
    if (!p->yield_pos) p->yield_pos = p->tok.pos + 1;
    js_node* n = node(p, JN_YIELD, p->tok.pos);
    next(p);
    if (at(p, JT_SEMI) || can_insert_semicolon(p) || (!at(p, JT_STAR) && !starts_expr(p))) return finish(p, n);
    if (eat(p, JT_STAR)) n->flags |= JF_DELEGATE;
    n->a = parse_maybe_assign(p, for_init, 0);
    return finish(p, n);
}

static bool is_assign_tok(int t) {
    return t >= JT_ASSIGN && t <= JT_COALESCE_ASSIGN;
}

static js_node* parse_maybe_conditional(js_parser* p, int for_init, js_derr* d);

static js_node* parse_maybe_assign(js_parser* p, int for_init, js_derr* d) {
    p->depth++;
    if (too_deep(p)) {
        p->depth--;
        return node(p, JN_NULL, p->tok.pos);
    }
    js_node* r;
    if (is_kw(p, JK_YIELD) && in_generator(p)) {
        r = parse_yield(p, for_init);
        p->depth--;
        return r;
    }
    js_derr local = {0};
    bool own = !d;
    uint32_t old_trailing = 0, old_proto = 0;
    if (d) {
        old_trailing = d->trailing_comma;
        old_proto = d->double_proto;
        d->trailing_comma = 0;
    } else {
        d = &local;
    }
    uint32_t start = p->tok.pos;
    if (at(p, JT_LPAREN) || at(p, JT_NAME)) {
        p->potential_arrow_at = start + 1;
        p->potential_arrow_for_await = for_init == 2;
    }
    js_node* left = parse_maybe_conditional(p, for_init, d);
    if (is_assign_tok(p->tok.type) && !p->failed) {
        int op = p->tok.type;
        bool logical = op == JT_LAND_ASSIGN || op == JT_LOR_ASSIGN || op == JT_COALESCE_ASSIGN;
        bool web_call = !logical && web_call_target(p, left);
        if (op == JT_ASSIGN && !web_call) to_assignable(p, left, false, d);
        if (!own) d->trailing_comma = d->double_proto = 0;
        if (d->shorthand_assign >= left->pos + 1) d->shorthand_assign = 0;
        if (web_call) {
            // checked by web_call_target
        } else if (op == JT_ASSIGN) {
            check_lval_pattern(p, left, BIND_NONE);
        } else {
            check_lval_simple(p, left, BIND_NONE);
        }
        js_node* n = node(p, JN_ASSIGN, start);
        n->op = (uint8_t) op;
        n->a = left;
        next(p);
        n->b = parse_maybe_assign(p, for_init, 0);
        if (old_proto) d->double_proto = old_proto;
        p->depth--;
        return finish(p, n);
    }
    if (own) check_expression_errors(p, d, true);
    if (old_trailing) d->trailing_comma = old_trailing;
    p->depth--;
    return left;
}

// binary operator precedence; 0: not a binary operator
static int binop(js_parser* p, int* op) {
    int t = p->tok.type;
    if (t == JT_NAME) {
        if (is_kw(p, JK_IN)) t = JT_IN;
        else if (is_kw(p, JK_INSTANCEOF)) t = JT_INSTANCEOF;
        else return 0;
    }
    *op = t;
    switch (t) {
    case JT_COALESCE: case JT_OR: return 1;
    case JT_AND: return 2;
    case JT_BITOR: return 3;
    case JT_BITXOR: return 4;
    case JT_BITAND: return 5;
    case JT_EQ: case JT_NE: case JT_SEQ: case JT_SNE: return 6;
    case JT_LT: case JT_GT: case JT_LE: case JT_GE: case JT_IN: case JT_INSTANCEOF: return 7;
    case JT_SHL: case JT_SAR: case JT_SHR: return 8;
    case JT_PLUS: case JT_MINUS: return 9;
    case JT_STAR: case JT_SLASH: case JT_PERCENT: return 10;
    }
    return 0;
}

static js_node* parse_expr_op(js_parser* p, js_node* left, uint32_t left_start, int min_prec, int for_init) {
    for (;;) {
        int op = 0;
        int prec = binop(p, &op);
        if (!prec || (for_init && op == JT_IN) || prec <= min_prec || p->failed) return left;
        bool logical = op == JT_OR || op == JT_AND;
        bool coalesce = op == JT_COALESCE;
        if (coalesce) prec = 2;
        next(p);
        uint32_t rstart = p->tok.pos;
        js_node* right = parse_expr_op(p, parse_maybe_unary(p, 0, false, false, for_init), rstart, prec, for_init);
        if (right->type == JN_PRIVATE_NAME) error_at(p, right->pos, "unexpected private name");
        js_node* n = node(p, logical || coalesce ? JN_LOGICAL : JN_BINARY, left_start);
        n->op = (uint8_t) op;
        n->a = left;
        n->b = right;
        finish(p, n);
        if ((logical && at(p, JT_COALESCE)) || (coalesce && (at(p, JT_OR) || at(p, JT_AND))))
            error_at(p, p->tok.pos, "cannot mix ?? with && or || without parentheses");
        left = n;
    }
}

static js_node* parse_expr_ops(js_parser* p, int for_init, js_derr* d) {
    uint32_t start = p->tok.pos;
    js_node* e = parse_maybe_unary(p, d, false, false, for_init);
    if (check_expression_errors(p, d, false)) return e;
    if (is_arrow(e) && e->pos == start) return e;
    return parse_expr_op(p, e, start, 0, for_init);
}

static js_node* parse_maybe_conditional(js_parser* p, int for_init, js_derr* d) {
    uint32_t start = p->tok.pos;
    js_node* e = parse_expr_ops(p, for_init, d);
    if (check_expression_errors(p, d, false)) return e;
    if (is_arrow(e)) return e;
    if (!eat(p, JT_QUESTION)) return e;
    js_node* n = node(p, JN_CONDITIONAL, start);
    n->a = e;
    n->b = parse_maybe_assign(p, 0, 0);
    expect(p, JT_COLON);
    n->c = parse_maybe_assign(p, for_init, 0);
    return finish(p, n);
}

static bool is_private_access(js_node* n) {
    if (n->type == JN_CHAIN) n = n->a;
    return n->type == JN_MEMBER && n->b && n->b->type == JN_PRIVATE_NAME;
}

static js_node* parse_await(js_parser* p, int for_init) {
    if (!p->await_pos) p->await_pos = p->tok.pos + 1;
    js_node* n = node(p, JN_AWAIT, p->tok.pos);
    next(p);
    n->a = parse_maybe_unary(p, 0, true, false, for_init);
    return finish(p, n);
}

static int prefix_op(js_parser* p) {
    switch (p->tok.type) {
    case JT_PLUS: case JT_MINUS: case JT_NOT: case JT_TILDE: case JT_INC: case JT_DEC:
        return p->tok.type;
    case JT_NAME:
        if (is_kw(p, JK_TYPEOF)) return JT_TYPEOF;
        if (is_kw(p, JK_VOID)) return JT_VOID;
        if (is_kw(p, JK_DELETE)) return JT_DELETE;
    }
    return 0;
}

static js_node* parse_expr_subscripts(js_parser* p, js_derr* d, int for_init) {
    uint32_t start = p->tok.pos;
    js_node* e = parse_expr_atom(p, d, for_init, false);
    if (is_arrow(e)) return e;
    return parse_subscripts(p, e, start, false, for_init);
}

static js_node* parse_maybe_unary(js_parser* p, js_derr* d, bool saw_unary, bool inc_dec, int for_init) {
    p->depth++;
    if (too_deep(p)) {
        p->depth--;
        return node(p, JN_NULL, p->tok.pos);
    }
    uint32_t start = p->tok.pos;
    js_node* e;
    int op;
    if (is_kw(p, JK_AWAIT) && can_await(p)) {
        e = parse_await(p, for_init);
        saw_unary = true;
    } else if ((op = prefix_op(p))) {
        bool update = op == JT_INC || op == JT_DEC;
        js_node* n = node(p, update ? JN_UPDATE : JN_UNARY, start);
        n->op = (uint8_t) op;
        n->flags |= JF_PREFIX;
        next(p);
        n->a = parse_maybe_unary(p, 0, true, update, for_init);
        check_expression_errors(p, d, true);
        if (update) {
            if (!web_call_target(p, n->a)) check_lval_simple(p, n->a, BIND_NONE);
        }
        else if (p->strict && op == JT_DELETE && n->a->type == JN_IDENT)
            error_at(p, n->pos, "delete of an unqualified identifier in strict mode");
        else if (op == JT_DELETE && is_private_access(n->a)) error_at(p, n->pos, "private fields can not be deleted");
        else saw_unary = true;
        e = finish(p, n);
    } else if (!saw_unary && at(p, JT_PRIVATE)) {
        if (for_init || !p->cls) unexpected(p);
        e = parse_private_name(p);
        if (!is_kw(p, JK_IN)) unexpected(p);
    } else {
        e = parse_expr_subscripts(p, d, for_init);
        if (check_expression_errors(p, d, false)) {
            p->depth--;
            return e;
        }
        while ((at(p, JT_INC) || at(p, JT_DEC)) && !can_insert_semicolon(p) && !p->failed) {
            js_node* n = node(p, JN_UPDATE, start);
            n->op = p->tok.type;
            n->a = e;
            if (!web_call_target(p, e)) check_lval_simple(p, e, BIND_NONE);
            next(p);
            e = finish(p, n);
        }
    }
    if (!inc_dec && at(p, JT_EXP)) {
        if (saw_unary) {
            error_at(p, p->tok.pos, "unary operator before ** needs parentheses");
        } else {
            next(p);
            js_node* n = node(p, JN_BINARY, start);
            n->op = JT_EXP;
            n->a = e;
            n->b = parse_maybe_unary(p, 0, false, false, for_init);
            e = finish(p, n);
        }
    }
    p->depth--;
    return e;
}

static js_node* parse_expr_list(js_parser* p, int close, bool allow_trailing, bool allow_empty, js_derr* d) {
    nlist l = {0};
    bool first = true;
    while (!eat(p, close) && !p->failed) {
        if (!first) {
            expect(p, JT_COMMA);
            if (allow_trailing && eat(p, close)) break;
        }
        first = false;
        if (allow_empty && at(p, JT_COMMA)) {
            push(&l, node(p, JN_HOLE, p->tok.pos));
        } else if (at(p, JT_ELLIPSIS)) {
            js_node* s = node(p, JN_SPREAD, p->tok.pos);
            next(p);
            s->a = parse_maybe_assign(p, 0, d);
            push(&l, finish(p, s));
            if (d && at(p, JT_COMMA) && !d->trailing_comma) d->trailing_comma = p->tok.pos + 1;
        } else {
            push(&l, parse_maybe_assign(p, 0, d));
        }
    }
    return l.head;
}

static js_node* parse_subscript(js_parser* p, js_node* base, uint32_t start, bool no_calls, bool maybe_async_arrow,
                                bool chained, int for_init) {
    bool optional = eat(p, JT_QDOT);
    if (no_calls && optional) {
        error_at(p, p->prev_end, "optional chaining cannot appear in the callee of new expressions");
        return base;
    }
    bool computed = eat(p, JT_LBRACKET);
    if (computed || (optional && !at(p, JT_LPAREN) && !at(p, JT_TEMPLATE)) || eat(p, JT_DOT)) {
        js_node* n = node(p, JN_MEMBER, start);
        n->a = base;
        if (computed) {
            n->b = parse_expression(p, 0, 0);
            expect(p, JT_RBRACKET);
            n->flags |= JF_COMPUTED;
        } else if (at(p, JT_PRIVATE) && base->type != JN_SUPER) {
            n->b = parse_private_name(p);
        } else {
            n->b = parse_ident_name(p);
        }
        if (optional) n->flags |= JF_OPTIONAL;
        return finish(p, n);
    }
    if (!no_calls && eat(p, JT_LPAREN)) {
        js_derr refd = {0};
        uint32_t oy = p->yield_pos, oa = p->await_pos, oai = p->await_ident_pos;
        p->yield_pos = p->await_pos = p->await_ident_pos = 0;
        js_node* args = parse_expr_list(p, JT_RPAREN, true, false, &refd);
        if (maybe_async_arrow && !optional && at(p, JT_ARROW) && !can_insert_semicolon(p)) {
            check_pattern_errors(p, &refd, false);
            check_yield_await_in_params(p);
            if (p->await_ident_pos) error_at(p, p->await_ident_pos - 1, "cannot use 'await' as an identifier inside an async function");
            p->yield_pos = oy;
            p->await_pos = oa;
            p->await_ident_pos = oai;
            next(p);
            return parse_arrow(p, node(p, JN_FUNCTION, start), args, true, for_init);
        }
        check_expression_errors(p, &refd, true);
        if (oy) p->yield_pos = oy;
        if (oa) p->await_pos = oa;
        if (oai) p->await_ident_pos = oai;
        js_node* n = node(p, JN_CALL, start);
        n->a = base;
        n->b = args;
        if (optional) n->flags |= JF_OPTIONAL;
        return finish(p, n);
    }
    if (at(p, JT_TEMPLATE)) {
        if (optional || chained) {
            error_at(p, p->tok.pos, "optional chaining cannot appear in the tag of tagged template expressions");
            return base;
        }
        js_node* n = node(p, JN_TAGGED, start);
        n->a = base;
        n->b = parse_template(p, true);
        return finish(p, n);
    }
    return base;
}

static js_node* parse_subscripts(js_parser* p, js_node* base, uint32_t start, bool no_calls, int for_init) {
    bool maybe_async_arrow = base->type == JN_IDENT && atom_is(base->v.atom, JK_ASYNC) && !(base->flags & JF_PAREN) &&
                             base->end == p->prev_end && !can_insert_semicolon(p) && base->end - base->pos == 5 &&
                             p->potential_arrow_at == base->pos + 1;
    bool chained = false;
    for (;;) {
        js_node* el = parse_subscript(p, base, start, no_calls, maybe_async_arrow, chained, for_init);
        if (el->flags & JF_OPTIONAL) chained = true;
        if (el == base || is_arrow(el) || p->failed) {
            if (chained && el->type != JN_FUNCTION) {
                js_node* c = node(p, JN_CHAIN, start);
                c->a = el;
                return finish(p, c);
            }
            return el;
        }
        base = el;
    }
}

static js_node* literal(js_parser* p) {
    js_node* n = node(p, JN_NUMBER, p->tok.pos);
    switch (p->tok.type) {
    case JT_NUM:
    case JT_BIGINT:
        if (p->tok.octal && p->strict) error_at(p, p->tok.pos, "octal literals are not allowed in strict mode");
        n->type = p->tok.type == JT_NUM ? JN_NUMBER : JN_BIGINT;
        n->v.raw.s = p->tok.pos;
        n->v.raw.e = p->tok.end;
        break;
    case JT_STRING:
        if (p->tok.octal && p->strict) error_at(p, p->tok.pos, "octal escape sequences are not allowed in strict mode");
        n->type = JN_STRING;
        n->v.str = p->tok.str;
        break;
    default:
        unexpected(p);
    }
    next(p);
    return finish(p, n);
}

static js_node* parse_paren_and_distinguish(js_parser* p, bool can_be_arrow, int for_init) {
    uint32_t start = p->tok.pos;
    next(p);
    nlist l = {0};
    bool first = true, last_comma = false;
    uint32_t spread = 0;
    js_derr refd = {0};
    uint32_t oy = p->yield_pos, oa = p->await_pos;
    p->yield_pos = p->await_pos = 0;
    while (!at(p, JT_RPAREN) && !p->failed) {
        if (first) first = false;
        else expect(p, JT_COMMA);
        if (at(p, JT_RPAREN)) {
            last_comma = true;
            break;
        }
        if (at(p, JT_ELLIPSIS)) {
            spread = p->tok.pos + 1;
            js_node* r = node(p, JN_REST, p->tok.pos);
            next(p);
            r->a = parse_binding_atom(p);
            push(&l, finish(p, r));
            if (at(p, JT_COMMA)) error_at(p, p->tok.pos, "comma is not permitted after the rest element");
            break;
        }
        push(&l, parse_maybe_assign(p, 0, &refd));
    }
    uint32_t close = p->tok.pos;
    expect(p, JT_RPAREN);
    if (can_be_arrow && at(p, JT_ARROW) && !can_insert_semicolon(p)) {
        check_pattern_errors(p, &refd, false);
        check_yield_await_in_params(p);
        p->yield_pos = oy;
        p->await_pos = oa;
        next(p);
        return parse_arrow(p, node(p, JN_FUNCTION, start), l.head, false, for_init);
    }
    if (!l.count || last_comma) error_at(p, close, "unexpected token");
    if (spread) error_at(p, spread - 1, "unexpected token");
    check_expression_errors(p, &refd, true);
    if (oy) p->yield_pos = oy;
    if (oa) p->await_pos = oa;
    js_node* v;
    if (l.count > 1) {
        v = node(p, JN_SEQUENCE, l.head->pos);
        v->a = l.head;
        v->end = l.tail->end;
    } else {
        v = l.head ? l.head : node(p, JN_NULL, start);
    }
    v->flags |= JF_PAREN;
    return v;
}

static js_node* parse_new(js_parser* p) {
    js_node* n = node(p, JN_NEW, p->tok.pos);
    next(p);
    if (at(p, JT_DOT)) {
        next(p);
        bool esc = p->tok.escaped;
        js_node* prop = parse_ident_name(p);
        if (!atom_is(prop->v.atom, JK_TARGET)) error_at(p, prop->pos, "the only valid meta property for new is new.target");
        else if (esc) error_at(p, prop->pos, "new.target must not contain escaped characters");
        else if (!allow_new_target(p)) error_at(p, n->pos, "new.target expression is not allowed here");
        n->type = JN_META;
        n->op = JK_TARGET;
        return finish(p, n);
    }
    uint32_t start = p->tok.pos;
    n->a = parse_subscripts(p, parse_expr_atom(p, 0, 0, true), start, true, 0);
    if (eat(p, JT_LPAREN)) n->b = parse_expr_list(p, JT_RPAREN, true, false, 0);
    return finish(p, n);
}

static js_node* parse_import_expr(js_parser* p, bool for_new) {
    js_node* n = node(p, JN_IMPORT_CALL, p->tok.pos);
    if (p->tok.escaped) error_at(p, p->tok.pos, "keywords must not contain escaped characters");
    next(p);
    if (at(p, JT_LPAREN) && !for_new) {
        next(p);
        n->a = parse_maybe_assign(p, 0, 0);
        if (eat(p, JT_COMMA) && !at(p, JT_RPAREN)) {
            n->b = parse_maybe_assign(p, 0, 0);
            eat(p, JT_COMMA);
        }
        expect(p, JT_RPAREN);
        return finish(p, n);
    }
    if (at(p, JT_DOT)) {
        next(p);
        bool esc = p->tok.escaped;
        js_node* prop = parse_ident_name(p);
        if (!atom_is(prop->v.atom, JK_META)) error_at(p, prop->pos, "the only valid meta property for import is import.meta");
        else if (esc) error_at(p, prop->pos, "import.meta must not contain escaped characters");
        else if (!p->module) error_at(p, n->pos, "cannot use import.meta outside a module");
        n->type = JN_META;
        n->op = JK_META;
        return finish(p, n);
    }
    unexpected(p);
    return n;
}

static js_node* parse_expr_atom(js_parser* p, js_derr* d, int for_init, bool for_new) {
    bool can_be_arrow = p->potential_arrow_at == p->tok.pos + 1;
    uint32_t start = p->tok.pos;
    switch (p->tok.type) {
    case JT_NAME: {
        if (!p->tok.escaped) {
            switch (p->tok.atom->kw) {
            case JK_SUPER: {
                js_node* n = node(p, JN_SUPER, start);
                if (!allow_super(p)) error_at(p, start, "'super' keyword unexpected here");
                next(p);
                if (at(p, JT_LPAREN) && (!allow_direct_super(p) || for_new))
                    error_at(p, start, "'super' call is not allowed here");
                if (!at(p, JT_DOT) && !at(p, JT_LBRACKET) && !at(p, JT_LPAREN)) unexpected(p);
                return finish(p, n);
            }
            case JK_THIS: { js_node* n = node(p, JN_THIS, start); next(p); return finish(p, n); }
            case JK_NULL: { js_node* n = node(p, JN_NULL, start); next(p); return finish(p, n); }
            case JK_TRUE: { js_node* n = node(p, JN_TRUE, start); next(p); return finish(p, n); }
            case JK_FALSE: { js_node* n = node(p, JN_FALSE, start); next(p); return finish(p, n); }
            case JK_FUNCTION: {
                js_node* n = node(p, JN_FUNCTION, start);
                next(p);
                return parse_function(p, n, 0, false, for_init, 0);
            }
            case JK_CLASS:
                return parse_class(p, false, false);
            case JK_NEW:
                return parse_new(p);
            case JK_IMPORT:
                return parse_import_expr(p, for_new);
            }
        }
        bool esc = p->tok.escaped;
        js_node* id = parse_ident(p);
        if (!esc && atom_is(id->v.atom, JK_ASYNC) && !can_insert_semicolon(p) && is_kw(p, JK_FUNCTION)) {
            next(p);
            return parse_function(p, node(p, JN_FUNCTION, start), 0, true, for_init, 0);
        }
        if (can_be_arrow && !can_insert_semicolon(p)) {
            if (eat(p, JT_ARROW)) return parse_arrow(p, node(p, JN_FUNCTION, start), id, false, for_init);
            if (atom_is(id->v.atom, JK_ASYNC) && at(p, JT_NAME) && !esc &&
                (!p->potential_arrow_for_await || !is_kw(p, JK_OF))) {
                js_node* param = parse_ident(p);
                if (can_insert_semicolon(p) || !eat(p, JT_ARROW)) {
                    unexpected(p);
                    return id;
                }
                return parse_arrow(p, node(p, JN_FUNCTION, start), param, true, for_init);
            }
        }
        return id;
    }
    case JT_SLASH: case JT_DIV_ASSIGN: {
        jl_regexp(p);
        js_node* n = node(p, JN_REGEXP, start);
        if (p->failed) return n;
        n->v.re.body = p->tok.str;
        n->v.re.flags = p->tok.raw;
        next(p);
        return finish(p, n);
    }
    case JT_NUM: case JT_BIGINT: case JT_STRING:
        return literal(p);
    case JT_LPAREN:
        return parse_paren_and_distinguish(p, can_be_arrow, for_init);
    case JT_LBRACKET: {
        js_node* n = node(p, JN_ARRAY, start);
        next(p);
        n->a = parse_expr_list(p, JT_RBRACKET, true, true, d);
        return finish(p, n);
    }
    case JT_LBRACE:
        return parse_obj(p, false, d);
    case JT_TEMPLATE:
        return parse_template(p, false);
    }
    unexpected(p);
    return node(p, JN_NULL, start);
}

static js_node* parse_template(js_parser* p, bool tagged) {
    js_node* n = node(p, JN_TEMPLATE, p->tok.pos);
    nlist quasis = {0}, exprs = {0};
    for (;;) {
        if (!at(p, JT_TEMPLATE)) {
            unexpected(p);
            break;
        }
        if (!tagged && p->tok.bad_escape) error_at(p, p->tok.pos, "invalid escape sequence in template");
        js_node* q = node(p, JN_TEMPLATE_ELEM, p->tok.pos);
        q->v.tpl.cooked = p->tok.str;
        q->v.tpl.raw = p->tok.raw;
        q->end = p->tok.end;
        push(&quasis, q);
        if (p->tok.tail) {
            next(p);
            break;
        }
        next(p);
        push(&exprs, parse_expression(p, 0, 0));
        if (!at(p, JT_RBRACE)) {
            unexpected(p);
            break;
        }
        jl_template_cont(p);
    }
    n->a = quasis.head;
    n->b = exprs.head;
    return finish(p, n);
}

// ---- object literals and patterns ----

static bool str_is(js_str* s, const char* lit) {
    uint32_t i = 0;
    for (; lit[i]; i++)
        if (i >= s->len || s->u[i] != (uint8_t) lit[i]) return false;
    return i == s->len;
}

// A property key's name is `kw` (an identifier) or the same string.
static bool key_is(js_node* key, int kw, const char* lit) {
    if (key->type == JN_IDENT) return atom_is(key->v.atom, kw);
    if (key->type == JN_STRING) return str_is(key->v.str, lit);
    return false;
}

static void parse_property_name(js_parser* p, js_node* prop) {
    if (eat(p, JT_LBRACKET)) {
        prop->flags |= JF_COMPUTED;
        prop->a = parse_maybe_assign(p, 0, 0);
        expect(p, JT_RBRACKET);
        return;
    }
    if (at(p, JT_NUM) || at(p, JT_STRING) || at(p, JT_BIGINT)) prop->a = literal(p);
    else if (at(p, JT_NAME)) prop->a = parse_ident_name(p);
    else {
        unexpected(p);
        prop->a = node(p, JN_NULL, p->tok.pos);
    }
}

static int params_count(js_node* fn, bool* has_rest) {
    int n = 0;
    *has_rest = false;
    for (js_node* c = fn->b; c; c = c->next) {
        n++;
        if (c->type == JN_REST) *has_rest = true;
    }
    return n;
}

static void check_accessor(js_parser* p, js_node* fn, int kind, uint32_t pos) {
    bool rest;
    int n = params_count(fn, &rest);
    if (kind == JP_GET && n != 0) error_at(p, pos, "getter must not have any formal parameters");
    if (kind == JP_SET && (n != 1 || rest)) error_at(p, pos, "setter must have exactly one formal parameter");
}

static js_node* parse_property(js_parser* p, bool is_pattern, js_derr* d) {
    uint32_t start = p->tok.pos;
    js_node* prop = node(p, JN_PROPERTY, start);
    if (at(p, JT_ELLIPSIS)) {
        next(p);
        if (is_pattern) {
            prop->type = JN_REST;
            prop->a = parse_ident(p);
            if (at(p, JT_COMMA)) error_at(p, p->tok.pos, "comma is not permitted after the rest element");
            return finish(p, prop);
        }
        prop->type = JN_SPREAD;
        prop->a = parse_maybe_assign(p, 0, d);
        if (d && at(p, JT_COMMA) && !d->trailing_comma) d->trailing_comma = p->tok.pos + 1;
        return finish(p, prop);
    }
    bool is_gen = false, is_async = false;
    if (!is_pattern) is_gen = eat(p, JT_STAR);
    bool esc = p->tok.escaped;
    parse_property_name(p, prop);
    if (!is_pattern && !esc && !is_gen && !(prop->flags & JF_COMPUTED) && prop->a->type == JN_IDENT &&
        atom_is(prop->a->v.atom, JK_ASYNC) && !can_insert_semicolon(p) &&
        (at(p, JT_NAME) || at(p, JT_NUM) || at(p, JT_STRING) || at(p, JT_BIGINT) || at(p, JT_LBRACKET) || at(p, JT_STAR))) {
        is_async = true;
        is_gen = eat(p, JT_STAR);
        prop->flags &= (uint16_t) ~JF_COMPUTED;
        parse_property_name(p, prop);
    }
    if ((is_gen || is_async) && at(p, JT_COLON)) unexpected(p);
    if (eat(p, JT_COLON)) {
        prop->b = is_pattern ? parse_binding_atom(p) : parse_maybe_assign(p, 0, d);
        if (is_pattern && at(p, JT_ASSIGN)) {
            js_node* ap = node(p, JN_ASSIGN_PATTERN, prop->b->pos);
            next(p);
            ap->a = prop->b;
            ap->b = parse_maybe_assign(p, 0, 0);
            prop->b = finish(p, ap);
        }
        prop->op = JP_INIT;
    } else if (at(p, JT_LPAREN)) {
        if (is_pattern) unexpected(p);
        prop->flags |= JF_METHOD;
        prop->op = JP_INIT;
        prop->b = parse_method(p, is_gen, is_async, false);
        prop->b->pos = start;
    } else if (!is_pattern && !esc && !(prop->flags & JF_COMPUTED) && prop->a->type == JN_IDENT &&
               (atom_is(prop->a->v.atom, JK_GET) || atom_is(prop->a->v.atom, JK_SET)) &&
               !at(p, JT_COMMA) && !at(p, JT_RBRACE) && !at(p, JT_ASSIGN)) {
        if (is_gen || is_async) unexpected(p);
        int kind = atom_is(prop->a->v.atom, JK_GET) ? JP_GET : JP_SET;
        prop->op = (uint8_t) kind;
        parse_property_name(p, prop);
        prop->b = parse_method(p, false, false, false);
        prop->b->pos = start;
        check_accessor(p, prop->b, kind, prop->a->pos);
    } else if (!(prop->flags & JF_COMPUTED) && prop->a->type == JN_IDENT) {
        if (is_gen || is_async) unexpected(p);
        js_node* key = prop->a;
        check_unreserved(p, key->v.atom, key->pos);
        if (atom_is(key->v.atom, JK_AWAIT) && !p->await_ident_pos) p->await_ident_pos = start + 1;
        js_node* val = node(p, JN_IDENT, key->pos);
        val->v.atom = key->v.atom;
        val->end = key->end;
        if (at(p, JT_ASSIGN) && (is_pattern || d)) {
            if (!is_pattern && !d->shorthand_assign) d->shorthand_assign = p->tok.pos + 1;
            js_node* ap = node(p, JN_ASSIGN_PATTERN, key->pos);
            next(p);
            ap->a = val;
            ap->b = parse_maybe_assign(p, 0, 0);
            val = finish(p, ap);
        }
        prop->b = val;
        prop->flags |= JF_SHORTHAND;
        prop->op = JP_INIT;
    } else {
        unexpected(p);
    }
    return finish(p, prop);
}

static js_node* parse_obj(js_parser* p, bool is_pattern, js_derr* d) {
    js_node* n = node(p, is_pattern ? JN_OBJECT_PATTERN : JN_OBJECT, p->tok.pos);
    next(p);
    nlist l = {0};
    bool first = true, proto = false;
    while (!eat(p, JT_RBRACE) && !p->failed) {
        if (!first) {
            expect(p, JT_COMMA);
            if (eat(p, JT_RBRACE)) break;
        }
        first = false;
        js_node* prop = parse_property(p, is_pattern, d);
        if (!is_pattern && prop->type == JN_PROPERTY && !(prop->flags & (JF_COMPUTED | JF_SHORTHAND | JF_METHOD)) &&
            prop->op == JP_INIT && key_is(prop->a, JK_PROTO, "__proto__")) {
            if (proto) {
                if (d) {
                    if (!d->double_proto) d->double_proto = prop->a->pos + 1;
                } else {
                    error_at(p, prop->a->pos, "duplicate __proto__ property");
                }
            }
            proto = true;
        }
        push(&l, prop);
    }
    n->a = l.head;
    return finish(p, n);
}

// ---- bindings ----

static js_node* parse_maybe_default(js_parser* p, js_node* left) {
    if (!at(p, JT_ASSIGN)) return left;
    js_node* n = node(p, JN_ASSIGN_PATTERN, left->pos);
    next(p);
    n->a = left;
    n->b = parse_maybe_assign(p, 0, 0);
    return finish(p, n);
}

static js_node* parse_binding_atom(js_parser* p) {
    p->depth++;
    js_node* r;
    if (too_deep(p)) {
        r = node(p, JN_NULL, p->tok.pos);
    } else if (at(p, JT_LBRACKET)) {
        r = node(p, JN_ARRAY_PATTERN, p->tok.pos);
        next(p);
        r->a = parse_binding_list(p, JT_RBRACKET, true, true);
        finish(p, r);
    } else if (at(p, JT_LBRACE)) {
        r = parse_obj(p, true, 0);
    } else {
        r = parse_ident(p);
    }
    p->depth--;
    return r;
}

static js_node* parse_binding_list(js_parser* p, int close, bool allow_empty, bool allow_trailing) {
    nlist l = {0};
    bool first = true;
    while (!eat(p, close) && !p->failed) {
        if (first) {
            first = false;
        } else {
            expect(p, JT_COMMA);
            if (allow_trailing && eat(p, close)) break;
        }
        if (allow_empty && at(p, JT_COMMA)) {
            push(&l, node(p, JN_HOLE, p->tok.pos));
        } else if (at(p, JT_ELLIPSIS)) {
            js_node* r = node(p, JN_REST, p->tok.pos);
            next(p);
            r->a = parse_binding_atom(p);
            push(&l, finish(p, r));
            if (at(p, JT_COMMA)) error_at(p, p->tok.pos, "comma is not permitted after the rest element");
            expect(p, close);
            break;
        } else {
            push(&l, parse_maybe_default(p, parse_binding_atom(p)));
        }
    }
    return l.head;
}

// ---- functions ----

static js_node* parse_statements_into(js_parser* p, int end, bool directives, bool top);

static void declare_param(js_parser* p, js_node* id, void* ctx) {
    (void) ctx;
    declare(p, id->v.atom, BIND_VAR, id->pos);
}

typedef struct {
    uint32_t sid;
    bool allow_dup;
} param_check;

static void check_param(js_parser* p, js_node* id, void* ctx) {
    param_check* c = ctx;
    int kw = id->v.atom->kw;
    if (p->strict && (kw == JK_EVAL || kw == JK_ARGUMENTS || is_strict_reserved(kw))) {
        error_at(p, id->pos, "invalid parameter name in strict mode");
        return;
    }
    if (c->allow_dup) return;
    js_decl* d = decl_find(p, c->sid, id->v.atom, false);
    if (d) error_at(p, id->pos, "duplicate parameter name");
    else decl_find(p, c->sid, id->v.atom, true);
}

// The function's scope is entered by the caller; this reads the body (with
// the parameters declared in that scope), runs the checks that depend on
// the body's strictness and leaves the scope.
static void parse_function_body(js_parser* p, js_node* n, bool is_arrow, bool is_method, int for_init) {
    bool old_strict = p->strict;
    bool simple = is_simple_params(n->b);
    for (js_node* c = n->b; c; c = c->next) bound_names(p, c, declare_param, 0);
    if (is_arrow && !at(p, JT_LBRACE)) {
        n->c = parse_maybe_assign(p, for_init, 0);
        n->flags |= JF_EXPR_BODY;
    } else {
        fnsave fs;
        enter_fn_labels(p, &fs);
        bool old_nonsimple = p->fn_nonsimple;
        p->fn_nonsimple = !simple;
        js_node* body = node(p, JN_BLOCK, p->tok.pos);
        expect(p, JT_LBRACE);
        body->a = parse_statements_into(p, JT_RBRACE, true, false);
        p->fn_nonsimple = old_nonsimple;
        exit_fn_labels(p, &fs);
        body->end = p->tok.end;
        n->c = body;
        expect(p, JT_RBRACE);
    }
    param_check pc = {++p->next_scope_id, !p->strict && !is_arrow && !is_method && simple};
    for (js_node* c = n->b; c; c = c->next) bound_names(p, c, check_param, &pc);
    if (p->strict) {
        n->flags |= JF_STRICT;
        if (n->a && n->a->type == JN_IDENT) check_lval_simple(p, n->a, BIND_OUTSIDE);
    }
    p->strict = old_strict;
    exit_scope(p);
    finish(p, n);
}

static uint32_t fn_scope_flags(bool is_async, bool is_gen) {
    return SC_FUNCTION | (is_async ? SC_ASYNC : 0) | (is_gen ? SC_GENERATOR : 0);
}

typedef struct {
    uint32_t y, a, ai;
} yasave;

static void ya_enter(js_parser* p, yasave* s) {
    s->y = p->yield_pos;
    s->a = p->await_pos;
    s->ai = p->await_ident_pos;
    p->yield_pos = p->await_pos = p->await_ident_pos = 0;
}

static void ya_exit(js_parser* p, yasave* s) {
    p->yield_pos = s->y;
    p->await_pos = s->a;
    p->await_ident_pos = s->ai;
}

// After `function` (or `async function`); n starts at the first keyword.
static js_node* parse_function(js_parser* p, js_node* n, int fl, bool is_async, int for_init, int ctx) {
    (void) ctx;
    n->type = JN_FUNCTION;
    if (is_async) n->flags |= JF_ASYNC;
    bool is_gen = false;
    if (at(p, JT_STAR)) {
        if (fl & FN_HANGING) unexpected(p);
        next(p);
        is_gen = true;
        n->flags |= JF_GENERATOR;
    }
    if (fl & FN_STATEMENT) {
        n->flags |= JF_DECL;
        if (!((fl & FN_NULLABLE) && !at(p, JT_NAME))) {
            n->a = parse_ident(p);
            int kind = (p->strict || is_gen || is_async)
                           ? (functions_as_var(p, p->scope) ? BIND_VAR : BIND_LEXICAL) : BIND_FUNCTION;
            check_lval_simple(p, n->a, kind);
        }
    }
    yasave ys;
    ya_enter(p, &ys);
    js_scope s;
    enter_scope(p, &s, fn_scope_flags(is_async, is_gen));
    if (!(fl & FN_STATEMENT) && at(p, JT_NAME)) n->a = parse_ident(p);
    expect(p, JT_LPAREN);
    n->b = parse_binding_list(p, JT_RPAREN, false, true);
    check_yield_await_in_params(p);
    parse_function_body(p, n, false, false, for_init);
    ya_exit(p, &ys);
    return n;
}

static js_node* parse_method(js_parser* p, bool is_gen, bool is_async, bool direct_super) {
    js_node* n = node(p, JN_FUNCTION, p->tok.pos);
    n->flags |= JF_METHOD | (is_gen ? JF_GENERATOR : 0) | (is_async ? JF_ASYNC : 0);
    yasave ys;
    ya_enter(p, &ys);
    js_scope s;
    enter_scope(p, &s, fn_scope_flags(is_async, is_gen) | SC_SUPER | (direct_super ? SC_DIRECT_SUPER : 0));
    expect(p, JT_LPAREN);
    n->b = parse_binding_list(p, JT_RPAREN, false, true);
    check_yield_await_in_params(p);
    parse_function_body(p, n, false, true, 0);
    ya_exit(p, &ys);
    return n;
}

static js_node* parse_arrow(js_parser* p, js_node* n, js_node* params, bool is_async, int for_init) {
    n->type = JN_FUNCTION;
    n->flags |= JF_ARROW | (is_async ? JF_ASYNC : 0);
    yasave ys;
    ya_enter(p, &ys);
    js_scope s;
    enter_scope(p, &s, fn_scope_flags(is_async, false) | SC_ARROW);
    to_assignable_list(p, params, true);
    n->b = params;
    parse_function_body(p, n, true, false, for_init);
    ya_exit(p, &ys);
    return n;
}

// ---- classes ----

static bool is_element_name_start(js_parser* p) {
    switch (p->tok.type) {
    case JT_NAME: case JT_PRIVATE: case JT_NUM: case JT_BIGINT: case JT_STRING: case JT_LBRACKET:
        return true;
    }
    return false;
}

static void parse_class_element_name(js_parser* p, js_node* el) {
    if (at(p, JT_PRIVATE)) {
        if (atom_is(p->tok.atom, JK_CONSTRUCTOR)) error_at(p, p->tok.pos, "classes can't have an element named '#constructor'");
        js_node* k = node(p, JN_PRIVATE_NAME, p->tok.pos);
        k->v.atom = p->tok.atom;
        next(p);
        el->a = finish(p, k);
        return;
    }
    parse_property_name(p, el);
}

static js_node* parse_class_element(js_parser* p, bool has_super) {
    if (eat(p, JT_SEMI)) return 0;
    js_node* el = node(p, JN_CLASS_ELEM, p->tok.pos);
    js_atom* key_name = 0;
    uint32_t key_pos = 0, key_end = 0;
    bool is_gen = false, is_async = false, is_static = false;
    int kind = JC_METHOD;
    if (is_kw(p, JK_STATIC)) {
        key_pos = p->tok.pos, key_end = p->tok.end;
        js_atom* a = p->tok.atom;
        next(p);
        if (at(p, JT_LBRACE)) {
            el->op = JC_STATIC_BLOCK;
            el->flags |= JF_STATIC;
            next(p);
            js_scope s;
            enter_scope(p, &s, SC_STATIC_BLOCK | SC_SUPER);
            fnsave fs;
            enter_fn_labels(p, &fs);
            yasave ys;
            ya_enter(p, &ys);
            js_node* b = node(p, JN_BLOCK, p->tok.pos);
            b->a = parse_statements_into(p, JT_RBRACE, false, false);
            ya_exit(p, &ys);
            exit_fn_labels(p, &fs);
            exit_scope(p);
            expect(p, JT_RBRACE);
            el->b = finish(p, b);
            return finish(p, el);
        }
        if (is_element_name_start(p) || at(p, JT_STAR)) is_static = true;
        else key_name = a;
    }
    if (is_static) el->flags |= JF_STATIC;
    uint32_t mstart = key_name ? key_pos : p->tok.pos;  // a method's source text starts after 'static'
    if (!key_name && is_kw(p, JK_ASYNC)) {
        js_atom* a = p->tok.atom;
        uint32_t ps = p->tok.pos, pe = p->tok.end;
        next(p);
        if ((is_element_name_start(p) || at(p, JT_STAR)) && !can_insert_semicolon(p)) {
            is_async = true;
        } else {
            key_name = a;
            key_pos = ps, key_end = pe;
        }
    }
    if (!key_name && eat(p, JT_STAR)) is_gen = true;
    if (!key_name && !is_async && !is_gen && (is_kw(p, JK_GET) || is_kw(p, JK_SET))) {
        js_atom* a = p->tok.atom;
        uint32_t ps = p->tok.pos, pe = p->tok.end;
        next(p);
        if (is_element_name_start(p)) {
            kind = atom_is(a, JK_GET) ? JC_GET : JC_SET;
        } else {
            key_name = a;
            key_pos = ps, key_end = pe;
        }
    }
    if (key_name) {
        js_node* k = node(p, JN_IDENT, key_pos);
        k->v.atom = key_name;
        k->end = key_end;
        el->a = k;
    } else {
        parse_class_element_name(p, el);
    }
    js_node* key = el->a;
    bool computed = el->flags & JF_COMPUTED;
    bool private_key = key->type == JN_PRIVATE_NAME;
    if (at(p, JT_LPAREN) || kind != JC_METHOD || is_gen || is_async) {
        bool is_ctor = !is_static && !computed && key_is(key, JK_CONSTRUCTOR, "constructor");
        if (is_ctor && kind != JC_METHOD) error_at(p, key->pos, "class constructor may not be an accessor");
        if (is_ctor && is_gen) error_at(p, key->pos, "class constructor may not be a generator");
        if (is_ctor && is_async) error_at(p, key->pos, "class constructor may not be an async method");
        if (is_static && !computed && key_is(key, JK_PROTOTYPE, "prototype"))
            error_at(p, key->pos, "classes may not have a static property named 'prototype'");
        el->op = (uint8_t) (is_ctor ? JC_CONSTRUCTOR : kind);
        if (private_key) declare_private(p, key, kind, is_static);
        el->b = parse_method(p, is_gen, is_async, is_ctor && has_super);
        el->b->pos = mstart;
        if (kind == JC_GET) check_accessor(p, el->b, JP_GET, key->pos);
        if (kind == JC_SET) check_accessor(p, el->b, JP_SET, key->pos);
    } else {
        if (!computed && key_is(key, JK_CONSTRUCTOR, "constructor"))
            error_at(p, key->pos, "classes may not have a field named 'constructor'");
        if (is_static && !computed && key_is(key, JK_PROTOTYPE, "prototype"))
            error_at(p, key->pos, "classes may not have a static property named 'prototype'");
        if (private_key) declare_private(p, key, JC_FIELD, is_static);
        el->op = JC_FIELD;
        if (eat(p, JT_ASSIGN)) {
            js_scope s;
            enter_scope(p, &s, SC_FIELD_INIT | SC_SUPER);
            fnsave fs;
            enter_fn_labels(p, &fs);
            yasave ys;
            ya_enter(p, &ys);
            el->b = parse_maybe_assign(p, 0, 0);
            ya_exit(p, &ys);
            exit_fn_labels(p, &fs);
            exit_scope(p);
        }
        semicolon(p);
    }
    return finish(p, el);
}

static js_node* parse_class(js_parser* p, bool statement, bool nullable) {
    js_node* n = node(p, JN_CLASS, p->tok.pos);
    next(p);
    bool old_strict = p->strict;
    p->strict = true;
    if (statement) n->flags |= JF_DECL;
    if (at(p, JT_NAME) && !is_kw(p, JK_EXTENDS)) {
        n->a = parse_ident(p);
        if (statement) check_lval_simple(p, n->a, BIND_LEXICAL);
    } else if (statement && !nullable) {
        unexpected(p);
    }
    if (eat_kw(p, JK_EXTENDS)) {
        uint32_t s = p->tok.pos;
        n->b = parse_subscripts(p, parse_expr_atom(p, 0, 0, false), s, false, 0);
    }
    js_class_ctx cc = {p->cls, ++p->next_scope_id, {0}};
    p->cls = &cc;
    js_scope cs;
    enter_scope(p, &cs, 0);
    expect(p, JT_LBRACE);
    nlist l = {0};
    bool had_ctor = false;
    while (!at(p, JT_RBRACE) && !p->failed) {
        js_node* el = parse_class_element(p, n->b != 0);
        if (!el) continue;
        if (el->op == JC_CONSTRUCTOR) {
            if (had_ctor) error_at(p, el->pos, "a class may only have one constructor");
            had_ctor = true;
        }
        push(&l, el);
    }
    n->c = l.head;
    exit_scope(p);
    p->strict = old_strict;
    expect(p, JT_RBRACE);
    exit_class(p, &cc);
    finish(p, n);
    for (js_node* el = n->c; el; el = el->next)  // the constructor's source text is the class's
        if (el->op == JC_CONSTRUCTOR && el->type == JN_CLASS_ELEM) {
            el->b->pos = n->pos;
            el->b->end = n->end;
        }
    return n;
}

// ---- statements ----

static js_node* parse_statement(js_parser* p, int ctx, bool top);

static js_node* parse_paren_expr(js_parser* p) {
    expect(p, JT_LPAREN);
    js_node* e = parse_expression(p, 0, 0);
    expect(p, JT_RPAREN);
    return e;
}

static bool is_let(js_parser* p, int ctx) {
    if (!is_kw(p, JK_LET)) return false;
    js_token t = peek(p);
    if (t.type == JT_LBRACKET) return true;
    if (ctx) return false;
    if (t.type == JT_LBRACE) return true;
    if (t.type == JT_NAME) return !(tok_is_kw(&t, JK_IN) || tok_is_kw(&t, JK_INSTANCEOF));
    return false;
}

static bool is_using(js_parser* p, bool in_for) {
    if (!is_kw(p, JK_USING)) return false;
    js_token t = peek(p);
    if (t.type != JT_NAME || t.nl_before) return false;
    if (tok_is_kw(&t, JK_IN) || tok_is_kw(&t, JK_INSTANCEOF)) return false;
    if (in_for && tok_is_kw(&t, JK_OF)) {
        // `for (using of ...)` is the identifier using ([lookahead != using of]), unless
        // `for (using of = ...;;)` declares of
        lexsave s;
        save(p, &s);
        next(p);
        next(p);
        bool decl = at(p, JT_ASSIGN);
        restore(p, &s);
        return decl;
    }
    return true;
}

static bool is_await_using(js_parser* p) {
    if (!is_kw(p, JK_AWAIT) || !can_await(p)) return false;
    lexsave s;
    save(p, &s);
    next(p);
    bool r = false;
    if (is_kw(p, JK_USING) && !p->tok.nl_before) {
        next(p);
        r = at(p, JT_NAME) && !p->tok.nl_before;
    }
    restore(p, &s);
    return r;
}

static void parse_var(js_parser* p, js_node* n, bool is_for, int kind) {
    nlist l = {0};
    for (;;) {
        js_node* d = node(p, JN_DECLARATOR, p->tok.pos);
        if (kind == JV_USING || kind == JV_AWAIT_USING) d->a = parse_ident(p);
        else d->a = parse_binding_atom(p);
        check_lval_pattern(p, d->a, kind == JV_VAR ? BIND_VAR : BIND_LEXICAL);
        if (eat(p, JT_ASSIGN)) {
            d->b = parse_maybe_assign(p, is_for, 0);
        } else if (!(is_for && (is_kw(p, JK_IN) || is_kw(p, JK_OF)))) {
            if (kind == JV_CONST || kind == JV_USING || kind == JV_AWAIT_USING)
                error_at(p, p->tok.pos, "missing initializer in declaration");
            else if (d->a->type != JN_IDENT)
                error_at(p, p->tok.pos, "missing initializer in destructuring declaration");
        }
        push(&l, finish(p, d));
        if (!eat(p, JT_COMMA) || p->failed) break;
    }
    n->a = l.head;
}

static void check_using_allowed(js_parser* p, uint32_t pos) {
    if (!p->module && (p->scope->flags & SC_TOP)) error_at(p, pos, "using declarations are not allowed at the top level of a script");
}

static js_node* parse_var_statement(js_parser* p, int kind) {
    js_node* n = node(p, JN_VAR, p->tok.pos);
    n->op = (uint8_t) kind;
    if (kind == JV_USING || kind == JV_AWAIT_USING) check_using_allowed(p, n->pos);
    if (kind == JV_AWAIT_USING) next(p);
    next(p);
    parse_var(p, n, false, kind);
    semicolon(p);
    return finish(p, n);
}

static void mark_loop_labels(js_parser* p, uint32_t start) {
    for (uint32_t i = p->label_count; i > p->label_base; i--) {
        js_label* l = &p->labels[i - 1];
        if (l->stmt_start != start) break;
        l->loop = true;
    }
}

static js_node* parse_loop_body(js_parser* p) {
    p->in_loop++;
    js_node* b = parse_statement(p, CTX_OTHER, false);
    p->in_loop--;
    return b;
}

static js_node* parse_for_rest(js_parser* p, js_node* n, js_node* init) {
    n->type = JN_FOR;
    n->a = init;
    expect(p, JT_SEMI);
    if (!at(p, JT_SEMI)) n->b = parse_expression(p, 0, 0);
    expect(p, JT_SEMI);
    if (!at(p, JT_RPAREN)) n->c = parse_expression(p, 0, 0);
    expect(p, JT_RPAREN);
    n->d = parse_loop_body(p);
    return finish(p, n);
}

static js_node* parse_for_in(js_parser* p, js_node* n, js_node* init) {
    bool is_in = is_kw(p, JK_IN);
    next(p);
    n->type = is_in ? JN_FOR_IN : JN_FOR_OF;
    if (init->type == JN_VAR && init->a->b &&
        (!is_in || p->strict || init->op != JV_VAR || init->a->a->type != JN_IDENT))
        error_at(p, init->pos, "for-in/of loop variable declaration may not have an initializer");
    n->a = init;
    n->b = is_in ? parse_expression(p, 0, 0) : parse_maybe_assign(p, 0, 0);
    expect(p, JT_RPAREN);
    n->d = parse_loop_body(p);
    return finish(p, n);
}

static js_node* parse_for(js_parser* p) {
    js_node* n = node(p, JN_FOR, p->tok.pos);
    mark_loop_labels(p, n->pos);
    next(p);
    uint32_t await_at = 0;
    if (is_kw(p, JK_AWAIT) && can_await(p)) {
        await_at = p->tok.pos + 1;
        next(p);
    }
    js_scope s;
    enter_scope(p, &s, 0);
    expect(p, JT_LPAREN);
    js_node* r;
    if (at(p, JT_SEMI)) {
        if (await_at) error_at(p, await_at - 1, "unexpected token");
        r = parse_for_rest(p, n, 0);
        exit_scope(p);
        return r;
    }
    int kind = -1;
    if (is_kw(p, JK_VAR)) kind = JV_VAR;
    else if (is_kw(p, JK_CONST)) kind = JV_CONST;
    else if (is_let(p, 0)) kind = JV_LET;
    else if (is_using(p, true)) kind = JV_USING;
    else if (is_await_using(p)) kind = JV_AWAIT_USING;
    if (kind >= 0) {
        js_node* init = node(p, JN_VAR, p->tok.pos);
        init->op = (uint8_t) kind;
        if (kind == JV_AWAIT_USING) next(p);
        next(p);
        parse_var(p, init, true, kind);
        finish(p, init);
        if ((is_kw(p, JK_IN) || is_kw(p, JK_OF)) && init->a && !init->a->next) {
            if (is_kw(p, JK_IN)) {
                if (await_at) error_at(p, await_at - 1, "unexpected token");
                if (kind == JV_USING || kind == JV_AWAIT_USING) error_at(p, init->pos, "using declarations are not allowed in for-in");
            } else {
                if (await_at) n->flags |= JF_AWAIT;
            }
            r = parse_for_in(p, n, init);
        } else {
            if (await_at) error_at(p, await_at - 1, "unexpected token");
            r = parse_for_rest(p, n, init);
        }
        exit_scope(p);
        return r;
    }
    bool starts_with_let = is_kw(p, JK_LET);
    bool esc = p->tok.escaped;
    uint32_t init_pos = p->tok.pos;
    js_derr refd = {0};
    js_node* init = parse_expression(p, await_at ? 2 : 1, &refd);
    bool is_of = is_kw(p, JK_OF);
    if (is_kw(p, JK_IN) || is_of) {
        if (await_at) {
            if (!is_of) error_at(p, await_at - 1, "unexpected token");
            n->flags |= JF_AWAIT;
        } else if (is_of && init->pos == init_pos && !esc && init->type == JN_IDENT && !(init->flags & JF_PAREN) &&
                   atom_is(init->v.atom, JK_ASYNC)) {
            error_at(p, init->pos, "the left-hand side of a for-of loop may not be 'async'");
        }
        if (starts_with_let && is_of) error_at(p, init->pos, "the left-hand side of a for-of loop may not start with 'let'");
        if (!web_call_target(p, init)) {
            to_assignable(p, init, false, &refd);
            check_lval_pattern(p, init, BIND_NONE);
        }
        r = parse_for_in(p, n, init);
    } else {
        check_expression_errors(p, &refd, true);
        if (await_at) error_at(p, await_at - 1, "unexpected token");
        r = parse_for_rest(p, n, init);
    }
    exit_scope(p);
    return r;
}

static js_node* parse_block(js_parser* p, bool new_scope) {
    js_node* n = node(p, JN_BLOCK, p->tok.pos);
    expect(p, JT_LBRACE);
    js_scope s;
    if (new_scope) enter_scope(p, &s, 0);
    n->a = parse_statements_into(p, JT_RBRACE, false, false);
    if (new_scope) exit_scope(p);
    expect(p, JT_RBRACE);
    return finish(p, n);
}

// A LabelIdentifier: an identifier, but `arguments` is fine wherever it is.
static js_atom* parse_label_ident(js_parser* p) {
    js_atom* a = p->tok.atom;
    int k = a->kw;
    if (is_reserved(k) || (k == JK_YIELD && (p->strict || in_generator(p))) ||
        (k == JK_AWAIT && (p->module || in_async(p) || in_static_block(p))) || (p->strict && is_strict_reserved(k)))
        error_at(p, p->tok.pos, "invalid label");
    next(p);
    return a;
}

static js_node* parse_break_continue(js_parser* p, bool is_break) {
    js_node* n = node(p, is_break ? JN_BREAK : JN_CONTINUE, p->tok.pos);
    next(p);
    if (!eat(p, JT_SEMI) && !can_insert_semicolon(p)) {
        if (!at(p, JT_NAME)) {
            unexpected(p);
            return n;
        }
        uint32_t lpos = p->tok.pos;
        js_atom* a = parse_label_ident(p);
        n->v.atom = a;
        semicolon(p);
        if (a->label <= p->label_base) error_at(p, lpos, "undefined label");
        else if (!is_break && !p->labels[a->label - 1].loop) error_at(p, lpos, "continue must refer to a loop label");
    } else if (is_break ? (!p->in_loop && !p->in_switch) : !p->in_loop) {
        error_at(p, n->pos, is_break ? "illegal break statement" : "illegal continue statement");
    }
    return finish(p, n);
}

static js_node* parse_try(js_parser* p) {
    js_node* n = node(p, JN_TRY, p->tok.pos);
    next(p);
    n->a = parse_block(p, true);
    if (eat_kw(p, JK_CATCH)) {
        js_scope s;
        if (eat(p, JT_LPAREN)) {
            js_node* param = parse_binding_atom(p);
            bool simple = param->type == JN_IDENT;
            enter_scope(p, &s, simple ? SC_SIMPLE_CATCH : 0);
            if (simple) check_lval_simple(p, param, BIND_SIMPLE_CATCH);
            else check_lval_pattern(p, param, BIND_LEXICAL);
            expect(p, JT_RPAREN);
            n->b = param;
        } else {
            enter_scope(p, &s, 0);
        }
        n->c = parse_block(p, false);
        exit_scope(p);
    }
    if (eat_kw(p, JK_FINALLY)) n->d = parse_block(p, true);
    if (!n->c && !n->d) error_at(p, n->pos, "missing catch or finally after try");
    return finish(p, n);
}

static js_node* parse_switch(js_parser* p) {
    js_node* n = node(p, JN_SWITCH, p->tok.pos);
    next(p);
    n->a = parse_paren_expr(p);
    expect(p, JT_LBRACE);
    js_scope s;
    enter_scope(p, &s, 0);
    p->in_switch++;
    nlist cases = {0};
    nlist body = {0};
    js_node* cur = 0;
    bool had_default = false;
    while (!at(p, JT_RBRACE) && !p->failed) {
        if (is_kw(p, JK_CASE) || is_kw(p, JK_DEFAULT)) {
            if (cur) cur->b = body.head;
            body = (nlist) {0};
            bool is_case = is_kw(p, JK_CASE);
            cur = node(p, JN_CASE, p->tok.pos);
            next(p);
            if (is_case) {
                cur->a = parse_expression(p, 0, 0);
            } else {
                if (had_default) error_at(p, cur->pos, "more than one default clause in switch statement");
                had_default = true;
            }
            expect(p, JT_COLON);
            push(&cases, cur);
        } else {
            if (!cur) {
                unexpected(p);
                break;
            }
            js_node* st = parse_statement(p, 0, false);
            if (st->type == JN_VAR && (st->op == JV_USING || st->op == JV_AWAIT_USING))
                error_at(p, st->pos, "using declarations are not allowed directly in a case clause");
            push(&body, st);
        }
    }
    if (cur) cur->b = body.head;
    p->in_switch--;
    exit_scope(p);
    expect(p, JT_RBRACE);
    n->b = cases.head;
    return finish(p, n);
}

// ---- modules ----

#define EXPORT_SCOPE 0xFFFFFFFFu

static bool well_formed(js_str* s) {
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t c = s->u[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 < s->len && s->u[i + 1] >= 0xDC00 && s->u[i + 1] <= 0xDFFF) i++;
            else return false;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            return false;
        }
    }
    return true;
}

static js_atom* str_atom(js_parser* p, js_str* s) {
    p->sb.len = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t c = s->u[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s->len) c = 0x10000 + ((c - 0xD800) << 10) + (s->u[++i] - 0xDC00u);
        hbuf_put_utf8(&p->sb, c);
    }
    return jl_atom(p, (const char*) p->sb.p, p->sb.len);
}

static js_node* parse_module_export_name(js_parser* p) {
    if (at(p, JT_STRING)) {
        js_node* s = literal(p);
        if (s->v.str && !well_formed(s->v.str)) error_at(p, s->pos, "module export names must be well-formed strings");
        return s;
    }
    return parse_ident_name(p);
}

static js_atom* name_atom(js_parser* p, js_node* n) {
    if (n->type == JN_STRING) return n->v.str ? str_atom(p, n->v.str) : 0;
    return n->v.atom;
}

static void check_export(js_parser* p, js_atom* a, uint32_t pos) {
    if (!a) return;
    if (decl_find(p, EXPORT_SCOPE, a, false)) error_at(p, pos, "duplicate export");
    else decl_find(p, EXPORT_SCOPE, a, true);
}

static void export_binding(js_parser* p, js_node* id, void* ctx) {
    (void) ctx;
    check_export(p, id->v.atom, id->pos);
}

static js_node* parse_with_clause(js_parser* p) {
    if (!is_kw(p, JK_WITH)) return 0;
    next(p);
    expect(p, JT_LBRACE);
    nlist l = {0};
    uint32_t sid = ++p->next_scope_id;
    while (!eat(p, JT_RBRACE) && !p->failed) {
        if (l.count) {
            expect(p, JT_COMMA);
            if (eat(p, JT_RBRACE)) break;
        }
        js_node* a = node(p, JN_ATTRIBUTE, p->tok.pos);
        a->a = at(p, JT_STRING) ? literal(p) : parse_ident_name(p);
        js_atom* k = name_atom(p, a->a);
        if (k && decl_find(p, sid, k, false)) error_at(p, a->a->pos, "duplicate import attribute");
        else if (k) decl_find(p, sid, k, true);
        expect(p, JT_COLON);
        if (!at(p, JT_STRING)) {
            unexpected(p);
            break;
        }
        a->b = literal(p);
        push(&l, finish(p, a));
    }
    return l.head;
}

static js_node* parse_from_source(js_parser* p) {
    expect_kw(p, JK_FROM);
    if (!at(p, JT_STRING)) {
        unexpected(p);
        return 0;
    }
    return literal(p);
}

static js_node* parse_import(js_parser* p) {
    js_node* n = node(p, JN_IMPORT, p->tok.pos);
    next(p);
    if (at(p, JT_STRING)) {
        n->b = literal(p);
        n->c = parse_with_clause(p);
        semicolon(p);
        return finish(p, n);
    }
    nlist l = {0};
    bool more = true;
    if (at(p, JT_NAME)) {
        js_node* s = node(p, JN_IMPORT_SPEC, p->tok.pos);
        s->op = JI_DEFAULT;
        s->b = parse_ident(p);
        check_lval_simple(p, s->b, BIND_LEXICAL);
        push(&l, finish(p, s));
        more = eat(p, JT_COMMA);
    }
    if (more) {
        if (at(p, JT_STAR)) {
            js_node* s = node(p, JN_IMPORT_SPEC, p->tok.pos);
            s->op = JI_NAMESPACE;
            next(p);
            expect_kw(p, JK_AS);
            s->b = parse_ident(p);
            check_lval_simple(p, s->b, BIND_LEXICAL);
            push(&l, finish(p, s));
        } else if (eat(p, JT_LBRACE)) {
            bool first = true;
            while (!eat(p, JT_RBRACE) && !p->failed) {
                if (!first) {
                    expect(p, JT_COMMA);
                    if (eat(p, JT_RBRACE)) break;
                }
                first = false;
                js_node* s = node(p, JN_IMPORT_SPEC, p->tok.pos);
                s->a = parse_module_export_name(p);
                if (eat_kw(p, JK_AS)) {
                    s->b = parse_ident(p);
                } else {
                    if (s->a->type == JN_STRING) {
                        error_at(p, s->a->pos, "a string import name must be followed by 'as'");
                        break;
                    }
                    check_unreserved(p, s->a->v.atom, s->a->pos);
                    s->b = s->a;
                }
                check_lval_simple(p, s->b, BIND_LEXICAL);
                push(&l, finish(p, s));
            }
        } else {
            unexpected(p);
        }
    }
    n->a = l.head;
    n->b = parse_from_source(p);
    n->c = parse_with_clause(p);
    semicolon(p);
    return finish(p, n);
}

static bool is_async_function(js_parser* p) {
    if (!is_kw(p, JK_ASYNC)) return false;
    js_token t = peek(p);
    return tok_is_kw(&t, JK_FUNCTION) && !t.nl_before;
}

static js_node* parse_function_statement(js_parser* p, int ctx, bool is_async) {
    js_node* n = node(p, JN_FUNCTION, p->tok.pos);
    if (is_async) next(p);
    next(p);
    return parse_function(p, n, FN_STATEMENT | (ctx ? FN_HANGING : 0), is_async, 0, ctx);
}

static js_node* parse_export(js_parser* p) {
    js_node* n = node(p, JN_EXPORT_NAMED, p->tok.pos);
    next(p);
    if (eat(p, JT_STAR)) {
        n->type = JN_EXPORT_ALL;
        if (eat_kw(p, JK_AS)) {
            n->a = parse_module_export_name(p);
            check_export(p, name_atom(p, n->a), n->a->pos);
        }
        n->c = parse_from_source(p);
        n->d = parse_with_clause(p);
        semicolon(p);
        return finish(p, n);
    }
    if (is_kw(p, JK_DEFAULT)) {
        n->type = JN_EXPORT_DEFAULT;
        check_export(p, p->kw_atoms[JK_DEFAULT], p->tok.pos);
        next(p);
        if (is_kw(p, JK_FUNCTION) || is_async_function(p)) {
            js_node* f = node(p, JN_FUNCTION, p->tok.pos);
            bool is_async = is_kw(p, JK_ASYNC);
            if (is_async) next(p);
            next(p);
            n->a = parse_function(p, f, FN_STATEMENT | FN_NULLABLE, is_async, 0, 0);
        } else if (is_kw(p, JK_CLASS)) {
            n->a = parse_class(p, true, true);
        } else {
            n->a = parse_maybe_assign(p, 0, 0);
            semicolon(p);
        }
        return finish(p, n);
    }
    if (is_kw(p, JK_VAR) || is_kw(p, JK_CONST) || is_kw(p, JK_LET) || is_kw(p, JK_FUNCTION) || is_kw(p, JK_CLASS) ||
        is_async_function(p)) {
        js_node* d = parse_statement(p, 0, false);
        n->a = d;
        if (d->type == JN_VAR) {
            for (js_node* c = d->a; c; c = c->next) bound_names(p, c->a, export_binding, 0);
        } else if (d->a && d->a->type == JN_IDENT) {
            check_export(p, d->a->v.atom, d->a->pos);
        }
        return finish(p, n);
    }
    expect(p, JT_LBRACE);
    nlist l = {0};
    bool first = true;
    while (!eat(p, JT_RBRACE) && !p->failed) {
        if (!first) {
            expect(p, JT_COMMA);
            if (eat(p, JT_RBRACE)) break;
        }
        first = false;
        js_node* s = node(p, JN_EXPORT_SPEC, p->tok.pos);
        s->a = parse_module_export_name(p);
        s->b = eat_kw(p, JK_AS) ? parse_module_export_name(p) : s->a;
        check_export(p, name_atom(p, s->b), s->b->pos);
        push(&l, finish(p, s));
    }
    n->b = l.head;
    if (is_kw(p, JK_FROM)) {
        n->c = parse_from_source(p);
        n->d = parse_with_clause(p);
    } else {
        for (js_node* s = l.head; s && !p->failed; s = s->next) {
            if (s->a->type == JN_STRING) {
                error_at(p, s->a->pos, "a string export name needs a from clause");
                break;
            }
            check_unreserved(p, s->a->v.atom, s->a->pos);
            hbuf_put_ptr(&p->export_locals, s->a);
        }
    }
    semicolon(p);
    return finish(p, n);
}

static js_node* statement_inner(js_parser* p, int ctx, bool top) {
    uint32_t start = p->tok.pos;
    if (is_let(p, ctx)) {
        if (ctx) unexpected(p);
        return parse_var_statement(p, JV_LET);
    }
    if (is_using(p, false)) {
        if (ctx) unexpected(p);
        return parse_var_statement(p, JV_USING);
    }
    if (is_await_using(p)) {
        if (ctx) unexpected(p);
        return parse_var_statement(p, JV_AWAIT_USING);
    }
    int kw = at(p, JT_NAME) && !p->tok.escaped ? p->tok.atom->kw : 0;
    switch (kw) {
    case JK_BREAK: return parse_break_continue(p, true);
    case JK_CONTINUE: return parse_break_continue(p, false);
    case JK_DEBUGGER: {
        js_node* n = node(p, JN_DEBUGGER, start);
        next(p);
        semicolon(p);
        return finish(p, n);
    }
    case JK_DO: {
        js_node* n = node(p, JN_DO_WHILE, start);
        mark_loop_labels(p, start);
        next(p);
        n->d = parse_loop_body(p);
        expect_kw(p, JK_WHILE);
        n->a = parse_paren_expr(p);
        eat(p, JT_SEMI);
        return finish(p, n);
    }
    case JK_FOR: return parse_for(p);
    case JK_FUNCTION:
        if (ctx && (p->strict || (ctx != CTX_IF && ctx != CTX_LABEL))) {
            error_at(p, start, "function declarations are not allowed in this context");
            return node(p, JN_EMPTY, start);
        }
        return parse_function_statement(p, ctx, false);
    case JK_CLASS:
        if (ctx) unexpected(p);
        return parse_class(p, true, false);
    case JK_IF: {
        js_node* n = node(p, JN_IF, start);
        next(p);
        n->a = parse_paren_expr(p);
        js_scope s;
        enter_scope(p, &s, 0);
        n->b = parse_statement(p, CTX_IF, false);
        exit_scope(p);
        if (eat_kw(p, JK_ELSE)) {
            enter_scope(p, &s, 0);
            n->c = parse_statement(p, CTX_IF, false);
            exit_scope(p);
        }
        return finish(p, n);
    }
    case JK_RETURN: {
        js_node* n = node(p, JN_RETURN, start);
        if (!in_function(p)) error_at(p, start, "illegal return statement");
        next(p);
        if (!eat(p, JT_SEMI) && !can_insert_semicolon(p)) {
            n->a = parse_expression(p, 0, 0);
            semicolon(p);
        }
        return finish(p, n);
    }
    case JK_SWITCH: return parse_switch(p);
    case JK_THROW: {
        js_node* n = node(p, JN_THROW, start);
        next(p);
        if (p->tok.nl_before) error_at(p, p->prev_end, "illegal newline after throw");
        n->a = parse_expression(p, 0, 0);
        semicolon(p);
        return finish(p, n);
    }
    case JK_TRY: return parse_try(p);
    case JK_CONST:
    case JK_VAR:
        if (ctx && kw != JK_VAR) unexpected(p);
        return parse_var_statement(p, kw == JK_VAR ? JV_VAR : JV_CONST);
    case JK_WHILE: {
        js_node* n = node(p, JN_WHILE, start);
        mark_loop_labels(p, start);
        next(p);
        n->a = parse_paren_expr(p);
        n->d = parse_loop_body(p);
        return finish(p, n);
    }
    case JK_WITH: {
        js_node* n = node(p, JN_WITH, start);
        if (p->strict) error_at(p, start, "strict mode code may not include a with statement");
        next(p);
        n->a = parse_paren_expr(p);
        n->d = parse_statement(p, CTX_OTHER, false);
        return finish(p, n);
    }
    case JK_IMPORT: {
        js_token t = peek(p);
        if (t.type == JT_LPAREN || t.type == JT_DOT) break;
        if (!top || !p->module) {
            error_at(p, start, p->module ? "import declarations may only appear at top level" : "cannot use import statement outside a module");
            return node(p, JN_EMPTY, start);
        }
        return parse_import(p);
    }
    case JK_EXPORT:
        if (!top || !p->module) {
            error_at(p, start, p->module ? "export declarations may only appear at top level" : "unexpected token 'export'");
            return node(p, JN_EMPTY, start);
        }
        return parse_export(p);
    }
    if (at(p, JT_LBRACE)) return parse_block(p, true);
    if (at(p, JT_SEMI)) {
        js_node* n = node(p, JN_EMPTY, start);
        next(p);
        return finish(p, n);
    }
    if (is_async_function(p)) {
        if (ctx) unexpected(p);
        return parse_function_statement(p, ctx, true);
    }
    if (at(p, JT_NAME) && peek(p).type == JT_COLON) {
        js_node* e = node(p, JN_IDENT, start);
        js_atom* a = parse_label_ident(p);
        next(p);
        if (!push_label(p, a, e->pos)) return e;
        // labels directly in front of this one label the same statement
        for (uint32_t i = p->label_count - 1; i > p->label_base; i--) {
            js_label* l = &p->labels[i - 1];
            if (l->stmt_start != start) break;
            l->stmt_start = p->tok.pos;
        }
        p->labels[p->label_count - 1].stmt_start = p->tok.pos;
        js_node* n = node(p, JN_LABELED, start);
        n->v.atom = a;
        n->d = parse_statement(p, ctx ? (ctx | CTX_LABEL) : CTX_LABEL, false);
        pop_label(p);
        return finish(p, n);
    }
    js_node* n = node(p, JN_EXPR_STMT, start);
    n->a = parse_expression(p, 0, 0);
    semicolon(p);
    return finish(p, n);
}

static js_node* parse_statement(js_parser* p, int ctx, bool top) {
    p->depth++;
    js_node* r = too_deep(p) ? node(p, JN_EMPTY, p->tok.pos) : statement_inner(p, ctx, top);
    p->depth--;
    return r;
}

static bool is_use_strict(js_parser* p, js_node* s) {
    return s->end - s->pos == 12 && __builtin_memcmp(p->src + s->pos + 1, "use strict", 10) == 0;
}

// Statements up to `end` (not consumed); with directives, the leading string
// expression statements are a directive prologue.
static js_node* parse_statements_into(js_parser* p, int end, bool directives, bool top) {
    nlist l = {0};
    bool prologue = directives;
    uint32_t octal_pos = 0;
    while (!at(p, end) && !p->failed) {
        if (at(p, JT_EOF)) {
            unexpected(p);
            break;
        }
        if (prologue && at(p, JT_STRING)) {
            js_token t = p->tok;
            js_node* s = parse_statement(p, 0, top);
            if (s->type == JN_EXPR_STMT && s->a->type == JN_STRING && !(s->a->flags & JF_PAREN) && s->a->pos == t.pos &&
                s->a->end == t.end) {
                s->flags |= JF_DIRECTIVE;
                if (t.octal && !octal_pos) octal_pos = t.pos + 1;
                if (is_use_strict(p, s->a)) {
                    if (p->fn_nonsimple) error_at(p, t.pos, "'use strict' not allowed in function with non-simple parameters");
                    if (octal_pos) error_at(p, octal_pos - 1, "octal escape sequences are not allowed in strict mode");
                    p->strict = true;
                }
            } else {
                prologue = false;
            }
            push(&l, s);
            continue;
        }
        prologue = false;
        push(&l, parse_statement(p, 0, top));
    }
    return l.head;
}

// ---- entry ----

static void pos_to_line_col(js_parser* p, js_program* prog) {
    uint32_t line = 1, col = 1;
    const uint8_t* s = p->src;
    for (uint32_t i = 0; i < prog->err_pos && i < p->len; i++) {
        uint8_t c = s[i];
        if (c == '\n' || (c == '\r' && !(i + 1 < p->len && s[i + 1] == '\n')) ||
            (c == 0xE2 && i + 2 < p->len && s[i + 1] == 0x80 && (s[i + 2] == 0xA8 || s[i + 2] == 0xA9))) {
            line++;
            col = 1;
            if (c == 0xE2) i += 2;
        } else if ((c & 0xC0) != 0x80 && c != '\r') {
            col++;
        }
    }
    prog->err_line = line;
    prog->err_col = col;
}

bool js_parse(const uint8_t* src, uint32_t len, int flags, js_program* prog) {
    return js_parse_eval(src, len, flags, 0, 0, prog);
}

bool js_parse_eval(const uint8_t* src, uint32_t len, int flags, const char* privs, uint32_t privs_len, js_program* prog) {
    *prog = (js_program) {0};
    js_parser p = {0};
    p.src = src;
    p.len = len;
    p.mem = &prog->mem;
    prog->mem.min_chunk = 16384;  // most scripts (and every eval) are small
    p.module = (flags & JS_PARSE_MODULE) != 0;
    p.wtf8 = (flags & JS_PARSE_WTF8) != 0;
    p.eval_new_target = (flags & JS_PARSE_NEW_TARGET) != 0;
    p.eval_super = (flags & JS_PARSE_SUPER_PROP) != 0;
    p.eval_no_args = (flags & JS_PARSE_NO_ARGUMENTS) != 0;
    p.strict = p.module || (flags & JS_PARSE_STRICT);
    jl_init(&p);
    js_scope top;
    enter_scope(&p, &top, SC_TOP);
    js_class_ctx outer = {0, 0, {0}};
    if (privs_len) {  // the enclosing classes' private names, as one class around the eval code
        outer.id = ++p.next_scope_id;
        p.cls = &outer;
        for (uint32_t i = 0; i < privs_len;) {
            uint32_t n = 0;
            while (i + n < privs_len && privs[i + n]) n++;
            js_atom* a = jl_atom(&p, privs + i, n);
            js_decl* d = a ? decl_find(&p, outer.id, a, true) : 0;
            if (d) d->flags = PN_PLAIN;
            i += n + 1;
        }
    }
    js_node* root = node(&p, JN_PROGRAM, 0);
    next(&p);
    root->a = parse_statements_into(&p, JT_EOF, true, true);
    if (privs_len) exit_class(&p, &outer);
    root->end = len;
    if (p.strict) root->flags |= JF_STRICT;
    if (!p.failed && p.module) {
        js_node** locals = HBUF_PTRS(&p.export_locals, js_node*);
        for (uint32_t i = 0; i < HBUF_PTR_LEN(&p.export_locals) && !p.failed; i++)
            if (!(decl_flags(&p, &top, locals[i]->v.atom) & D_ANY)) error_at(&p, locals[i]->pos, "export of an undeclared name");
    }
    if (!p.failed && (p.sb.failed || p.export_locals.failed)) error_at(&p, 0, "out of memory");
    hbuf_free(&p.sb);
    hbuf_free(&p.export_locals);
    hbuf_free(&p.export_names);
    prog->ok = !p.failed;
    if (p.failed) {
        prog->err_pos = p.err_pos;
        for (uint32_t i = 0; i < sizeof prog->err; i++) {
            prog->err[i] = p.err[i];
            if (!p.err[i]) break;
        }
        pos_to_line_col(&p, prog);
    } else {
        prog->root = root;
    }
    return prog->ok;
}

void js_program_free(js_program* prog) {
    arena_free(&prog->mem);
    prog->root = 0;
}
