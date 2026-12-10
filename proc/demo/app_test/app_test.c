// The Image Viewer and the Archive Manager checked end to end: spawned by
// the shell's `apptest`, this program starts both apps and drives them
// over their message ports, the way the File Manager does.
//
//   viewer:  "open" each picture, then "check" - the app's own decoded
//            size and pixel hash must equal a decode of the same file
//            here (proc/lib/png; the hashes also match
//            tools/gfx_test/png_reference.py).
//   archive: "extract" a ZIP (stored + deflated entries), a .tar.gz and a
//            .gz that Python's zipfile/tarfile/gzip made
//            (tools/app_test/make_samples.py), then "compress" a folder
//            and extract that ZIP again - every extracted file must equal
//            its original byte for byte.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../lib/png/png_core.h"

#define APP_VIEWER 10
#define APP_ARCHIVE 12
#define FILE_MAX (1u << 20)

static uint8_t* g_a;
static uint8_t* g_b;
static uint32_t g_failures;

static void report(const char* label, const char* detail, uint64_t value) {
    char line[128];
    uint32_t n = 0;
    for (const char* p = "app: "; *p; p++) {
        line[n++] = *p;
    }
    for (const char* p = label; *p && n + 8 < sizeof(line); p++) {
        line[n++] = *p;
    }
    for (const char* p = detail; p && *p && n + 8 < sizeof(line); p++) {
        line[n++] = *p;
    }
    line[n++] = '=';
    line[n++] = '0';
    line[n++] = 'x';
    line[n] = 0;
    gt_debug_print(line, value);
}

static void join(char* out, uint32_t cap, const char* a, const char* b) {
    uint32_t n = 0;
    for (const char* p = a; *p && n + 1 < cap; p++) {
        out[n++] = *p;
    }
    for (const char* p = b; *p && n + 1 < cap; p++) {
        out[n++] = *p;
    }
    out[n] = 0;
}

