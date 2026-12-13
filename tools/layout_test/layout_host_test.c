// The browser's layout engine (proc/apps/browser/layout/) on the host:
//
//   layout_host_test geom <page> <vw> <vh>   the geometry dump (layout.h's
//                                            format; compare.py compares it
//                                            with Chrome's)
//   layout_host_test stat <page> <vw> <vh>   boxes, document size, timings
//                                            (paint: the first and the last
//                                            viewport), peak html_pages_alloc
//                                            blocks
//   layout_host_test render <page> <vw> <vh> [out.ppm]
//                                            paints the whole document and
//                                            prints "render W H <sha256>" of
//                                            its RGB bytes, row by row (the
//                                            browser port's render hash)
//
// Sheets (<link>, @import) and images (<img src>) load as files next to
// the page; images decode through proc/lib/image. Fonts come from
// assets/fonts (DejaVu Sans, DejaVu Sans Mono), or LAYOUT_FONTS=<dir>.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../proc/apps/browser/css/cascade.h"
#include "../../proc/apps/browser/html/tokenizer.h"
#include "../../proc/apps/browser/html/tree.h"
#include "../../proc/apps/browser/layout/layout.h"
#include "../../kernel/security/hash/sha256.h"
#include "../../proc/lib/image/image.h"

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

static bool fetch_file(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* data, hbuf* new_base) {
    (void) ctx;
    for (uint32_t k = 0; k < url_len; k++) {
        if (url[k] == ':' || url[k] == '?' || url[k] == '#') {
            return false;
        }
    }
    if (url_len >= 1 && url[0] == '/') {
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
    char* slash = strrchr(path, '/');
    hbuf_push(new_base, path, slash ? (uint32_t) (slash - path + 1) : 0);
    return true;
}

// css_resolve_fn: a relative URL against a directory path is a file path.
static bool resolve_path(void* ctx, const char* base, const char* url, uint32_t url_len, hbuf* out) {
    (void) ctx;
    for (uint32_t k = 0; k < url_len; k++) {
        if (url[k] == ':' || url[k] == '?' || url[k] == '#' || url[k] == 0) {
            return false;
        }
    }
    if (url_len == 0 || url[0] == '/') {
        return false;
    }
    return hbuf_push(out, base, (uint32_t) strlen(base)) && hbuf_push(out, url, url_len);
}

// The images of a page, decoded once per path.
#define MAX_IMAGES 256
static struct {
    char path[4096];
    bool ok;
    layout_image img;
} g_images[MAX_IMAGES];
static uint32_t g_image_count;

// layout_image_fn: an <img>'s src relative to the page, or a background's
// path (resolve_path made it).
static const layout_image* image_for(void* ctx, const dom_node* el, const char* url, uint32_t url_len) {
    const char* base = (const char*) ctx;
    hbuf path = {0};
    if (el != NULL) {
        const dom_attr* a = dom_get_attr(el, "src");
        if (a == NULL || !resolve_path(NULL, base, a->value, a->value_len, &path)) {
            return NULL;
        }
    } else if (!hbuf_push(&path, url, url_len)) {
        return NULL;
    }
    if (path.len == 0 || path.len >= sizeof g_images[0].path) {
        hbuf_free(&path);
        return NULL;
    }
    for (uint32_t i = 0; i < g_image_count; i++) {
        if (strlen(g_images[i].path) == path.len && memcmp(g_images[i].path, path.p, path.len) == 0) {
            hbuf_free(&path);
            return g_images[i].ok ? &g_images[i].img : NULL;
        }
    }
    if (g_image_count == MAX_IMAGES) {
        hbuf_free(&path);
        return NULL;
    }
    typeof(g_images[0])* e = &g_images[g_image_count++];
    memcpy(e->path, path.p, path.len);
    e->path[path.len] = 0;
    hbuf_free(&path);
    uint8_t* bytes;
    size_t nbytes;
    hbuf data = {0};
    if (read_file(e->path, &bytes, &nbytes)) {
        hbuf_push(&data, bytes, (uint32_t) nbytes);
        free(bytes);
        image_info info;
        if (image_parse(data.p, data.len, &info) && image_pixels(&info) <= (1u << 26)) {
            uint8_t* scratch = malloc(image_scratch_size(&info) + 1);
            uint32_t* px = malloc(image_pixels(&info) * 4);
            if (image_decode(data.p, data.len, &info, scratch, px)) {
                e->ok = true;
                e->img = (layout_image){info.width, info.height, px};  // kept to the end
            } else {
                free(px);
            }
            free(scratch);
        }
    }
    hbuf_free(&data);
    return e->ok ? &e->img : NULL;
}

static void load_font(layout_fonts* f, int face, const char* dir, const char* name) {
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    uint8_t* d;
    size_t len;
    if (!read_file(path, &d, &len)) {
        fprintf(stderr, "no font %s\n", path);
        return;
    }
    f->ok[face] = ttf_init(&f->face[face], d, (uint32_t) len);  // d stays: the font points into it
}

static void flush_stdout(void* ctx, const uint8_t* data, uint32_t len) {
    (void) ctx;
    fwrite(data, 1, len, stdout);
}

// Paints the document in strips of 256 rows, hashing RGB bytes.
static bool render(const layout_tree* t, const layout_fonts* fonts, const char* ppm, double* ms) {
    uint32_t w = (uint32_t) ((t->doc_w + 63) / 64), h = (uint32_t) ((t->doc_h + 63) / 64);
    layout_painter* p = layout_painter_new(fonts);
    uint32_t* px = malloc((size_t) w * 256 * 4);
    uint8_t* rgb = malloc((size_t) w * 3);
    FILE* out = ppm ? fopen(ppm, "wb") : NULL;
    if (p == NULL || px == NULL || rgb == NULL || (ppm && out == NULL)) {
        return false;
    }
    if (out) {
        fprintf(out, "P6\n%u %u\n255\n", w, h);
    }
    sha256_ctx s;
    sha256_init(&s);
    double t0 = now_ms();
    for (uint32_t y = 0; y < h; y += 256) {
        uint32_t rows = h - y < 256 ? h - y : 256;
        layout_paint(p, t, px, w, rows, 0, (int32_t) y, 0);
        for (uint32_t r = 0; r < rows; r++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t c = px[(size_t) r * w + x];
                rgb[x * 3] = (uint8_t) (c >> 16);
                rgb[x * 3 + 1] = (uint8_t) (c >> 8);
                rgb[x * 3 + 2] = (uint8_t) c;
            }
            sha256_update(&s, rgb, w * 3);
            if (out) {
                fwrite(rgb, 1, (size_t) w * 3, out);
            }
        }
    }
    *ms = now_ms() - t0;
    uint8_t d[32];
    sha256_final(&s, d);
    printf("render %u %u ", w, h);
    for (int i = 0; i < 32; i++) {
        printf("%02x", d[i]);
    }
    printf("\n");
    if (out) {
        fclose(out);
    }
    free(rgb);
    free(px);
    layout_painter_free(p);
    return true;
}

