// The bytecode compiler: AST (js_parse.c) -> js_code.
//
// Two passes over each program. The analysis pass builds the scope tree
// (function, block, catch, with scopes), hoists declarations and resolves
// every identifier, marking a binding captured when a closure, a `with`
// body or a direct eval can see it - captured bindings live in heap
// environments (js_env), the rest in frame locals. The code pass emits
// stack bytecode, resolving names again against the same scopes: a local
// slot, an environment slot `hops` environments up, or - past a `with`, a
// sloppy direct eval or the top - a lookup by name.
//
// Left-deep chains (a+b+c..., a.b.c..., f()()...) are walked iteratively:
// the parser bounds every other kind of nesting.

#include "js_int.h"
#include "js_op.h"
#include "js_rt.h"

enum { BK_VAR, BK_FUNC, BK_PARAM, BK_LET, BK_CONST, BK_CLASS, BK_CATCH, BK_ARGS, BK_CALLEE,
       BK_IMPORT };  // a module's named import: slot = its import index (an indirect binding)
enum { CS_FUNC, CS_BLOCK, CS_CATCH, CS_WITH, CS_GLOBAL, CS_EVAL, CS_FNAME, CS_MODULE };

typedef struct cbind {
    js_atom* name;
    uint8_t kind;
    bool captured;
    bool env;          // lives in the scope's environment
    bool annexb;       // a block function also copied to a var binding
    bool tdz;          // a parameter of a non-simple list: in TDZ until its turn
    bool ns_import;    // import * as x: initialized by linking (no TDZ mark)
    uint32_t slot;     // local slot or environment slot
    uint32_t pslot;    // parameters: the frame slot holding the argument
    struct cbind* next;
} cbind;

typedef struct cfunc cfunc;

typedef struct cscope {
    struct cscope* parent;
    cfunc* fn;
    uint8_t type;
    bool has_env;
    bool dyn;          // sloppy direct eval may add names here (function var scope)
    bool varbody;      // the body's var scope of a function with parameter expressions
    cbind* binds;
    cbind* last;
    uint32_t nbinds;
    uint32_t env_size;
    int32_t names_const;
    js_node* node;
} cscope;

typedef struct {
    uint32_t key;      // const index + 1 by hash of value
} cslot;

struct cfunc {
    cfunc* parent;
    js_node* node;     // JN_FUNCTION, or NULL for script/eval
    cscope* scope;     // var scope (with parameter expressions: the parameters' scope)
    cscope* body_scope;// with parameter expressions: the body's vars, functions and lexicals
    bool strict, arrow, has_eval, uses_args, uses_this, global, eval, method, ctor;
    bool complex;      // parameters with defaults, a rest or patterns
    bool in_params;    // compiling the parameters' initialization
    uint8_t ctor_kind; // a class constructor: CK_BASE / CK_DERIVED
    bool default_ctor; // ... the implicit one
    cbind* args_bind;
    cbind* callee_bind;
    // code
    hbuf bc;
    hbuf consts;       // jsv
    uint32_t* chash;   // const dedup: index + 1
    uint32_t chash_cap;
    hbuf handlers;     // js_handler
    uint32_t nlocals;
    int32_t depth, maxdepth;
    uint32_t cv_slot;  // completion value (script / eval), +1
    uint32_t ret_slot; // return value through finally, +1
    struct cctl* ctl;  // control stack
    uint32_t try_depth;
    struct cctl* body_ctl; // a derived constructor: the control stack at its body
    hbuf dret;         // ... its returns: jumps to the check after the body (u32 patch positions)
};

// Control entries: loops, switches, labels, try/finally, environments.
enum { CT_LOOP, CT_SWITCH, CT_LABEL, CT_BLOCK_LABEL, CT_ENV, CT_TRY, CT_FINALLY_TRY, CT_FINALLY_BODY, CT_FOR_IN, CT_FOR_OF };
typedef struct cctl {
    struct cctl* prev;
    uint8_t type;
    js_atom* label;
    hbuf breaks;       // u32 patch positions
    hbuf conts;
    uint32_t finally_pc;  // CT_FINALLY_TRY: patch list of jumps into the finally (positions)
    hbuf fin_jumps;
    int32_t depth;     // operand stack depth at entry
    bool aw;           // CT_FOR_OF: for await (closing awaits return()'s result)
} cctl;

// Annex B var names of a sloppy script or eval, with the local holding
// whether the binding could be made (OP_DECL_ANNEXB)
// private names (#x) and the hidden bindings of derived constructors are
// bindings with made-up atoms no identifier can spell
typedef struct fatom {
    js_atom* src;      // the parser atom (private names: without the #)
    js_atom* fake;
    struct fatom* next;
} fatom;

enum { CK_NONE, CK_BASE, CK_DERIVED };

typedef struct abname {
    js_atom* name;
    uint32_t slot;
    struct abname* next;
} abname;

typedef struct {
    js_vm* vm;
    arena mem;
    const uint8_t* src;
    uint32_t len;
    jsv source;
    uint32_t* u16_at;       // UTF-16 offset of every 64th source byte; null when the source is ASCII
    const char* err;
    uint32_t err_pos;
    bool failed;
    // node -> scope / function
    js_node** mkeys;
    void** mvals;
    uint32_t mcap, mcount;
    // atom -> runtime atom (js_atom.label holds index + 1 during compilation)
    hbuf ratoms;       // jsv
    hbuf touched;      // js_atom* whose label we changed
    cfunc* fn;         // current (both passes)
    cscope* scope;
    const js_compile_opts* opts;
    uint32_t depth;
    abname* annexb;
    hbuf* chain_sites;    // inside an optional chain: (patch, stack entries to drop) per ?. check
    int32_t chain_base;
    fatom* privs;
    js_atom* atom_this;   // a derived constructor's this (TDZ until super())
    js_atom* atom_ctor;   // ... and the constructor itself (super())
    uint8_t pending_ctor; // CK_*: the next an_function analyzes a class constructor
    uint32_t using_local; // the resource list of the statements being compiled (local + 1), 0 none
    js_node* for_using;   // the for (using ...;;) whose disposing region is being compiled
    bool module;          // compiling a module
    bool tla;             // ... with a top-level await
    uint8_t eval_params;  // eval code called from parameter expressions (js_compile_opts.in_params)
    bool eval_new_target; // eval code where new.target is allowed
    js_atom* atom_default;      // "*default*": export default's binding
    js_atom* atom_default_name; // "default": the name its anonymous function or class gets
} comp;

static uint32_t u16_pos(comp* c, uint32_t pos);

// Growable buffers of the compiler live in its arena (abandoned blocks and
// all go with arena_free at the end): nothing leaks when a failure returns
// early, and no buffer is a mapping of its own.
static bool cb_reserve(comp* c, hbuf* b, uint32_t extra) {
    uint64_t need = (uint64_t) b->len + extra;
    if (need <= b->cap) return true;
    if (need > 0x7FFFFFFFu) {
        b->failed = true;
        return false;
    }
    uint64_t cap = b->cap ? (uint64_t) b->cap * 2 : 256;
    while (cap < need) cap *= 2;
    uint8_t* p = (uint8_t*) arena_alloc(&c->mem, cap);
    if (!p) {
        b->failed = true;
        return false;
    }
    for (uint32_t i = 0; i < b->len; i++) p[i] = b->p[i];
    b->p = p;
    b->cap = (uint32_t) cap;
    return true;
}

static bool cb_push(comp* c, hbuf* b, const void* data, uint32_t n) {
    if (!cb_reserve(c, b, n)) return false;
    const uint8_t* d = (const uint8_t*) data;
    for (uint32_t i = 0; i < n; i++) b->p[b->len + i] = d[i];
    b->len += n;
    return true;
}

static void cb_free(hbuf* b) {
    b->p = 0;
    b->len = b->cap = 0;
    b->failed = false;
}

static void fail(comp* c, js_node* n, const char* msg) {
    if (!c->failed) {
        c->failed = true;
        c->err = msg;
        c->err_pos = n ? n->pos : 0;
    }
}

static void* calloc_c(comp* c, uint64_t n) {
    void* p = arena_alloc(&c->mem, n);
    if (!p) fail(c, 0, "out of memory");
    return p;
}

// ---- node map ----
static uint32_t ptr_hash(const void* p) {
    uint64_t x = (uint64_t) (uintptr_t) p * 0x9E3779B97F4A7C15ull;
    return (uint32_t) (x >> 32);
}

static void map_put(comp* c, js_node* k, void* v) {
    if ((c->mcount + 1) * 2 > c->mcap) {
        uint32_t cap = c->mcap ? c->mcap * 2 : 256;
        js_node** nk = (js_node**) arena_alloc(&c->mem, (uint64_t) cap * sizeof(void*));
        void** nv = (void**) arena_alloc(&c->mem, (uint64_t) cap * sizeof(void*));
        if (!nk || !nv) {
            fail(c, k, "out of memory");
            return;
        }
        for (uint32_t i = 0; i < c->mcap; i++) {
            if (!c->mkeys[i]) continue;
            uint32_t j = ptr_hash(c->mkeys[i]) & (cap - 1);
            while (nk[j]) j = (j + 1) & (cap - 1);
            nk[j] = c->mkeys[i];
            nv[j] = c->mvals[i];
        }
        c->mkeys = nk;
        c->mvals = nv;
        c->mcap = cap;
    }
    uint32_t j = ptr_hash(k) & (c->mcap - 1);
    while (c->mkeys[j] && c->mkeys[j] != k) j = (j + 1) & (c->mcap - 1);
    if (!c->mkeys[j]) c->mcount++;
    c->mkeys[j] = k;
    c->mvals[j] = v;
}

static void* map_get(comp* c, js_node* k) {
    if (!c->mcap) return 0;
    uint32_t j = ptr_hash(k) & (c->mcap - 1);
    while (c->mkeys[j]) {
        if (c->mkeys[j] == k) return c->mvals[j];
        j = (j + 1) & (c->mcap - 1);
    }
    return 0;
}

// ---- runtime atoms ----
static jsv ratom(comp* c, js_atom* a) {
    if (a->label && a->label <= c->ratoms.len / 8) return ((jsv*) c->ratoms.p)[a->label - 1];
    jsv s = js_str_from_utf8(c->vm, a->s, a->len);
    jsv at = s == JSV_UNDEF ? s : js_intern(c->vm, s);
    if (at == JSV_UNDEF) {
        fail(c, 0, "out of memory");
        return JS_A(c->vm, JS_ATOM_EMPTY);
    }
    cb_push(c, &c->ratoms, &at, 8);
    cb_push(c, &c->touched, &a, sizeof a);
    a->label = c->ratoms.len / 8;
    return at;
}

static bool atom_is(js_atom* a, const char* s) {
    uint32_t i = 0;
    while (i < a->len && s[i] && a->s[i] == s[i]) i++;
    return i == a->len && !s[i];
}

static js_atom* fake_atom(comp* c, const char* pre, js_atom* src) {
    uint32_t pl = 0;
    while (pre[pl]) pl++;
    uint32_t len = pl + (src ? src->len : 0);
    js_atom* a = (js_atom*) calloc_c(c, sizeof(js_atom) + len + 1);
    if (!a) return 0;
    a->len = len;
    for (uint32_t i = 0; i < pl; i++) a->s[i] = pre[i];
    for (uint32_t i = 0; src && i < src->len; i++) a->s[pl + i] = src->s[i];
    return a;
}

// the binding name of private name #x: one atom per name in the compilation
static js_atom* priv_atom(comp* c, js_atom* x) {
    for (fatom* f = c->privs; f; f = f->next)
        if (f->src == x) return f->fake;
    fatom* f = (fatom*) calloc_c(c, sizeof(fatom));
    js_atom* a = fake_atom(c, "#", x);
    if (!f || !a) return x;
    f->src = x;
    f->fake = a;
    f->next = c->privs;
    c->privs = f;
    return a;
}

// the function whose this a this expression means (arrows have none)
static cfunc* this_func(comp* c) {
    cfunc* f = c->fn;
    while (f && f->arrow) f = f->parent;
    return f;
}

static bool in_derived_ctor(comp* c) {
    cfunc* f = this_func(c);
    return f && f->ctor_kind == CK_DERIVED;
}

// ================= analysis =================

static cscope* new_scope(comp* c, uint8_t type, js_node* node) {
    cscope* s = (cscope*) calloc_c(c, sizeof(cscope));
    if (!s) return 0;
    s->parent = c->scope;
    s->fn = c->fn;
    s->type = type;
    s->node = node;
    s->names_const = -1;
    if (node) map_put(c, node, s);
    return s;
}

static cbind* find_in(cscope* s, js_atom* name) {
    for (cbind* b = s->binds; b; b = b->next)
        if (b->name == name) return b;
    return 0;
}

static cbind* declare(comp* c, cscope* s, js_atom* name, uint8_t kind) {
    cbind* b = find_in(s, name);
    if (b) {
        // var after var / function: one binding; a function declaration replaces the kind
        if (kind == BK_FUNC && (b->kind == BK_VAR || b->kind == BK_PARAM)) {
            if (b->kind == BK_VAR) b->kind = BK_FUNC;
        }
        if (kind == BK_CALLEE || kind == BK_ARGS) return b;
        return b;
    }
    b = (cbind*) calloc_c(c, sizeof(cbind));
    if (!b) return 0;
    b->name = name;
    b->kind = kind;
    if (s->last) s->last->next = b;
    else s->binds = b;
    s->last = b;
    s->nbinds++;
    return b;
}

static bool is_lexical(uint8_t k) {
    return k == BK_LET || k == BK_CONST || k == BK_CLASS;
}

static void an_expr(comp* c, js_node* n);
static void an_stmt(comp* c, js_node* n);
static void an_function(comp* c, js_node* fn);
static void an_class(comp* c, js_node* n);

// Bound names of a binding target (identifiers only for now; patterns walk).
static void declare_target(comp* c, cscope* s, js_node* t, uint8_t kind) {
    if (!t) return;
    switch (t->type) {
    case JN_IDENT: declare(c, s, t->v.atom, kind); break;
    case JN_ASSIGN_PATTERN: declare_target(c, s, t->a, kind); break;
    case JN_REST: declare_target(c, s, t->a, kind); break;
    case JN_ARRAY_PATTERN:
        for (js_node* e = t->a; e; e = e->next) declare_target(c, s, e, kind);
        break;
    case JN_OBJECT_PATTERN:
        for (js_node* e = t->a; e; e = e->next) declare_target(c, s, e->type == JN_PROPERTY ? e->b : e, kind);
        break;
    default: break;
    }
}

// var declarations (and Annex B function names) of a function body, not
// entering nested functions.
static void hoist_vars(comp* c, cscope* fs, js_node* n) {
    for (; n; n = n->next) {
        switch (n->type) {
        case JN_VAR:
            if (n->op == JV_VAR)
                for (js_node* d = n->a; d; d = d->next) declare_target(c, fs, d->a, BK_VAR);
            break;
        case JN_BLOCK: hoist_vars(c, fs, n->a); break;
        case JN_EXPORT_NAMED: if (n->a && n->a->type == JN_VAR) hoist_vars(c, fs, n->a); break;
        case JN_IF:
            hoist_vars(c, fs, n->b);
            hoist_vars(c, fs, n->c);
            break;
        case JN_FOR:
            if (n->a && n->a->type == JN_VAR) hoist_vars(c, fs, n->a);
            hoist_vars(c, fs, n->d);
            break;
        case JN_FOR_IN: case JN_FOR_OF:
            if (n->a && n->a->type == JN_VAR) hoist_vars(c, fs, n->a);
            hoist_vars(c, fs, n->d);
            break;
        case JN_WHILE: case JN_DO_WHILE: case JN_WITH: case JN_LABELED: hoist_vars(c, fs, n->d); break;
        case JN_SWITCH:
            for (js_node* k = n->b; k; k = k->next) hoist_vars(c, fs, k->b);
            break;
        case JN_TRY:
            hoist_vars(c, fs, n->a);
            hoist_vars(c, fs, n->c);
            hoist_vars(c, fs, n->d);
            break;
        default: break;
        }
        // hoist_vars walks lists through next itself; nested single statements
        // (if bodies etc.) are single nodes whose next is NULL
        if (n->type == JN_IF || n->type == JN_FOR || n->type == JN_WHILE) {}
    }
}

// Lexical declarations directly in a statement list.
// a module item's declaration (export var / let / ..., export default function / class)
static js_node* exported_decl(js_node* n) {
    if (n->type == JN_EXPORT_NAMED && n->a) return n->a;
    if (n->type == JN_EXPORT_DEFAULT && n->a && (n->a->type == JN_FUNCTION || n->a->type == JN_CLASS) &&
        (n->a->flags & JF_DECL))
        return n->a;
    return n;
}

static void declare_lexicals(comp* c, cscope* s, js_node* list, bool fn_top) {
    for (js_node* n = list; n; n = n->next) {
        js_node* d = exported_decl(n);
        if (d->type == JN_LABELED) {
            while (d && d->type == JN_LABELED) d = d->d;
            if (!d || d->type != JN_FUNCTION) continue;
        }
        if (d->type == JN_VAR && d->op != JV_VAR) {
            for (js_node* x = d->a; x; x = x->next) declare_target(c, s, x->a, d->op == JV_LET ? BK_LET : BK_CONST);
        } else if (d->type == JN_CLASS && (d->flags & JF_DECL) && !d->a && d != n) {
            declare(c, s, c->atom_default, BK_CLASS);  // export default class {}
        } else if (d->type == JN_FUNCTION && (d->flags & JF_DECL) && !d->a && d != n) {
            declare(c, s, c->atom_default, BK_FUNC);   // export default function () {}
        } else if (d->type == JN_CLASS && (d->flags & JF_DECL) && d->a) {
            declare(c, s, d->a->v.atom, BK_CLASS);
        } else if (d->type == JN_FUNCTION && (d->flags & JF_DECL) && d->a) {
            // a script's and a sloppy eval's are var declarations of the global object /
            // the caller's variable environment (OP_DECL_FUNC), resolved by name
            if (fn_top && (s->type == CS_GLOBAL || (s->type == CS_EVAL && !c->fn->strict))) continue;
            // function declarations: var-like at function top level, lexical in blocks
            declare(c, s, d->a->v.atom, fn_top ? BK_FUNC : BK_LET);
            cbind* b = find_in(s, d->a->v.atom);
            if (b && !fn_top) b->kind = BK_FUNC;  // initialized at block entry, never in TDZ
        }
    }
}

// ---- Annex B.3.3 (B.3.2.2 / B.3.2.3 for scripts and eval): a function
// declaration in a block of sloppy code also gets a var binding, assigned
// when the declaration is evaluated, if a var declaration of its name in
// its place would be no early error: no lexical declaration of the name in
// any enclosing block (block functions of enclosing blocks count), for
// head or catch pattern, nor at the top level, and not a parameter. ----

typedef struct alevel {
    struct alevel* up;
    js_node* list;   // statements directly in it
    js_node* sw;     // a switch: every case's statements
    js_node* head;   // a let / const for head, or a catch parameter pattern
} alevel;

static bool target_binds(js_node* t, js_atom* name) {
    if (!t) return false;
    switch (t->type) {
    case JN_IDENT: return t->v.atom == name;
    case JN_ASSIGN_PATTERN: case JN_REST: return target_binds(t->a, name);
    case JN_ARRAY_PATTERN:
        for (js_node* e = t->a; e; e = e->next)
            if (target_binds(e, name)) return true;
        return false;
    case JN_OBJECT_PATTERN:
        for (js_node* e = t->a; e; e = e->next)
            if (target_binds(e->type == JN_PROPERTY ? e->b : e, name)) return true;
        return false;
    default: return false;
    }
}

static bool decls_bind(js_node* var, js_atom* name) {
    for (js_node* x = var->a; x; x = x->next)
        if (target_binds(x->a, name)) return true;
    return false;
}

static bool list_declares(js_node* list, js_atom* name, bool fns) {
    for (js_node* n = list; n; n = n->next) {
        js_node* d = n;
        while (d && d->type == JN_LABELED) d = d->d;
        if (!d) continue;
        if (d->type == JN_FUNCTION) {
            if (fns && (d->flags & JF_DECL) && d->a && d->a->v.atom == name) return true;
        } else if (d != n) {
            continue;  // labels go only on functions in a declaration position
        } else if (d->type == JN_VAR && d->op != JV_VAR) {
            if (decls_bind(d, name)) return true;
        } else if (d->type == JN_CLASS && (d->flags & JF_DECL) && d->a && d->a->v.atom == name) {
            return true;
        }
    }
    return false;
}

static bool level_declares(alevel* l, js_atom* name, bool fns) {
    if (l->head && (l->head->type == JN_VAR ? decls_bind(l->head, name) : target_binds(l->head, name))) return true;
    if (l->sw)
        for (js_node* k = l->sw->b; k; k = k->next)
            if (list_declares(k->b, name, fns)) return true;
    return list_declares(l->list, name, fns);
}

static void annexb_fn(comp* c, cscope* fs, js_node* d, alevel* own) {
    js_atom* name = d->a->v.atom;
    if (fs->type == CS_FUNC && atom_is(name, "arguments")) return;
    for (alevel* l = own; l; l = l->up)
        if (level_declares(l, name, l != own)) return;
    cbind* b = find_in(fs, name);
    if (b && (is_lexical(b->kind) || b->kind == BK_PARAM)) return;
    if (fs->varbody) {
        cbind* pb = find_in(fs->parent, name);
        if (pb && pb->kind == BK_PARAM) return;
    }
    map_put(c, (js_node*) ((uintptr_t) d + 2), fs);  // keyed next to the function node
    if (fs->type == CS_FUNC) {
        if (!b) declare(c, fs, name, BK_VAR);
        return;
    }
    abname** at = &c->annexb;  // in source order
    for (; *at; at = &(*at)->next)
        if ((*at)->name == name) return;
    abname* a = (abname*) calloc_c(c, sizeof(abname));
    if (!a) return;
    a->name = name;
    *at = a;
}

static void annexb_stmt(comp* c, cscope* fs, js_node* n, alevel* up);

static void annexb_list(comp* c, cscope* fs, js_node* list, alevel* l) {
    for (js_node* n = list; n; n = n->next) {
        js_node* d = n;
        while (d && d->type == JN_LABELED) d = d->d;
        if (d && d->type == JN_FUNCTION && (d->flags & JF_DECL) && d->a) {
            if (d->flags & (JF_GENERATOR | JF_ASYNC)) continue;  // B.3.3: plain function declarations only
            if (l) annexb_fn(c, fs, d, l);
            continue;
        }
        annexb_stmt(c, fs, n, l);
    }
}

