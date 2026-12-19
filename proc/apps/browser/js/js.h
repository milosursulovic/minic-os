#pragma once
// The browser's JavaScript front end: an ECMAScript lexer and parser that
// turns a script or module into an AST and reports every early error
// (ECMA-262's "Static Semantics: Early Errors", Annex B in scripts) as a
// SyntaxError, plus the regular expression pattern checker
// (js_regexp_check) the parser runs on every literal.
//
// Memory comes from html_pages_alloc/free through an arena owned by the
// js_program; nothing here is thread safe. Portable C, no libc.

#include <stdbool.h>
#include <stdint.h>

#include "../html/html_mem.h"

#pragma GCC visibility push(hidden)

// An interned name (identifier, property name, label) as UTF-8. Identifiers
// never hold lone surrogates; property names that do are kept as strings.
typedef struct js_atom {
    struct js_atom* next;  // hash chain
    uint32_t hash;
    uint32_t len;
    uint16_t kw;           // JK_* when the name is a keyword or contextual word
    uint16_t pad;
    uint32_t label;        // parser: index + 1 of the innermost active label with this name
    char s[];              // len bytes + NUL
} js_atom;

// A string value: UTF-16 code units (lone surrogates kept).
typedef struct {
    uint32_t len;
    uint16_t u[];
} js_str;

enum js_kw {
    JK_NONE,
    // reserved words
    JK_AWAIT, JK_BREAK, JK_CASE, JK_CATCH, JK_CLASS, JK_CONST, JK_CONTINUE, JK_DEBUGGER,
    JK_DEFAULT, JK_DELETE, JK_DO, JK_ELSE, JK_ENUM, JK_EXPORT, JK_EXTENDS, JK_FALSE,
    JK_FINALLY, JK_FOR, JK_FUNCTION, JK_IF, JK_IMPORT, JK_IN, JK_INSTANCEOF, JK_NEW,
    JK_NULL, JK_RETURN, JK_SUPER, JK_SWITCH, JK_THIS, JK_THROW, JK_TRUE, JK_TRY,
    JK_TYPEOF, JK_VAR, JK_VOID, JK_WHILE, JK_WITH, JK_YIELD,
    // reserved in strict mode code
    JK_LET, JK_STATIC, JK_IMPLEMENTS, JK_INTERFACE, JK_PACKAGE, JK_PRIVATE,
    JK_PROTECTED, JK_PUBLIC,
    // contextual
    JK_ASYNC, JK_OF, JK_GET, JK_SET, JK_TARGET, JK_META, JK_FROM, JK_AS,
    JK_ARGUMENTS, JK_EVAL, JK_CONSTRUCTOR, JK_PROTOTYPE, JK_USING, JK_PROTO,
    JK_COUNT
};

