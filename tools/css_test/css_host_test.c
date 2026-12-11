// The browser's CSS engine (proc/apps/browser/css/) on the host:
//
//   css_host_test selfcheck              property/keyword tables
//   css_host_test style <page> <vw> <vh> the computed-style dump of a page
//                                        (<link>/@import resolved as files
//                                        next to it), as cascade.h prints it
//   css_host_test stat <page> <vw> <vh>  no dump: element/style/rule counts,
//                                        match work, milliseconds, and the
//                                        most html_pages_alloc blocks live at
//                                        once (the browser maps each one, and
//                                        a process holds at most 256 maps)
//   css_host_test tokens                 stdin: one CSS text per record
//   css_host_test color | anb            (see run_parsing_tests.py)
//
// Records on stdin: a 4-byte little-endian length, then that many bytes.
// Output per record: one line, then "\x1e\n".

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../proc/apps/browser/css/cascade.h"
#include "../../proc/apps/browser/html/tokenizer.h"
#include "../../proc/apps/browser/html/tree.h"

static uint32_t g_live;
static uint32_t g_peak;

void* html_pages_alloc(uint64_t bytes) {
    void* p = calloc(1, bytes ? bytes : 1);
    if (p != NULL && ++g_live > g_peak) {
        g_peak = g_live;
    }
    return p;
}

