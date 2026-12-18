#pragma once
// Internals shared by the lexer (js_lex.c) and the parser (js_parse.c).

#include "js.h"

#pragma GCC visibility push(hidden)

enum js_tok {
    JT_EOF, JT_NAME, JT_PRIVATE, JT_NUM, JT_BIGINT, JT_STRING, JT_TEMPLATE, JT_REGEXP,
    // punctuators
    JT_LBRACE, JT_RBRACE, JT_LPAREN, JT_RPAREN, JT_LBRACKET, JT_RBRACKET,
    JT_DOT, JT_ELLIPSIS, JT_SEMI, JT_COMMA, JT_QUESTION, JT_QDOT, JT_COLON, JT_ARROW, JT_AT,
    // prefix / postfix
    JT_INC, JT_DEC, JT_NOT, JT_TILDE,
    // binary operators, in groups of precedence (js_parse.c's prec table follows this order)
    JT_COALESCE, JT_OR, JT_AND, JT_BITOR, JT_BITXOR, JT_BITAND,
    JT_EQ, JT_NE, JT_SEQ, JT_SNE,
    JT_LT, JT_GT, JT_LE, JT_GE,  // plus `instanceof` and `in` (names)
    JT_SHL, JT_SAR, JT_SHR,
    JT_PLUS, JT_MINUS,
    JT_STAR, JT_SLASH, JT_PERCENT,
    JT_EXP,
    // assignment operators
    JT_ASSIGN, JT_ADD_ASSIGN, JT_SUB_ASSIGN, JT_MUL_ASSIGN, JT_DIV_ASSIGN, JT_MOD_ASSIGN,
    JT_EXP_ASSIGN, JT_SHL_ASSIGN, JT_SAR_ASSIGN, JT_SHR_ASSIGN, JT_AND_ASSIGN, JT_OR_ASSIGN,
    JT_XOR_ASSIGN, JT_LAND_ASSIGN, JT_LOR_ASSIGN, JT_COALESCE_ASSIGN,
    // `in` and `instanceof` as binary operators in js_node.op
    JT_IN, JT_INSTANCEOF,
    // unary keywords in js_node.op
    JT_TYPEOF, JT_VOID, JT_DELETE,
    JT_COUNT
};

typedef struct {
    uint8_t type;
    bool nl_before;   // a line terminator came before it
    bool escaped;     // a name written with \u escapes
    bool octal;       // a legacy octal literal / escape or \8 \9: an error in strict code
    bool tail;        // template: ended by a backquote
    bool bad_escape;  // template: an invalid escape (cooked is NULL)
    uint32_t pos, end;
    js_atom* atom;    // JT_NAME, JT_PRIVATE
    js_str* str;      // JT_STRING; JT_TEMPLATE cooked; JT_REGEXP body
    js_str* raw;      // JT_TEMPLATE raw; JT_REGEXP flags
} js_token;

typedef struct js_scope js_scope;
typedef struct js_class_ctx js_class_ctx;

typedef struct {
    js_atom* atom;
    uint32_t scope;
    uint32_t flags;
} js_decl;

typedef struct {
    js_atom* atom;
    uint32_t prev_mark;
    uint32_t stmt_start;  // where the labelled statement begins (nested labels share it)
    bool loop;
} js_label;

typedef struct js_parser {
    const uint8_t* src;
    uint32_t len;
    uint32_t pos;         // lexer position
    bool line_start;      // only white space / comments since the last line terminator
    bool module;
    bool wtf8;       // JS_PARSE_WTF8
    bool eval_new_target, eval_super, eval_no_args;  // JS_PARSE_NEW_TARGET, JS_PARSE_SUPER_PROP
    bool strict;
    js_token tok;
    uint32_t prev_end;    // end of the previous token
    arena* mem;
    hbuf sb;              // scratch: names, strings
    // atoms
    js_atom** atoms;
    uint32_t atom_cap, atom_count;
    js_atom* kw_atoms[JK_COUNT];
    // declarations: open addressing over (scope id, atom)
    js_decl* decls;
    uint32_t decl_cap, decl_count;
    uint32_t next_scope_id;
    js_scope* scope;
    js_class_ctx* cls;
    // labels
    js_label* labels;
    uint32_t label_count, label_cap, label_base;
    // arrow parameter / default parameter tracking (positions + 1, 0 none)
    uint32_t yield_pos, await_pos, await_ident_pos;
    // module exports
    hbuf export_names;    // js_atom* (string names interned too)
    hbuf export_locals;   // js_node* identifiers to check at the end
    uint32_t potential_arrow_at;   // position + 1 where an arrow's parameters may start
    bool potential_arrow_for_await;
    uint32_t in_loop, in_switch;   // breakable / continuable statements in this function
    bool fn_nonsimple;             // the function whose body is being read has non-simple parameters
    bool fn_directives;            // ... and its directive prologue is being read
    uint32_t depth;
    // errors
    bool failed;
    uint32_t err_pos;
    char err[160];
} js_parser;

// js_lex.c
void jl_init(js_parser* p);
void jl_next(js_parser* p);                 // reads the next token into p->tok
void jl_regexp(js_parser* p);               // re-reads the current `/` or `/=` token as a regexp
void jl_template_cont(js_parser* p);        // after the `}` of a substitution
js_atom* jl_atom(js_parser* p, const char* s, uint32_t len);
js_str* jl_str_ascii(js_parser* p, const char* s);
void jl_error(js_parser* p, uint32_t pos, const char* msg);
void* jl_alloc(js_parser* p, uint64_t n);

#pragma GCC visibility pop