static bool is_fn_decl(js_node* n) {
    return n && n->type == JN_FUNCTION && (n->flags & JF_DECL) && n->a;
}

static void annexb_stmt(comp* c, cscope* fs, js_node* n, alevel* up) {
    if (!n) return;
    alevel l = {up, 0, 0, 0};
    switch (n->type) {
    case JN_BLOCK:
        l.list = n->a;
        annexb_list(c, fs, n->a, &l);
        break;
    case JN_IF:
        for (int k = 0; k < 2; k++) {
            js_node* b = k ? n->c : n->b;
            if (is_fn_decl(b)) {  // B.3.4: as if in a block of its own
                alevel lb = {up, b, 0, 0};
                annexb_fn(c, fs, b, &lb);
            } else {
                annexb_stmt(c, fs, b, up);
            }
        }
        break;
    case JN_FOR: case JN_FOR_IN: case JN_FOR_OF:
        if (n->a && n->a->type == JN_VAR && n->a->op != JV_VAR) {
            l.head = n->a;
            annexb_stmt(c, fs, n->d, &l);
        } else {
            annexb_stmt(c, fs, n->d, up);
        }
        break;
    case JN_WHILE: case JN_DO_WHILE: case JN_WITH: case JN_LABELED: annexb_stmt(c, fs, n->d, up); break;
    case JN_SWITCH:
        l.sw = n;
        for (js_node* k = n->b; k; k = k->next) annexb_list(c, fs, k->b, &l);
        break;
    case JN_TRY:
        annexb_stmt(c, fs, n->a, up);
        if (n->c) {
            if (n->b && n->b->type != JN_IDENT) {  // B.3.4: a plain catch parameter doesn't conflict
                l.head = n->b;
                annexb_stmt(c, fs, n->c, &l);
            } else {
                annexb_stmt(c, fs, n->c, up);
            }
        }
        annexb_stmt(c, fs, n->d, up);
        break;
    default: break;
    }
}

// A synthetic function node: a field initializer (an expression body), a
// static block (a block body) or an implicit constructor (an empty one).
static js_node* synth_fn(comp* c, js_node* at, js_node* body, bool expr) {
    js_node* f = (js_node*) calloc_c(c, sizeof(js_node));
    if (!f) return 0;
    f->type = JN_FUNCTION;
    f->flags = JF_METHOD | JF_STRICT | (expr ? JF_EXPR_BODY : 0);
    f->pos = at->pos;
    f->end = at->end;
    if (!body) {
        body = (js_node*) calloc_c(c, sizeof(js_node));
        if (!body) return 0;
        body->type = JN_BLOCK;
    }
    f->c = body;
    return f;
}

// Classes: a block scope holds the inner name and the private names;
// methods, field initializers (each a method of its own, as the spec has
// it) and static blocks are functions analyzed in it.
static void an_class(comp* c, js_node* n) {
    cscope* s = new_scope(c, CS_BLOCK, n);
    if (!s) return;
    c->scope = s;
    if (n->a) declare(c, s, n->a->v.atom, BK_CONST);
    js_node* ctor = 0;
    for (js_node* e = n->c; e; e = e->next) {
        if (e->a && e->a->type == JN_PRIVATE_NAME) declare(c, s, priv_atom(c, e->a->v.atom), BK_CONST);
        if (e->op == JC_CONSTRUCTOR) ctor = e->b;
    }
    if (n->b) an_expr(c, n->b);
    for (js_node* e = n->c; e && !c->failed; e = e->next) {
        if ((e->flags & JF_COMPUTED) && e->a) an_expr(c, e->a);
        switch (e->op) {
        case JC_CONSTRUCTOR:
            c->pending_ctor = n->b ? CK_DERIVED : CK_BASE;
            an_function(c, e->b);
            break;
        case JC_METHOD: case JC_GET: case JC_SET: an_function(c, e->b); break;
        case JC_FIELD:
            if (e->b) {
                js_node* f = synth_fn(c, e, e->b, true);
                if (!f) return;
                map_put(c, e, f);
                an_function(c, f);
            }
            break;
        case JC_STATIC_BLOCK: {
            js_node* f = synth_fn(c, e, e->b, false);
            if (!f) return;
            map_put(c, e, f);
            an_function(c, f);
            break;
        }
        default: fail(c, e, "unsupported: accessor fields"); return;
        }
    }
    if (!ctor) {
        js_node* f = synth_fn(c, n, 0, false);
        if (!f) return;
        map_put(c, (js_node*) ((uintptr_t) n + 1), f);
        c->pending_ctor = n->b ? CK_DERIVED : CK_BASE;
        an_function(c, f);
        cfunc* cf = (cfunc*) map_get(c, f);
        if (cf) cf->default_ctor = true;
    }
    c->scope = s->parent;
}

// Resolution during analysis: marks captures.
static void an_ref(comp* c, js_atom* name) {
    bool crossed_fn = false, crossed_with = false;
    for (cscope* s = c->scope; s; s = s->parent) {
        cbind* b = find_in(s, name);
        if (!b && s->type == CS_FUNC && !s->varbody && s->fn->node && !s->fn->arrow && atom_is(name, "arguments")) {
            b = declare(c, s, name, BK_ARGS);
            s->fn->args_bind = b;
        }
        if (b) {
            if (b->kind == BK_VAR && s->type == CS_FUNC && !s->varbody && s->fn->node && !s->fn->arrow && atom_is(name, "arguments"))
                s->fn->args_bind = b;  // var arguments: the same binding, holding the object
            if (crossed_fn || crossed_with) b->captured = true;
            return;
        }
        if (s->type == CS_WITH) crossed_with = true;
        if (s->type == CS_FUNC && s->parent && s->parent->fn != s->fn) crossed_fn = true;
        if (s->type == CS_FNAME) crossed_fn = true;
    }
}

static void an_list(comp* c, js_node* n, bool stmts) {
    for (; n; n = n->next) {
        if (stmts) an_stmt(c, n);
        else an_expr(c, n);
    }
}

static void an_target(comp* c, js_node* t) {
    if (!t) return;
    switch (t->type) {
    case JN_IDENT: an_ref(c, t->v.atom); break;
    case JN_ASSIGN_PATTERN:
        an_target(c, t->a);
        an_expr(c, t->b);
        break;
    case JN_REST: an_target(c, t->a); break;
    case JN_ARRAY_PATTERN:
        for (js_node* e = t->a; e; e = e->next) an_target(c, e);
        break;
    case JN_OBJECT_PATTERN:
        for (js_node* e = t->a; e; e = e->next) {
            if (e->type == JN_PROPERTY) {
                if (e->flags & JF_COMPUTED) an_expr(c, e->a);
                an_target(c, e->b);
            } else {
                an_target(c, e);
            }
        }
        break;
    case JN_HOLE: break;
    default: an_expr(c, t); break;
    }
}

static void an_expr(comp* c, js_node* n) {
    while (n) {
        if (++c->depth > 4000) {
            c->depth--;
            fail(c, n, "too deeply nested");
            return;
        }
        js_node* next = 0;
        switch (n->type) {
        case JN_IDENT: an_ref(c, n->v.atom); break;
        case JN_THIS: case JN_SUPER:
            for (cfunc* f = c->fn; f; f = f->parent) {
                f->uses_this = true;
                if (!f->arrow) break;
            }
            if (in_derived_ctor(c)) {
                an_ref(c, c->atom_this);
                an_ref(c, c->atom_ctor);
            }
            break;
        case JN_PRIVATE_NAME: an_ref(c, priv_atom(c, n->v.atom)); break;
        case JN_FUNCTION: an_function(c, n); break;
        case JN_CLASS: an_class(c, n); break;
        case JN_BINARY: case JN_LOGICAL:
            an_expr(c, n->b);
            next = n->a;
            break;
        case JN_MEMBER:
            if (n->flags & JF_COMPUTED) an_expr(c, n->b);
            if (n->b && n->b->type == JN_PRIVATE_NAME) an_expr(c, n->b);
            next = n->a;
            break;
        case JN_CALL:
            an_list(c, n->b, false);
            if (n->a && n->a->type == JN_IDENT && atom_is(n->a->v.atom, "eval")) {
                // direct eval: every binding visible here must be findable by name
                for (cfunc* f = c->fn; f; f = f->parent) f->has_eval = true;
                for (cscope* s = c->scope; s; s = s->parent)
                    for (cbind* b = s->binds; b; b = b->next) b->captured = true;
                if (!c->fn->strict) {
                    c->fn->scope->dyn = true;
                    if (c->fn->body_scope) c->fn->body_scope->dyn = true;
                }
                for (cfunc* f = c->fn; f; f = f->parent) {
                    f->uses_this = true;
                    if (!f->arrow && f->node) {
                        f->uses_args = true;
                        break;
                    }
                }
            }
            next = n->a;
            break;
        case JN_NEW: an_list(c, n->b, false); next = n->a; break;
        case JN_ASSIGN:
            an_target(c, n->a);
            next = n->b;
            break;
        case JN_AWAIT:
            if (c->module && !c->fn->node) c->tla = true;
            next = n->a;
            break;
        case JN_UNARY: case JN_UPDATE: case JN_SPREAD: case JN_YIELD: next = n->a; break;
        case JN_CONDITIONAL:
            an_expr(c, n->a);
            an_expr(c, n->b);
            next = n->c;
            break;
        case JN_SEQUENCE: case JN_ARRAY: an_list(c, n->a, false); break;
        case JN_TEMPLATE: an_list(c, n->b, false); break;
        case JN_TAGGED: an_expr(c, n->a); an_list(c, n->b->b, false); break;
        case JN_OBJECT:
            for (js_node* p = n->a; p; p = p->next) {
                if (p->type == JN_SPREAD) {
                    an_expr(c, p->a);
                    continue;
                }
                if (p->flags & JF_COMPUTED) an_expr(c, p->a);
                if (p->flags & JF_SHORTHAND) an_ref(c, p->a->v.atom);
                else an_expr(c, p->b);
            }
            break;
        case JN_CHAIN: next = n->a; break;
        case JN_HOLE: break;
        case JN_ARRAY_PATTERN: case JN_OBJECT_PATTERN: case JN_ASSIGN_PATTERN: an_target(c, n); break;
        case JN_META: break;
        case JN_IMPORT_CALL: an_expr(c, n->b); next = n->a; break;
        default: break;
        }
        c->depth--;
        n = next;
    }
}

static void an_block_body(comp* c, js_node* node, js_node* list) {
    cscope* s = new_scope(c, CS_BLOCK, node);
    if (!s) return;
    c->scope = s;
    declare_lexicals(c, s, list, false);
    an_list(c, list, true);
    c->scope = s->parent;
}

static void an_stmt(comp* c, js_node* n) {
    if (!n || c->failed) return;
    if (++c->depth > 4000) {
        c->depth--;
        fail(c, n, "too deeply nested");
        return;
    }
    switch (n->type) {
    case JN_EXPR_STMT: case JN_THROW: case JN_RETURN: an_expr(c, n->a); break;
    case JN_VAR:
        if (n->op == JV_AWAIT_USING && c->module && !c->fn->node) c->tla = true;
        for (js_node* d = n->a; d; d = d->next) {
            an_target(c, d->a);
            an_expr(c, d->b);
        }
        break;
    case JN_FUNCTION: an_function(c, n); break;
    case JN_CLASS: an_class(c, n); break;
    case JN_EXPORT_NAMED: if (n->a) an_stmt(c, n->a); break;
    case JN_EXPORT_DEFAULT:
        if ((n->a->type == JN_FUNCTION || n->a->type == JN_CLASS) && (n->a->flags & JF_DECL)) an_stmt(c, n->a);
        else an_expr(c, n->a);
        break;
    case JN_BLOCK: an_block_body(c, n, n->a); break;
    case JN_IF:
        an_expr(c, n->a);
        for (int k = 1; k <= 2; k++) {
            js_node* b = k == 1 ? n->b : n->c;
            // B.3.4: a function declaration as the body is in a block of its own
            if (is_fn_decl(b)) an_block_body(c, (js_node*) ((uintptr_t) n + k), b);
            else an_stmt(c, b);
        }
        break;
    case JN_FOR: {
        cscope* s = new_scope(c, CS_BLOCK, n);
        if (!s) break;
        c->scope = s;
        if (n->a && n->a->type == JN_VAR && n->a->op != JV_VAR) declare_lexicals(c, s, n->a, false);
        if (n->a && n->a->type == JN_VAR) an_stmt(c, n->a);
        else an_expr(c, n->a);
        an_expr(c, n->b);
        an_expr(c, n->c);
        an_stmt(c, n->d);
        c->scope = s->parent;
        break;
    }
    case JN_FOR_IN: case JN_FOR_OF: {
        if (((n->flags & JF_AWAIT) || (n->a && n->a->type == JN_VAR && n->a->op == JV_AWAIT_USING)) && c->module &&
            !c->fn->node)
            c->tla = true;
        cscope* s = new_scope(c, CS_BLOCK, n);
        if (!s) break;
        c->scope = s;
        if (n->a && n->a->type == JN_VAR && n->a->op != JV_VAR) declare_lexicals(c, s, n->a, false);
        an_expr(c, n->b);
        if (n->a && n->a->type == JN_VAR) {
            an_target(c, n->a->a->a);
            an_expr(c, n->a->a->b);
        } else {
            an_target(c, n->a);
        }
        an_stmt(c, n->d);
        c->scope = s->parent;
        break;
    }
    case JN_WHILE: case JN_DO_WHILE:
        an_expr(c, n->a);
        an_stmt(c, n->d);
        break;
    case JN_LABELED: an_stmt(c, n->d); break;
    case JN_WITH: {
        an_expr(c, n->a);
        cscope* s = new_scope(c, CS_WITH, n);
        if (!s) break;
        c->scope = s;
        an_stmt(c, n->d);
        c->scope = s->parent;
        break;
    }
    case JN_SWITCH: {
        an_expr(c, n->a);
        cscope* s = new_scope(c, CS_BLOCK, n);
        if (!s) break;
        c->scope = s;
        for (js_node* k = n->b; k; k = k->next) declare_lexicals(c, s, k->b, false);
        for (js_node* k = n->b; k; k = k->next) {
            an_expr(c, k->a);
            an_list(c, k->b, true);
        }
        c->scope = s->parent;
        break;
    }
    case JN_TRY:
        an_stmt(c, n->a);
        if (n->c) {
            cscope* s = new_scope(c, CS_CATCH, n);
            if (!s) break;
            c->scope = s;
            declare_target(c, s, n->b, BK_CATCH);
            an_target(c, n->b);
            an_stmt(c, n->c);
            c->scope = s->parent;
        }
        an_stmt(c, n->d);
        break;
    default: break;
    }
    c->depth--;
}

static void an_function(comp* c, js_node* fn) {
    cfunc* f = (cfunc*) calloc_c(c, sizeof(cfunc));
    if (!f) return;
    f->parent = c->fn;
    f->node = fn;
    f->strict = (fn->flags & JF_STRICT) != 0 || (c->fn && c->fn->strict);
    f->arrow = (fn->flags & JF_ARROW) != 0;
    f->method = (fn->flags & JF_METHOD) != 0;
    f->ctor_kind = c->pending_ctor;
    c->pending_ctor = CK_NONE;
    map_put(c, fn, f);
    cscope* saved = c->scope;
    cfunc* saved_fn = c->fn;
    // a named function expression sees its own name in a scope of its own
    if (fn->a && !(fn->flags & JF_DECL)) {
        cscope* ns = new_scope(c, CS_FNAME, 0);
        if (!ns) return;
        ns->fn = c->fn;
        c->scope = ns;
        f->callee_bind = declare(c, ns, fn->a->v.atom, BK_CALLEE);
        map_put(c, (js_node*) ((uintptr_t) fn + 1), ns);  // keyed next to the function node
    }
    c->fn = f;
    cscope* s = new_scope(c, CS_FUNC, 0);
    if (!s) return;
    s->fn = f;
    f->scope = s;
    c->scope = s;
    bool simple = true;
    for (js_node* p = fn->b; p; p = p->next) {
        if (p->type != JN_IDENT) simple = false;
        declare_target(c, s, p, BK_PARAM);
    }
    if (!simple) {
        f->complex = true;
        for (cbind* b = s->binds; b; b = b->next) b->tdz = true;
    }
    if (f->ctor_kind == CK_DERIVED) {
        declare(c, s, c->atom_this, BK_LET);
        declare(c, s, c->atom_ctor, BK_VAR);
    }
    js_node* body = (fn->flags & JF_EXPR_BODY) ? 0 : fn->c->a;
    if (!simple && body) {
        // FunctionDeclarationInstantiation with parameter expressions: the
        // parameters (and closures in them) don't see the body's
        // declarations, which get an environment of their own
        for (js_node* p = fn->b; p; p = p->next) an_target(c, p);
        cscope* bs = new_scope(c, CS_FUNC, 0);
        if (!bs) return;
        bs->fn = f;
        bs->varbody = true;
        f->body_scope = bs;
        c->scope = bs;
        hoist_vars(c, bs, body);
        declare_lexicals(c, bs, body, true);
        if (!f->strict) annexb_list(c, bs, body, 0);
        if (!f->arrow) {
            // var arguments in the body starts as the arguments object
            cbind* vb = 0;
            for (cbind* b = bs->binds; b; b = b->next)
                if (b->kind == BK_VAR && atom_is(b->name, "arguments")) vb = b;
            if (vb && !find_in(s, vb->name)) f->args_bind = declare(c, s, vb->name, BK_ARGS);
        }
        an_list(c, body, true);
        if (f->args_bind && f->args_bind->kind == BK_PARAM) f->args_bind = 0;
        c->scope = saved;
        c->fn = saved_fn;
        return;
    }
    hoist_vars(c, s, body);
    declare_lexicals(c, s, body, true);
    if (!f->strict) annexb_list(c, s, body, 0);
    if (!f->arrow) {
        js_atom* args = 0;
        // `arguments` unless a parameter or a function / lexical declaration has that name
        for (cbind* b = s->binds; b; b = b->next)
            if (atom_is(b->name, "arguments")) args = b->name;
        if (!args) {
            f->args_bind = 0;  // declared lazily below when referenced
        }
    }
    // parameter defaults and computed keys of parameter patterns
    if (!simple)
        for (js_node* p = fn->b; p; p = p->next) an_target(c, p);
    if (fn->flags & JF_EXPR_BODY) an_expr(c, fn->c);
    else an_list(c, body, true);
    if (f->args_bind && (f->args_bind->kind == BK_PARAM || f->args_bind->kind == BK_FUNC || is_lexical(f->args_bind->kind)))
        f->args_bind = 0;  // a parameter, function or lexical declaration named arguments: no object
    if (f->args_bind && !f->strict && simple)
        for (cbind* b = s->binds; b; b = b->next)
            if (b->kind == BK_PARAM) b->captured = true;  // mapped: the object aliases the parameters
    c->scope = saved;
    c->fn = saved_fn;
}

// ================= code generation =================

static void emit_u8(comp* c, uint8_t v) {
    cb_push(c, &c->fn->bc, &v, 1);
}
static void emit_u16(comp* c, uint16_t v) {
    cb_push(c, &c->fn->bc, &v, 2);
}
static void emit_u32(comp* c, uint32_t v) {
    cb_push(c, &c->fn->bc, &v, 4);
}
static uint32_t pc(comp* c) {
    return c->fn->bc.len;
}
static void patch(comp* c, uint32_t at, uint32_t v) {
    if (at + 4 <= c->fn->bc.len) {
        uint8_t* p = c->fn->bc.p + at;
        p[0] = (uint8_t) v;
        p[1] = (uint8_t) (v >> 8);
        p[2] = (uint8_t) (v >> 16);
        p[3] = (uint8_t) (v >> 24);
    }
}

static void adj(comp* c, int32_t d) {
    c->fn->depth += d;
    if (c->fn->depth > c->fn->maxdepth) c->fn->maxdepth = c->fn->depth;
}

static int8_t op_effect(uint8_t op) {
    switch (op) {
    case OP_UNDEF: case OP_NULL: case OP_TRUE: case OP_FALSE: case OP_HOLE: case OP_CONST: case OP_INT:
    case OP_THIS: case OP_CALLEE: case OP_NEW_TARGET: case OP_DUP: case OP_OVER: case OP_GET_LOC:
    case OP_GET_LOC_CHK: case OP_GET_ENV: case OP_GET_ENV_CHK: case OP_GET_NAME: case OP_TYPEOF_NAME:
    case OP_DELETE_NAME: case OP_GET_FIELD_KEEP: case OP_GET_ELEM_KEEP: case OP_CLOSURE: case OP_OBJECT:
    case OP_ARRAY: case OP_REGEXP: case OP_ARGUMENTS:
        return 1;
    case OP_DECL_ANNEXB: case OP_GET_ITER: case OP_REST: case OP_NEW_PRIVATE: case OP_GET_IMPORT: case OP_IMPORT_META:
        return 1;
    case OP_SET_PRIVATE: case OP_SET_SUPER: case OP_SUPER_CALL_SPREAD: case OP_INIT_ELEMENTS: case OP_RUN_FIELDS:
        return -2;
    case OP_CLASS_METHOD: return -3;
    case OP_CLASS_ADD: return -4;
    case OP_DUP2: case OP_GET_NAME_CALL: case OP_REF_NAME: return 2;
    case OP_GET_REF: case OP_SUPER_REF: case OP_GET_SUPER_REF: return 1;
    case OP_PUT_REF: return -2;
    case OP_SET_SUPER_REF: return -3;
    case OP_POP: case OP_PUT_LOC: case OP_PUT_ENV: case OP_INIT_NAME: case OP_DECL_FUNC: case OP_SET_FIELD:
    case OP_GET_ELEM: case OP_DELETE_ELEM: case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
    case OP_EXP: case OP_SHL: case OP_SAR: case OP_SHR: case OP_BAND: case OP_BOR: case OP_BXOR: case OP_EQ:
    case OP_NE: case OP_SEQ: case OP_SNE: case OP_LT: case OP_GT: case OP_LE: case OP_GE: case OP_IN:
    case OP_INSTANCEOF: case OP_JF: case OP_JT: case OP_RET: case OP_THROW: case OP_DEF_FIELD: case OP_SET_PROTO:
    case OP_APPEND: case OP_WITH: case OP_SET_VAR: case OP_SPREAD: case OP_OBJ_REST: case OP_COPY_DATA:
    case OP_NEW_SPREAD: case OP_GET_PRIVATE: case OP_HAS_PRIVATE: case OP_GET_SUPER: case OP_CLASS_FIELDS:
    case OP_THROW_IF_INIT: case OP_YIELD: case OP_YIELD_RAW: case OP_AWAIT:
        return -1;
    case OP_SET_ELEM: case OP_DEF_ELEM: case OP_DEF_GETTER: case OP_DEF_SETTER: case OP_END_FINALLY: return -2;
    default: return 0;
    }
}