static int run(const char* path, uint32_t vw, uint32_t vh, int mode, const char* ppm) {
    bool stat = mode == 1;
    uint8_t* data;
    size_t len;
    if (!read_file(path, &data, &len)) {
        perror(path);
        return 1;
    }
    const char* fonts_dir = getenv("LAYOUT_FONTS") ? getenv("LAYOUT_FONTS") : "assets/fonts";
    static layout_fonts fonts;
    static const char* const files[LF_COUNT] = {"DejaVuSans.ttf",          "DejaVuSans-Bold.ttf",
                                                 "DejaVuSans-Oblique.ttf",  "DejaVuSans-BoldOblique.ttf",
                                                 "DejaVuSansMono.ttf",      "DejaVuSansMono-Bold.ttf",
                                                 "DejaVuSansMono-Oblique.ttf", "DejaVuSansMono-BoldOblique.ttf"};
    for (int face = 0; face < LF_COUNT; face++) {
        load_font(&fonts, face, fonts_dir, files[face]);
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
    if (!css_engine_init(&e, (float) vw, (float) vh, doc.quirks == DOM_QUIRKS)) {
        return 1;
    }
    e.fetch = fetch_file;
    e.resolve = resolve_path;
    css_styler st;
    double t1 = now_ms();
    if (!css_add_ua_sheets(&e) || !css_collect_sheets(&e, &doc, base) || !css_style_document(&e, &doc, &st)) {
        fprintf(stderr, "css: out of memory\n");
        return 1;
    }
    double t2 = now_ms();
    layout_tree t;
    if (!layout_document(&t, &doc, &fonts, vw, vh, image_for, base)) {
        fprintf(stderr, "layout: out of memory\n");
        return 1;
    }
    double t3 = now_ms();
    if (mode == 3) {
        // hit: "<x>,<y>" in ppm's place
        int hx = atoi(ppm), hy = atoi(strchr(ppm, ',') + 1);
        dom_node* n = layout_hit(&t, hx, hy);
        while (n && n->type != DOM_ELEMENT) {
            n = n->parent;
        }
        printf("hit %d %d %s\n", hx, hy, n ? n->name : "-");
    } else if (mode == 2) {
        double ms;
        if (!render(&t, &fonts, ppm, &ms)) {
            fprintf(stderr, "render: out of memory\n");
            return 1;
        }
        fprintf(stderr, "paint %.0fms\n", ms);
    } else if (stat) {
        layout_painter* p = layout_painter_new(&fonts);
        uint32_t* px = malloc((size_t) vw * vh * 4);
        if (p == NULL || px == NULL) {
            fprintf(stderr, "paint: out of memory\n");
            return 1;
        }
        int32_t last = (int32_t) ((t.doc_h + 63) / 64) - (int32_t) vh;
        layout_paint(p, &t, px, vw, vh, 0, 0, 0);
        layout_paint(p, &t, px, vw, vh, 0, last > 0 ? last : 0, last > 0 ? last : 0);
        double t4 = now_ms();
        printf("boxes %u document %.2f x %.2f html %.0fms style %.0fms layout %.0fms paint %.0fms peak-blocks %u\n",
               t.boxes, t.doc_w / 64.0, t.doc_h / 64.0, t1 - t0, t2 - t1, t3 - t2, t4 - t3, g_peak);
        free(px);
        layout_painter_free(p);
    } else {
        hbuf out = {0};
        if (!layout_dump(&t, &doc, &out, flush_stdout, NULL)) {
            fprintf(stderr, "dump: out of memory\n");
            return 1;
        }
        hbuf_free(&out);
    }
    layout_free(&t, &doc);
    css_styler_free(&st);
    css_engine_free(&e);
    dom_document_free(&doc);
    free(cps);
    free(data);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 5 && argc <= 6) {
        int mode = strcmp(argv[1], "geom") == 0 ? 0 : strcmp(argv[1], "stat") == 0 ? 1 : strcmp(argv[1], "render") == 0 ? 2
                   : strcmp(argv[1], "hit") == 0 && argc == 6 ? 3 : -1;
        if (mode >= 0 && (argc == 5 || mode >= 2)) {
            return run(argv[2], (uint32_t) atoi(argv[3]), (uint32_t) atoi(argv[4]), mode, argc == 6 ? argv[5] : NULL);
        }
    }
    fprintf(stderr, "usage: layout_host_test geom|stat|render <page> <vw> <vh> [out.ppm]\n");
    return 2;
}