static uint32_t str_len(const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

// Sends a text message to app `name`; the reply in reply (NUL-ended).
// Retries until the app's port exists (it was just spawned).
static int send(const char* name, const char* msg, char* reply, uint32_t cap) {
    uint64_t start = gt_get_ticks();
    for (;;) {
        int n = gt_app_send(name, msg, str_len(msg), reply, cap - 1);
        if (n >= 0) {
            reply[n] = 0;
            return n;
        }
        if (gt_get_ticks() - start > 1500) {
            reply[0] = 0;
            return -1;
        }
        gt_sleep_ticks(10);
    }
}

static bool reply_is(const char* reply, const char* want) {
    uint32_t i = 0;
    while (want[i] && reply[i] == want[i]) {
        i++;
    }
    return want[i] == 0 && reply[i] == 0;
}

static uint64_t fnv(const uint8_t* p, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

// "<w> <h> <hash>" -> numbers.
static bool parse_check(const char* s, uint32_t* w, uint32_t* h, uint64_t* hash) {
    uint32_t v[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        while (*s >= '0' && *s <= '9') {
            v[k] = v[k] * 10 + (uint32_t) (*s++ - '0');
        }
        if (*s++ != ' ') {
            return false;
        }
    }
    uint64_t x = 0;
    for (int i = 0; i < 16; i++) {
        char c = s[i];
        int d = c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1);
        if (d < 0) {
            return false;
        }
        x = (x << 4) | (uint64_t) d;
    }
    *w = v[0];
    *h = v[1];
    *hash = x;
    return true;
}

static void check_picture(const char* name) {
    char path[96];
    join(path, sizeof(path), "/ext2/pictures/", name);
    char msg[128];
    join(msg, sizeof(msg), "open ", path);
    char reply[96];
    send("viewer", msg, reply, sizeof(reply));
    bool opened = reply_is(reply, "ok");
    send("viewer", "check", reply, sizeof(reply));
    uint32_t w = 0, h = 0;
    uint64_t hash = 0;
    bool parsed = parse_check(reply, &w, &h, &hash);

    // The same file decoded here.
    int size = gt_vfs_read(path, g_a, FILE_MAX);
    static png_info info;
    bool ours = size > 0 && png_parse(g_a, (uint32_t) size, &info);
    uint64_t expect = 0;
    if (ours) {
        uint64_t pixel_bytes = (uint64_t) info.width * info.height * 4;
        uint8_t* scratch = (uint8_t*) gt_mem_map(png_scratch_size(&info), GT_MEM_READ | GT_MEM_WRITE);
        uint8_t* pixels = (uint8_t*) gt_mem_map(pixel_bytes, GT_MEM_READ | GT_MEM_WRITE);
        ours = scratch && pixels && png_decode_into(g_a, (uint32_t) size, &info, scratch, (uint32_t*) pixels);
        if (ours) {
            expect = fnv(pixels, pixel_bytes);
        }
        gt_mem_unmap((uint64_t) scratch, png_scratch_size(&info));
        gt_mem_unmap((uint64_t) pixels, pixel_bytes);
    }
    bool match = opened && parsed && ours && w == info.width && h == info.height && hash == expect;
    g_failures += !match;
    report(name, " viewer pixel hash", hash);
    report(name, " viewer matches", match);
}

// Two files equal byte for byte?
static bool same_file(const char* a, const char* b) {
    int na = gt_vfs_read((char*) a, g_a, FILE_MAX);
    int nb = gt_vfs_read((char*) b, g_b, FILE_MAX);
    if (na < 0 || na != nb) {
        return false;
    }
    for (int i = 0; i < na; i++) {
        if (g_a[i] != g_b[i]) {
            return false;
        }
    }
    return true;
}

// Every original file against its copy under `folder`.
static void check_tree(const char* what, const char* folder) {
    static const char names[4][16] = {"hello.txt", "prose.txt", "noise.bin", "sub/nested.txt"};
    uint32_t equal = 0;
    for (int i = 0; i < 4; i++) {
        char orig[96], copy[96];
        join(orig, sizeof(orig), "/ext2/test/orig/", names[i]);
        join(copy, sizeof(copy), folder, names[i]);
        equal += same_file(orig, copy);
    }
    g_failures += equal != 4;
    report(what, " files equal to the originals", equal);
}

static void archive(const char* command, const char* what) {
    char reply[16];
    send("archive", command, reply, sizeof(reply));
    bool ok = reply_is(reply, "ok");
    g_failures += !ok;
    report(what, " archive replied ok", ok);
}

__attribute__((section(".text.start"))) void _start(void) {
    g_a = (uint8_t*) gt_mem_map(FILE_MAX, GT_MEM_READ | GT_MEM_WRITE);
    g_b = (uint8_t*) gt_mem_map(FILE_MAX, GT_MEM_READ | GT_MEM_WRITE);
    int viewer = gt_spawn_app(APP_VIEWER);
    int arch = gt_spawn_app(APP_ARCHIVE);
    report("apps started", "", viewer >= 0 && arch >= 0);

    check_picture("wallpaper.png");
    check_picture("icon.png");
    check_picture("cursor.png");
    check_picture("linkedin_banner.png");

    archive("extract /ext2/test/zipped.zip", "zip");
    check_tree("zip", "/ext2/test/zipped/");
    archive("extract /ext2/test/tarred.tar.gz", "tar.gz");
    check_tree("tar.gz", "/ext2/test/tarred/");
    archive("extract /ext2/test/single.gz", "gz");
    bool gz = same_file("/ext2/test/orig/prose.txt", "/ext2/test/single/single");
    g_failures += !gz;
    report("gz", " file equal to the original", gz);
    archive("compress /ext2/test/orig", "compress");
    archive("extract /ext2/test/orig.zip", "own zip");
    check_tree("own zip", "/ext2/test/orig_2/orig/");  // a compressed folder keeps its name as the root

    report("failures", "", g_failures);
    gt_syscall(12, 0, 0, 0);
}