static void op(comp* c, uint8_t o) {
    emit_u8(c, o);
    adj(c, op_effect(o));
}

static uint32_t add_const(comp* c, jsv v) {
    cfunc* f = c->fn;
    if ((f->consts.len / 8 + 1) * 2 > f->chash_cap) {
        uint32_t cap = f->chash_cap ? f->chash_cap * 2 : 64;
        uint32_t* h = (uint32_t*) arena_alloc(&c->mem, (uint64_t) cap * 4);
        if (!h) {
            fail(c, 0, "out of memory");
            return 0;
        }
        for (uint32_t i = 0; i < f->consts.len / 8; i++) {
            jsv k = ((jsv*) f->consts.p)[i];
            uint32_t j = ptr_hash((void*) (uintptr_t) k) & (cap - 1);
            while (h[j]) j = (j + 1) & (cap - 1);
            h[j] = i + 1;
        }
        f->chash = h;
        f->chash_cap = cap;
    }
    uint32_t j = ptr_hash((void*) (uintptr_t) v) & (f->chash_cap - 1);
    while (f->chash[j]) {
        if (((jsv*) f->consts.p)[f->chash[j] - 1] == v) return f->chash[j] - 1;
        j = (j + 1) & (f->chash_cap - 1);
    }
    cb_push(c, &f->consts, &v, 8);
    f->chash[j] = f->consts.len / 8;
    return f->consts.len / 8 - 1;
}

static void op_u32(comp* c, uint8_t o, uint32_t v) {
    op(c, o);
    emit_u32(c, v);
}

static void op_const(comp* c, jsv v) {
    if (jsv_is_num(v)) {
        double d = jsv_num(v);
        int32_t i = (int32_t) d;
        if ((double) i == d && !(d == 0 && 1 / d < 0)) {
            op_u32(c, OP_INT, (uint32_t) i);
            return;
        }
    }
    op_u32(c, OP_CONST, add_const(c, v));
}

static uint32_t jump(comp* c, uint8_t o) {
    op(c, o);
    uint32_t at = pc(c);
    emit_u32(c, 0);
    return at;
}

static void land(comp* c, uint32_t at) {
    patch(c, at, pc(c));
}

static uint32_t name_const(comp* c, js_atom* a) {
    return add_const(c, ratom(c, a));
}

// ---- name resolution ----
typedef struct {
    uint8_t where;  // 0 local, 1 env, 2 name
    cbind* b;
    uint16_t hops;
} cref;

static cref resolve(comp* c, js_atom* name) {
    cref r = {2, 0, 0};
    uint16_t hops = 0;
    for (cscope* s = c->scope; s; s = s->parent) {
        if (s->type == CS_WITH) return r;  // by name, through the object
        if (s->type == CS_GLOBAL) return r;  // globals are found by name
        cbind* b = find_in(s, name);
        if (b) {
            r.b = b;
            if (b->kind == BK_IMPORT) {
                r.where = 3;
                r.hops = hops;
            } else if (b->env) {
                r.where = 1;
                r.hops = hops;
            } else {
                r.where = 0;
            }
            return r;
        }
        if (s->has_env) hops++;
        if (s->dyn) return r;  // eval may have added the name
        if (s->type == CS_GLOBAL || s->type == CS_EVAL) {
            if (s->type == CS_EVAL && !c->fn->strict) return r;
        }
    }
    return r;
}

static bool needs_tdz(cbind* b) {
    return b && (is_lexical(b->kind) || b->tdz);
}

// environments from here to the module's (0xFFFF: not in a module)
static uint16_t module_hops(comp* c) {
    uint16_t hops = 0;
    for (cscope* s = c->scope; s; s = s->parent) {
        if (s->type == CS_MODULE) return hops;
        if (s->has_env || s->type == CS_WITH) hops++;
    }
    return 0xFFFF;
}

static void emit_get(comp* c, js_atom* name) {
    cref r = resolve(c, name);
    if (r.where == 0) {
        if (needs_tdz(r.b)) {
            op_u32(c, OP_GET_LOC_CHK, r.b->slot);
            emit_u32(c, name_const(c, name));
        } else {
            op_u32(c, OP_GET_LOC, r.b->slot);
        }
    } else if (r.where == 1) {
        op(c, needs_tdz(r.b) ? OP_GET_ENV_CHK : OP_GET_ENV);
        emit_u16(c, r.hops);
        emit_u32(c, r.b->slot);
        if (needs_tdz(r.b)) emit_u32(c, name_const(c, name));
    } else if (r.where == 3) {
        op(c, OP_GET_IMPORT);
        emit_u16(c, r.hops);
        emit_u32(c, r.b->slot);
        emit_u32(c, name_const(c, name));
    } else {
        op_u32(c, OP_GET_NAME, name_const(c, name));
    }
}

// value -> value (assignment); init: a declaration's initialization
static void emit_set(comp* c, js_atom* name, bool init, bool keep) {
    cref r = resolve(c, name);
    if (r.b && !init && (r.b->kind == BK_CONST || r.b->kind == BK_CALLEE || r.b->kind == BK_IMPORT)) {
        if (r.b->kind == BK_CALLEE && !c->fn->strict) {
            if (!keep) op(c, OP_POP);
            return;  // silently ignored
        }
        // TDZ check first, then the TypeError
        if (r.b->kind == BK_CONST || r.b->kind == BK_IMPORT) {
            emit_get(c, name);
            op(c, OP_POP);
        }
        op_u32(c, OP_THROW_CONST, name_const(c, name));
        if (!keep) op(c, OP_POP);
        return;
    }
    bool chk = !init && needs_tdz(r.b);
    if (r.where == 0) {
        if (chk) {
            op_u32(c, OP_SET_LOC_CHK, r.b->slot);
            emit_u32(c, name_const(c, name));
            if (!keep) op(c, OP_POP);
        } else {
            op_u32(c, keep ? OP_SET_LOC : OP_PUT_LOC, r.b->slot);
        }
    } else if (r.where == 1) {
        op(c, chk ? OP_SET_ENV_CHK : keep ? OP_SET_ENV : OP_PUT_ENV);
        emit_u16(c, r.hops);
        emit_u32(c, r.b->slot);
        if (chk) {
            emit_u32(c, name_const(c, name));
            if (!keep) op(c, OP_POP);
        }
    } else {
        if (init) {
            if (keep) op(c, OP_DUP);
            op_u32(c, OP_INIT_NAME, name_const(c, name));
        } else {
            op_u32(c, OP_SET_NAME, name_const(c, name));
            if (!keep) op(c, OP_POP);
        }
    }
}

// A name found only at run time: its reference is resolved before the
// right-hand side of an assignment runs (OP_REF_NAME), so a binding the
// right-hand side adds or deletes doesn't change which one is assigned.
static bool dyn_name(comp* c, js_atom* name) {
    return resolve(c, name).where == 2;
}

// ---- scopes at code time ----

static void alloc_scope(comp* c, cscope* s) {
    // bindings: env or local
    uint32_t env = 0;
    for (cbind* b = s->binds; b; b = b->next) {
        if (b->kind == BK_IMPORT) continue;
        bool in_env = b->captured || s->type == CS_GLOBAL || s->type == CS_MODULE;
        if (s->type == CS_EVAL) in_env = true;
        b->env = in_env;
        if (in_env) b->slot = env++;
    }
    if (s->type == CS_GLOBAL) {
        s->has_env = false;  // globals are found by name
        for (cbind* b = s->binds; b; b = b->next) b->env = false;
        return;
    }
    s->env_size = env;
    s->has_env = env > 0 || (s->type == CS_FUNC && s->fn->has_eval) || s->type == CS_EVAL || s->type == CS_MODULE;
    for (cbind* b = s->binds; b; b = b->next) {
        if (b->kind == BK_IMPORT) continue;
        if (s->type == CS_FUNC && b->kind == BK_PARAM && s->fn->complex) {
            // bound from the argument slots by the prologue, in order
            if (!b->env) b->slot = c->fn->nlocals++;
        } else if (s->type == CS_FUNC && b->kind == BK_PARAM) {
            // the frame slot of the last parameter with the name
            uint32_t i = 0;
            for (js_node* p = s->fn->node->b; p; p = p->next, i++)
                if (p->type == JN_IDENT && p->v.atom == b->name) b->pslot = i;
            if (!b->env) b->slot = b->pslot;
        } else if (!b->env) {
            b->slot = c->fn->nlocals++;
        }
    }
}

static uint32_t scope_names(comp* c, cscope* s) {
    js_scope_names* sn = (js_scope_names*) js_cell_alloc(c->vm, JS_CELL_SCOPE, sizeof(js_scope_names) + (uint64_t) s->env_size * 16 + 8);
    if (!sn) {
        fail(c, 0, "out of memory");
        return 0;
    }
    sn->h.aux = s->env_size;
    for (uint32_t i = 0; i < s->env_size; i++) sn->names[s->env_size + i] = jsv_from_num(0);
    for (cbind* b = s->binds; b; b = b->next)
        if (b->env && b->kind != BK_IMPORT) {
            sn->names[b->slot] = ratom(c, b->name);
            // 1 const, 2 a function expression's name, 3 other lexical, 4 a catch parameter,
            // 5 a parameter or the arguments object
            uint32_t k = b->kind == BK_CONST ? 1 : b->kind == BK_CALLEE ? 2 : b->kind == BK_CATCH ? 4 : 0;
            if (b->kind == BK_PARAM || b->kind == BK_ARGS) k = 5;
            if (is_lexical(b->kind) && !k) k = 3;
            if (b->kind == BK_FUNC && s->type == CS_BLOCK) k = 3;  // a block function
            sn->names[s->env_size + b->slot] = jsv_from_num(k);
        }
    return add_const(c, JSV_MK(JSV_TAG_OBJ, 0) | (uintptr_t) sn);  // tagged so the collector traces it
}

static void push_env(comp* c, cscope* s, uint32_t kind);
static void emit_closure(comp* c, js_node* fn, js_atom* name_hint);

static void push_ctl(comp* c, cctl* t, uint8_t type) {
    *t = (cctl) {0};
    t->type = type;
    t->prev = c->fn->ctl;
    t->depth = c->fn->depth;
    c->fn->ctl = t;
}

static void pop_ctl(comp* c, cctl* t) {
    c->fn->ctl = t->prev;
    cb_free(&t->breaks);
    cb_free(&t->conts);
    cb_free(&t->fin_jumps);
}

static void push_env(comp* c, cscope* s, uint32_t kind) {
    uint32_t k = scope_names(c, s);
    op_u32(c, OP_PUSH_ENV, k);
    emit_u32(c, s->env_size | (kind << 28));
}

// Entering a block-like scope: allocate, push its environment, initialize
// lexical bindings (TDZ) and instantiate its function declarations.
static void hoist_functions(comp* c, cscope* s, js_node* list, bool fn_top);

static void enter_scope(comp* c, cscope* s, cctl* envctl, js_node* list) {
    alloc_scope(c, s);
    c->scope = s;
    if (s->has_env) {
        push_env(c, s, JS_ENV_DECL);
        push_ctl(c, envctl, CT_ENV);
    }
    for (cbind* b = s->binds; b; b = b->next) {
        if (is_lexical(b->kind)) {
            op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
            emit_set(c, b->name, true, false);
        }
    }
    hoist_functions(c, s, list, false);
}

static void leave_scope(comp* c, cscope* s, cctl* envctl) {
    if (s->has_env) {
        op(c, OP_POP_ENV);
        pop_ctl(c, envctl);
    }
    c->scope = s->parent;
}

static void hoist_functions(comp* c, cscope* s, js_node* list, bool fn_top) {
    (void) s;
    for (js_node* n = list; n; n = n->next) {
        js_node* d = exported_decl(n);
        while (d && d->type == JN_LABELED) d = d->d;
        if (d && d->type == JN_FUNCTION && (d->flags & JF_DECL) && !d->a && d != n) {
            emit_closure(c, d, c->atom_default_name);  // export default function () {}
            emit_set(c, c->atom_default, true, false);
            continue;
        }
        if (d && d->type == JN_FUNCTION && (d->flags & JF_DECL) && d->a) {
            if (fn_top && (c->fn->global || (c->fn->eval && !c->fn->strict))) {
                emit_closure(c, d, 0);
                op_u32(c, OP_DECL_FUNC, name_const(c, d->a->v.atom));
            } else {
                emit_closure(c, d, 0);
                emit_set(c, d->a->v.atom, true, false);
            }
        }
    }
}

// ---- expressions ----
static void cg_expr(comp* c, js_node* n);
static void cg_stmt(comp* c, js_node* n);
static void cg_stmts(comp* c, js_node* n);

static jsv lit_string(comp* c, js_str* s) {
    jsv v = js_str_from_u16(c->vm, s ? s->u : 0, s ? s->len : 0);
    if (v == JSV_UNDEF) fail(c, 0, "out of memory");
    return v;
}

static jsv lit_number(comp* c, js_node* n) {
    (void) c;
    return jsv_from_num(js_lit_number(c->src + n->v.raw.s, n->v.raw.e - n->v.raw.s));
}

// A property key known at compile time: an atom, or an index number.
static bool static_key(comp* c, js_node* k, jsv* out) {
    if (k->type == JN_IDENT) {
        *out = ratom(c, k->v.atom);
        return true;
    }
    if (k->type == JN_STRING) {
        jsv s = lit_string(c, k->v.str);
        js_string* str = (js_string*) jsv_ptr(s);
        uint32_t idx;
        if (js_str_is_index(str->u, str->len, &idx)) *out = jsv_from_num(idx);
        else *out = js_intern(c->vm, s);
        return true;
    }
    if (k->type == JN_NUMBER) {
        double d = jsv_num(lit_number(c, k));
        if (d >= 0 && d < 4294967295.0 && (double) (uint32_t) d == d) {
            *out = jsv_from_num((uint32_t) d);
            return true;
        }
        *out = js_intern(c->vm, js_num_to_str(c->vm, d));
        return true;
    }
    return false;
}

// key on the stack (computed) or as an atom operand
static void cg_this(comp* c) {
    if (in_derived_ctor(c)) emit_get(c, c->atom_this);  // ReferenceError before super()
    else op(c, OP_THIS);
}

// a member whose property is a private name or whose object is super
static bool special_member(js_node* m) {
    return m->type == JN_MEMBER && (m->a->type == JN_SUPER || (m->b && m->b->type == JN_PRIVATE_NAME));
}

static void chain_check(comp* c, uint8_t k);

// special member: pushes its base (object, or this for super) and key
static void cg_special_ref(comp* c, js_node* m) {
    if (m->a->type == JN_SUPER) cg_this(c);
    else cg_expr(c, m->a);
    if (m->flags & JF_OPTIONAL) chain_check(c, 0);  // o?.#x
    if (m->b->type == JN_PRIVATE_NAME) {
        emit_get(c, priv_atom(c, m->b->v.atom));
    } else if (m->flags & JF_COMPUTED) {
        cg_expr(c, m->b);  // super[k]: converted after GetSuperBase, by the get / set
    } else {
        op_const(c, ratom(c, m->b->v.atom));
    }
}

// super[k] / super.x as an assignment target: this k base (OP_SUPER_REF).
// convert: the key is converted now (a get follows: compound, update).
static void cg_super_ref(comp* c, js_node* m, bool convert) {
    cg_special_ref(c, m);
    op(c, OP_SUPER_REF);
    emit_u8(c, convert ? 1 : 0);
}

static uint8_t special_get(js_node* m, bool keep) {
    if (m->a->type == JN_SUPER) return keep ? OP_GET_SUPER_KEEP : OP_GET_SUPER;
    return keep ? OP_GET_PRIVATE_KEEP : OP_GET_PRIVATE;
}

static uint8_t special_set(js_node* m) {
    return m->a->type == JN_SUPER ? OP_SET_SUPER : OP_SET_PRIVATE;
}

static void emit_get_prop(comp* c, js_node* m, bool keep) {
    // object already on the stack
    if (m->flags & JF_COMPUTED) {
        cg_expr(c, m->b);
        op(c, keep ? OP_GET_ELEM_KEEP : OP_GET_ELEM);
        if (keep) adj(c, -1);  // o k -> o v
    } else {
        op_u32(c, keep ? OP_GET_FIELD_KEEP : OP_GET_FIELD, add_const(c, ratom(c, m->b->v.atom)));
    }
}

static uint8_t binop(uint8_t tok) {
    switch (tok) {
    case JT_PLUS: return OP_ADD;
    case JT_MINUS: return OP_SUB;
    case JT_STAR: return OP_MUL;
    case JT_SLASH: return OP_DIV;
    case JT_PERCENT: return OP_MOD;
    case JT_EXP: return OP_EXP;
    case JT_SHL: return OP_SHL;
    case JT_SAR: return OP_SAR;
    case JT_SHR: return OP_SHR;
    case JT_BITAND: return OP_BAND;
    case JT_BITOR: return OP_BOR;
    case JT_BITXOR: return OP_BXOR;
    case JT_EQ: return OP_EQ;
    case JT_NE: return OP_NE;
    case JT_SEQ: return OP_SEQ;
    case JT_SNE: return OP_SNE;
    case JT_LT: return OP_LT;
    case JT_GT: return OP_GT;
    case JT_LE: return OP_LE;
    case JT_GE: return OP_GE;
    case JT_IN: return OP_IN;
    case JT_INSTANCEOF: return OP_INSTANCEOF;
    case JT_ADD_ASSIGN: return OP_ADD;
    case JT_SUB_ASSIGN: return OP_SUB;
    case JT_MUL_ASSIGN: return OP_MUL;
    case JT_DIV_ASSIGN: return OP_DIV;
    case JT_MOD_ASSIGN: return OP_MOD;
    case JT_EXP_ASSIGN: return OP_EXP;
    case JT_SHL_ASSIGN: return OP_SHL;
    case JT_SAR_ASSIGN: return OP_SAR;
    case JT_SHR_ASSIGN: return OP_SHR;
    case JT_AND_ASSIGN: return OP_BAND;
    case JT_OR_ASSIGN: return OP_BOR;
    case JT_XOR_ASSIGN: return OP_BXOR;
    }
    return OP_NOP;
}

static bool is_anon_fn(js_node* v) {
    // also parenthesized (IsAnonymousFunctionDefinition)
    return v && (v->type == JN_FUNCTION || v->type == JN_CLASS) && !v->a;
}

static void cg_class(comp* c, js_node* n, js_atom* name);
static void cg_super_call(comp* c, js_node* n);
static void cg_yield(comp* c, js_node* n);
static void cg_await(comp* c);
static void cg_stmts_using(comp* c, js_node* list);
static void cg_async_delegate(comp* c, js_node* n);
static void emit_async_close(comp* c, uint32_t it);
static void unwind_to(comp* c, struct cctl* upto);
static void put_patch(comp* c, hbuf* list, uint32_t at);

static void cg_value_named(comp* c, js_node* v, js_atom* name) {
    if (is_anon_fn(v) && v->type == JN_CLASS) cg_class(c, v, name);
    else if (is_anon_fn(v)) emit_closure(c, v, name);
    else cg_expr(c, v);
}

enum { BM_ASSIGN, BM_VAR, BM_LET };  // how a pattern binds: assignment, var, let / const / parameter
static void cg_bind(comp* c, js_node* t, int mode);