// Node types. Field use per type (lists are chained through `next`):
enum js_node_type {
    JN_PROGRAM,      // a: statements
    // statements
    JN_EMPTY,
    JN_BLOCK,        // a: statements
    JN_EXPR_STMT,    // a: expression (flags JF_DIRECTIVE for prologue strings)
    JN_VAR,          // op: JV_*; a: declarators
    JN_DECLARATOR,   // a: target, b: init
    JN_IF,           // a: test, b: then, c: else
    JN_FOR,          // a: init, b: test, c: update, d: body
    JN_FOR_IN,       // a: left, b: right, d: body
    JN_FOR_OF,       // a: left, b: right, d: body; JF_AWAIT for for await
    JN_WHILE,        // a: test, d: body
    JN_DO_WHILE,     // a: test, d: body
    JN_CONTINUE,     // v.atom: label or NULL
    JN_BREAK,        // v.atom: label or NULL
    JN_RETURN,       // a: argument
    JN_WITH,         // a: object, d: body
    JN_SWITCH,       // a: discriminant, b: cases
    JN_CASE,         // a: test (NULL for default), b: statements
    JN_LABELED,      // v.atom: label, d: body
    JN_THROW,        // a: argument
    JN_TRY,          // a: block, b: catch param, c: handler block, d: finalizer
    JN_DEBUGGER,
    JN_FUNCTION,     // a: id, b: params, c: body (block, or an expression - JF_EXPR_BODY)
                     // flags JF_ASYNC/JF_GENERATOR/JF_ARROW/JF_STRICT/JF_DECL/JF_METHOD
    JN_CLASS,        // a: id, b: superclass, c: elements; JF_DECL
    JN_CLASS_ELEM,   // op: JC_*; a: key, b: value (function, initializer or block); JF_STATIC, JF_COMPUTED
    JN_IMPORT,       // a: specifiers, b: source string, c: attributes
    JN_IMPORT_SPEC,  // op: JI_*; a: imported name (ident or string), b: local ident
    JN_EXPORT_NAMED, // a: declaration, b: specifiers, c: source, d: attributes
    JN_EXPORT_DEFAULT, // a: declaration or expression
    JN_EXPORT_ALL,   // a: exported name or NULL, c: source, d: attributes
    JN_EXPORT_SPEC,  // a: local (ident or string), b: exported (ident or string)
    JN_ATTRIBUTE,    // a: key, b: value string
    // expressions
    JN_IDENT,        // v.atom
    JN_PRIVATE_NAME, // v.atom (without #)
    JN_NUMBER,       // v.raw: source range
    JN_BIGINT,       // v.raw
    JN_STRING,       // v.str
    JN_TEMPLATE,     // a: quasis (JN_TEMPLATE_ELEM), b: expressions
    JN_TEMPLATE_ELEM,// v.tpl
    JN_TAGGED,       // a: tag, b: template
    JN_REGEXP,       // v.re
    JN_NULL, JN_TRUE, JN_FALSE, JN_THIS, JN_SUPER,
    JN_ARRAY,        // a: elements (JN_HOLE for holes)
    JN_HOLE,
    JN_OBJECT,       // a: properties
    JN_PROPERTY,     // op: JP_*; a: key, b: value; JF_COMPUTED, JF_SHORTHAND, JF_METHOD
    JN_SPREAD,       // a: argument
    JN_UNARY,        // op: token; a: argument
    JN_UPDATE,       // op: token; a: argument; JF_PREFIX
    JN_BINARY,       // op: token; a, b
    JN_LOGICAL,      // op: token; a, b
    JN_ASSIGN,       // op: token; a: target, b: value
    JN_CONDITIONAL,  // a: test, b: consequent, c: alternate
    JN_CALL,         // a: callee, b: arguments; JF_OPTIONAL
    JN_NEW,          // a: callee, b: arguments
    JN_MEMBER,       // a: object, b: property (ident, private name or expression); JF_COMPUTED, JF_OPTIONAL
    JN_CHAIN,        // a: an optional chain
    JN_SEQUENCE,     // a: expressions
    JN_YIELD,        // a: argument; JF_DELEGATE
    JN_AWAIT,        // a: argument
    JN_META,         // op: JK_TARGET (new.target) or JK_META (import.meta)
    JN_IMPORT_CALL,  // a: specifier, b: options
    JN_CLASS_EXPR_UNUSED,
    // patterns
    JN_ARRAY_PATTERN,  // a: elements (JN_HOLE)
    JN_OBJECT_PATTERN, // a: properties (JN_PROPERTY, value a pattern) and a rest
    JN_ASSIGN_PATTERN, // a: target, b: default
    JN_REST,           // a: target
    JN_COUNT
};

enum { JV_VAR, JV_LET, JV_CONST, JV_USING, JV_AWAIT_USING };
enum { JP_INIT, JP_GET, JP_SET };
enum { JC_METHOD, JC_GET, JC_SET, JC_FIELD, JC_ACCESSOR, JC_STATIC_BLOCK, JC_CONSTRUCTOR };
enum { JI_NAMED, JI_DEFAULT, JI_NAMESPACE };

#define JF_PAREN      0x0001  // written in parentheses
#define JF_COMPUTED   0x0002
#define JF_SHORTHAND  0x0004
#define JF_METHOD     0x0008
#define JF_OPTIONAL   0x0010
#define JF_PREFIX     0x0020
#define JF_DELEGATE   0x0040
#define JF_ASYNC      0x0080
#define JF_GENERATOR  0x0100
#define JF_ARROW      0x0200
#define JF_STRICT     0x0400
#define JF_EXPR_BODY  0x0800
#define JF_DECL       0x1000
#define JF_STATIC     0x2000
#define JF_AWAIT      0x4000
#define JF_DIRECTIVE  0x8000

typedef struct {
    js_str* cooked;  // NULL: an invalid escape (only allowed in tagged templates)
    js_str* raw;
} js_tpl;

typedef struct {
    js_str* body;
    js_str* flags;
} js_re;

typedef struct js_node js_node;
struct js_node {
    uint8_t type;
    uint8_t op;
    uint16_t flags;
    uint32_t pos, end;  // byte offsets in the source
    js_node* a;
    js_node* b;
    js_node* c;
    js_node* d;
    js_node* next;
    union {
        js_atom* atom;
        js_str* str;
        js_tpl tpl;
        js_re re;
        struct { uint32_t s, e; } raw;
    } v;
};

