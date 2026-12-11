#pragma once
// CSS Syntax Level 3: the tokenizer (4) and the helpers the rule and
// declaration parsers (5) are built on. A style sheet is tokenized once
// into an array; every block, function, (...) and [...] token records
// where its matching closer is, so parsers walk ranges instead of
// building a component-value tree.

#include "../html/html_mem.h"

#pragma GCC visibility push(hidden)

typedef enum {
    CT_IDENT,
    CT_FUNCTION,  // s = the name (without "(")
    CT_AT,        // s = the name (without "@")
    CT_HASH,      // s = the name; flags & CTF_ID for an "id" hash
    CT_STRING,
    CT_BAD_STRING,
    CT_URL,       // url(unquoted): s = the URL
    CT_BAD_URL,
    CT_DELIM,     // cp
    CT_NUMBER,
    CT_PERCENT,
    CT_DIMENSION, // unit in u
    CT_WS,
    CT_CDO,
    CT_CDC,
    CT_COLON,
    CT_SEMI,
    CT_COMMA,
    CT_LBRACKET,
    CT_RBRACKET,
    CT_LPAREN,
    CT_RPAREN,
    CT_LBRACE,
    CT_RBRACE,
    CT_EOF,
} css_tok_type;

#define CTF_ID 1        // a hash that would make a valid identifier
#define CTF_INTEGER 2   // a number token of type "integer"
#define CTF_SIGN 4      // the number was written with a + or - sign

typedef struct {
    uint8_t type;
    uint8_t flags;
    uint32_t cp;       // CT_DELIM
    const char* s;     // UTF-8, escapes resolved, NUL-terminated
    uint32_t len;
    const char* u;     // CT_DIMENSION's unit
    uint32_t ulen;
    double num;
    uint32_t end;      // CT_FUNCTION/LPAREN/LBRACKET/LBRACE: index of the matching closer
                       // (== the last token, EOF, when the input ends first)
} css_token;

typedef struct {
    css_token* t;
    uint32_t n;  // tokens, the last one CT_EOF
} css_tokens;

// The tokenizer's working memory. One kept across calls saves the
// mappings each buffer is in the browser (style attributes: one per element).
typedef struct {
    hbuf cps;
    hbuf str;
    hbuf unit;
    hbuf toks;
    hbuf stack;
} css_lex_scratch;

void css_lex_scratch_free(css_lex_scratch* s);

// Tokenizes UTF-8 text (decoded, preprocessed: CR/FF/CRLF -> LF, NUL ->
// U+FFFD). Tokens and their strings come from mem; scratch may be NULL
// (then the working memory is the call's own). False on out of memory.
bool css_tokenize(arena* mem, const uint8_t* text, uint32_t len, css_tokens* out, css_lex_scratch* scratch);
// (Re)computes every opener's end - for token arrays built by hand.
bool css_match_blocks(css_tokens* ts);

// FNV-1a over bytes (case-sensitive names: custom properties).
uint32_t css_hash_bytes(const char* s, uint32_t len);

// Small helpers used by every parser.
uint32_t css_skip_ws(const css_tokens* ts, uint32_t i, uint32_t end);
// Index after the component value starting at i (a block or function as a whole).
uint32_t css_next(const css_tokens* ts, uint32_t i);
bool css_ieq(const char* s, uint32_t len, const char* lower);  // ASCII case-insensitive
bool css_is_ident(const css_token* t, const char* lower);
bool css_is_delim(const css_token* t, uint32_t cp);

#pragma GCC visibility pop