void html_pages_free(void* p, uint64_t bytes) {
    (void) bytes;
    if (p != NULL) {
        g_live--;
    }
    free(p);
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static bool read_file(const char* path, uint8_t** data, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    size_t cap = 65536;
    size_t n = 0;
    uint8_t* p = malloc(cap);
    size_t r;
    while ((r = fread(p + n, 1, cap - n, f)) > 0) {
        n += r;
        if (n == cap) {
            cap *= 2;
            p = realloc(p, cap);
        }
    }
    fclose(f);
    *data = p;
    *len = n;
    return true;
}

// Sheets next to the page: base is a directory path ending in '/'; only
// relative URLs (no scheme, no "//") load.
static bool fetch_file(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* data, hbuf* new_base) {
    (void) ctx;
    for (uint32_t k = 0; k < url_len; k++) {
        if (url[k] == ':' || url[k] == '?' || url[k] == '#') {
            return false;
        }
    }
    if (url_len >= 2 && url[0] == '/' && url[1] == '/') {
        return false;
    }
    char path[4096];
    int n = snprintf(path, sizeof path, "%s%.*s", base, (int) url_len, url);
    if (n <= 0 || (size_t) n >= sizeof path) {
        return false;
    }
    uint8_t* d;
    size_t len;
    if (!read_file(path, &d, &len)) {
        return false;
    }
    hbuf_push(data, d, (uint32_t) len);
    free(d);
    // The new base: the sheet's directory.
    char* slash = strrchr(path, '/');
    hbuf_push(new_base, path, slash ? (uint32_t) (slash - path + 1) : 0);
    return true;
}

static int style_page(const char* path, float vw, float vh, bool stat) {
    uint8_t* data;
    size_t len;
    if (!read_file(path, &data, &len)) {
        perror(path);
        return 1;
    }
    uint32_t* cps = malloc((len + 1) * 4);
    uint32_t n = html_decode_utf8(data, (uint32_t) len, cps);
    dom_document doc;
    if (!dom_document_init(&doc)) {
        return 1;
    }
    html_parse_options opt = {0};
    double t0 = now_ms();
    if (!html_parse(&doc, cps, n, &opt, NULL)) {
        fprintf(stderr, "html: out of memory\n");
        return 1;
    }
    char base[4096];
    const char* slash = strrchr(path, '/');
    snprintf(base, sizeof base, "%.*s", slash ? (int) (slash - path + 1) : 0, path);
    css_engine e;
    if (!css_engine_init(&e, vw, vh, doc.quirks == DOM_QUIRKS)) {
        return 1;
    }
    e.fetch = fetch_file;
    css_styler st;
    double t1 = now_ms();
    if (!css_add_ua_sheets(&e) || !css_collect_sheets(&e, &doc, base)) {
        fprintf(stderr, "css: out of memory\n");
        return 1;
    }
    double t2 = now_ms();
    if (!css_style_document(&e, &doc, &st)) {
        fprintf(stderr, "css: out of memory\n");
        return 1;
    }
    double t3 = now_ms();
    if (stat) {
        printf("elements %u styles %u rules %u match %llu%s html %.0fms sheets %.0fms style %.0fms peak-blocks %u\n",
               st.elements, st.styles, (unsigned) (e.rules.len / sizeof(css_rule)),
               (unsigned long long) (st.budget_total - st.budget), st.budget == 0 ? " (budget spent)" : "",
               t1 - t0, t2 - t1, t3 - t2, g_peak);
    } else {
        hbuf out = {0};
        if (!css_dump_styles(&doc, vw, vh, &out, NULL, NULL)) {
            fprintf(stderr, "css: out of memory\n");
            return 1;
        }
        fwrite(out.p, 1, out.len, stdout);
        fprintf(stderr, "elements %u styles %u rules %u\n", st.elements, st.styles,
                (unsigned) (e.rules.len / sizeof(css_rule)));
        hbuf_free(&out);
    }
    css_styler_free(&st);
    css_engine_free(&e);
    dom_document_free(&doc);
    free(cps);
    free(data);
    return 0;
}

static void json_str(const char* s, uint32_t n) {
    putchar('"');
    for (uint32_t k = 0; k < n; k++) {
        uint8_t c = (uint8_t) s[k];
        if (c == '"' || c == '\\') {
            printf("\\%c", c);
        } else if (c < 0x20) {
            printf("\\u%04x", c);
        } else {
            putchar(c);
        }
    }
    putchar('"');
}

// One record: the flat tokens as JSON [type, string, unit, number,
// flags, delim code point].
static void dump_tokens(arena* mem, const uint8_t* in, uint32_t len) {
    css_tokens ts;
    if (!css_tokenize(mem, in, len, &ts, NULL)) {
        printf("null");
        return;
    }
    putchar('[');
    for (uint32_t k = 0; k + 1 < ts.n; k++) {
        const css_token* t = &ts.t[k];
        printf("%s[%d,", k ? "," : "", t->type);
        json_str(t->s ? t->s : "", t->s ? t->len : 0);
        putchar(',');
        json_str(t->u ? t->u : "", t->u ? t->ulen : 0);
        printf(",%.17g,%d,%u]", t->num, t->flags, t->cp);
    }
    putchar(']');
}

static void dump_anb(arena* mem, const uint8_t* in, uint32_t len) {
    // As the argument of :nth-child().
    char buf[4096];
    int n = snprintf(buf, sizeof buf, "a:nth-child(%.*s)", (int) len, (const char*) in);
    css_tokens ts;
    css_selector_list* l = NULL;
    if (n > 0 && (size_t) n < sizeof buf && css_tokenize(mem, (const uint8_t*) buf, (uint32_t) n, &ts, NULL)) {
        css_selector_parse_ctx ctx = {0, NULL, NULL};
        l = css_parse_selector_list(mem, &ts, 0, ts.n - 1, &ctx);
    }
    if (l == NULL || l->n != 1 || l->s[0].n != 1) {
        printf("null");
        return;
    }
    const css_compound* c = &l->s[0].c[0];
    for (uint32_t k = 0; k < c->n; k++) {
        if (c->s[k].kind == SS_NTH && c->s[k].sub == NULL) {
            printf("[%d,%d]", c->s[k].a, c->s[k].b);
            return;
        }
    }
    printf("null");
}

static void dump_color(arena* mem, const uint8_t* in, uint32_t len) {
    css_tokens ts;
    css_value v;
    if (!css_tokenize(mem, in, len, &ts, NULL) || !css_parse_color(mem, &ts, 0, ts.n - 1, &v)) {
        printf("null");
        return;
    }
    if (v.kw == K_CURRENTCOLOR) {
        printf("\"currentcolor\"");
        return;
    }
    hbuf o = {0};
    css_fmt_color(&o, v.u.rgb, v.num);
    json_str((const char*) o.p, o.len);
    hbuf_free(&o);
}

static int records(void (*fn)(arena*, const uint8_t*, uint32_t)) {
    uint32_t len;
    while (fread(&len, 4, 1, stdin) == 1) {
        uint8_t* in = malloc(len + 1);
        if (len && fread(in, 1, len, stdin) != len) {
            return 1;
        }
        arena mem = {0};
        fn(&mem, in, len);
        printf("\n\x1e\n");
        fflush(stdout);
        arena_free(&mem);
        free(in);
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "tokens") == 0) {
        return records(dump_tokens);
    }
    if (argc == 2 && strcmp(argv[1], "anb") == 0) {
        return records(dump_anb);
    }
    if (argc == 2 && strcmp(argv[1], "color") == 0) {
        return records(dump_color);
    }
    if (argc == 2 && strcmp(argv[1], "selfcheck") == 0) {
        char bad[1024];
        int problems = css_props_selfcheck(bad, sizeof bad);
        printf("%d properties, %d problems%s%s\n", P_COUNT, problems, problems ? ": " : "", bad);
        return problems != 0;
    }
    if (argc == 2 && strcmp(argv[1], "props") == 0) {
        for (int p = 0; p < P_COUNT; p++) {
            if (g_css_prop_flags[p] & PF_DUMP) {
                printf("%s\n", g_css_prop_names[p]);
            }
        }
        return 0;
    }
    if (argc == 5 && (strcmp(argv[1], "style") == 0 || strcmp(argv[1], "stat") == 0)) {
        return style_page(argv[2], (float) atof(argv[3]), (float) atof(argv[4]), strcmp(argv[1], "stat") == 0);
    }
    fprintf(stderr, "usage: css_host_test selfcheck | props | style|stat <page> <vw> <vh> | tokens | anb | color\n");
    return 2;
}