static void cg_assign(comp* c, js_node* n, bool keep) {
    js_node* t = n->a;
    uint8_t o = n->op;
    bool logical = o == JT_LAND_ASSIGN || o == JT_LOR_ASSIGN || o == JT_COALESCE_ASSIGN;
    if (o == JT_ASSIGN && (t->type == JN_ARRAY_PATTERN || t->type == JN_OBJECT_PATTERN)) {
        cg_expr(c, n->b);
        if (keep) op(c, OP_DUP);
        cg_bind(c, t, BM_ASSIGN);
        return;
    }
    if (t->type == JN_IDENT && dyn_name(c, t->v.atom)) {
        uint32_t k = name_const(c, t->v.atom);
        op_u32(c, OP_REF_NAME, k);
        if (o == JT_ASSIGN) {
            if (t->flags & JF_PAREN) cg_expr(c, n->b);
            else cg_value_named(c, n->b, t->v.atom);
            op_u32(c, OP_PUT_REF, k);
        } else {
            op_u32(c, OP_GET_REF, k);  // base aux v
            if (logical) {
                uint32_t j = jump(c, o == JT_LAND_ASSIGN ? OP_JF_KEEP : o == JT_LOR_ASSIGN ? OP_JT_KEEP : OP_JNN_KEEP);
                adj(c, -1);
                cg_value_named(c, n->b, t->v.atom);
                op_u32(c, OP_PUT_REF, k);
                uint32_t e = jump(c, OP_JMP);
                adj(c, 2);
                land(c, j);
                op(c, OP_ROT3);
                op(c, OP_POP);
                op(c, OP_POP);
                land(c, e);
            } else {
                cg_expr(c, n->b);
                op(c, binop(o));
                op_u32(c, OP_PUT_REF, k);
            }
        }
        if (!keep) op(c, OP_POP);
        return;
    }
    if (t->type == JN_IDENT) {
        if (o == JT_ASSIGN) {
            if (t->flags & JF_PAREN) cg_expr(c, n->b);  // (fn) = function () {}: no name
            else cg_value_named(c, n->b, t->v.atom);
            emit_set(c, t->v.atom, false, keep);
            return;
        }
        emit_get(c, t->v.atom);
        if (logical) {
            uint32_t j = jump(c, o == JT_LAND_ASSIGN ? OP_JF_KEEP : o == JT_LOR_ASSIGN ? OP_JT_KEEP : OP_JNN_KEEP);
            adj(c, -1);
            cg_value_named(c, n->b, t->v.atom);
            emit_set(c, t->v.atom, false, true);
            land(c, j);
            if (!keep) op(c, OP_POP);
            return;
        }
        cg_expr(c, n->b);
        op(c, binop(o));
        emit_set(c, t->v.atom, false, keep);
        return;
    }
    if (t->type == JN_MEMBER && t->a->type == JN_SUPER) {
        cg_super_ref(c, t, o != JT_ASSIGN);
        if (o == JT_ASSIGN) {
            cg_expr(c, n->b);
            op(c, OP_SET_SUPER_REF);
        } else {
            op(c, OP_GET_SUPER_REF);  // this key base v
            if (logical) {
                uint32_t j = jump(c, o == JT_LAND_ASSIGN ? OP_JF_KEEP : o == JT_LOR_ASSIGN ? OP_JT_KEEP : OP_JNN_KEEP);
                adj(c, -1);
                cg_expr(c, n->b);
                op(c, OP_SET_SUPER_REF);
                uint32_t e = jump(c, OP_JMP);
                adj(c, 3);
                land(c, j);
                op(c, OP_ROT4);  // v this key base
                op(c, OP_POP);
                op(c, OP_POP);
                op(c, OP_POP);
                land(c, e);
            } else {
                cg_expr(c, n->b);
                op(c, binop(o));
                op(c, OP_SET_SUPER_REF);
            }
        }
        if (!keep) op(c, OP_POP);
        return;
    }
    if (t->type == JN_MEMBER) {
        bool sp = special_member(t);
        uint8_t get_op = sp ? special_get(t, false) : OP_GET_ELEM, set_op = sp ? special_set(t) : OP_SET_ELEM;
        if (sp) cg_special_ref(c, t);
        else cg_expr(c, t->a);
        if (sp || (t->flags & JF_COMPUTED)) {
            if (!sp) cg_expr(c, t->b);
            if (o == JT_ASSIGN) {
                cg_expr(c, n->b);
                op(c, set_op);
            } else {
                if (!sp) op(c, OP_TO_KEY);
                op(c, OP_DUP2);
                op(c, get_op);  // o k v
                if (logical) {
                    uint32_t j = jump(c, o == JT_LAND_ASSIGN ? OP_JF_KEEP : o == JT_LOR_ASSIGN ? OP_JT_KEEP : OP_JNN_KEEP);
                    adj(c, -1);
                    cg_expr(c, n->b);
                    op(c, set_op);
                    uint32_t e = jump(c, OP_JMP);
                    adj(c, 2);
                    land(c, j);
                    // o k v -> v
                    op(c, OP_ROT3);
                    op(c, OP_POP);
                    op(c, OP_POP);
                    land(c, e);
                } else {
                    cg_expr(c, n->b);
                    op(c, binop(o));
                    op(c, set_op);
                }
            }
        } else {
            uint32_t k = add_const(c, ratom(c, t->b->v.atom));
            if (o == JT_ASSIGN) {
                cg_expr(c, n->b);
                op_u32(c, OP_SET_FIELD, k);
            } else {
                op(c, OP_DUP);
                op_u32(c, OP_GET_FIELD, k);
                if (logical) {
                    uint32_t j = jump(c, o == JT_LAND_ASSIGN ? OP_JF_KEEP : o == JT_LOR_ASSIGN ? OP_JT_KEEP : OP_JNN_KEEP);
                    adj(c, -1);
                    cg_expr(c, n->b);
                    op_u32(c, OP_SET_FIELD, k);
                    uint32_t e = jump(c, OP_JMP);
                    adj(c, 1);
                    land(c, j);
                    op(c, OP_SWAP);
                    op(c, OP_POP);
                    land(c, e);
                } else {
                    cg_expr(c, n->b);
                    op(c, binop(o));
                    op_u32(c, OP_SET_FIELD, k);
                }
            }
        }
        if (!keep) op(c, OP_POP);
        return;
    }
    if (t->type == JN_CALL && !c->fn->strict) {
        // Annex B: a call as an assignment target throws a ReferenceError at run time
        cg_expr(c, t);
        op(c, OP_POP);
        op_u32(c, OP_THROW_REF, add_const(c, JS_A(c->vm, JS_ATOM_EMPTY)));
        if (keep) op(c, OP_UNDEF);
        return;
    }
    fail(c, t, "invalid assignment target");
}

static void cg_update(comp* c, js_node* n, bool keep) {
    js_node* t = n->a;
    bool prefix = (n->flags & JF_PREFIX) != 0;
    uint8_t o = n->op == JT_INC ? OP_INC : OP_DEC;
    if (t->type == JN_IDENT && dyn_name(c, t->v.atom)) {
        uint32_t k = name_const(c, t->v.atom);
        op_u32(c, OP_REF_NAME, k);
        op_u32(c, OP_GET_REF, k);  // base aux v
        if (prefix) {
            op(c, o);
            op_u32(c, OP_PUT_REF, k);
            if (!keep) op(c, OP_POP);
        } else {
            op(c, OP_TO_NUMERIC);
            if (keep) {
                op(c, OP_DUP);   // base aux n n
                op(c, OP_ROT4);  // n base aux n
            }
            op(c, o);
            op_u32(c, OP_PUT_REF, k);
            op(c, OP_POP);
        }
        return;
    }
    if (t->type == JN_IDENT) {
        emit_get(c, t->v.atom);
        if (prefix) {
            op(c, o);
            emit_set(c, t->v.atom, false, keep);
        } else {
            op(c, OP_TO_NUMERIC);
            if (keep) op(c, OP_DUP);
            op(c, o);
            emit_set(c, t->v.atom, false, false);
        }
        return;
    }
    if (t->type == JN_MEMBER && t->a->type == JN_SUPER) {
        cg_super_ref(c, t, true);
        op(c, OP_GET_SUPER_REF);  // this key base v
        if (prefix) {
            op(c, o);
            op(c, OP_SET_SUPER_REF);
            if (!keep) op(c, OP_POP);
        } else {
            op(c, OP_TO_NUMERIC);
            if (keep) {
                op(c, OP_DUP);   // this key base n n
                op(c, OP_ROT5);  // n this key base n
            }
            op(c, o);
            op(c, OP_SET_SUPER_REF);
            op(c, OP_POP);
        }
        return;
    }
    if (t->type == JN_MEMBER) {
        bool sp = special_member(t);
        uint8_t get_op = sp ? special_get(t, false) : OP_GET_ELEM, set_op = sp ? special_set(t) : OP_SET_ELEM;
        if (sp) cg_special_ref(c, t);
        else cg_expr(c, t->a);
        if (sp || (t->flags & JF_COMPUTED)) {
            if (!sp) {
                cg_expr(c, t->b);
                op(c, OP_TO_KEY);
            }
            op(c, OP_DUP2);
            op(c, get_op);  // o k v
            if (prefix) {
                op(c, o);
                op(c, set_op);
                if (!keep) op(c, OP_POP);
            } else {
                op(c, OP_TO_NUMERIC);  // o k n
                if (keep) {
                    op(c, OP_DUP);   // o k n n
                    op(c, OP_ROT4);  // n o k n
                }
                op(c, o);
                op(c, set_op);
                op(c, OP_POP);
            }
        } else {
            uint32_t k = add_const(c, ratom(c, t->b->v.atom));
            op(c, OP_DUP);
            op_u32(c, OP_GET_FIELD, k);  // o v
            if (prefix) {
                op(c, o);
                op_u32(c, OP_SET_FIELD, k);
                if (!keep) op(c, OP_POP);
            } else {
                op(c, OP_TO_NUMERIC);  // o n
                if (keep) {
                    op(c, OP_DUP);   // o n n
                    op(c, OP_ROT3);  // n o n
                }
                op(c, o);
                op_u32(c, OP_SET_FIELD, k);
                op(c, OP_POP);
            }
        }
        return;
    }
    if (t->type == JN_CALL && !c->fn->strict) {
        cg_expr(c, t);
        op(c, OP_POP);
        op_u32(c, OP_THROW_REF, add_const(c, JS_A(c->vm, JS_ATOM_EMPTY)));
        if (keep) op(c, OP_UNDEF);
        return;
    }
    fail(c, t, "invalid update target");
}

// ---- destructuring (binding and assignment patterns) ----
// A value on the stack is bound to a target: an identifier, a member
// (assignment only), or an array / object pattern. Sources live in locals
// (the iterator record, the object, a computed key), so element code never
// digs into the stack.

// An assignment target's reference is evaluated before its value:
// pushes the member's object (and key). Returns how many values.
static uint32_t bind_prep(comp* c, js_node* t, int mode) {
    if (t->type == JN_IDENT && mode != BM_LET && dyn_name(c, t->v.atom)) {
        // a name inside with / under direct eval: resolved before the value is read
        op_u32(c, OP_REF_NAME, name_const(c, t->v.atom));
        return 4;
    }
    if (mode != BM_ASSIGN || t->type != JN_MEMBER) return 0;
    if (t->a->type == JN_SUPER) {
        cg_super_ref(c, t, false);
        return 3;
    }
    if (special_member(t)) {
        cg_special_ref(c, t);
        return 2;
    }
    cg_expr(c, t->a);
    if (t->flags & JF_COMPUTED) {
        cg_expr(c, t->b);  // converted by the store (PutValue)
        return 2;
    }
    return 1;
}

// [reference] v ->
static void bind_store(comp* c, js_node* t, int mode, uint32_t refs) {
    switch (t->type) {
    case JN_IDENT:
        if (refs == 4) {
            op_u32(c, OP_PUT_REF, name_const(c, t->v.atom));
            op(c, OP_POP);
            return;
        }
        emit_set(c, t->v.atom, mode == BM_LET, false);
        return;
    case JN_MEMBER:
        if (refs == 3) op(c, OP_SET_SUPER_REF);
        else if (special_member(t)) op(c, special_set(t));
        else if (refs == 2) op(c, OP_SET_ELEM);
        else op_u32(c, OP_SET_FIELD, add_const(c, ratom(c, t->b->v.atom)));
        op(c, OP_POP);
        return;
    case JN_ARRAY_PATTERN: case JN_OBJECT_PATTERN: cg_bind(c, t, mode); return;
    case JN_CALL:
        if (!c->fn->strict) {  // Annex B: a ReferenceError at run time
            op(c, OP_POP);
            cg_expr(c, t);
            op(c, OP_POP);
            op_u32(c, OP_THROW_REF, add_const(c, JS_A(c->vm, JS_ATOM_EMPTY)));
            return;
        }
        break;
    default: break;
    }
    fail(c, t, "invalid destructuring target");
}

// v -> v, or the default's value when v is undefined
static void bind_default(comp* c, js_node* def, js_node* t) {
    uint32_t j = jump(c, OP_JNUNDEF_KEEP);
    adj(c, -1);
    if (t->type == JN_IDENT) cg_value_named(c, def, t->v.atom);
    else cg_expr(c, def);
    land(c, j);
}

static void emit_iter_op(comp* c, uint8_t o, uint32_t it, uint32_t nx) {
    emit_u8(c, o);
    emit_u32(c, it);
    emit_u32(c, nx);
    adj(c, 1);
}

static void cg_array_pattern(comp* c, js_node* p, int mode) {
    uint32_t it = c->fn->nlocals++, nx = c->fn->nlocals++;
    op(c, OP_GET_ITER);
    op_u32(c, OP_PUT_LOC, nx);
    op_u32(c, OP_PUT_LOC, it);
    // an abrupt completion closes the iterator (unless it was the iterator's own): a throw
    // through the try record, a generator's return resumption (a yield in a target) through
    // unwind_to like a for-of's
    uint32_t h = jump(c, OP_TRY);
    cctl ctl;
    push_ctl(c, &ctl, CT_FOR_OF);
    ctl.finally_pc = it;
    for (js_node* e = p->a; e && !c->failed; e = e->next) {
        if (e->type == JN_HOLE) {
            emit_iter_op(c, OP_ITER_VALUE, it, nx);
            op(c, OP_POP);
            continue;
        }
        js_node* t = e;
        js_node* def = 0;
        bool rest = e->type == JN_REST;
        if (rest) t = e->a;
        else if (e->type == JN_ASSIGN_PATTERN) {
            t = e->a;
            def = e->b;
        }
        uint32_t refs = bind_prep(c, t, mode);
        emit_iter_op(c, rest ? OP_ITER_REST : OP_ITER_VALUE, it, nx);
        if (def) bind_default(c, def, t);
        bind_store(c, t, mode, refs);
    }
    pop_ctl(c, &ctl);
    op(c, OP_TRY_END);
    op_u32(c, OP_ITER_CLOSE, it);
    uint32_t done = jump(c, OP_JMP);
    land(c, h);
    adj(c, 1);  // the exception
    op_u32(c, OP_ITER_CLOSE_THROW, it);
    op(c, OP_THROW);
    land(c, done);
}

static void cg_object_pattern(comp* c, js_node* p, int mode) {
    op(c, OP_REQ_COERCIBLE);
    bool has_rest = false;
    for (js_node* e = p->a; e; e = e->next)
        if (e->type == JN_REST) has_rest = true;
    uint32_t src = c->fn->nlocals++, kt = c->fn->nlocals++, ex = 0;
    op_u32(c, OP_PUT_LOC, src);
    if (has_rest) {
        ex = c->fn->nlocals++;  // the keys taken, for the rest
        op(c, OP_ARRAY);
        op_u32(c, OP_PUT_LOC, ex);
    }
    for (js_node* e = p->a; e && !c->failed; e = e->next) {
        if (e->type == JN_REST) {
            uint32_t refs = bind_prep(c, e->a, mode);
            op_u32(c, OP_GET_LOC, src);
            op_u32(c, OP_GET_LOC, ex);
            op(c, OP_OBJ_REST);
            bind_store(c, e->a, mode, refs);
            continue;
        }
        js_node* t = e->b;
        js_node* def = 0;
        if (t->type == JN_ASSIGN_PATTERN) {
            def = t->b;
            t = t->a;
        }
        jsv key = JSV_UNDEF;
        bool st = !(e->flags & JF_COMPUTED) && static_key(c, e->a, &key);
        if (!st) {
            cg_expr(c, e->a);
            op(c, OP_TO_PROPKEY);
            op_u32(c, OP_PUT_LOC, kt);
        }
        if (has_rest) {
            op_u32(c, OP_GET_LOC, ex);
            if (st) op_const(c, key);
            else op_u32(c, OP_GET_LOC, kt);
            op(c, OP_APPEND);
            op(c, OP_POP);
        }
        uint32_t refs = bind_prep(c, t, mode);
        op_u32(c, OP_GET_LOC, src);
        if (st && !jsv_is_num(key)) {
            op_u32(c, OP_GET_FIELD, add_const(c, key));
        } else {
            if (st) op_const(c, key);
            else op_u32(c, OP_GET_LOC, kt);
            op(c, OP_GET_ELEM);
        }
        if (def) bind_default(c, def, t);
        bind_store(c, t, mode, refs);
    }
}

// v ->
static void cg_bind(comp* c, js_node* t, int mode) {
    switch (t->type) {
    case JN_ARRAY_PATTERN: cg_array_pattern(c, t, mode); return;
    case JN_OBJECT_PATTERN: cg_object_pattern(c, t, mode); return;
    case JN_MEMBER:
        if (mode == BM_ASSIGN && special_member(t)) {
            // a for-in/of head: the value comes first, then the reference
            uint32_t tmp = c->fn->nlocals++;
            op_u32(c, OP_PUT_LOC, tmp);
            cg_special_ref(c, t);
            op_u32(c, OP_GET_LOC, tmp);
            op(c, special_set(t));
            op(c, OP_POP);
            return;
        }
        if (mode == BM_ASSIGN) {
            // a for-in/of head: the value comes first, then the reference
            cg_expr(c, t->a);
            op(c, OP_SWAP);
            if (t->flags & JF_COMPUTED) {
                cg_expr(c, t->b);
                op(c, OP_SWAP);
                op(c, OP_SET_ELEM);
            } else {
                op_u32(c, OP_SET_FIELD, add_const(c, ratom(c, t->b->v.atom)));
            }
            op(c, OP_POP);
            return;
        }
        break;
    default: break;
    }
    bind_store(c, t, mode, 0);
}

// Pushes the arguments; with a spread among them, one array of them all
// (returns true: the call is OP_CALL_SPREAD / OP_NEW_SPREAD).
static bool cg_args(comp* c, js_node* a, uint32_t* argc) {
    *argc = 0;
    bool spread = false;
    for (js_node* x = a; x; x = x->next)
        if (x->type == JN_SPREAD) spread = true;
    if (spread) {
        op(c, OP_ARRAY);
        for (; a; a = a->next) {
            cg_expr(c, a->type == JN_SPREAD ? a->a : a);
            op(c, a->type == JN_SPREAD ? OP_SPREAD : OP_APPEND);
        }
        return true;
    }
    for (; a; a = a->next) {
        cg_expr(c, a);
        (*argc)++;
    }
    if (*argc > 65535) fail(c, 0, "too many arguments");
    return false;
}

// a direct eval call's flags: 1, | 2 from parameter expressions, | 4 ... of a non-arrow function
static uint8_t eval_call_flags(comp* c) {
    if (!c->fn->in_params) return 1;
    return c->fn->arrow ? 3 : 7;
}

static void cg_call_op(comp* c, uint8_t o, uint32_t argc) {
    emit_u8(c, o);
    emit_u16(c, (uint16_t) argc);
    adj(c, -(int32_t) argc - (o == OP_NEW ? 0 : 1));
}

static void cg_object(comp* c, js_node* n) {
    op(c, OP_OBJECT);
    for (js_node* p = n->a; p; p = p->next) {
        if (p->type == JN_SPREAD) {
            cg_expr(c, p->a);
            op(c, OP_COPY_DATA);
            continue;
        }
        jsv key = JSV_UNDEF;
        bool st = !(p->flags & JF_COMPUTED) && static_key(c, p->a, &key);
        js_atom* hint = p->a->type == JN_IDENT ? p->a->v.atom : 0;
        if (p->op == JP_GET || p->op == JP_SET) {
            if (st) op_const(c, key);
            else {
                cg_expr(c, p->a);
                op(c, OP_TO_KEY);  // o k -> o key: TO_KEY wants (obj, key); we have obj below
            }
            emit_closure(c, p->b, 0);
            op(c, OP_SET_HOME);
            emit_u8(c, 1);
            op(c, p->op == JP_GET ? OP_DEF_GETTER : OP_DEF_SETTER);
            continue;
        }
        if (st && !(p->flags & (JF_SHORTHAND | JF_METHOD)) && p->a->type != JN_NUMBER && jsv_is_str(key) &&
            key == JS_A(c->vm, JS_ATOM_EMPTY) + 0 && 0) {}
        if (st && !(p->flags & (JF_SHORTHAND | JF_METHOD)) && jsv_is_str(key) &&
            (p->a->type == JN_IDENT || p->a->type == JN_STRING)) {
            // __proto__: value sets the prototype
            js_string* s = (js_string*) jsv_ptr(key);
            static const char pr[] = "__proto__";
            bool proto = s->len == 9;
            for (uint32_t i = 0; proto && i < 9; i++)
                if (s->u[i] != (uint16_t) pr[i]) proto = false;
            if (proto) {
                cg_expr(c, p->b);
                op(c, OP_SET_PROTO);
                continue;
            }
        }
        if (p->flags & JF_SHORTHAND) {
            emit_get(c, p->a->v.atom);
            op_u32(c, OP_DEF_FIELD, add_const(c, key));
            continue;
        }
        if (st) {
            if (p->flags & JF_METHOD) {
                emit_closure(c, p->b, hint);
                op(c, OP_SET_HOME);
                emit_u8(c, 0);
            } else {
                cg_value_named(c, p->b, hint);
            }
            if (jsv_is_num(key)) {
                op_const(c, key);
                op(c, OP_SWAP);
                op(c, OP_DEF_ELEM);
            } else {
                op_u32(c, OP_DEF_FIELD, add_const(c, key));
            }
        } else {
            cg_expr(c, p->a);
            op(c, OP_TO_KEY);
            if (is_anon_fn(p->b) || (p->flags & JF_METHOD)) {
                if (p->b->type == JN_CLASS) cg_class(c, p->b, 0);
                else emit_closure(c, p->b, 0);
                if (p->flags & JF_METHOD) {
                    op(c, OP_SET_HOME);
                    emit_u8(c, 1);
                }
                op(c, OP_SET_NAME_FN_KEY);
            } else {
                cg_expr(c, p->b);
            }
            op(c, OP_DEF_ELEM);
        }
    }
}

static void cg_template(comp* c, js_node* n) {
    js_node* q = n->a;
    js_node* e = n->b;
    if (!q->v.tpl.cooked) {
        fail(c, q, "invalid escape in template");
        return;
    }
    op_const(c, lit_string(c, q->v.tpl.cooked));
    for (q = q->next; q; q = q->next, e = e ? e->next : 0) {
        cg_expr(c, e);
        op(c, OP_TO_STRING);
        op(c, OP_ADD);
        if (q->v.tpl.cooked && q->v.tpl.cooked->len) {
            op_const(c, lit_string(c, q->v.tpl.cooked));
            op(c, OP_ADD);
        }
    }
}

// Applies one level of a left spine on top of the value below.
static void cg_chain_level(comp* c, js_node* n, js_node* parent);

// ---- optional chains: every ?. check jumps out when its value is nullish,
// to a stub that drops what the chain had pushed and leaves undefined ----

static void patch_list(comp* c, hbuf* l, uint32_t target);
static void cg_callee(comp* c, js_node* callee, bool on_stack);
#define CJ_OBJ(v) ((js_object*) jsv_ptr(v))

static void chain_check(comp* c, uint8_t k) {
    if (!c->chain_sites) {
        fail(c, 0, "internal: ?. outside a chain");
        return;
    }
    emit_u8(c, OP_JNULLISH_AT);
    emit_u8(c, k);
    uint32_t rec[2] = {pc(c), (uint32_t) (c->fn->depth - c->chain_base)};
    emit_u32(c, 0);
    cb_push(c, c->chain_sites, rec, 8);
}

