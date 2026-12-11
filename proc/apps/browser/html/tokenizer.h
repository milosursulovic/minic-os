#pragma once
// The HTML tokenizer (HTML Standard 13.2.5), every state of it, including
// processing instructions and character references against the full
// WHATWG entity table.
//
// Input is the whole document as code points, newlines already normalized
// (html_decode_utf8() does both for a UTF-8 body). The tree builder pulls
// one token at a time with html_tokenizer_next() and switches the state
// (RCDATA, RAWTEXT, script data, PLAINTEXT) when it sees the start tags
// that need it. Runs of characters come out as one token.

#include "html_mem.h"

#pragma GCC visibility push(hidden)

typedef enum {
    HTML_TOK_DOCTYPE,
    HTML_TOK_START,
    HTML_TOK_END,
    HTML_TOK_COMMENT,
    HTML_TOK_PI,
    HTML_TOK_CHARS,
    HTML_TOK_EOF,
} html_token_type;

typedef enum {
    HTML_STATE_DATA,
    HTML_STATE_RCDATA,
    HTML_STATE_RAWTEXT,
    HTML_STATE_SCRIPT_DATA,
    HTML_STATE_PLAINTEXT,
    HTML_STATE_CDATA,  // only for tests (initialStates "CDATA section state")
} html_tokenizer_state;

typedef struct {
    const char* name;  // UTF-8, lowercased
    uint32_t name_len;
    const char* value;
    uint32_t value_len;
} html_attr;

typedef struct {
    html_token_type type;
    // START/END: tag name. DOCTYPE: name. PI: target.
    const char* name;
    uint32_t name_len;
    bool self_closing;
    const html_attr* attrs;
    uint32_t attr_count;
    // COMMENT, PI: data.
    const char* data;
    uint32_t data_len;
    // DOCTYPE
    bool has_name;
    bool has_public;
    bool has_system;
    bool force_quirks;
    const char* public_id;
    uint32_t public_len;
    const char* system_id;
    uint32_t system_len;
    // CHARS
    const uint32_t* chars;
    uint32_t char_count;
} html_token;

typedef struct {
    const uint32_t* in;
    uint32_t len;
    uint32_t pos;
    int state;
    int return_state;
    bool reconsume;
    bool eof_emitted;
    // Set by the tree builder: the adjusted current node is not an HTML
    // element (a CDATA section is real only then).
    bool foreign_content;
    bool out_of_memory;
    // The token being built and what's waiting to come out.
    html_token tok;
    html_token char_tok;
    html_token eof_tok;
    int pending;          // a finished non-character token behind buffered characters (-1 none)
    hbuf chars;            // code points of the current character run
    hbuf out_chars;        // the run being returned
    hbuf name;             // tag name / doctype name / PI target
    hbuf data;             // comment / PI data
    hbuf public_id;
    hbuf system_id;
    hbuf attrs;            // html_attr records being built (offsets)
    hbuf attr_bytes;       // their names and values
    hbuf attr_out;         // html_attr with pointers, for the emitted token
    hbuf attr_hash;        // uint32 slots: attribute index + 1 by name, for tags with many
    uint32_t attr_hash_slots;  // 0 = not built for this tag
    hbuf temp;             // the temporary buffer (code points)
    hbuf last_start_tag;   // for "appropriate end tag"
    uint32_t char_ref_code;
    bool char_ref_overflow;
    bool cur_attr_dropped;
} html_tokenizer;

void html_tokenizer_init(html_tokenizer* t, const uint32_t* in, uint32_t len);
void html_tokenizer_free(html_tokenizer* t);
void html_tokenizer_set_state(html_tokenizer* t, html_tokenizer_state s);
// For tests: the tag name of "the last start tag emitted".
void html_tokenizer_set_last_start_tag(html_tokenizer* t, const char* name, uint32_t len);
// The next token; valid until the next call. After HTML_TOK_EOF it keeps
// returning EOF. Out of memory ends the input (t->out_of_memory is set).
const html_token* html_tokenizer_next(html_tokenizer* t);

// Decodes UTF-8 into code points with CR LF and CR turned into LF
// (13.2.3.5); invalid sequences become U+FFFD (one per maximal invalid
// subpart, as the Encoding Standard's decoder does). out needs room for
// len code points. Returns the count. A leading BOM is skipped.
uint32_t html_decode_utf8(const uint8_t* in, uint32_t len, uint32_t* out);

// Longest-prefix lookup in the named character reference table: how many
// code points of in[0..len) form the longest entity name (0 = none), and
// its one or two code points (cp[1] = 0 if one).
uint32_t html_entity_match(const uint32_t* in, uint32_t len, uint32_t cp[2]);

#pragma GCC visibility pop