#define JS_PARSE_MODULE 1  // goal symbol Module (strict, import/export, top-level await)
#define JS_PARSE_STRICT 2  // a script that starts strict
#define JS_PARSE_WTF8 4    // the source may hold lone surrogates as 3-byte sequences (eval of a JS string)
#define JS_PARSE_NEW_TARGET 8  // eval code where new.target is allowed (inside a function)
#define JS_PARSE_SUPER_PROP 16 // eval code where super.x is allowed (inside a method)
#define JS_PARSE_NO_ARGUMENTS 32 // eval code in a class field initializer: `arguments` is a SyntaxError

typedef struct {
    js_node* root;
    arena mem;
    bool ok;
    uint32_t err_pos;      // byte offset of the error
    uint32_t err_line;     // 1-based
    uint32_t err_col;      // 1-based, in code points
    char err[160];
} js_program;

// Parses src (UTF-8; invalid sequences read as U+FFFD). Returns prog->ok;
// on false prog->err says why (a SyntaxError, or "out of memory" /
// "too deeply nested"). js_program_free() releases the AST either way.
bool js_parse(const uint8_t* src, uint32_t len, int flags, js_program* prog);
// Direct eval code: privs holds the private names (without '#', each NUL-terminated) of the
// classes around the eval, which its code may use.
bool js_parse_eval(const uint8_t* src, uint32_t len, int flags, const char* privs, uint32_t privs_len, js_program* prog);
void js_program_free(js_program* prog);

// Appends prog's statements as S-expressions (js_dump.c) to out, src being
// what was parsed (numbers are printed as written). False when out of
// memory. The host test's selfcheck and the browser port's `js` use it.
bool js_dump(const js_program* prog, const uint8_t* src, hbuf* out);

// Checks a regular expression (pattern and flags as UTF-16, as the RegExp
// constructor sees them). Returns NULL when valid, else the reason.
const char* js_regexp_check(const uint16_t* pat, uint32_t len, const uint16_t* flags, uint32_t flen);

// Unicode tables (js_unicode.c).
bool js_id_start(uint32_t c);
bool js_id_continue(uint32_t c);
bool js_is_space(uint32_t c);       // WhiteSpace (not line terminators)
// \p{} names: 0 unknown, 1 binary property, 2 General_Category value,
// 3 Script value, 4 property of strings. name is "gc=<v>"/"sc=<v>" for values.
int js_uprop_kind(const char* name, uint32_t len);
int js_uprop_index(const char* name, uint32_t len);  // -1 when unknown

// A \p{} name's code point set as inclusive ranges in ascending order (scx:
// a Script value's Script_Extensions set; a property of strings: its single
// code points).
typedef struct {
    const uint8_t* p;
    uint32_t left, next;
} js_uset_iter;
void js_uprop_open(int index, bool scx, js_uset_iter* it);
bool js_uset_next(js_uset_iter* it, uint32_t* lo, uint32_t* hi);

// A property of strings' strings of two or more code points, sorted; each
// js_ustr_next() leaves the next one in it->s[0 .. it->len) (none for other names).
typedef struct {
    const uint8_t* p;
    uint32_t left, len;
    uint32_t s[16];
} js_ustr_iter;
void js_ustr_open(int index, js_ustr_iter* it);
bool js_ustr_next(js_ustr_iter* it);

// Normalization (String.prototype.normalize): the length of s's full
// decomposition in code points, then the normalization into buf (that many
// code points, tmp as many); returns the count.
uint64_t js_norm_decomposed_len(const uint16_t* s, uint32_t n, bool compat);
uint32_t js_normalize(const uint16_t* s, uint32_t n, bool compat, bool compose, uint32_t* buf, uint32_t* tmp);

// Case data: simple mappings, simple case folding (C + S) and the RegExp
// Canonicalize of patterns without u / v (code units).
enum { JS_UC_UPPER, JS_UC_LOWER, JS_UC_FOLD, JS_UC_RE_CANON };
uint32_t js_uc_map(int table, uint32_t c);
// Run i of a table: start + k * stride (k < count) maps to itself + delta.
// False past the last run.
bool js_uc_run(int table, uint32_t i, uint32_t* start, uint32_t* count, uint32_t* stride, int32_t* delta);
// SpecialCasing's unconditional full mapping of c when it differs from the
// simple one: its length (up to 3 code points in out), else 0.
uint32_t js_uc_special(bool upper, uint32_t c, uint32_t out[3]);

#pragma GCC visibility pop