// del: the chain is a delete's operand (its member deleted; a short circuit gives true)
// call: the chain is a callee, (a?.b)(): its member's f this (a short circuit gives undefined twice)
static void emit_get_prop(comp* c, js_node* m, bool keep);
static void cg_chain(comp* c, js_node* n, bool del, bool call) {
    hbuf sites = {0};
    hbuf* saved = c->chain_sites;
    int32_t saved_base = c->chain_base;
    c->chain_sites = &sites;
    c->chain_base = c->fn->depth;
    if (del) {
        js_node* m = n->a;
        cg_expr(c, m->a);
        if (m->flags & JF_OPTIONAL) chain_check(c, 0);
        if (m->flags & JF_COMPUTED) {
            cg_expr(c, m->b);
            op(c, OP_DELETE_ELEM);
        } else {
            op_u32(c, OP_DELETE_FIELD, add_const(c, ratom(c, m->b->v.atom)));
        }
    } else if (call) {
        js_node* m = n->a;
        if (special_member(m)) {
            cg_special_ref(c, m);
            op(c, special_get(m, true));
        } else {
            cg_expr(c, m->a);
            if (m->flags & JF_OPTIONAL) chain_check(c, 0);
            emit_get_prop(c, m, true);
        }
        op(c, OP_SWAP);  // o f -> f o
    } else {
        cg_expr(c, n->a);
    }
    c->chain_sites = saved;
    c->chain_base = saved_base;
    int32_t base = c->fn->depth - (call ? 2 : 1);
    hbuf ends = {0};
    uint32_t j = jump(c, OP_JMP);
    cb_push(c, &ends, &j, 4);
    uint32_t* s = (uint32_t*) sites.p;
    for (uint32_t i = 0; i + 1 < sites.len / 4; i += 2) {
        c->fn->depth = base + (int32_t) s[i + 1];
        land(c, s[i]);
        for (uint32_t k = 0; k < s[i + 1]; k++) op(c, OP_POP);
        op(c, del ? OP_TRUE : OP_UNDEF);
        if (call) op(c, OP_UNDEF);
        j = jump(c, OP_JMP);
        cb_push(c, &ends, &j, 4);
    }
    c->fn->depth = base + (call ? 2 : 1);
    patch_list(c, &ends, pc(c));
    cb_free(&sites);
    cb_free(&ends);
}

// ---- tagged templates ----

// the template object of a site: frozen cooked strings with a frozen raw array, made once
static jsv template_object(comp* c, js_node* tpl) {
    js_vm* vm = c->vm;
    jsv arr = js_array_new(vm, 0), raw = js_array_new(vm, 0);
    if (arr == JSV_UNDEF || raw == JSV_UNDEF) return JSV_UNDEF;
    for (js_node* q = tpl->a; q; q = q->next) {
        if (!js_array_push(vm, CJ_OBJ(arr), q->v.tpl.cooked ? lit_string(c, q->v.tpl.cooked) : JSV_UNDEF) ||
            !js_array_push(vm, CJ_OBJ(raw), lit_string(c, q->v.tpl.raw)))
            return JSV_UNDEF;
    }
    if (!js_define_value(vm, CJ_OBJ(arr), js_intern_ascii(vm, "raw"), raw, 0) || js_set_integrity(vm, CJ_OBJ(raw), true) < 0 ||
        js_set_integrity(vm, CJ_OBJ(arr), true) < 0)
        return JSV_UNDEF;
    return arr;
}

static void cg_tagged(comp* c, js_node* n) {
    js_node* tag = n->a;
    if (tag->type == JN_MEMBER && special_member(tag)) {
        cg_special_ref(c, tag);
        op(c, special_get(tag, true));
        op(c, OP_SWAP);
    } else if (tag->type == JN_MEMBER) {
        cg_expr(c, tag->a);
        emit_get_prop(c, tag, true);
        op(c, OP_SWAP);
    } else {
        cg_callee(c, tag, false);
    }
    jsv t = template_object(c, n->b);
    if (t == JSV_UNDEF) {
        fail(c, n, "out of memory");
        return;
    }
    op_const(c, t);
    uint32_t argc = 1;
    for (js_node* e = n->b->b; e; e = e->next, argc++) cg_expr(c, e);
    cg_call_op(c, OP_CALL, argc);
}

static void cg_expr(comp* c, js_node* n) {
    if (c->failed || !n) {
        if (!n) op(c, OP_UNDEF);
        return;
    }
    switch (n->type) {
    case JN_NUMBER: op_const(c, lit_number(c, n)); return;
    case JN_STRING: op_const(c, lit_string(c, n->v.str)); return;
    case JN_NULL: op(c, OP_NULL); return;
    case JN_TRUE: op(c, OP_TRUE); return;
    case JN_FALSE: op(c, OP_FALSE); return;
    case JN_THIS: cg_this(c); return;
    case JN_PRIVATE_NAME: emit_get(c, priv_atom(c, n->v.atom)); return;  // #x in o
    case JN_IDENT:
        if (atom_is(n->v.atom, "undefined") && resolve(c, n->v.atom).where == 2) {
            op_u32(c, OP_GET_NAME, name_const(c, n->v.atom));
            return;
        }
        emit_get(c, n->v.atom);
        return;
    case JN_FUNCTION: emit_closure(c, n, 0); return;
    case JN_REGEXP:
        op_u32(c, OP_REGEXP, add_const(c, lit_string(c, n->v.re.body)));
        emit_u32(c, add_const(c, lit_string(c, n->v.re.flags)));
        return;
    case JN_TEMPLATE: cg_template(c, n); return;
    case JN_OBJECT: cg_object(c, n); return;
    case JN_ARRAY:
        op(c, OP_ARRAY);
        for (js_node* e = n->a; e; e = e->next) {
            if (e->type == JN_HOLE) op(c, OP_APPEND_HOLE);
            else if (e->type == JN_SPREAD) {
                cg_expr(c, e->a);
                op(c, OP_SPREAD);
            } else {
                cg_expr(c, e);
                op(c, OP_APPEND);
            }
        }
        return;
    case JN_SEQUENCE:
        for (js_node* e = n->a; e; e = e->next) {
            cg_expr(c, e);
            if (e->next) op(c, OP_POP);
        }
        return;
    case JN_ASSIGN: cg_assign(c, n, true); return;
    case JN_UPDATE: cg_update(c, n, true); return;
    case JN_CONDITIONAL: {
        cg_expr(c, n->a);
        uint32_t jf = jump(c, OP_JF);
        cg_expr(c, n->b);
        uint32_t je = jump(c, OP_JMP);
        adj(c, -1);
        land(c, jf);
        cg_expr(c, n->c);
        land(c, je);
        return;
    }
    case JN_UNARY: {
        js_node* a = n->a;
        switch (n->op) {
        case JT_TYPEOF:
            if (a->type == JN_IDENT && resolve(c, a->v.atom).where == 2) {
                op_u32(c, OP_TYPEOF_NAME, name_const(c, a->v.atom));
                return;
            }
            cg_expr(c, a);
            op(c, OP_TYPEOF);
            return;
        case JT_DELETE:
            if (a->type == JN_IDENT) {
                cref r = resolve(c, a->v.atom);
                if (r.where == 2) op_u32(c, OP_DELETE_NAME, name_const(c, a->v.atom));
                else op(c, OP_FALSE);
                return;
            }
            if (a->type == JN_MEMBER && a->a->type == JN_SUPER) {
                // delete super.x: the reference is made (this checked, key evaluated), then a ReferenceError
                cg_this(c);
                op(c, OP_POP);
                if (a->flags & JF_COMPUTED) {
                    cg_expr(c, a->b);
                    op(c, OP_POP);
                }
                op_u32(c, OP_THROW_REF, add_const(c, jsv_from_num(0)));
                op(c, OP_UNDEF);  // unreachable: the expression's value for the depth bookkeeping
                return;
            }
            if (a->type == JN_CHAIN && a->a->type == JN_MEMBER && !special_member(a->a)) {
                cg_chain(c, a, true, false);  // delete a?.b: true when it short-circuits
                return;
            }
            if (a->type == JN_MEMBER && !(a->flags & JF_OPTIONAL)) {
                cg_expr(c, a->a);
                if (a->flags & JF_COMPUTED) {
                    cg_expr(c, a->b);
                    op(c, OP_DELETE_ELEM);
                } else {
                    op_u32(c, OP_DELETE_FIELD, add_const(c, ratom(c, a->b->v.atom)));
                }
                return;
            }
            cg_expr(c, a);
            op(c, OP_POP);
            op(c, OP_TRUE);
            return;
        case JT_VOID:
            cg_expr(c, a);
            op(c, OP_POP);
            op(c, OP_UNDEF);
            return;
        case JT_NOT: cg_expr(c, a); op(c, OP_NOT); return;
        case JT_TILDE: cg_expr(c, a); op(c, OP_BNOT); return;
        case JT_MINUS: cg_expr(c, a); op(c, OP_NEG); return;
        case JT_PLUS: cg_expr(c, a); op(c, OP_PLUS); return;
        }
        fail(c, n, "unknown unary operator");
        return;
    }
    case JN_BINARY: case JN_LOGICAL: case JN_MEMBER: case JN_CALL: case JN_NEW: break;
    case JN_META:
        if (n->op == JK_TARGET) {
            op(c, OP_NEW_TARGET);
            return;
        }
        if (module_hops(c) == 0xFFFF) {
            fail(c, n, "import.meta outside a module");
            return;
        }
        op(c, OP_IMPORT_META);
        emit_u16(c, module_hops(c));
        return;
    case JN_TAGGED: cg_tagged(c, n); return;
    case JN_CHAIN: cg_chain(c, n, false, false); return;
    case JN_SUPER: fail(c, n, "unsupported: super"); return;
    case JN_CLASS: cg_class(c, n, 0); return;
    case JN_BIGINT: {
        jsv b = js_big_literal(c->vm, c->src + n->v.raw.s, n->v.raw.e - n->v.raw.s);
        if (b == JSV_UNDEF) {
            fail(c, n, "invalid BigInt literal");
            return;
        }
        op_const(c, b);
        return;
    }
    case JN_YIELD: cg_yield(c, n); return;
    case JN_AWAIT:
        cg_expr(c, n->a);
        cg_await(c);
        return;
    case JN_IMPORT_CALL:
        cg_expr(c, n->a);
        if (n->b) cg_expr(c, n->b);  // the options (import attributes)
        else op(c, OP_UNDEF);
        op(c, OP_IMPORT_CALL);
        emit_u16(c, module_hops(c));
        return;
    default: fail(c, n, "unsupported expression"); return;
    }
    // left spines: collect, compile the bottom, apply the levels upward
    hbuf spine = {0};
    js_node* b = n;
    for (;;) {
        cb_push(c, &spine, &b, sizeof b);
        js_node* l = 0;
        if (b->type == JN_BINARY || b->type == JN_LOGICAL || b->type == JN_MEMBER || b->type == JN_CALL) l = b->a;
        if (b->type == JN_MEMBER && b->b && b->b->type == JN_PRIVATE_NAME) l = 0;
        if (!l || !(l->type == JN_BINARY || l->type == JN_LOGICAL || l->type == JN_MEMBER || l->type == JN_CALL)) break;
        // a call whose callee is a member is applied as one method-call level
        b = l;
    }
    if (spine.failed) {
        fail(c, n, "out of memory");
        cb_free(&spine);
        return;
    }
    js_node** sp = HBUF_PTRS(&spine, js_node*);
    uint32_t cnt = HBUF_PTR_LEN(&spine);
    js_node* bottom = sp[cnt - 1];
    // the bottom node's own left operand is compiled normally
    for (uint32_t i = cnt; i-- > 0 && !c->failed;) {
        js_node* lvl = sp[i];
        js_node* parent = i > 0 ? sp[i - 1] : 0;
        if (lvl == bottom) {
            if (lvl->type == JN_CALL || lvl->type == JN_NEW || special_member(lvl)) {
                cg_chain_level(c, lvl, parent);
            } else {
                cg_expr(c, lvl->a);
                cg_chain_level(c, lvl, parent);
            }
        } else {
            cg_chain_level(c, lvl, parent);
        }
    }
    cb_free(&spine);
}

// The callee of a call: pushes f and this.
static void cg_callee(comp* c, js_node* callee, bool on_stack) {
    if (on_stack) {
        // the member's object is already on the stack, the member is this level
        return;
    }
    if (callee->type == JN_IDENT) {
        cref r = resolve(c, callee->v.atom);
        if (r.where == 2) {
            op_u32(c, OP_GET_NAME_CALL, name_const(c, callee->v.atom));
            return;
        }
        emit_get(c, callee->v.atom);
        op(c, OP_UNDEF);
        return;
    }
    if (callee->type == JN_CHAIN && callee->a->type == JN_MEMBER) {
        cg_chain(c, callee, false, true);  // (a?.b)(): a reference, this is a
        return;
    }
    cg_expr(c, callee);
    op(c, OP_UNDEF);
}

static void cg_chain_level(comp* c, js_node* n, js_node* parent) {
    switch (n->type) {
    case JN_BINARY:
        cg_expr(c, n->b);
        if (n->op == JT_IN && n->a->type == JN_PRIVATE_NAME) op(c, OP_HAS_PRIVATE);  // #x in o
        else op(c, binop(n->op));
        return;
    case JN_LOGICAL: {
        uint32_t j = jump(c, n->op == JT_AND ? OP_JF_KEEP : n->op == JT_OR ? OP_JT_KEEP : OP_JNN_KEEP);
        adj(c, -1);
        cg_expr(c, n->b);
        land(c, j);
        return;
    }
    case JN_MEMBER:
        if ((n->flags & JF_OPTIONAL) && !special_member(n)) chain_check(c, 0);  // the object
        if (special_member(n)) {
            // the base was not compiled below: this level is the whole member
            bool call = parent && parent->type == JN_CALL && parent->a == n;
            cg_special_ref(c, n);
            op(c, special_get(n, call));
            if (call) op(c, OP_SWAP);
            return;
        }
        // a method call applies the member with the object kept
        emit_get_prop(c, n, parent && parent->type == JN_CALL && parent->a == n);
        if (parent && parent->type == JN_CALL && parent->a == n) op(c, OP_SWAP);  // o f -> f o
        return;
    case JN_CALL: {
        js_node* callee = n->a;
        if (callee->type == JN_SUPER) {
            cg_super_call(c, n);
            return;
        }
        bool method = callee->type == JN_MEMBER && !(callee->flags & JF_PAREN && 0);
        // the callee was applied by the level below when it is a member (f this on the stack)
        bool below = callee->type == JN_BINARY || callee->type == JN_LOGICAL || callee->type == JN_MEMBER ||
                     callee->type == JN_CALL;
        if (!below) {
            cg_callee(c, callee, false);
        } else if (!method) {
            op(c, OP_UNDEF);  // a computed callee value: this is undefined
        }
        if (n->flags & JF_OPTIONAL) chain_check(c, 1);  // the function (this is above it)
        uint32_t argc;
        bool spread = cg_args(c, n->b, &argc);
        bool direct_eval = callee->type == JN_IDENT && atom_is(callee->v.atom, "eval") && !(n->flags & JF_OPTIONAL);
        if (spread) {
            op(c, OP_CALL_SPREAD);
            emit_u8(c, direct_eval ? eval_call_flags(c) : 0);
            adj(c, -2);  // f this arr -> r
        } else {
            cg_call_op(c, direct_eval ? OP_CALL_EVAL : OP_CALL, argc);
            if (direct_eval) emit_u8(c, eval_call_flags(c));
        }
        return;
    }
    case JN_NEW: {
        cg_expr(c, n->a);
        uint32_t argc;
        if (cg_args(c, n->b, &argc)) op(c, OP_NEW_SPREAD);
        else cg_call_op(c, OP_NEW, argc);
        return;
    }
    }
}

// ---- functions ----

static js_code* cg_function_code(comp* c, cfunc* f);

// a function's compiled code as a constant (for OP_CLASS), or -1
static int64_t code_const(comp* c, js_node* fn, jsv name) {
    cfunc* f = (cfunc*) map_get(c, fn);
    if (!f) {
        fail(c, fn, "internal: function not analyzed");
        return -1;
    }
    cfunc* saved = c->fn;
    cscope* saved_scope = c->scope;
    js_code* code = cg_function_code(c, f);
    c->fn = saved;
    c->scope = saved_scope;
    if (!code) return -1;
    code->name = name;
    return add_const(c, JSV_MK(JSV_TAG_OBJ, 0) | (uintptr_t) code);
}

static void emit_closure(comp* c, js_node* fn, js_atom* name_hint) {
    cfunc* f = (cfunc*) map_get(c, fn);
    if (!f) {
        fail(c, fn, "internal: function not analyzed");
        return;
    }
    cfunc* saved = c->fn;
    cscope* saved_scope = c->scope;
    // the function's name scope (named function expressions)
    cscope* ns = (cscope*) map_get(c, (js_node*) ((uintptr_t) fn + 1));
    if (ns) {
        alloc_scope(c, ns);
        // the callee binding: in an environment only when captured; else the function reads OP_CALLEE
    }
    js_code* code = cg_function_code(c, f);
    c->fn = saved;
    c->scope = saved_scope;
    if (!code) return;
    if (name_hint && !fn->a) code->name = ratom(c, name_hint);
    uint32_t k = add_const(c, JSV_MK(JSV_TAG_OBJ, 0) | (uintptr_t) code);
    if (ns && ns->has_env) {
        // the name scope's environment wraps the closure: push it, create, store, pop
        push_env(c, ns, JS_ENV_DECL);
        op_u32(c, OP_CLOSURE, k);
        op(c, OP_DUP);
        op(c, OP_PUT_ENV);
        emit_u16(c, 0);
        emit_u32(c, f->callee_bind->slot);
        op(c, OP_POP_ENV);
        return;
    }
    op_u32(c, OP_CLOSURE, k);
}

// v -> (returns it: finally blocks and for-of iterators on the way run first)
static void cg_return_tail(comp* c) {
    bool through = false;
    for (cctl* t = c->fn->ctl; t; t = t->prev)
        if (t->type == CT_FINALLY_TRY || t->type == CT_FINALLY_BODY || t->type == CT_FOR_OF) through = true;
    if (through) {
        if (!c->fn->ret_slot) c->fn->ret_slot = ++c->fn->nlocals;
        op_u32(c, OP_PUT_LOC, c->fn->ret_slot - 1);
        int32_t d = c->fn->depth;
        unwind_to(c, 0);
        c->fn->depth = d;
        op_u32(c, OP_GET_LOC, c->fn->ret_slot - 1);
    }
    op(c, OP_RET);
}

// yield / yield*: resumed with (received, mode) - next continues, throw
// throws, return returns through the finally blocks
// await v: v -> its settled value (a rejection throws)
static void cg_await(comp* c) {
    op(c, OP_AWAIT);
    adj(c, 2);
    uint32_t j = jump(c, OP_GEN_RESUME);  // there is no return resumption
    adj(c, -1);
    land(c, j);
}

// yield* in an async generator (14.4.14): each inner result awaited, its
// value yielded; a return resumption's value is awaited first and a
// rejection there becomes a throw for the inner iterator
static void cg_async_delegate(comp* c, js_node* n) {
    uint32_t it = c->fn->nlocals++, nx = c->fn->nlocals++, rv = c->fn->nlocals++, rm = c->fn->nlocals++;
    cg_expr(c, n->a);
    op(c, OP_GET_ASYNC_ITER);
    op_u32(c, OP_PUT_LOC, nx);
    op_u32(c, OP_PUT_LOC, it);
    op(c, OP_UNDEF);
    op_u32(c, OP_PUT_LOC, rv);
    op_u32(c, OP_INT, 0);
    op_u32(c, OP_PUT_LOC, rm);
    uint32_t top = pc(c);
    emit_u8(c, OP_ADELEGATE);
    emit_u32(c, it);
    emit_u32(c, nx);
    emit_u32(c, rv);
    emit_u32(c, rm);
    uint32_t noret = pc(c);
    emit_u32(c, 0);
    uint32_t nothrow = pc(c);
    emit_u32(c, 0);
    adj(c, 1);
    cg_await(c);
    emit_u8(c, OP_ADELEGATE_RES);
    emit_u32(c, rm);
    uint32_t done = pc(c);
    emit_u32(c, 0);
    uint32_t ret = pc(c);
    emit_u32(c, 0);
    op(c, OP_YIELD);
    adj(c, 2);
    op_u32(c, OP_PUT_LOC, rm);
    op_u32(c, OP_PUT_LOC, rv);
    emit_u8(c, OP_JMODE);
    emit_u32(c, rm);
    uint32_t skip = pc(c);
    emit_u32(c, 0);
    op_u32(c, OP_GET_LOC, rv);
    op(c, OP_AWAIT);
    adj(c, 2);
    emit_u8(c, OP_UNWRAP);
    emit_u32(c, rv);
    emit_u32(c, rm);
    adj(c, -2);
    patch(c, skip, pc(c));
    op_u32(c, OP_JMP, top);
    // a return resumption the iterator has no return method for: the value awaited, returned
    patch(c, noret, pc(c));
    op_u32(c, OP_GET_LOC, rv);
    cg_await(c);
    cg_return_tail(c);
    // the inner iterator finished a return: its value awaited, returned
    patch(c, ret, pc(c));
    adj(c, 1);
    cg_await(c);
    cg_return_tail(c);
    // a throw resumption the iterator has no throw method for: closed, then a TypeError
    patch(c, nothrow, pc(c));
    emit_async_close(c, it);
    op_u32(c, OP_THROW_TYPE, add_const(c, js_str_from_ascii(c->vm, "The iterator does not provide a 'throw' method")));
    patch(c, done, pc(c));
    adj(c, 1);
}

static bool in_async_gen(comp* c) {
    return c->fn->node && (c->fn->node->flags & JF_ASYNC) && (c->fn->node->flags & JF_GENERATOR);
}

static void cg_yield(comp* c, js_node* n) {
    bool ag = in_async_gen(c);
    if (!(n->flags & JF_DELEGATE)) {
        cg_expr(c, n->a);
        if (ag) cg_await(c);  // AsyncGeneratorYield awaits the value first
        op(c, OP_YIELD);
        adj(c, 2);
        uint32_t ret = jump(c, OP_GEN_RESUME);
        adj(c, -1);
        uint32_t after = jump(c, OP_JMP);
        land(c, ret);
        if (ag) cg_await(c);  // a return resumption awaits its value too
        cg_return_tail(c);
        adj(c, 1);
        land(c, after);
        return;
    }
    if (ag) {
        cg_async_delegate(c, n);
        return;
    }
    uint32_t it = c->fn->nlocals++, nx = c->fn->nlocals++;
    cg_expr(c, n->a);
    op(c, OP_GET_ITER);
    op_u32(c, OP_PUT_LOC, nx);
    op_u32(c, OP_PUT_LOC, it);
    op(c, OP_UNDEF);
    op_u32(c, OP_INT, 0);
    uint32_t top = pc(c);
    emit_u8(c, OP_DELEGATE);
    emit_u32(c, it);
    emit_u32(c, nx);
    uint32_t done = pc(c);
    emit_u32(c, 0);
    uint32_t ret = pc(c);
    emit_u32(c, 0);
    adj(c, -1);
    op(c, OP_YIELD_RAW);
    adj(c, 2);  // (received, mode) on resume
    op_u32(c, OP_JMP, top);
    adj(c, -1);
    patch(c, ret, pc(c));
    cg_return_tail(c);
    adj(c, 1);
    patch(c, done, pc(c));
}

