// Host harness for the browser's HTML parser (proc/apps/browser/html/):
// the same sources the browser links, driven by tools/html_test/run_tests.py
// over html5lib-tests.
//
// stdin is a sequence of cases. Each is a header line, then a little-endian
// uint32 count and that many uint32 code points (the input, already
// newline-normalized by the runner):
//   T <state> <last start tag or ->      tokenize, print the tokens as JSON
//   D <scripting 0|1> <ns> <context|->   parse, print the html5lib tree dump
// (<ns>: html, svg or math). Each answer ends with a line holding only
// "\x01" so the runner can split them.
//
// "html_host_test file.html" parses one UTF-8 file and prints its dump,
// node count and quirks mode (the browser's QEMU check compares against it);
// "html_host_test -s file.html" prints only the counts (pathological pages).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../proc/apps/browser/html/dom.h"
#include "../../proc/apps/browser/html/tokenizer.h"
#include "../../proc/apps/browser/html/tree.h"

void* html_pages_alloc(uint64_t bytes) {
    return malloc(bytes);
}

void html_pages_free(void* p, uint64_t bytes) {
    (void) bytes;
    free(p);
}

static void json_str(hbuf* o, const char* s, uint32_t n) {
    hbuf_putc(o, '"');
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t) s[i];
        if (c == '"' || c == '\\') {
            hbuf_putc(o, '\\');
            hbuf_putc(o, c);
        } else if (c < 0x20) {
            char tmp[8];
            snprintf(tmp, sizeof tmp, "\\u%04x", c);
            hbuf_push(o, tmp, 6);
        } else {
            hbuf_putc(o, c);
        }
    }
    hbuf_putc(o, '"');
}

static void json_lit(hbuf* o, const char* s) {
    hbuf_push(o, s, (uint32_t) strlen(s));
}

static void tokenize(const uint32_t* in, uint32_t len, int state, const char* last) {
    html_tokenizer t;
    html_tokenizer_init(&t, in, len);
    html_tokenizer_set_state(&t, (html_tokenizer_state) state);
    if (strcmp(last, "-") != 0) {
        html_tokenizer_set_last_start_tag(&t, last, (uint32_t) strlen(last));
    }
    hbuf o = {0};
    hbuf text = {0};
    hbuf_putc(&o, '[');
    bool first = true;
    for (;;) {
        const html_token* k = html_tokenizer_next(&t);
        if (k->type == HTML_TOK_EOF) {
            break;
        }
        if (!first) {
            hbuf_putc(&o, ',');
        }
        first = false;
        switch (k->type) {
        case HTML_TOK_CHARS:
            text.len = 0;
            for (uint32_t i = 0; i < k->char_count; i++) {
                hbuf_put_utf8(&text, k->chars[i]);
            }
            json_lit(&o, "[\"Character\",");
            json_str(&o, (const char*) text.p, text.len);
            json_lit(&o, "]");
            break;
        case HTML_TOK_START:
            json_lit(&o, "[\"StartTag\",");
            json_str(&o, k->name, k->name_len);
            json_lit(&o, ",{");
            for (uint32_t i = 0; i < k->attr_count; i++) {
                if (i) {
                    hbuf_putc(&o, ',');
                }
                json_str(&o, k->attrs[i].name, k->attrs[i].name_len);
                hbuf_putc(&o, ':');
                json_str(&o, k->attrs[i].value, k->attrs[i].value_len);
            }
            json_lit(&o, k->self_closing ? "},true]" : "}]");
            break;
        case HTML_TOK_END:
            json_lit(&o, "[\"EndTag\",");
            json_str(&o, k->name, k->name_len);
            json_lit(&o, "]");
            break;
        case HTML_TOK_COMMENT:
            json_lit(&o, "[\"Comment\",");
            json_str(&o, k->data, k->data_len);
            json_lit(&o, "]");
            break;
        case HTML_TOK_PI:
            json_lit(&o, "[\"ProcessingInstruction\",");
            json_str(&o, k->name, k->name_len);
            hbuf_putc(&o, ',');
            json_str(&o, k->data, k->data_len);
            json_lit(&o, "]");
            break;
        case HTML_TOK_DOCTYPE:
            json_lit(&o, "[\"DOCTYPE\",");
            if (k->has_name) {
                json_str(&o, k->name, k->name_len);
            } else {
                json_lit(&o, "null");
            }
            hbuf_putc(&o, ',');
            if (k->has_public) {
                json_str(&o, k->public_id, k->public_len);
            } else {
                json_lit(&o, "null");
            }
            hbuf_putc(&o, ',');
            if (k->has_system) {
                json_str(&o, k->system_id, k->system_len);
            } else {
                json_lit(&o, "null");
            }
            json_lit(&o, k->force_quirks ? ",false]" : ",true]");
            break;
        default:
            break;
        }
    }
    hbuf_putc(&o, ']');
    fwrite(o.p, 1, o.len, stdout);
    hbuf_free(&o);
    hbuf_free(&text);
    html_tokenizer_free(&t);
}

