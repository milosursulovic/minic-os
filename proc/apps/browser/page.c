// A loaded body into a DOM (page.h).

#include "page.h"
#include "../../gui_toolkit.h"
#include "../../lib/crypto/hash.h"
#include "html/tree.h"

// The HTML code's memory: whole pages straight from the kernel.
void* html_pages_alloc(uint64_t bytes) {
    return (void*) gt_mem_map(bytes == 0 ? 1 : bytes, GT_MEM_READ | GT_MEM_WRITE);
}

void html_pages_free(void* p, uint64_t bytes) {
    gt_mem_unmap((uint64_t) p, bytes == 0 ? 1 : bytes);
}

void page_parse(const uint8_t* body, size_t len, page_dom* out) {
    uint64_t start = gt_get_ticks();
    out->status = PAGE_NONE;
    out->have_doc = false;
    if (len > PAGE_PARSE_MAX) {
        out->status = PAGE_TOO_LARGE;
        return;
    }
    uint64_t cp_bytes = ((uint64_t) len + 1) * 4;
    uint32_t* cps = (uint32_t*) html_pages_alloc(cp_bytes);
    if (cps == NULL || !dom_document_init(&out->doc)) {
        if (cps != NULL) {
            html_pages_free(cps, cp_bytes);
        }
        out->status = PAGE_MEMORY;
        return;
    }
    out->have_doc = true;
    uint32_t n = html_decode_utf8(body, (uint32_t) len, cps);
    html_parse_options opt = {0};
    bool ok = html_parse(&out->doc, cps, n, &opt, NULL);
    html_pages_free(cps, cp_bytes);
    out->status = ok ? PAGE_OK : PAGE_MEMORY;
    out->ticks = gt_get_ticks() - start;
}

void page_free(page_dom* p) {
    if (p->have_doc) {
        dom_document_free(&p->doc);
    }
    p->have_doc = false;
    p->status = PAGE_NONE;
}

static void append(char* out, size_t cap, const char* s) {
    size_t n = 0;
    while (out[n]) {
        n++;
    }
    while (*s && n + 1 < cap) {
        out[n++] = *s++;
    }
    out[n] = 0;
}

static void append_dec(char* out, size_t cap, uint64_t v) {
    char tmp[24];
    int i = 23;
    tmp[i] = 0;
    do {
        tmp[--i] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    append(out, cap, tmp + i);
}

void page_describe(const page_dom* p, char* out, size_t cap) {
    out[0] = 0;
    if (p->status == PAGE_NONE || p->status == PAGE_TOO_LARGE) {
        append(out, cap, p->status == PAGE_NONE ? "none" : "error toolarge");
        return;
    }
    hbuf dump = {0};
    bool dumped = dom_dump(p->doc.root, &dump);
    if (p->status == PAGE_MEMORY || !dumped) {
        append(out, cap, "error memory");
        hbuf_free(&dump);
        return;
    }
    uint8_t digest[32];
    hash_once(HASH_SHA256, dump.p ? dump.p : (const uint8_t*) "", dump.len, digest);
    append_dec(out, cap, p->doc.node_count);
    append(out, cap, " ");
    append_dec(out, cap, p->doc.quirks);
    append(out, cap, " ");
    append_dec(out, cap, dump.len);
    append(out, cap, " ");
    static const char hex[] = "0123456789abcdef";
    char h[65];
    for (int i = 0; i < 32; i++) {
        h[2 * i] = hex[digest[i] >> 4];
        h[2 * i + 1] = hex[digest[i] & 15];
    }
    h[64] = 0;
    append(out, cap, h);
    hbuf_free(&dump);
}