// ---- classes ----

// a binding's raw value, TDZ marker and all
static void emit_get_raw(comp* c, js_atom* name) {
    cref r = resolve(c, name);
    if (r.where == 0) {
        op_u32(c, OP_GET_LOC, r.b->slot);
    } else if (r.where == 1) {
        op(c, OP_GET_ENV);
        emit_u16(c, r.hops);
        emit_u32(c, r.b->slot);
    } else {
        fail(c, 0, "internal: hidden binding not found");
    }
}

// super(args) in a derived constructor (or an arrow in one); n NULL: the
// implicit constructor's, which passes its own arguments on
static void cg_super_call(comp* c, js_node* n) {
    if (!in_derived_ctor(c)) {
        fail(c, n, "'super' keyword unexpected here");
        return;
    }
    emit_get(c, c->atom_ctor);
    op(c, OP_NEW_TARGET);
    uint32_t argc = 0;
    if (!n) {
        op_u32(c, OP_REST, 0);
        op(c, OP_SUPER_CALL_SPREAD);
    } else if (cg_args(c, n->b, &argc)) {
        op(c, OP_SUPER_CALL_SPREAD);
    } else {
        emit_u8(c, OP_SUPER_CALL);
        emit_u16(c, (uint16_t) argc);
        adj(c, -(int32_t) argc - 1);
    }
    // this is bound once, then the class's instance elements run on it
    op(c, OP_DUP);
    emit_get_raw(c, c->atom_this);
    op(c, OP_THROW_IF_INIT);
    emit_set(c, c->atom_this, true, false);
    emit_get(c, c->atom_ctor);
    emit_get(c, c->atom_this);
    op(c, OP_RUN_FIELDS);
}

// A derived constructor's this as its result: read without the TDZ check,
// since GetThisBinding runs after [[Construct]] restored the caller's
// context - OP_THIS_RET throws the ReferenceError there. -> this
static void emit_this_ret(comp* c) {
    emit_get_raw(c, c->atom_this);
    op_u32(c, OP_THIS_RET, name_const(c, c->atom_this));
}

// A derived constructor returns its this for undefined (ReferenceError
// when super() never ran); v -> v'
static void cg_derived_return(comp* c) {
    uint32_t j = jump(c, OP_JNUNDEF_KEEP);
    adj(c, -1);
    emit_this_ret(c);
    land(c, j);
}

// ClassDefinitionEvaluation -> F. F, the prototype and the element lists
// wait in locals while elements (with their computed keys) are evaluated
// in order; static elements run last, after the inner name is bound.
static void cg_class(comp* c, js_node* n, js_atom* name) {
    cscope* s = (cscope*) map_get(c, n);
    if (!s) {
        fail(c, n, "internal: class not analyzed");
        return;
    }
    cctl envctl;
    alloc_scope(c, s);
    c->scope = s;
    if (s->has_env) {
        push_env(c, s, JS_ENV_DECL);
        push_ctl(c, &envctl, CT_ENV);
    }
    for (cbind* b = s->binds; b; b = b->next) {
        if (b->name->len && b->name->s[0] == '#' && (!n->a || b->name != n->a->v.atom)) {
            op_u32(c, OP_NEW_PRIVATE, add_const(c, ratom(c, b->name)));
        } else {
            op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
        }
        emit_set(c, b->name, true, false);
    }
    if (n->b) cg_expr(c, n->b);
    js_node* ctor = 0;
    for (js_node* e = n->c; e; e = e->next)
        if (e->op == JC_CONSTRUCTOR) ctor = e->b;
    if (!ctor) ctor = (js_node*) map_get(c, (js_node*) ((uintptr_t) n + 1));
    jsv cname = n->a ? ratom(c, n->a->v.atom) : name ? ratom(c, name) : JS_A(c->vm, JS_ATOM_EMPTY);
    int64_t k = ctor ? code_const(c, ctor, cname) : -1;
    if (k < 0) return;
    op_u32(c, OP_CLASS, (uint32_t) k);
    emit_u8(c, n->b != 0);
    adj(c, n->b ? 1 : 2);
    uint32_t lf = c->fn->nlocals++, lp = c->fn->nlocals++, li = c->fn->nlocals++, ls = c->fn->nlocals++;
    op_u32(c, OP_PUT_LOC, lp);
    op_u32(c, OP_PUT_LOC, lf);
    op(c, OP_ARRAY);
    op_u32(c, OP_PUT_LOC, li);
    op(c, OP_ARRAY);
    op_u32(c, OP_PUT_LOC, ls);
    for (js_node* e = n->c; e && !c->failed; e = e->next) {
        if (e->op == JC_CONSTRUCTOR) continue;
        bool st = (e->flags & JF_STATIC) != 0;
        bool priv = e->a && e->a->type == JN_PRIVATE_NAME;
        uint32_t home = st ? lf : lp, list = st ? ls : li;
        bool add = priv || e->op == JC_FIELD || e->op == JC_STATIC_BLOCK;  // a record, not a definition now
        if (add) op_u32(c, OP_GET_LOC, list);
        op_u32(c, OP_GET_LOC, home);
        // the key
        jsv key;
        if (e->op == JC_STATIC_BLOCK) op(c, OP_UNDEF);
        else if (priv) emit_get(c, priv_atom(c, e->a->v.atom));
        else if (!(e->flags & JF_COMPUTED) && static_key(c, e->a, &key)) op_const(c, key);
        else {
            cg_expr(c, e->a);
            op(c, OP_TO_PROPKEY);
        }
        // the function
        js_node* fn = e->op == JC_FIELD || e->op == JC_STATIC_BLOCK ? (js_node*) map_get(c, e) : e->b;
        if (fn) emit_closure(c, fn, 0);
        else op(c, OP_UNDEF);
        uint8_t kind;
        if (add) {
            if (e->op == JC_STATIC_BLOCK) kind = 5;  // CE_BLOCK
            else if (e->op == JC_FIELD) kind = priv ? 1 : 0;
            else kind = e->op == JC_GET ? 3 : e->op == JC_SET ? 4 : 2;
            op(c, OP_CLASS_ADD);
        } else {
            kind = e->op == JC_GET ? 1 : e->op == JC_SET ? 2 : 0;
            op(c, OP_CLASS_METHOD);
        }
        emit_u8(c, kind);
    }
    op_u32(c, OP_GET_LOC, lf);
    op_u32(c, OP_GET_LOC, li);
    op(c, OP_CLASS_FIELDS);
    if (n->a) {
        op(c, OP_DUP);
        emit_set(c, n->a->v.atom, true, false);
    }
    op_u32(c, OP_GET_LOC, lf);
    op_u32(c, OP_GET_LOC, ls);
    op(c, OP_INIT_ELEMENTS);
    if (s->has_env) {
        op(c, OP_POP_ENV);
        pop_ctl(c, &envctl);
    }
    c->scope = s->parent;
}

static void cg_body_prologue(comp* c, cfunc* f, js_node* body_list) {
    cscope* s = f->scope;
    c->scope = s;
    // a base class's instance elements come before anything of the body
    if (f->ctor_kind == CK_BASE) {
        op(c, OP_CALLEE);
        op(c, OP_THIS);
        op(c, OP_RUN_FIELDS);
    }
    // captured parameters move into the environment
    for (cbind* b = s->binds; b; b = b->next) {
        if (b->kind == BK_PARAM && b->env && !f->complex) {
            op_u32(c, OP_GET_LOC, b->pslot);
            op(c, OP_PUT_ENV);
            emit_u16(c, 0);
            emit_u32(c, b->slot);
        }
    }
    // the arguments object; mapped: each index aliases its parameter's slot
    if (f->args_bind) {
        uint32_t n = 0;
        for (js_node* p = f->node->b; p; p = p->next) n++;
        bool mapped = !f->strict;
        for (js_node* p = f->node->b; p; p = p->next)
            if (p->type != JN_IDENT) mapped = false;
        op_u32(c, OP_ARGUMENTS, mapped ? n : 0xFFFFFFFFu);
        if (mapped) {
            uint32_t i = 0;
            for (js_node* p = f->node->b; p; p = p->next, i++) {
                cbind* b = find_in(s, p->v.atom);
                emit_u32(c, b && b->env && b->pslot == i ? b->slot + 1 : 0);
            }
        }
        emit_set(c, f->args_bind->name, true, false);
    }
    if (f->complex) {
        // IteratorBindingInitialization of the formals, left to right; each
        // name is in TDZ until its own parameter is bound
        for (cbind* b = s->binds; b; b = b->next) {
            if (b->kind == BK_PARAM) {
                op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
                emit_set(c, b->name, true, false);
            }
        }
        uint32_t i = 0;
        f->in_params = true;
        for (js_node* p = f->node->b; p && !c->failed; p = p->next, i++) {
            if (p->type == JN_REST) {
                op_u32(c, OP_REST, i);
                cg_bind(c, p->a, BM_LET);
                continue;
            }
            op_u32(c, OP_GET_LOC, i);
            if (p->type == JN_ASSIGN_PATTERN) {
                bind_default(c, p->b, p->a);
                cg_bind(c, p->a, BM_LET);
            } else {
                cg_bind(c, p, BM_LET);
            }
        }
        f->in_params = false;
    }
    if (f->body_scope) {
        // the body's vars named like a parameter (or arguments) start with
        // its value; the values are read before the body scope is entered
        cscope* bs = f->body_scope;
        uint32_t first = f->nlocals;
        for (cbind* b = bs->binds; b; b = b->next) {
            if (b->kind != BK_VAR) continue;
            cbind* pb = find_in(s, b->name);
            if (!pb || (pb->kind != BK_PARAM && pb->kind != BK_ARGS)) continue;
            emit_get(c, b->name);
            op_u32(c, OP_PUT_LOC, f->nlocals++);
        }
        for (cbind* b = s->binds; b; b = b->next) {
            if (is_lexical(b->kind)) {
                op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
                emit_set(c, b->name, true, false);
            }
        }
        alloc_scope(c, bs);
        c->scope = bs;
        if (bs->has_env) push_env(c, bs, JS_ENV_FUNC);
        uint32_t t = first;
        for (cbind* b = bs->binds; b; b = b->next) {
            if (b->kind != BK_VAR) continue;
            cbind* pb = find_in(s, b->name);
            if (!pb || (pb->kind != BK_PARAM && pb->kind != BK_ARGS)) continue;
            op_u32(c, OP_GET_LOC, t++);
            emit_set(c, b->name, true, false);
        }
        s = bs;
    }
    for (cbind* b = s->binds; b; b = b->next) {
        if (is_lexical(b->kind)) {
            op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
            emit_set(c, b->name, true, false);
        }
    }
    hoist_functions(c, s, body_list, true);
    if (f->ctor_kind == CK_DERIVED) {
        op(c, OP_CALLEE);
        emit_set(c, c->atom_ctor, true, false);
    }
}

// Rewrites the name scope's callee binding to read the running function
// when it isn't captured (no environment): resolve() finds it in the outer
// name scope, which has no slot; emit OP_CALLEE instead.
static js_code* finish_code(comp* c, cfunc* f, js_node* fn);

static js_code* cg_function_code(comp* c, cfunc* f) {
    js_node* fn = f->node;
    c->fn = f;
    cscope* s = f->scope;
    // name scope: an uncaptured callee becomes a local of the function
    cscope* ns = (cscope*) map_get(c, (js_node*) ((uintptr_t) fn + 1));
    f->nlocals = 0;
    for (js_node* p = fn->b; p; p = p->next) f->nlocals++;
    uint32_t nparams = f->nlocals;
    // `arguments` binding
    if (!f->arrow) {
        bool shadow = false;
        for (cbind* b = s->binds; b; b = b->next)
            if (atom_is(b->name, "arguments") && (b->kind == BK_PARAM || b->kind == BK_FUNC || is_lexical(b->kind)))
                shadow = true;
        if (!shadow) {
            js_atom* aa = 0;
            // find the parser atom for "arguments": any reference used the interned js_atom
            for (cbind* b = s->binds; b; b = b->next)
                if (atom_is(b->name, "arguments")) aa = b->name;
            (void) aa;
        }
    }
    alloc_scope(c, s);
    // an async function: errors from here on (parameters too) reject its promise
    if ((fn->flags & JF_ASYNC) && !(fn->flags & JF_GENERATOR)) op(c, OP_ASYNC_START);
    if (ns && !ns->has_env && f->callee_bind) {
        // move the callee binding into the function as a local initialized from OP_CALLEE
        f->callee_bind->env = false;
        f->callee_bind->slot = f->nlocals++;
    }
    c->scope = s;
    if (s->has_env) push_env(c, s, JS_ENV_FUNC);
    if (ns && !ns->has_env && f->callee_bind) {
        op(c, OP_CALLEE);
        op_u32(c, OP_PUT_LOC, f->callee_bind->slot);
    }
    (void) nparams;
    js_node* body = (fn->flags & JF_EXPR_BODY) ? 0 : fn->c->a;
    cg_body_prologue(c, f, body);
    if (fn->flags & JF_GENERATOR) {
        // the call returns the generator; the first next() resumes here
        op(c, OP_GEN_START);
        adj(c, 2);
        op(c, OP_POP);
        op(c, OP_POP);
    }
    if (fn->flags & JF_EXPR_BODY) {
        cg_expr(c, fn->c);
        op(c, OP_RET);
    } else if (f->ctor_kind == CK_DERIVED) {
        if (f->default_ctor) {
            cg_super_call(c, 0);
            op(c, OP_POP);
        } else {
            f->body_ctl = c->fn->ctl;
            cg_stmts_using(c, body);
        }
        emit_this_ret(c);
        op(c, OP_RET);
        if (f->dret.len) {
            // the returns: v -> v, or this for undefined
            patch_list(c, &f->dret, pc(c));
            adj(c, 1);
            cg_derived_return(c);
            op(c, OP_RET);
        }
        cb_free(&f->dret);
    } else {
        cg_stmts_using(c, body);
        op(c, OP_RET_UNDEF);
    }
    return finish_code(c, f, fn);
}

static js_code* finish_code(comp* c, cfunc* f, js_node* fn) {
    if (c->failed) return 0;
    if (f->bc.failed || f->consts.failed || f->handlers.failed) {
        fail(c, fn, "out of memory");
        return 0;
    }
    js_vm* vm = c->vm;
    js_code* k = (js_code*) js_cell_alloc(vm, JS_CELL_CODE, sizeof(js_code));
    if (k) k->realm = vm->realm;
    if (!k) {
        fail(c, fn, "out of memory");
        return 0;
    }
    k->bc = (uint8_t*) js_buf_alloc(vm, f->bc.len + 1);
    k->consts = (jsv*) js_buf_alloc(vm, f->consts.len + 8);
    k->handlers = (js_handler*) js_buf_alloc(vm, f->handlers.len + 8);
    if (!k->bc || !k->consts || !k->handlers) {
        fail(c, fn, "out of memory");
        return 0;
    }
    for (uint32_t i = 0; i < f->bc.len; i++) k->bc[i] = f->bc.p[i];
    k->bclen = f->bc.len;
    jsv* cs = (jsv*) f->consts.p;
    k->nconsts = f->consts.len / 8;
    for (uint32_t i = 0; i < k->nconsts; i++) {
        jsv v = cs[i];
        // code and scope-name cells were tagged as objects with a 0 payload base; keep the pointer
        k->consts[i] = v;
    }
    for (uint32_t i = 0; i < f->handlers.len; i++) ((uint8_t*) k->handlers)[i] = f->handlers.p[i];
    k->nhandlers = f->handlers.len / sizeof(js_handler);
    k->nlocals = f->nlocals;
    k->maxstack = (uint32_t) f->maxdepth + 4;
    k->source = c->source;
    uint32_t flags = 0;
    if (f->strict) flags |= JS_CODE_STRICT;
    if (fn) {
        for (cfunc* g = f; g; g = g->parent) {
            if (g->global) break;
            if (g->eval) {
                if (c->eval_new_target) flags |= JS_CODE_NEW_TARGET;
                break;
            }
            if (!g->arrow) {
                flags |= JS_CODE_NEW_TARGET;
                if (g->node && (g->node->flags & JF_METHOD) && (g->node->flags & JF_EXPR_BODY)) flags |= JS_CODE_FIELD_INIT;
                break;
            }
        }
        // NamedEvaluation of a field's anonymous function (a class names itself)
        if ((fn->flags & JF_METHOD) && (fn->flags & JF_EXPR_BODY) && fn->c && fn->c->type == JN_FUNCTION && !fn->c->a)
            flags |= JS_CODE_NAME_FIELD;
        if (f->arrow) flags |= JS_CODE_ARROW;
        else if (f->ctor_kind) flags |= JS_CODE_CTOR | JS_CODE_CLASS | (f->ctor_kind == CK_DERIVED ? JS_CODE_DERIVED : 0);
        else if (!f->method && !(fn->flags & (JF_GENERATOR | JF_ASYNC))) flags |= JS_CODE_CTOR;
        if (f->method && !f->ctor_kind) flags |= JS_CODE_METHOD;
        if (fn->flags & JF_GENERATOR) flags |= JS_CODE_GENERATOR;
        if (fn->flags & JF_ASYNC) flags |= JS_CODE_ASYNC;
        uint32_t np = 0, slots = 0;
        bool counting = true;
        for (js_node* p = fn->b; p; p = p->next) {
            slots++;
            if (p->type == JN_ASSIGN_PATTERN || p->type == JN_REST) counting = false;  // ExpectedArgumentCount
            if (counting) np++;
        }
        k->nparams = (uint16_t) np;
        k->nargs = (uint16_t) slots;
        k->name = fn->a ? ratom(c, fn->a->v.atom) : JS_A(vm, JS_ATOM_EMPTY);
        k->src_start = u16_pos(c, fn->pos);
        k->src_end = u16_pos(c, fn->end);
        if (f->args_bind) flags |= JS_CODE_ARGS;
        bool simple = true;
        for (js_node* p = fn->b; p; p = p->next)
            if (p->type != JN_IDENT) simple = false;
        if (simple) flags |= JS_CODE_SIMPLE;
        if (f->args_bind && !f->strict && simple) flags |= JS_CODE_MAPPED;
    } else {
        k->name = JS_A(vm, JS_ATOM_EMPTY);
        if (f->global) flags |= JS_CODE_GLOBAL;
        if (f->eval) flags |= JS_CODE_EVAL;
        if (f->eval && c->eval_params) flags |= JS_CODE_EVAL_PARAMS;
        if (f->eval && c->eval_params == 2) flags |= JS_CODE_EVAL_ARGS;
        k->src_start = 0;
        k->src_end = u16_pos(c, c->len);
    }
    k->flags = flags;
    cb_free(&f->bc);
    cb_free(&f->consts);
    cb_free(&f->handlers);
    return k;
}

// ---- statements ----

static void set_cv(comp* c) {
    // value -> (stored as the completion value, script / eval code)
    if (c->fn->cv_slot) op_u32(c, OP_PUT_LOC, c->fn->cv_slot - 1);
    else op(c, OP_POP);
}

static void cv_undef(comp* c) {
    if (c->fn->cv_slot) {
        op(c, OP_UNDEF);
        op_u32(c, OP_PUT_LOC, c->fn->cv_slot - 1);
    }
}

static void put_patch(comp* c, hbuf* list, uint32_t at) {
    cb_push(c, list, &at, 4);
}

// AsyncIteratorClose for a normal completion: return()'s result awaited and
// checked to be an object. Raw bytes, no net stack effect.
static void emit_async_close(comp* c, uint32_t it) {
    emit_u8(c, OP_ITER_RETURN);
    emit_u32(c, it);
    uint32_t skip = pc(c);
    emit_u32(c, 0);
    emit_u8(c, OP_AWAIT);
    emit_u8(c, OP_GEN_RESUME);
    emit_u32(c, pc(c) + 4);
    emit_u8(c, OP_CHECK_OBJ);
    patch(c, skip, pc(c));
}

// Leaves control entries from the innermost up to (not including) `upto`,
// emitting what each needs: environments popped, try records dropped,
// finally blocks run (through a trampoline), operand stack values dropped.
static void unwind_to(comp* c, cctl* upto) {
    for (cctl* t = c->fn->ctl; t && t != upto; t = t->prev) {
        switch (t->type) {
        case CT_ENV: emit_u8(c, OP_POP_ENV); break;
        case CT_TRY: emit_u8(c, OP_TRY_END); break;
        case CT_FOR_IN: break;
        case CT_FOR_OF:  // the loop's iterator is closed (finally_pc: its local)
            emit_u8(c, OP_TRY_END);
            if (t->aw) {
                emit_async_close(c, t->finally_pc);
            } else {
                emit_u8(c, OP_ITER_CLOSE);
                emit_u32(c, t->finally_pc);
            }
            break;
        case CT_FINALLY_BODY:
            emit_u8(c, OP_POP);
            emit_u8(c, OP_POP);
            break;
        case CT_FINALLY_TRY: {
            emit_u8(c, OP_TRY_END);
            // push (stub pc, kind 2) and run the finally; it jumps back to the stub
            emit_u8(c, OP_INT);
            uint32_t at = pc(c);
            emit_u32(c, 0);
            emit_u8(c, OP_INT);
            emit_u32(c, 2);
            emit_u8(c, OP_JMP);
            uint32_t j = pc(c);
            emit_u32(c, 0);
            put_patch(c, &t->fin_jumps, j);
            patch(c, at, pc(c));
            break;
        }
        default: break;
        }
    }
}

static cctl* find_target(comp* c, js_atom* label, bool cont) {
    for (cctl* t = c->fn->ctl; t; t = t->prev) {
        if (label) {
            if ((t->type == CT_LABEL || t->type == CT_BLOCK_LABEL) && t->label == label) {
                if (!cont) return t;
                // continue L: the loop right inside the label(s)
                cctl* inner = 0;
                for (cctl* x = c->fn->ctl; x && x != t; x = x->prev)
                    if (x->type == CT_LOOP) inner = x;
                return inner;
            }
        } else if (t->type == CT_LOOP || (!cont && t->type == CT_SWITCH)) {
            return t;
        }
    }
    return 0;
}