static void parse_and_dump(const uint32_t* in, uint32_t len, bool scripting, const char* ns, const char* ctx,
                           bool stats, bool dump) {
    dom_document doc;
    if (!dom_document_init(&doc)) {
        printf("OOM\n");
        return;
    }
    html_parse_options opt = {0};
    opt.scripting = scripting;
    if (strcmp(ctx, "-") != 0) {
        opt.fragment = true;
        opt.context_ns = strcmp(ns, "svg") == 0 ? DOM_NS_SVG : strcmp(ns, "math") == 0 ? DOM_NS_MATHML : DOM_NS_HTML;
        opt.context_name = ctx;
        opt.context_name_len = (uint32_t) strlen(ctx);
    }
    dom_node* frag = NULL;
    bool ok = html_parse(&doc, in, len, &opt, &frag);
    hbuf o = {0};
    if (dump) {
        dom_dump(opt.fragment ? frag : doc.root, &o);
        fwrite(o.p, 1, o.len, stdout);
    }
    if (!ok) {
        printf("OOM\n");
    }
    if (stats) {
        printf("nodes %u quirks %u\n", doc.node_count, doc.quirks);
    }
    hbuf_free(&o);
    dom_document_free(&doc);
}

static bool read_all(FILE* f, uint8_t** data, size_t* len) {
    size_t cap = 1 << 16;
    *data = malloc(cap);
    *len = 0;
    size_t n;
    while ((n = fread(*data + *len, 1, cap - *len, f)) > 0) {
        *len += n;
        if (*len == cap) {
            cap *= 2;
            *data = realloc(*data, cap);
        }
    }
    return true;
}

int main(int argc, char** argv) {
    // The tag table must be sorted for html_tag_lookup()'s binary search.
    for (int i = 1; i < TAG_COUNT; i++) {
        const char* name = html_tag_name((uint16_t) i);
        if (html_tag_lookup(name, (uint32_t) strlen(name)) != i) {
            fprintf(stderr, "tag table broken at %s\n", name);
            return 1;
        }
    }
    bool dump = !(argc == 3 && strcmp(argv[1], "-s") == 0);
    if (argc == 2 || !dump) {
        const char* path = argv[argc - 1];
        FILE* f = fopen(path, "rb");
        if (f == NULL) {
            perror(path);
            return 1;
        }
        uint8_t* data;
        size_t len;
        read_all(f, &data, &len);
        fclose(f);
        uint32_t* cps = malloc((len + 1) * 4);
        uint32_t n = html_decode_utf8(data, (uint32_t) len, cps);
        parse_and_dump(cps, n, false, "html", "-", true, dump);
        free(cps);
        free(data);
        return 0;
    }
    char line[512];
    while (fgets(line, sizeof line, stdin) != NULL) {
        uint32_t count;
        if (fread(&count, 4, 1, stdin) != 1) {
            return 1;
        }
        uint32_t* cps = malloc(((size_t) count + 1) * 4);
        if (count && fread(cps, 4, count, stdin) != count) {
            return 1;
        }
        char a[64] = {0}, b[64] = {0}, c[256] = {0};
        char kind = line[0];
        sscanf(line + 2, "%63s %63s %255s", a, b, c);
        if (kind == 'T') {
            tokenize(cps, count, atoi(a), b);
        } else {
            parse_and_dump(cps, count, a[0] == '1', b, c, false, true);
        }
        printf("\n\x01\n");
        fflush(stdout);
        free(cps);
    }
    return 0;
}
