// Host harness for the browser's DOM bindings and script runner
// (proc/apps/browser/dom/): a page parsed with its scripts run, as the
// browser does it.
//
//   dom_host_test dump <page.html>     the document as Chrome's --dump-dom
//                                       prints it (doctype, newline, outerHTML)
//   dom_host_test jsrun <page.html>    the dump, and the counts on stderr (the
//                                       browser port's jsrun line, check.py)
//   dom_host_test console <page.html>  console.* and uncaught errors
//   dom_host_test stat <page.html>     counts, time and peak-blocks
//
// URLs are file paths (file:// accepted): scripts and modules are files
// relative to the page.

#define _DEFAULT_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "proc/apps/browser/dom/dom_js.h"
#include "proc/apps/browser/dom/serialize.h"
#include "proc/apps/browser/html/tokenizer.h"
#include "proc/apps/browser/html/tree.h"

static long g_live, g_peak;

// The collector scans the C stack: locals must live on it, not on
// AddressSanitizer's fake frames.
const char* __asan_default_options(void);
const char* __asan_default_options(void) {
    return "detect_stack_use_after_return=0";
}

void* html_pages_alloc(uint64_t bytes) {
    void* p = calloc(1, bytes ? bytes : 1);
    if (p && ++g_live > g_peak) g_peak = g_live;
    return p;
}

void html_pages_free(void* p, uint64_t bytes) {
    (void) bytes;
    if (p) {
        g_live--;
        free(p);
    }
}

static unsigned char* read_file(const char* path, long* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) < 0 || !S_ISREG(st.st_mode)) {
        fclose(f);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* b = malloc(*len ? (size_t) *len : 1);
    if (fread(b, 1, (size_t) *len, f) != (size_t) *len) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    return b;
}

static char g_url[4096];  // the page's absolute path: URLs here are file paths

// spec against base (a path): file:// URLs and paths, dot segments removed
static bool host_resolve(void* ctx, const char* base, uint32_t base_len, const char* spec, uint32_t len, hbuf* out) {
    (void) ctx;
    char buf[8192];
    uint32_t n = 0;
    while (n < len && spec[n] != '?' && spec[n] != '#') n++;
    if (n >= 7 && memcmp(spec, "file://", 7) == 0) {
        spec += 7;
        n -= 7;
    } else {
        for (uint32_t i = 0; i < n && spec[i] != '/'; i++)
            if (spec[i] == ':') return false;  // another scheme
    }
    if (n == 0) return false;
    if (!base) {
        base = g_url;
        base_len = (uint32_t) strlen(g_url);
    }
    int l;
    if (spec[0] == '/') {
        l = snprintf(buf, sizeof buf, "%.*s", (int) n, spec);
    } else {
        uint32_t d = base_len;
        while (d && base[d - 1] != '/') d--;
        l = snprintf(buf, sizeof buf, "%.*s%.*s", (int) d, base, (int) n, spec);
    }
    if (l < 0 || l >= (int) sizeof buf) return false;
    // remove dot segments
    char res[8192];
    uint32_t r = 0;
    for (const char* p = buf; *p;) {
        const char* e = strchr(p + 1, '/');
        uint32_t seg = e ? (uint32_t) (e - p) : (uint32_t) strlen(p);  // "/name"
        if (seg == 2 && p[1] == '.') {
        } else if (seg == 3 && p[1] == '.' && p[2] == '.') {
            while (r && res[r - 1] != '/') r--;
            if (r) r--;
        } else {
            memcpy(res + r, p, seg);
            r += seg;
        }
        p += seg;
    }
    return hbuf_push(out, res, r);
}

static bool host_fetch(void* ctx, const char* url, uint32_t len, const uint8_t** out, uint32_t* out_len) {
    (void) ctx;
    char path[8192];
    if (snprintf(path, sizeof path, "%.*s", (int) len, url) >= (int) sizeof path) return false;
    long l;
    unsigned char* b = read_file(path, &l);
    if (!b) return false;
    *out = b;
    *out_len = (uint32_t) l;
    return true;
}

static void host_release(void* ctx, const uint8_t* p, uint32_t len) {
    (void) ctx;
    (void) len;
    free((void*) p);
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s dump|jsrun|console|stat <page.html>\n", argv[0]);
        return 2;
    }
    const char* mode = argv[1];
    long len;
    unsigned char* body = read_file(argv[2], &len);
    if (!body) {
        fprintf(stderr, "can't read %s\n", argv[2]);
        return 2;
    }
    if (!realpath(argv[2], g_url)) return 2;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint32_t* cps = malloc(((size_t) len + 1) * 4);
    uint32_t n = html_decode_utf8(body, (uint32_t) len, cps);
    dom_document doc;
    if (!dom_document_init(&doc)) return 2;
    hbuf console = {0};
    dom_script_host host = {0};
    host.resolve = host_resolve;
    host.fetch = host_fetch;
    host.url = g_url;
    host.url_len = (uint32_t) strlen(g_url);
    host.release = host_release;
    host.now = 1700000000000.0;
    if (getenv("DOM_STEPS")) host.step_limit = strtoull(getenv("DOM_STEPS"), NULL, 10);
    dom_page_js* pj = dom_js_new(&doc, &host, &console);
    if (!pj) {
        fprintf(stderr, "js init failed\n");
        return 2;
    }
    html_parse_options opt = {0};
    opt.scripting = true;
    opt.on_script = dom_js_on_script;
    opt.script_ctx = pj;
    bool ok = html_parse(&doc, cps, n, &opt, NULL);
    dom_js_finish(pj);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    dom_js_stats st = *dom_js_get_stats(pj);
    dom_js_free(pj);
    int rc = 0;
    if (strcmp(mode, "dump") == 0 || strcmp(mode, "jsrun") == 0) {
        if (mode[0] == 'j')
            fprintf(stderr, "run %u external %u failed %u errors %u modules %u stopped %d\n", st.run, st.external,
                    st.failed, st.errors, st.modules, st.stopped);
        hbuf out = {0};
        if (!dom_serialize_document(doc.root, true, &out)) rc = 1;
        fwrite(out.p, 1, out.len, stdout);
        hbuf_free(&out);
    } else if (strcmp(mode, "console") == 0) {
        if (console.len) fwrite(console.p, 1, console.len, stdout);
    } else if (strcmp(mode, "stat") == 0) {
        double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        printf("parse %s nodes %u run %u external %u failed %u errors %u modules %u stopped %d ms %.1f peak-blocks %ld\n",
               ok ? "ok" : "oom", doc.node_count, st.run, st.external, st.failed, st.errors, st.modules,
               st.stopped, ms, g_peak);
    } else {
        fprintf(stderr, "unknown mode %s\n", mode);
        rc = 2;
    }
    hbuf_free(&console);
    dom_document_free(&doc);
    free(cps);
    free(body);
    return rc;
}