static void cg_jump_out(comp* c, js_node* n, bool cont) {
    cctl* t = find_target(c, n->v.atom, cont);
    if (!t) {
        fail(c, n, "jump target not found");
        return;
    }
    // continue L: unwind to the loop entry (a for-of's iterator stays open); break L: to the label entry
    cctl* upto = t;
    if (cont)
        for (cctl* x = c->fn->ctl; x && x != t; x = x->prev)
            if (x->prev == t && x->type == CT_FOR_OF) upto = x;
    int32_t d = c->fn->depth;
    unwind_to(c, upto);
    c->fn->depth = d;
    emit_u8(c, OP_JMP);
    put_patch(c, cont ? &t->conts : &t->breaks, pc(c));
    emit_u32(c, 0);
}

static void patch_list(comp* c, hbuf* l, uint32_t target) {
    for (uint32_t i = 0; i < l->len / 4; i++) patch(c, ((uint32_t*) l->p)[i], target);
}

static void cg_loop_body(comp* c, js_node* body, cctl* loop) {
    (void) loop;
    cg_stmt(c, body);
}

// Labels directly around a loop: `L: while ...` - continue L targets the loop.
static void cg_stmts_using(comp* c, js_node* list);
static void cg_disposing(comp* c, uint32_t d, bool aw, js_node* body, bool single);

static void cg_var_decl(comp* c, js_node* n) {
    bool use = n->op == JV_USING || n->op == JV_AWAIT_USING;
    if (use && !c->using_local) {
        fail(c, n, "unsupported: using here");
        return;
    }
    if (use) {
        for (js_node* d = n->a; d; d = d->next) {
            cg_value_named(c, d->b, d->a->v.atom);
            emit_u8(c, OP_USING_ADD);
            emit_u32(c, c->using_local - 1);
            emit_u8(c, n->op == JV_AWAIT_USING);
            emit_set(c, d->a->v.atom, true, false);
        }
        return;
    }
    for (js_node* d = n->a; d; d = d->next) {
        if (d->a->type != JN_IDENT) {
            cg_expr(c, d->b);
            cg_bind(c, d->a, n->op == JV_VAR ? BM_VAR : BM_LET);
            continue;
        }
        if (d->b && n->op == JV_VAR && dyn_name(c, d->a->v.atom)) {
            // the binding is resolved before the initializer runs
            uint32_t k = name_const(c, d->a->v.atom);
            op_u32(c, OP_REF_NAME, k);
            cg_value_named(c, d->b, d->a->v.atom);
            op_u32(c, OP_PUT_REF, k);
            op(c, OP_POP);
        } else if (d->b) {
            cg_value_named(c, d->b, d->a->v.atom);
            emit_set(c, d->a->v.atom, n->op != JV_VAR, false);
        } else if (n->op != JV_VAR) {
            op(c, OP_UNDEF);
            emit_set(c, d->a->v.atom, true, false);
        }
    }
}

// for-in / for-of. The head's let / const names exist (in TDZ) while its
// expression runs; each iteration then binds them in a new environment.
// for-of keeps its iterator record in two locals and a try record around
// the loop: a throw closes the iterator, a break / return out closes it
// through unwind_to (CT_FOR_OF), exhaustion or a throw from the iterator
// itself doesn't.
static void cg_for_in(comp* c, js_node* n, cctl* loop) {
    cscope* s = (cscope*) map_get(c, n);
    cctl envctl;
    bool of = n->type == JN_FOR_OF;
    alloc_scope(c, s);
    c->scope = s;
    if (s->has_env) {
        push_env(c, s, JS_ENV_DECL);
        push_ctl(c, &envctl, CT_ENV);
    }
    for (cbind* b = s->binds; b; b = b->next) {
        op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
        emit_set(c, b->name, true, false);
    }
    js_node* t = n->a;
    if (t->type == JN_VAR && t->op == JV_VAR && t->a->b) {
        // for (var x = init in o): Annex B
        cg_value_named(c, t->a->b, t->a->a->v.atom);
        emit_set(c, t->a->a->v.atom, false, false);
    }
    cg_expr(c, n->b);
    if (s->has_env) {
        op(c, OP_POP_ENV);  // the head's environment ends before the loop (each iteration gets a new one)
        pop_ctl(c, &envctl);
    }
    bool aw = (n->flags & JF_AWAIT) != 0;
    uint32_t it = c->fn->nlocals++, nx = 0, h = 0, tmp = 0;
    cctl forof;
    if (of) {
        nx = c->fn->nlocals++;
        op(c, aw ? OP_GET_ASYNC_ITER : OP_GET_ITER);
        op_u32(c, OP_PUT_LOC, nx);
        op_u32(c, OP_PUT_LOC, it);
        h = jump(c, OP_TRY);
        push_ctl(c, &forof, CT_FOR_OF);
        forof.finally_pc = it;
        forof.aw = aw;
    } else {
        op(c, OP_FOR_IN);
        op_u32(c, OP_PUT_LOC, it);
    }
    uint32_t top = pc(c), exit;
    if (aw) {
        // the iterator counts as done while next() and its await run: their errors don't close it
        tmp = c->fn->nlocals++;
        op_u32(c, OP_GET_LOC, it);
        op_u32(c, OP_PUT_LOC, tmp);
        op(c, OP_UNDEF);
        op_u32(c, OP_PUT_LOC, it);
        op_u32(c, OP_GET_LOC, nx);
        op_u32(c, OP_GET_LOC, tmp);
        cg_call_op(c, OP_CALL, 0);
        op(c, OP_AWAIT);
        adj(c, 2);
        uint32_t j = jump(c, OP_GEN_RESUME);
        adj(c, -1);
        land(c, j);
        exit = jump(c, OP_ITER_RESULT);
        op_u32(c, OP_GET_LOC, tmp);
        op_u32(c, OP_PUT_LOC, it);
    } else {
        emit_u8(c, of ? OP_ITER_STEP : OP_FOR_IN_NEXT);
        emit_u32(c, it);
        if (of) emit_u32(c, nx);
        exit = pc(c);
        emit_u32(c, 0);
        adj(c, 1);
    }
    // the value -> the target, in this iteration's environment
    cctl body_env;
    if (s->has_env) {
        push_env(c, s, JS_ENV_DECL);
        push_ctl(c, &body_env, CT_ENV);
    }
    bool use = t->type == JN_VAR && (t->op == JV_USING || t->op == JV_AWAIT_USING);
    uint32_t ud = 0;
    if (use) {
        // for (using x of ...): each iteration's value is disposed at its end
        ud = c->fn->nlocals++;
        op_u32(c, OP_USING_INIT, ud);
        emit_u8(c, OP_USING_ADD);
        emit_u32(c, ud);
        emit_u8(c, t->op == JV_AWAIT_USING);
    }
    if (t->type == JN_VAR) cg_bind(c, t->a->a, t->op == JV_VAR ? BM_VAR : BM_LET);
    else cg_bind(c, t, BM_ASSIGN);
    if (use) cg_disposing(c, ud, t->op == JV_AWAIT_USING, n->d, true);
    else cg_loop_body(c, n->d, loop);
    if (s->has_env) {
        op(c, OP_POP_ENV);
        pop_ctl(c, &body_env);
    }
    uint32_t cont_target = pc(c);  // a continue has popped the body environment already
    op_u32(c, OP_JMP, top);
    land(c, exit);  // ITER_RESULT leaves without its operand: the depth of the loop's top
    if (of) {
        pop_ctl(c, &forof);
        op(c, OP_TRY_END);
        uint32_t done = jump(c, OP_JMP);
        land(c, h);
        adj(c, 1);  // the exception
        if (aw) {
            // AsyncIteratorClose with a throw completion: return() awaited, its errors ignored
            uint32_t et = c->fn->nlocals++;
            op_u32(c, OP_PUT_LOC, et);
            uint32_t h2 = jump(c, OP_TRY);
            emit_u8(c, OP_ITER_RETURN);
            emit_u32(c, it);
            uint32_t skip = pc(c);
            emit_u32(c, 0);
            adj(c, 1);
            op(c, OP_AWAIT);
            adj(c, 2);
            uint32_t j = jump(c, OP_GEN_RESUME);
            adj(c, -1);
            land(c, j);
            op(c, OP_POP);
            patch(c, skip, pc(c));
            op(c, OP_TRY_END);
            uint32_t rethrow = jump(c, OP_JMP);
            land(c, h2);
            adj(c, 1);
            op(c, OP_POP);
            land(c, rethrow);
            op_u32(c, OP_GET_LOC, et);
        } else {
            op_u32(c, OP_ITER_CLOSE_THROW, it);
        }
        op(c, OP_THROW);
        land(c, done);
    }
    c->scope = s->parent;
    patch_list(c, &loop->conts, cont_target);
}

static void cg_loop(comp* c, js_node* n, js_atom** labels, uint32_t nlabels) {
    if (n->type == JN_FOR && n->a && n->a->type == JN_VAR && (n->a->op == JV_USING || n->a->op == JV_AWAIT_USING) &&
        c->for_using != n) {
        // for (using x = ...;;): its resources are disposed when the loop ends
        js_node* saved = c->for_using;
        c->for_using = n;
        uint32_t d = c->fn->nlocals++;
        op_u32(c, OP_USING_INIT, d);
        cg_disposing(c, d, n->a->op == JV_AWAIT_USING, n, true);
        c->for_using = saved;
        return;
    }
    cctl loop;
    push_ctl(c, &loop, CT_LOOP);
    (void) labels;
    (void) nlabels;
    switch (n->type) {
    case JN_WHILE: {
        cv_undef(c);
        uint32_t top = pc(c);
        cg_expr(c, n->a);
        uint32_t jf = jump(c, OP_JF);
        cg_loop_body(c, n->d, &loop);
        op_u32(c, OP_JMP, top);
        land(c, jf);
        patch_list(c, &loop.conts, top);
        break;
    }
    case JN_DO_WHILE: {
        cv_undef(c);
        uint32_t top = pc(c);
        cg_loop_body(c, n->d, &loop);
        uint32_t ct = pc(c);
        cg_expr(c, n->a);
        op_u32(c, OP_JT, top);
        patch_list(c, &loop.conts, ct);
        break;
    }
    case JN_FOR: {
        cscope* s = (cscope*) map_get(c, n);
        cctl envctl;
        alloc_scope(c, s);
        c->scope = s;
        cv_undef(c);
        if (s->has_env) {
            push_env(c, s, JS_ENV_DECL);
            push_ctl(c, &envctl, CT_ENV);
        }
        for (cbind* b = s->binds; b; b = b->next) {
            op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
            emit_set(c, b->name, true, false);
        }
        if (n->a) {
            if (n->a->type == JN_VAR) cg_var_decl(c, n->a);
            else {
                cg_expr(c, n->a);
                op(c, OP_POP);
            }
        }
        // the loop entry sits inside the head's environment
        c->fn->ctl = loop.prev;
        loop.prev = c->fn->ctl;
        // re-link: loop must be inside envctl so breaks pop the env
        if (s->has_env) {
            envctl.prev = loop.prev;
            loop.prev = &envctl;
            c->fn->ctl = &loop;
        } else {
            c->fn->ctl = &loop;
        }
        if (s->has_env) op(c, OP_COPY_ENV);
        uint32_t top = pc(c);
        uint32_t jf = 0;
        bool has_test = n->b != 0;
        if (has_test) {
            cg_expr(c, n->b);
            jf = jump(c, OP_JF);
        }
        cg_loop_body(c, n->d, &loop);
        uint32_t ct = pc(c);
        if (s->has_env) op(c, OP_COPY_ENV);
        if (n->c) {
            cg_expr(c, n->c);
            op(c, OP_POP);
        }
        op_u32(c, OP_JMP, top);
        if (has_test) land(c, jf);
        patch_list(c, &loop.conts, ct);
        uint32_t end = pc(c);
        patch_list(c, &loop.breaks, end);
        // breaks land before the env pop
        c->fn->ctl = loop.prev;
        cb_free(&loop.breaks);
        cb_free(&loop.conts);
        if (s->has_env) {
            op(c, OP_POP_ENV);
            pop_ctl(c, &envctl);
        }
        c->scope = s->parent;
        return;
    }
    case JN_FOR_IN: case JN_FOR_OF:
        cv_undef(c);
        cg_for_in(c, n, &loop);
        break;
    }
    patch_list(c, &loop.breaks, pc(c));
    pop_ctl(c, &loop);
}

static void cg_switch(comp* c, js_node* n) {
    cv_undef(c);
    cg_expr(c, n->a);
    uint32_t tmp = c->fn->nlocals++;
    op_u32(c, OP_PUT_LOC, tmp);
    cscope* s = (cscope*) map_get(c, n);
    cctl envctl, sw;
    alloc_scope(c, s);
    c->scope = s;
    if (s->has_env) {
        push_env(c, s, JS_ENV_DECL);
        push_ctl(c, &envctl, CT_ENV);
    }
    for (cbind* b = s->binds; b; b = b->next) {
        if (is_lexical(b->kind)) {
            op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
            emit_set(c, b->name, true, false);
        }
    }
    for (js_node* k = n->b; k; k = k->next) hoist_functions(c, s, k->b, false);
    push_ctl(c, &sw, CT_SWITCH);
    hbuf jumps = {0};
    js_node* def = 0;
    for (js_node* k = n->b; k; k = k->next) {
        if (!k->a) {
            def = k;
            { uint32_t z = 0; cb_push(c, &jumps, &z, 4); }
            continue;
        }
        op_u32(c, OP_GET_LOC, tmp);
        cg_expr(c, k->a);
        op(c, OP_SEQ);
        { uint32_t j = jump(c, OP_JT); cb_push(c, &jumps, &j, 4); }
    }
    uint32_t jdef = jump(c, OP_JMP);
    uint32_t i = 0;
    for (js_node* k = n->b; k; k = k->next, i++) {
        if (k == def) patch(c, jdef, pc(c));
        else land(c, ((uint32_t*) jumps.p)[i]);
        cg_stmts(c, k->b);
    }
    if (!def) land(c, jdef);
    cb_free(&jumps);
    patch_list(c, &sw.breaks, pc(c));
    pop_ctl(c, &sw);
    leave_scope(c, s, &envctl);
}

static void cg_try(comp* c, js_node* n) {
    cv_undef(c);
    bool fin = n->d != 0;
    cctl ft, tt;
    uint32_t fin_handler = 0;
    if (fin) {
        fin_handler = jump(c, OP_TRY);
        push_ctl(c, &ft, CT_FINALLY_TRY);
    }
    if (n->c) {
        uint32_t h = jump(c, OP_TRY);
        push_ctl(c, &tt, CT_TRY);
        cg_stmt(c, n->a);
        pop_ctl(c, &tt);
        op(c, OP_TRY_END);
        uint32_t skip = jump(c, OP_JMP);
        land(c, h);
        adj(c, 1);  // the exception
        cscope* s = (cscope*) map_get(c, n);
        cctl envctl;
        alloc_scope(c, s);
        c->scope = s;
        if (s->has_env) {
            push_env(c, s, JS_ENV_DECL);
            push_ctl(c, &envctl, CT_ENV);
        }
        if (n->b) {
            cg_bind(c, n->b, BM_LET);
        } else {
            op(c, OP_POP);
        }
        cg_stmt(c, n->c);
        leave_scope(c, s, &envctl);
        land(c, skip);
    } else {
        cg_stmt(c, n->a);
    }
    if (fin) {
        c->fn->ctl = ft.prev;  // fin_jumps stay until patched below
        op(c, OP_TRY_END);
        op(c, OP_UNDEF);
        op_u32(c, OP_INT, 0);
        uint32_t to_body = jump(c, OP_JMP);
        adj(c, -2);
        land(c, fin_handler);
        adj(c, 1);  // exception
        op_u32(c, OP_INT, 1);
        land(c, to_body);
        patch_list(c, &ft.fin_jumps, pc(c));
        cb_free(&ft.fin_jumps);
        cb_free(&ft.breaks);
        cb_free(&ft.conts);
        // the finally body runs with (value, kind) on the stack; its own
        // completion value does not replace the try's
        uint32_t saved_cv = c->fn->cv_slot;
        uint32_t keep_cv = 0;
        if (saved_cv) {
            keep_cv = c->fn->nlocals++;
            op_u32(c, OP_GET_LOC, saved_cv - 1);
            op_u32(c, OP_PUT_LOC, keep_cv);
        }
        cv_undef(c);  // an abrupt exit from the finally block takes its own value (UpdateEmpty undefined)
        cctl fb;
        push_ctl(c, &fb, CT_FINALLY_BODY);
        cg_stmt(c, n->d);
        pop_ctl(c, &fb);
        if (saved_cv) {
            op_u32(c, OP_GET_LOC, keep_cv);
            op_u32(c, OP_PUT_LOC, saved_cv - 1);
        }
        op(c, OP_END_FINALLY);
    }
}

static void cg_labeled(comp* c, js_node* n) {
    // collect consecutive labels
    js_node* body = n;
    cctl lbls[64];
    uint32_t nl = 0;
    while (body->type == JN_LABELED && nl < 64) {
        push_ctl(c, &lbls[nl], CT_LABEL);
        lbls[nl].label = body->v.atom;
        nl++;
        body = body->d;
    }
    if (body->type == JN_FUNCTION) {
        // a labelled function declaration (sloppy): already hoisted
    } else {
        cg_stmt(c, body);
    }
    uint32_t end = pc(c);
    while (nl > 0) {
        nl--;
        patch_list(c, &lbls[nl].breaks, end);
        pop_ctl(c, &lbls[nl]);
    }
}

// Annex B: evaluating a block function copies it to its var binding
static void cg_annexb_copy(comp* c, js_node* n) {
    cscope* fs = n->a ? (cscope*) map_get(c, (js_node*) ((uintptr_t) n + 2)) : 0;
    if (!fs) return;
    js_atom* name = n->a->v.atom;
    emit_get(c, name);  // the block's binding
    if (fs->type == CS_FUNC) {
        uint16_t hops = 0;
        for (cscope* s = c->scope; s && s != fs; s = s->parent)
            if (s->has_env || s->type == CS_WITH) hops++;
        cbind* b = find_in(fs, name);
        if (b->env) {
            op(c, OP_PUT_ENV);
            emit_u16(c, hops);
            emit_u32(c, b->slot);
        } else {
            op_u32(c, OP_PUT_LOC, b->slot);
        }
        return;
    }
    abname* a = c->annexb;
    while (a && a->name != name) a = a->next;
    if (!a) {
        op(c, OP_POP);
        return;
    }
    op_u32(c, OP_GET_LOC, a->slot);
    uint32_t skip = jump(c, OP_JF);
    op_u32(c, OP_SET_VAR, name_const(c, name));
    uint32_t done = jump(c, OP_JMP);
    land(c, skip);
    op(c, OP_POP);
    land(c, done);
}

// an if statement's body; B.3.4: a function declaration there is in a block of its own
static void cg_if_body(comp* c, js_node* n, int k) {
    js_node* b = k == 1 ? n->b : n->c;
    if (!is_fn_decl(b)) {
        cg_stmt(c, b);
        return;
    }
    cscope* s = (cscope*) map_get(c, (js_node*) ((uintptr_t) n + k));
    cctl envctl;
    enter_scope(c, s, &envctl, b);
    cg_stmt(c, b);
    leave_scope(c, s, &envctl);
}

static void cg_stmt(comp* c, js_node* n) {
    if (!n || c->failed) return;
    switch (n->type) {
    case JN_EMPTY: case JN_DEBUGGER: return;
    case JN_EXPR_STMT:
        if (n->a->type == JN_ASSIGN && !c->fn->cv_slot) {
            cg_assign(c, n->a, false);
            return;
        }
        if (n->a->type == JN_UPDATE && !c->fn->cv_slot) {
            cg_update(c, n->a, false);
            return;
        }
        cg_expr(c, n->a);
        set_cv(c);
        return;
    case JN_VAR: cg_var_decl(c, n); return;
    case JN_FUNCTION: cg_annexb_copy(c, n); return;
    case JN_RETURN: {
        if (n->a && n->a->type == JN_CALL && c->fn->strict && c->fn->ctor_kind != CK_DERIVED && !in_async_gen(c)) {
            // return f() in a finally block is still a tail call: the pending
            // completion is dropped first, so the call is followed by OP_RET
            bool fin = false, other = false;
            for (cctl* t = c->fn->ctl; t; t = t->prev) {
                if (t->type == CT_FINALLY_BODY) fin = true;
                if (t->type == CT_FINALLY_TRY || t->type == CT_FOR_OF || t->type == CT_TRY) other = true;
            }
            if (fin && !other) {
                for (cctl* t = c->fn->ctl; t; t = t->prev)
                    if (t->type == CT_FINALLY_BODY) {
                        emit_u8(c, OP_POP);  // raw: the code after this return still sees them
                        emit_u8(c, OP_POP);
                    }
                cg_expr(c, n->a);
                op(c, OP_RET);
                return;
            }
        }
        if (n->a) cg_expr(c, n->a);
        else op(c, OP_UNDEF);
        if (c->fn->ctor_kind == CK_DERIVED && !c->fn->default_ctor) {
            // [[Construct]] checks the value after the body is left (finally
            // blocks run, try / catch can't catch the TypeError)
            if (!c->fn->ret_slot) c->fn->ret_slot = ++c->fn->nlocals;
            op_u32(c, OP_PUT_LOC, c->fn->ret_slot - 1);
            int32_t d = c->fn->depth;
            unwind_to(c, c->fn->body_ctl);
            c->fn->depth = d;
            op_u32(c, OP_GET_LOC, c->fn->ret_slot - 1);
            emit_u8(c, OP_JMP);
            put_patch(c, &c->fn->dret, pc(c));
            emit_u32(c, 0);
            adj(c, -1);
            return;
        }
        if (n->a && in_async_gen(c)) cg_await(c);
        cg_return_tail(c);
        return;
    }
    case JN_IF: {
        cv_undef(c);
        cg_expr(c, n->a);
        uint32_t jf = jump(c, OP_JF);
        cg_if_body(c, n, 1);
        if (n->c) {
            uint32_t je = jump(c, OP_JMP);
            land(c, jf);
            cg_if_body(c, n, 2);
            land(c, je);
        } else {
            land(c, jf);
        }
        return;
    }
    case JN_BLOCK: {
        cscope* s = (cscope*) map_get(c, n);
        cctl envctl;
        enter_scope(c, s, &envctl, n->a);
        cg_stmts_using(c, n->a);
        leave_scope(c, s, &envctl);
        return;
    }
    case JN_WHILE: case JN_DO_WHILE: case JN_FOR: case JN_FOR_IN: case JN_FOR_OF: cg_loop(c, n, 0, 0); return;
    case JN_CONTINUE: cg_jump_out(c, n, true); return;
    case JN_BREAK: cg_jump_out(c, n, false); return;
    case JN_THROW:
        cg_expr(c, n->a);
        op(c, OP_THROW);
        return;
    case JN_TRY: cg_try(c, n); return;
    case JN_SWITCH: cg_switch(c, n); return;
    case JN_LABELED: cg_labeled(c, n); return;
    case JN_WITH: {
        cv_undef(c);
        cg_expr(c, n->a);
        op(c, OP_WITH);
        cscope* s = (cscope*) map_get(c, n);
        cctl envctl;
        push_ctl(c, &envctl, CT_ENV);
        c->scope = s;
        cg_stmt(c, n->d);
        c->scope = s->parent;
        op(c, OP_POP_ENV);
        pop_ctl(c, &envctl);
        return;
    }
    case JN_CLASS:
        cg_class(c, n, 0);
        emit_set(c, n->a->v.atom, true, false);
        return;
    case JN_IMPORT: case JN_EXPORT_ALL: return;  // linking did them
    case JN_EXPORT_NAMED:
        if (n->a) cg_stmt(c, n->a);
        return;
    case JN_EXPORT_DEFAULT: {
        js_node* a = n->a;
        if (a->type == JN_FUNCTION && (a->flags & JF_DECL)) return;  // hoisted
        if (a->type == JN_CLASS && (a->flags & JF_DECL) && a->a) {
            cg_stmt(c, a);
            return;
        }
        // export default <expression> / anonymous class: the *default* binding, named "default"
        cv_undef(c);
        cg_value_named(c, a, c->atom_default_name);
        emit_set(c, c->atom_default, true, false);
        return;
    }
    default: fail(c, n, "unsupported statement"); return;
    }
}

static void cg_stmts(comp* c, js_node* n) {
    for (; n && !c->failed; n = n->next) cg_stmt(c, n);
}

// a statement list declaring using / await using directly (*aw: an await using among them)
static bool has_using(js_node* list, bool* aw) {
    bool any = false;
    *aw = false;
    for (js_node* n = list; n; n = n->next) {
        if (n->type != JN_VAR || (n->op != JV_USING && n->op != JV_AWAIT_USING)) continue;
        any = true;
        if (n->op == JV_AWAIT_USING) *aw = true;
    }
    return any;
}

// Statements (a list, or one) whose resources (list local d) are disposed
// however they end: an implicit try / finally whose finally runs
// DisposeResources - an await per async resource - and replaces the
// completion with its error, if any (errors after the first suppressing).
static void cg_disposing(comp* c, uint32_t d, bool aw, js_node* body, bool single) {
    cctl ft;
    uint32_t fin_handler = jump(c, OP_TRY);
    push_ctl(c, &ft, CT_FINALLY_TRY);
    uint32_t saved = c->using_local;
    c->using_local = d + 1;
    if (single) cg_stmt(c, body);
    else cg_stmts(c, body);
    c->using_local = saved;
    c->fn->ctl = ft.prev;
    op(c, OP_TRY_END);
    op(c, OP_UNDEF);
    op_u32(c, OP_INT, 0);
    uint32_t to_body = jump(c, OP_JMP);
    adj(c, -2);
    land(c, fin_handler);
    adj(c, 1);  // exception
    op_u32(c, OP_INT, 1);
    land(c, to_body);
    patch_list(c, &ft.fin_jumps, pc(c));
    cb_free(&ft.fin_jumps);
    cb_free(&ft.breaks);
    cb_free(&ft.conts);
    cctl fb;
    push_ctl(c, &fb, CT_FINALLY_BODY);
    uint32_t err = c->fn->nlocals++;
    op_u32(c, OP_DISPOSE_BEGIN, err);
    uint32_t top = pc(c);
    emit_u8(c, OP_DISPOSE_STEP);
    emit_u32(c, d);
    emit_u32(c, err);
    uint32_t done = pc(c);
    emit_u32(c, 0);
    if (aw) {
        adj(c, 1);
        op(c, OP_AWAIT);
        adj(c, 2);
        op_u32(c, OP_DISPOSE_AWAITED, err);
        adj(c, -2);
        op_u32(c, OP_JMP, top);
    }
    patch(c, done, pc(c));
    op_u32(c, OP_DISPOSE_FINISH, err);
    pop_ctl(c, &fb);
    op(c, OP_END_FINALLY);
}

// cg_stmts with the list's own resources disposed at its end
static void cg_stmts_using(comp* c, js_node* list) {
    bool aw;
    if (!has_using(list, &aw)) {
        cg_stmts(c, list);
        return;
    }
    uint32_t d = c->fn->nlocals++;
    op_u32(c, OP_USING_INIT, d);
    cg_disposing(c, d, aw, list, false);
}

// ================= entry =================

// Parser positions are UTF-8 byte offsets; a function's source text is cut
// from the UTF-16 source string (Function.prototype.toString).
static void index_utf16(comp* c) {
    uint32_t i = 0;
    while (i < c->len && c->src[i] < 0x80) i++;
    if (i == c->len) return;
    uint32_t* at = (uint32_t*) arena_alloc(&c->mem, ((uint64_t) (c->len >> 6) + 1) * sizeof(uint32_t));
    if (!at) return;
    uint32_t n = 0;
    for (i = 0; i < c->len; i++) {
        if (!(i & 63)) at[i >> 6] = n;
        uint8_t x = c->src[i];
        if ((x & 0xC0) != 0x80) n += x >= 0xF0 ? 2 : 1;  // a lead byte; 4-byte sequences are surrogate pairs
    }
    if (!(c->len & 63)) at[c->len >> 6] = n;
    c->u16_at = at;
}

static uint32_t u16_pos(comp* c, uint32_t pos) {
    if (!c->u16_at) return pos;
    uint32_t n = c->u16_at[pos >> 6];
    for (uint32_t i = pos & ~63u; i < pos; i++)
        if ((c->src[i] & 0xC0) != 0x80) n += c->src[i] >= 0xF0 ? 2 : 1;
    return n;
}

js_code* js_compile(js_vm* vm, const js_program* prog, const uint8_t* src, uint32_t len, jsv source,
                    const js_compile_opts* opts, const char** err) {
    comp cc = {0};
    comp* c = &cc;
    c->vm = vm;
    c->src = src;
    c->len = len;
    c->source = source;
    c->opts = opts;
    c->mem.min_chunk = 16384;
    c->atom_this = fake_atom(c, "this", 0);
    c->atom_ctor = fake_atom(c, "%ctor", 0);
    index_utf16(c);
    vm->no_gc++;
    cfunc* top = (cfunc*) arena_alloc(&c->mem, sizeof(cfunc));
    js_code* code = 0;
    if (!top) {
        *err = "out of memory";
        vm->no_gc--;
        return 0;
    }
    bool eval = opts && opts->eval;
    c->eval_params = eval ? opts->in_params : 0;
    c->eval_new_target = eval && opts->in_function;
    top->strict = (prog->root->flags & JF_STRICT) != 0;
    top->global = !eval;
    top->eval = eval;
    c->fn = top;
    // the eval's scope chain is dynamic: names resolve at run time
    cscope* s = new_scope(c, eval ? CS_EVAL : CS_GLOBAL, 0);
    if (s) {
        s->fn = top;
        top->scope = s;
        c->scope = s;
        // declarations
        if (eval && top->strict) {
            hoist_vars(c, s, prog->root->a);
            declare_lexicals(c, s, prog->root->a, true);
        } else {
            declare_lexicals(c, s, prog->root->a, true);
            // var names stay dynamic (global object / the caller's variable environment)
            if (!top->strict) annexb_list(c, s, prog->root->a, 0);
        }
        an_list(c, prog->root->a, true);
    }
    if (!c->failed) {
        // code
        c->fn = top;
        c->scope = s;
        top->cv_slot = ++top->nlocals;
        alloc_scope(c, s);
        if (s->type == CS_EVAL) {
            s->has_env = true;
            push_env(c, s, top->strict ? JS_ENV_FUNC : JS_ENV_DECL);
        }
        // instantiate declarations
        if (!eval || !top->strict) {
            // var names
            cscope tmp = {0};
            tmp.type = CS_BLOCK;
            hoist_vars(c, &tmp, prog->root->a);
            if (s->type == CS_GLOBAL || eval) {
                // GlobalDeclarationInstantiation: every check before any binding is made
                // (0 lexical / 1 var name taken by a lexical: SyntaxError; 2 function / 3 var
                // the global object can't take: TypeError); EvalDeclarationInstantiation
                // checks 2 and 3 when its variable environment is the global one
                for (int kind = eval ? 2 : 0; kind < 4; kind++) {
                    if (kind == 0) {
                        for (cbind* b = s->binds; b; b = b->next)
                            if (is_lexical(b->kind)) {
                                op_u32(c, OP_GLOBAL_CHECK, name_const(c, b->name));
                                emit_u8(c, 0);
                            }
                        continue;
                    }
                    if (kind != 2)
                        for (cbind* b = tmp.binds; b; b = b->next) {
                            op_u32(c, OP_GLOBAL_CHECK, name_const(c, b->name));
                            emit_u8(c, (uint8_t) kind);
                        }
                    if (kind != 3)
                        for (js_node* d = prog->root->a; d; d = d->next) {
                            js_node* x = d;
                            while (x && x->type == JN_LABELED) x = x->d;
                            if (x && x->type == JN_FUNCTION && (x->flags & JF_DECL) && x->a) {
                                op_u32(c, OP_GLOBAL_CHECK, name_const(c, x->a->v.atom));
                                emit_u8(c, (uint8_t) kind);
                            }
                        }
                }
            }
            for (cbind* b = tmp.binds; b; b = b->next) op_u32(c, OP_DECL_VAR, name_const(c, b->name));
            for (js_node* d = prog->root->a; d; d = d->next) {
                js_node* x = d;
                while (x && x->type == JN_LABELED) x = x->d;
                if (x && x->type == JN_FUNCTION && (x->flags & JF_DECL) && x->a)
                    op_u32(c, OP_DECL_VAR, name_const(c, x->a->v.atom));
            }
            for (abname* a = c->annexb; a; a = a->next) {
                a->slot = top->nlocals++;
                op_u32(c, OP_DECL_ANNEXB, name_const(c, a->name));
                op_u32(c, OP_PUT_LOC, a->slot);
            }
        }
        if (s->type == CS_GLOBAL) {
            for (cbind* b = s->binds; b; b = b->next) {
                if (is_lexical(b->kind)) {
                    op_u32(c, OP_DECL_LEX, name_const(c, b->name));
                    emit_u8(c, b->kind == BK_CONST ? 1 : 0);
                }
            }
        } else {
            for (cbind* b = s->binds; b; b = b->next) {
                if (is_lexical(b->kind)) {
                    op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
                    emit_set(c, b->name, true, false);
                }
            }
        }
        hoist_functions(c, s, prog->root->a, true);
        cg_stmts(c, prog->root->a);
        op_u32(c, OP_GET_LOC, top->cv_slot - 1);
        op(c, OP_RET);
        code = finish_code(c, top, 0);
    }
    // restore the parser atoms' labels
    js_atom** t = HBUF_PTRS(&c->touched, js_atom*);
    for (uint32_t i = 0; i < HBUF_PTR_LEN(&c->touched); i++) t[i]->label = 0;
    cb_free(&c->touched);
    cb_free(&c->ratoms);
    arena_free(&c->mem);
    vm->no_gc--;
    if (c->failed) {
        *err = c->err;
        return 0;
    }
    return code;
}

// ================= modules =================

static jsv name_value(comp* c, js_node* n) {  // an import / export name: ident or string
    if (n->type == JN_IDENT) return ratom(c, n->v.atom);
    return js_intern(c->vm, lit_string(c, n->v.str));
}

// a ModuleRequest's index: requests are (specifier, type) pairs - type the
// value of the attribute "type", undefined without one, null when another key
// is there (loading it is a SyntaxError: AllImportAttributesSupported)
static jsv request_index(comp* c, jsv reqs, js_node* src, js_node* attrs) {
    jsv spec = js_intern(c->vm, lit_string(c, src->v.str)), type = JSV_UNDEF;
    bool other = false;
    for (js_node* a = attrs; a; a = a->next) {
        if (js_str_eq(name_value(c, a->a), js_intern_ascii(c->vm, "type"))) type = js_intern(c->vm, lit_string(c, a->b->v.str));
        else other = true;
    }
    if (other) type = JSV_NULL;
    js_object* r = (js_object*) jsv_ptr(reqs);
    for (uint32_t i = 0; i + 1 < r->elen; i += 2)
        if (r->elems[i] == spec && r->elems[i + 1] == type) return jsv_from_num(i / 2);
    js_array_push(c->vm, r, spec);
    js_array_push(c->vm, r, type);
    return jsv_from_num(r->elen / 2 - 1);
}

static void push3(comp* c, jsv arr, jsv a, jsv b, jsv d) {
    js_object* o = (js_object*) jsv_ptr(arr);
    js_array_push(c->vm, o, a);
    js_array_push(c->vm, o, b);
    if (d != JSV_HOLE) js_array_push(c->vm, o, d);
}

// the names a binding target binds, each a local export (name, environment slot)
static void export_targets(comp* c, cscope* s, js_node* t, jsv locals) {
    if (!t) return;
    switch (t->type) {
    case JN_IDENT: {
        cbind* b = find_in(s, t->v.atom);
        if (b) push3(c, locals, ratom(c, t->v.atom), jsv_from_num(b->slot), JSV_HOLE);
        break;
    }
    case JN_ASSIGN_PATTERN: case JN_REST: export_targets(c, s, t->a, locals); break;
    case JN_ARRAY_PATTERN:
        for (js_node* e = t->a; e; e = e->next) export_targets(c, s, e, locals);
        break;
    case JN_OBJECT_PATTERN:
        for (js_node* e = t->a; e; e = e->next) export_targets(c, s, e->type == JN_PROPERTY ? e->b : e, locals);
        break;
    default: break;
    }
}

// The module record's static part: [requests (specifier, type), imports, local exports,
// indirect exports, star exports, has top-level await]. imports are
// (request, name | null for a namespace, import slot | environment slot),
// local exports (name, environment slot), indirect exports (name,
// request, import name | null for export * as name), star exports requests.
static jsv module_desc(comp* c, cscope* s, js_node* list) {
    js_vm* vm = c->vm;
    jsv d = js_array_new(vm, 0), reqs = js_array_new(vm, 0), imps = js_array_new(vm, 0), locals = js_array_new(vm, 0),
        indirect = js_array_new(vm, 0), stars = js_array_new(vm, 0);
    if (d == JSV_UNDEF || reqs == JSV_UNDEF || imps == JSV_UNDEF || locals == JSV_UNDEF || indirect == JSV_UNDEF ||
        stars == JSV_UNDEF)
        return JSV_UNDEF;
    // requests in source order, imports
    for (js_node* n = list; n; n = n->next) {
        if (n->type == JN_IMPORT) {
            jsv req = request_index(c, reqs, n->b, n->c);
            for (js_node* sp = n->a; sp; sp = sp->next) {
                cbind* b = find_in(s, sp->b->v.atom);
                jsv name = sp->op == JI_NAMESPACE ? JSV_NULL
                         : sp->op == JI_DEFAULT ? js_intern_ascii(vm, "default") : name_value(c, sp->a);
                push3(c, imps, req, name, jsv_from_num(b ? b->slot : 0));
            }
        } else if ((n->type == JN_EXPORT_NAMED && n->c) || n->type == JN_EXPORT_ALL) {
            request_index(c, reqs, n->c, n->d);
        }
    }
    for (js_node* n = list; n; n = n->next) {
        if (n->type == JN_EXPORT_ALL) {
            jsv req = request_index(c, reqs, n->c, n->d);
            if (n->a) push3(c, indirect, name_value(c, n->a), req, JSV_NULL);
            else js_array_push(vm, (js_object*) jsv_ptr(stars), req);
        } else if (n->type == JN_EXPORT_NAMED && n->a) {
            js_node* dcl = n->a;
            if (dcl->type == JN_VAR) {
                for (js_node* x = dcl->a; x; x = x->next) export_targets(c, s, x->a, locals);
            } else if (dcl->a) {
                export_targets(c, s, dcl->a, locals);  // function / class
            }
        } else if (n->type == JN_EXPORT_NAMED) {
            jsv req = n->c ? request_index(c, reqs, n->c, n->d) : JSV_UNDEF;
            for (js_node* sp = n->b; sp; sp = sp->next) {
                jsv ename = name_value(c, sp->b);
                if (n->c) {
                    push3(c, indirect, ename, req, name_value(c, sp->a));
                    continue;
                }
                cbind* b = find_in(s, sp->a->v.atom);
                if (b && (b->kind == BK_IMPORT || b->ns_import)) {
                    // re-exporting an import: an indirect export of what it imports
                    // (import * as x: of the module's namespace, as export * as x from)
                    js_object* im = (js_object*) jsv_ptr(imps);
                    for (uint32_t i = 0; i + 2 < im->elen; i += 3)
                        if ((im->elems[i + 1] == JSV_NULL) == b->ns_import && jsv_num(im->elems[i + 2]) == b->slot) {
                            push3(c, indirect, ename, im->elems[i], im->elems[i + 1]);
                            break;
                        }
                } else if (b) {
                    push3(c, locals, ename, jsv_from_num(b->slot), JSV_HOLE);
                }
            }
        } else if (n->type == JN_EXPORT_DEFAULT) {
            js_node* a = n->a;
            js_atom* local = (a->type == JN_FUNCTION || a->type == JN_CLASS) && (a->flags & JF_DECL) && a->a ? a->a->v.atom
                                                                                                             : c->atom_default;
            cbind* b = find_in(s, local);
            if (b) push3(c, locals, js_intern_ascii(vm, "default"), jsv_from_num(b->slot), JSV_HOLE);
        }
    }
    js_object* o = (js_object*) jsv_ptr(d);
    js_array_push(vm, o, reqs);
    js_array_push(vm, o, imps);
    js_array_push(vm, o, locals);
    js_array_push(vm, o, indirect);
    js_array_push(vm, o, stars);
    js_array_push(vm, o, jsv_bool(c->tla));
    return d;
}

// A module: init code (runs at link time in the module's environment:
// function declarations, TDZ marks) and body code (its evaluation; an
// async function when it has a top-level await).
js_code* js_compile_module(js_vm* vm, const js_program* prog, const uint8_t* src, uint32_t len, jsv source,
                           js_code** body_out, jsv* desc_out, const char** err) {
    comp cc = {0};
    comp* c = &cc;
    c->vm = vm;
    c->src = src;
    c->len = len;
    c->source = source;
    c->mem.min_chunk = 16384;
    c->module = true;
    c->atom_this = fake_atom(c, "this", 0);
    c->atom_ctor = fake_atom(c, "%ctor", 0);
    c->atom_default = fake_atom(c, "*default*", 0);
    c->atom_default_name = fake_atom(c, "default", 0);
    index_utf16(c);
    vm->no_gc++;
    cfunc* init = (cfunc*) arena_alloc(&c->mem, sizeof(cfunc));
    cfunc* body = (cfunc*) arena_alloc(&c->mem, sizeof(cfunc));
    js_code* ic = 0;
    js_code* bc = 0;
    jsv desc = JSV_UNDEF;
    cscope* s = 0;
    js_node* list = prog->root->a;
    if (init && body) {
        init->strict = body->strict = true;
        c->fn = init;
        s = new_scope(c, CS_MODULE, 0);
    }
    if (s) {
        s->fn = init;
        init->scope = body->scope = s;
        c->scope = s;
        uint32_t nimp = 0;
        for (js_node* n = list; n; n = n->next) {
            if (n->type != JN_IMPORT) continue;
            for (js_node* sp = n->a; sp; sp = sp->next) {
                cbind* b = declare(c, s, sp->b->v.atom, sp->op == JI_NAMESPACE ? BK_CONST : BK_IMPORT);
                if (!b) break;
                if (sp->op == JI_NAMESPACE) b->ns_import = true;
                else b->slot = nimp++;
            }
        }
        hoist_vars(c, s, list);
        declare_lexicals(c, s, list, true);
        for (js_node* n = list; n; n = n->next)
            if (n->type == JN_EXPORT_DEFAULT && exported_decl(n) == n) declare(c, s, c->atom_default, BK_LET);
        an_list(c, list, true);
    }
    if (s && !c->failed) {
        alloc_scope(c, s);
        // init
        c->fn = init;
        c->scope = s;
        uint32_t names = scope_names(c, s);
        for (cbind* b = s->binds; b; b = b->next) {
            if (is_lexical(b->kind) && !b->ns_import) {
                op_u32(c, OP_CONST, add_const(c, JSV_UNINIT));
                emit_set(c, b->name, true, false);
            }
        }
        hoist_functions(c, s, list, true);
        op(c, OP_RET_UNDEF);
        ic = finish_code(c, init, 0);
        if (ic) {
            ic->fenv_size = s->env_size;
            ic->fenv_names = (js_scope_names*) jsv_ptr(ic->consts[names]);
        }
        // body
        c->fn = body;
        c->scope = s;
        if (c->tla) op(c, OP_ASYNC_START);
        cg_stmts_using(c, list);
        op(c, OP_RET_UNDEF);
        bc = finish_code(c, body, 0);
        desc = module_desc(c, s, list);
        if (desc == JSV_UNDEF && !c->failed) fail(c, 0, "out of memory");
    }
    js_atom** t = HBUF_PTRS(&c->touched, js_atom*);
    for (uint32_t i = 0; i < HBUF_PTR_LEN(&c->touched); i++) t[i]->label = 0;
    cb_free(&c->touched);
    cb_free(&c->ratoms);
    arena_free(&c->mem);
    vm->no_gc--;
    if (c->failed || !ic || !bc) {
        *err = c->err ? c->err : "out of memory";
        return 0;
    }
    *body_out = bc;
    *desc_out = desc;
    return ic;
}
