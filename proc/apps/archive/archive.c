// Archive Manager (Faza II point 30): opens ZIP (stored and deflate), TAR,
// TAR.GZ / TGZ and GZ files, lists what's inside, extracts all of it or
// one entry, and makes ZIP archives of a file or a whole folder. Built on
// the application framework (gui_toolkit/app.h).
//
// Everything is hand-written: reading uses the kernel's own DEFLATE
// decoder (kernel/inflate/inflate.c, compiled into this app's image, the
// same way the Image Viewer does), writing this app's compressor
// (deflate.h - LZ77 plus the fixed Huffman codes; an entry that doesn't
// shrink is stored instead). Every extracted file's CRC-32 is checked
// against the archive's.
//
// Extraction goes to a new folder next to the archive, named after it
// ("photos.zip" -> "photos/", "photos_2/" if that's taken), recreating
// the archive's folders. Names a disk can't hold (FAT32's 8.3, the VFS's
// 19-character listing limit) fail one by one and are counted.
//
// Other apps talk to it on "app.archive": "open <path>", "extract
// <path>", "compress <path>" (a file or a folder -> "<name>.zip" beside
// it); the reply is "ok" or "err". File Manager uses all three.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../../kernel/inflate/inflate.c"
#include "deflate.h"

#define WINDOW_W 680
#define WINDOW_H 460
#define PATH_MAX_LEN 128
#define NAME_MAX 20  // kernel/fs/vfs/vfs.h's VFS_LIST_NAME_MAX
#define MAX_ENTRIES 512
#define ENTRY_NAME_MAX 128
#define MAX_FILE_BYTES (32u * 1024 * 1024)
#define MAX_DATA_BYTES (64u * 1024 * 1024)  // one gt_mem_map region
#define MINIFS_SLOTS 16
#define MAX_TREE_DEPTH 8
#define HEADER_H 24
#define ROW_H 26
#define SIZE_COL_W 100
#define PACKED_COL_W 100

#define ROW_COLOR 0xFFFFFFu
#define ROW_ALT_COLOR 0xF3F6FAu
#define SELECTED_COLOR 0x3875D7u
#define HEADER_COLOR 0xDCE3ECu
#define TEXT_COLOR 0x202020u
#define DIM_COLOR 0x6B7785u

#define KIND_NONE 0
#define KIND_ZIP 1
#define KIND_TAR 2   // entries point into g_data (a plain tar, or a gunzipped one)
#define KIND_GZIP 3  // one file: all of g_data

// The window/menu icon - for now the Papirus file icon.
#define GT_ICON_ARCHIVE GT_ICON_FILE

typedef struct {
    char name[ENTRY_NAME_MAX];  // path inside the archive, '/'-separated
    uint32_t size;              // uncompressed
    uint32_t packed;
    uint32_t offset;   // ZIP: local header offset; TAR: data offset in g_data
    uint32_t crc;      // ZIP and GZIP; TAR has none
    uint16_t method;   // ZIP: 0 stored, 8 deflate
    bool is_dir;
    bool encrypted;
} entry;

static gt_app g_app;
static gt_app_window* g_window;
static gt_widget* g_canvas;
static gt_widget* g_status;

static char g_path[PATH_MAX_LEN];
static int g_kind;
static uint8_t* g_file;  // the archive file as read
static uint32_t g_file_size;
static uint64_t g_file_bytes;
static uint8_t* g_data;  // gunzipped contents (TAR.GZ, GZ)
static uint32_t g_data_size;
static uint64_t g_data_bytes;
static entry g_entries[MAX_ENTRIES];
static int g_count;
static int g_selected = -1;
static int g_scroll;

// ---- strings ----

static uint32_t length_of(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static void append_text(char* out, uint32_t max, const char* text) {
    uint32_t len = length_of(out);
    while (*text != '\0' && len + 1 < max) {
        out[len++] = *text++;
    }
    out[len] = '\0';
}

static void append_uint(char* out, uint32_t max, uint64_t value) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    uint32_t len = length_of(out);
    while (n > 0 && len + 1 < max) {
        out[len++] = digits[--n];
    }
    out[len] = '\0';
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char) (c - 'A' + 'a') : c;
}

static bool ends_with(const char* s, const char* suffix) {
    uint32_t n = length_of(s);
    uint32_t m = length_of(suffix);
    if (n < m) {
        return false;
    }
    for (uint32_t i = 0; i < m; i++) {
        if (lower(s[n - m + i]) != suffix[i]) {
            return false;
        }
    }
    return true;
}

static bool names_equal(const char* a, const char* b) {
    while (*a != '\0' && lower(*a) == lower(*b)) {
        a++;
        b++;
    }
    return lower(*a) == lower(*b);
}

static int last_slash(const char* path) {
    int cut = -1;
    for (int i = 0; path[i] != '\0'; i++) {
        if (path[i] == '/') {
            cut = i;
        }
    }
    return cut;
}

static const char* name_of(const char* path) {
    return path + last_slash(path) + 1;
}

static void parent_of(const char* path, char* out) {
    copy_text(out, path, PATH_MAX_LEN);
    int cut = last_slash(out);
    out[cut > 0 ? cut : 0] = '\0';
}

static void join_path(char* out, const char* base, const char* name) {
    copy_text(out, base, PATH_MAX_LEN);
    append_text(out, PATH_MAX_LEN, "/");
    append_text(out, PATH_MAX_LEN, name);
}

// "512 B", "4.5 KB", "1.2 MB".
static void format_size(uint64_t bytes, char* out, uint32_t max) {
    out[0] = '\0';
    if (bytes < 1024) {
        append_uint(out, max, bytes);
        append_text(out, max, " B");
        return;
    }
    uint64_t unit = bytes < 1024 * 1024 ? 1024 : 1024 * 1024;
    uint64_t tenths = (bytes * 10 + unit / 2) / unit;
    append_uint(out, max, tenths / 10);
    append_text(out, max, ".");
    append_uint(out, max, tenths % 10);
    append_text(out, max, unit == 1024 ? " KB" : " MB");
}

static void set_status(const char* a, const char* b) {
    char s[160];
    copy_text(s, a, sizeof(s));
    append_text(s, sizeof(s), b);
    gt_widget_set_text(g_status, s);
}

// ---- bytes ----

static uint32_t rd16(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8);
}

static uint32_t rd32(const uint8_t* p) {
    return rd16(p) | (rd16(p + 2) << 16);
}

static void wr16(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
}

static void wr32(uint8_t* p, uint32_t v) {
    wr16(p, v);
    wr16(p + 2, v >> 16);
}

// CRC-32 (the standard reflected polynomial 0xEDB88320) - ZIP and gzip.
static uint32_t g_crc_table[256];

static uint32_t crc32_of(const uint8_t* data, uint32_t len) {
    if (g_crc_table[1] == 0) {
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) {
                c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            g_crc_table[n] = c;
        }
    }
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        c = g_crc_table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

static void* map_bytes(uint64_t bytes) {
    return (void*) gt_mem_map(bytes == 0 ? 1 : bytes, GT_MEM_READ | GT_MEM_WRITE);
}

static void unmap_bytes(void* base, uint64_t bytes) {
    if (base != NULL) {
        gt_mem_unmap((uint64_t) base, bytes == 0 ? 1 : bytes);
    }
}

// ---- files ----

static bool stat_size(const char* path, uint32_t* size, bool* is_dir) {
    char p[PATH_MAX_LEN];
    copy_text(p, path, sizeof(p));
    uint8_t uid;
    uint8_t mode;
    if (gt_vfs_stat(p, size, is_dir, &uid, &mode)) {
        return true;
    }
    // Not every mount implements stat: the folder's listing then.
    char dir[PATH_MAX_LEN];
    parent_of(path, dir);
    for (int slot = 0;; slot++) {
        char name[NAME_MAX];
        if (!gt_fs_list(dir, slot, name, size, is_dir)) {
            if (slot >= MINIFS_SLOTS - 1) {
                return false;
            }
            continue;
        }
        if (names_equal(name, name_of(path))) {
            return true;
        }
    }
}

static bool exists(const char* path) {
    uint32_t size;
    bool is_dir;
    return stat_size(path, &size, &is_dir);
}

// Reads a whole file into a new region (size + 1 bytes, so a short read
// shows up). NULL if it can't.
static uint8_t* read_whole(const char* path, uint32_t* size_out, uint64_t* bytes_out) {
    uint32_t size = 0;
    bool is_dir = false;
    if (!stat_size(path, &size, &is_dir) || is_dir || size > MAX_FILE_BYTES) {
        return NULL;
    }
    uint64_t bytes = (uint64_t) size + 1;
    uint8_t* buf = (uint8_t*) map_bytes(bytes);
    if (buf == NULL) {
        return NULL;
    }
    char p[PATH_MAX_LEN];
    copy_text(p, path, sizeof(p));
    if (gt_vfs_read(p, buf, size + 1) != (int) size) {
        unmap_bytes(buf, bytes);
        return NULL;
    }
    *size_out = size;
    *bytes_out = bytes;
    return buf;
}

static bool write_whole(const char* path, const uint8_t* data, uint32_t len) {
    char p[PATH_MAX_LEN];
    copy_text(p, path, sizeof(p));
    // Some backends refuse a zero-length create; a 1-byte one then.
    return gt_vfs_write(p, (uint8_t*) data, len) || (len == 0 && gt_vfs_write(p, (uint8_t*) data, 1));
}

// A name in dir that isn't taken: base+ext, else base_2+ext, base_3+ext...
static bool free_name_in(const char* dir, const char* base, const char* ext, char* out) {
    for (uint32_t n = 1; n < 100; n++) {
        char suffix[8];
        suffix[0] = '\0';
        if (n > 1) {
            copy_text(suffix, "_", sizeof(suffix));
            append_uint(suffix, sizeof(suffix), n);
        }
        uint32_t room = NAME_MAX - 1 - length_of(suffix) - length_of(ext);
        copy_text(out, base, room + 1);
        append_text(out, NAME_MAX, suffix);
        append_text(out, NAME_MAX, ext);
        char path[PATH_MAX_LEN];
        join_path(path, dir, out);
        if (!exists(path)) {
            return true;
        }
    }
    return false;
}

// ---- reading archives ----

static void close_archive(void) {
    unmap_bytes(g_file, g_file_bytes);
    unmap_bytes(g_data, g_data_bytes);
    g_file = NULL;
    g_data = NULL;
    g_file_size = 0;
    g_data_size = 0;
    g_kind = KIND_NONE;
    g_count = 0;
    g_selected = -1;
    g_scroll = 0;
}

static bool parse_zip(void) {
    if (g_file_size < 22) {
        return false;
    }
    // The end-of-central-directory record: within the last 64KB + 22.
    int64_t eocd = -1;
    int64_t lowest = (int64_t) g_file_size - 22 - 65535;
    for (int64_t p = (int64_t) g_file_size - 22; p >= 0 && p >= lowest; p--) {
        if (rd32(&g_file[p]) == 0x06054B50u) {
            eocd = p;
            break;
        }
    }
    if (eocd < 0) {
        return false;
    }
    uint32_t total = rd16(&g_file[eocd + 10]);
    uint32_t cd = rd32(&g_file[eocd + 16]);
    for (uint32_t i = 0; i < total && g_count < MAX_ENTRIES; i++) {
        if ((uint64_t) cd + 46 > g_file_size || rd32(&g_file[cd]) != 0x02014B50u) {
            return false;
        }
        uint32_t name_len = rd16(&g_file[cd + 28]);
        uint32_t extra_len = rd16(&g_file[cd + 30]);
        uint32_t comment_len = rd16(&g_file[cd + 32]);
        if ((uint64_t) cd + 46 + name_len > g_file_size) {
            return false;
        }
        entry* e = &g_entries[g_count];
        uint32_t n = name_len < ENTRY_NAME_MAX - 1 ? name_len : ENTRY_NAME_MAX - 1;
        for (uint32_t k = 0; k < n; k++) {
            e->name[k] = (char) g_file[cd + 46 + k];
        }
        e->name[n] = '\0';
        e->encrypted = (rd16(&g_file[cd + 8]) & 1) != 0;
        e->method = (uint16_t) rd16(&g_file[cd + 10]);
        e->crc = rd32(&g_file[cd + 16]);
        e->packed = rd32(&g_file[cd + 20]);
        e->size = rd32(&g_file[cd + 24]);
        e->offset = rd32(&g_file[cd + 42]);
        e->is_dir = n > 0 && e->name[n - 1] == '/';
        if (e->is_dir) {
            e->name[n - 1] = '\0';
        }
        g_count++;
        cd += 46 + name_len + extra_len + comment_len;
    }
    return true;
}

static uint32_t octal(const uint8_t* p, uint32_t len) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < len && p[i] >= '0' && p[i] <= '7'; i++) {
        v = v * 8 + (uint32_t) (p[i] - '0');
    }
    return v;
}

// A tar header: the sum of its bytes with the checksum field as spaces.
static bool tar_header_ok(const uint8_t* h) {
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) {
        sum += (i >= 148 && i < 156) ? ' ' : h[i];
    }
    return sum == octal(&h[148], 8) && sum != 8 * ' ';
}

static bool parse_tar(const uint8_t* buf, uint32_t size) {
    char long_name[ENTRY_NAME_MAX];
    long_name[0] = '\0';
    uint32_t off = 0;
    while ((uint64_t) off + 512 <= size && g_count < MAX_ENTRIES) {
        const uint8_t* h = &buf[off];
        if (h[0] == 0) {
            break;  // the end-of-archive zero blocks
        }
        if (!tar_header_ok(h)) {
            return g_count > 0;
        }
        uint32_t len = octal(&h[124], 12);
        char type = (char) h[156];
        uint32_t data = off + 512;
        if ((uint64_t) data + len > size) {
            return false;
        }
        off = data + ((len + 511) & ~511u);
        if (type == 'L') {  // GNU long name: the next entry's name
            uint32_t n = len < ENTRY_NAME_MAX - 1 ? len : ENTRY_NAME_MAX - 1;
            for (uint32_t k = 0; k < n; k++) {
                long_name[k] = (char) buf[data + k];
            }
            long_name[n] = '\0';
            continue;
        }
        if (type != '0' && type != '\0' && type != '5') {
            long_name[0] = '\0';
            continue;  // links, devices, pax headers: skipped
        }
        entry* e = &g_entries[g_count];
        if (long_name[0] != '\0') {
            copy_text(e->name, long_name, ENTRY_NAME_MAX);
            long_name[0] = '\0';
        } else {
            e->name[0] = '\0';
            if (h[345] != 0) {  // ustar prefix
                char prefix[156];
                uint32_t k = 0;
                while (k < 155 && h[345 + k] != 0) {
                    prefix[k] = (char) h[345 + k];
                    k++;
                }
                prefix[k] = '\0';
                copy_text(e->name, prefix, ENTRY_NAME_MAX);
                append_text(e->name, ENTRY_NAME_MAX, "/");
            }
            char name[101];
            uint32_t k = 0;
            while (k < 100 && h[k] != 0) {
                name[k] = (char) h[k];
                k++;
            }
            name[k] = '\0';
            append_text(e->name, ENTRY_NAME_MAX, name);
        }
        uint32_t n = length_of(e->name);
        while (n > 0 && e->name[n - 1] == '/') {
            e->name[--n] = '\0';
        }
        // "./docs" -> "docs"
        if (e->name[0] == '.' && e->name[1] == '/') {
            copy_text(e->name, e->name + 2, ENTRY_NAME_MAX);
        }
        if (e->name[0] == '\0' || (e->name[0] == '.' && e->name[1] == '\0')) {
            continue;
        }
        e->is_dir = type == '5';
        e->size = e->is_dir ? 0 : len;
        e->packed = e->size;
        e->offset = data;
        e->crc = 0;
        e->method = 0;
        e->encrypted = false;
        g_count++;
    }
    return true;
}

static bool looks_like_tar(const uint8_t* buf, uint32_t size) {
    return size >= 512 && tar_header_ok(buf);
}

// gzip (RFC 1952) -> g_data, checked against the trailer's CRC and size.
static bool gunzip(char* stored_name, uint32_t name_max) {
    if (g_file_size < 18 || g_file[0] != 0x1F || g_file[1] != 0x8B || g_file[2] != 8) {
        return false;
    }
    uint8_t flags = g_file[3];
    uint32_t p = 10;
    if (flags & 4) {  // FEXTRA
        p += 2 + rd16(&g_file[p]);
    }
    stored_name[0] = '\0';
    if (flags & 8) {  // FNAME
        uint32_t k = 0;
        while (p < g_file_size && g_file[p] != 0) {
            if (k + 1 < name_max) {
                stored_name[k++] = (char) g_file[p];
            }
            p++;
        }
        stored_name[k] = '\0';
        p++;
    }
    if (flags & 16) {  // FCOMMENT
        while (p < g_file_size && g_file[p] != 0) {
            p++;
        }
        p++;
    }
    if (flags & 2) {  // FHCRC
        p += 2;
    }
    if ((uint64_t) p + 8 > g_file_size) {
        return false;
    }
    uint32_t want_crc = rd32(&g_file[g_file_size - 8]);
    uint32_t want_size = rd32(&g_file[g_file_size - 4]);  // mod 2^32 - fine below 4GB
    if (want_size > MAX_DATA_BYTES) {
        return false;
    }
    g_data_bytes = (uint64_t) want_size + 1;
    g_data = (uint8_t*) map_bytes(g_data_bytes);
    if (g_data == NULL) {
        return false;
    }
    uint32_t out = 0;
    if (!inflate(&g_file[p], g_file_size - 8 - p, g_data, want_size, &out) || out != want_size
        || crc32_of(g_data, out) != want_crc) {
        return false;
    }
    g_data_size = out;
    return true;
}

// The archive's name minus its extension(s): "photos.tar.gz" -> "photos".
static void base_name(const char* path, char* out, uint32_t max) {
    copy_text(out, name_of(path), max);
    const char* exts[6];
    exts[0] = ".tar.gz";
    exts[1] = ".tgz";
    exts[2] = ".zip";
    exts[3] = ".tar";
    exts[4] = ".gz";
    exts[5] = NULL;
    for (int i = 0; exts[i] != NULL; i++) {
        if (ends_with(out, exts[i]) && length_of(out) > length_of(exts[i])) {
            out[length_of(out) - length_of(exts[i])] = '\0';
            return;
        }
    }
}

static bool open_archive(const char* path) {
    close_archive();
    g_file = read_whole(path, &g_file_size, &g_file_bytes);
    if (g_file == NULL) {
        set_status(name_of(path), ": can't read the file.");
        return false;
    }
    bool ok = false;
    if (g_file_size >= 4 && g_file[0] == 'P' && g_file[1] == 'K') {
        g_kind = KIND_ZIP;
        ok = parse_zip();
    } else if (g_file_size >= 2 && g_file[0] == 0x1F && g_file[1] == 0x8B) {
        char stored[ENTRY_NAME_MAX];
        ok = gunzip(stored, sizeof(stored));
        if (ok && looks_like_tar(g_data, g_data_size)) {
            g_kind = KIND_TAR;
            ok = parse_tar(g_data, g_data_size);
        } else if (ok) {
            g_kind = KIND_GZIP;
            entry* e = &g_entries[0];
            if (stored[0] != '\0') {
                copy_text(e->name, name_of(stored), ENTRY_NAME_MAX);
            } else {
                base_name(path, e->name, ENTRY_NAME_MAX);
            }
            e->size = g_data_size;
            e->packed = g_file_size;
            e->offset = 0;
            e->crc = 0;
            e->method = 0;
            e->is_dir = false;
            e->encrypted = false;
            g_count = 1;
        }
    } else if (looks_like_tar(g_file, g_file_size)) {
        g_kind = KIND_TAR;
        ok = parse_tar(g_file, g_file_size);
    }
    if (!ok) {
        close_archive();
        set_status(name_of(path), ": not a ZIP, TAR or GZIP archive this can read.");
        return false;
    }
    copy_text(g_path, path, sizeof(g_path));
    char title[64];
    copy_text(title, name_of(path), sizeof(title));
    append_text(title, sizeof(title), " - Archive Manager");
    gt_app_window_set_title(g_window, title);
    char s[64];
    s[0] = '\0';
    append_uint(s, sizeof(s), (uint64_t) g_count);
    append_text(s, sizeof(s), g_count == 1 ? " item" : " items");
    gt_widget_set_text(g_status, s);
    gt_widget_redraw(g_canvas);
    return true;
}

// The bytes of entry i, decompressed and checked, in a region *bytes_out
// long (to unmap) - or straight into the archive (*bytes_out = 0).
static const uint8_t* entry_data(const entry* e, uint64_t* bytes_out, const char** why) {
    *bytes_out = 0;
    if (g_kind == KIND_TAR) {
        return g_data != NULL ? &g_data[e->offset] : &g_file[e->offset];
    }
    if (g_kind == KIND_GZIP) {
        return g_data;
    }
    // ZIP: past the local header.
    uint32_t lh = e->offset;
    if ((uint64_t) lh + 30 > g_file_size || rd32(&g_file[lh]) != 0x04034B50u) {
        *why = "bad local header";
        return NULL;
    }
    uint32_t data = lh + 30 + rd16(&g_file[lh + 26]) + rd16(&g_file[lh + 28]);
    if ((uint64_t) data + e->packed > g_file_size) {
        *why = "truncated";
        return NULL;
    }
    if (e->encrypted) {
        *why = "encrypted";
        return NULL;
    }
    const uint8_t* out;
    if (e->method == 0) {
        out = &g_file[data];
        if (e->packed != e->size) {
            *why = "bad size";
            return NULL;
        }
    } else if (e->method == 8) {
        if (e->size > MAX_DATA_BYTES) {
            *why = "too large";
            return NULL;
        }
        uint64_t bytes = (uint64_t) e->size + 1;
        uint8_t* buf = (uint8_t*) map_bytes(bytes);
        uint32_t n = 0;
        if (buf == NULL || !inflate(&g_file[data], e->packed, buf, e->size, &n) || n != e->size) {
            unmap_bytes(buf, bytes);
            *why = "damaged data";
            return NULL;
        }
        *bytes_out = bytes;
        out = buf;
    } else {
        *why = "unsupported compression";
        return NULL;
    }
    if (crc32_of(out, e->size) != e->crc) {
        if (*bytes_out != 0) {
            unmap_bytes((void*) out, *bytes_out);
        }
        *why = "CRC mismatch";
        return NULL;
    }
    return out;
}

// ---- extracting ----

// Creates every folder on the way to `rel` (a '/'-separated path inside
// dest; the last component too when is_dir).
static void make_parents(const char* dest, const char* rel, bool is_dir) {
    char path[PATH_MAX_LEN];
    copy_text(path, dest, sizeof(path));
    uint32_t i = 0;
    while (rel[i] != '\0') {
        char part[ENTRY_NAME_MAX];
        uint32_t k = 0;
        while (rel[i] != '\0' && rel[i] != '/') {
            part[k++] = rel[i++];
        }
        part[k] = '\0';
        bool last = rel[i] == '\0';
        if (rel[i] == '/') {
            i++;
        }
        if (last && !is_dir) {
            return;
        }
        if (k == 0) {
            continue;
        }
        append_text(path, sizeof(path), "/");
        append_text(path, sizeof(path), part);
        if (!exists(path)) {
            gt_vfs_mkdir(path);
        }
    }
}

// Never write outside the destination: no "..", no absolute paths.
static bool safe_name(const char* name) {
    if (name[0] == '/') {
        return false;
    }
    for (uint32_t i = 0; name[i] != '\0'; i++) {
        if (name[i] == '.' && name[i + 1] == '.' && (i == 0 || name[i - 1] == '/')
            && (name[i + 2] == '/' || name[i + 2] == '\0')) {
            return false;
        }
    }
    return true;
}

// Extracts entry `only` (or all, when -1) into a new folder beside the
// archive. Returns false if nothing could be written at all.
static bool extract(int only) {
    if (g_kind == KIND_NONE) {
        gt_widget_set_text(g_status, "Open an archive first.");
        return false;
    }
    char dir[PATH_MAX_LEN];
    parent_of(g_path, dir);
    char base[NAME_MAX];
    base_name(g_path, base, sizeof(base));
    char folder[NAME_MAX];
    if (!gt_vfs_writable(dir) || !free_name_in(dir, base, "", folder)) {
        set_status("Can't extract here: ", gt_vfs_writable(dir) ? "no free folder name." : "the folder is read-only.");
        return false;
    }
    char dest[PATH_MAX_LEN];
    join_path(dest, dir, folder);
    if (!gt_vfs_mkdir(dest)) {
        set_status("Can't create ", folder);
        return false;
    }
    gt_widget_set_text(g_status, "Extracting...");
    uint32_t done = 0;
    uint32_t failed = 0;
    const char* last_why = "";
    for (int i = 0; i < g_count; i++) {
        if (only >= 0 && i != only) {
            continue;
        }
        const entry* e = &g_entries[i];
        if (!safe_name(e->name)) {
            failed++;
            last_why = "unsafe name";
            continue;
        }
        make_parents(dest, e->name, e->is_dir);
        if (e->is_dir) {
            continue;
        }
        uint64_t bytes = 0;
        const char* why = "";
        const uint8_t* data = entry_data(e, &bytes, &why);
        char path[PATH_MAX_LEN];
        join_path(path, dest, e->name);
        bool ok = data != NULL && write_whole(path, data, e->size);
        if (data != NULL && !ok) {
            why = "the disk refused the name or the data";
        }
        if (bytes != 0) {
            unmap_bytes((void*) data, bytes);
        }
        if (ok) {
            done++;
        } else {
            failed++;
            last_why = why;
        }
    }
    char s[160];
    s[0] = '\0';
    append_uint(s, sizeof(s), done);
    append_text(s, sizeof(s), done == 1 ? " file extracted to " : " files extracted to ");
    append_text(s, sizeof(s), folder);
    if (failed > 0) {
        append_text(s, sizeof(s), ", ");
        append_uint(s, sizeof(s), failed);
        append_text(s, sizeof(s), " failed (");
        append_text(s, sizeof(s), last_why);
        append_text(s, sizeof(s), ")");
    }
    append_text(s, sizeof(s), ".");
    gt_widget_set_text(g_status, s);
    gt_debug_print("archive: extracted ", done);
    gt_debug_print("archive: failed ", failed);
    return done > 0 || failed == 0;
}

// ---- making ZIP archives ----

typedef struct {
    char rel[ENTRY_NAME_MAX];  // name inside the archive
    uint32_t size;
    bool is_dir;
} source_item;

static source_item g_items[MAX_ENTRIES];
static int g_item_count;

static void add_item(const char* rel, uint32_t size, bool is_dir) {
    if (g_item_count < MAX_ENTRIES) {
        copy_text(g_items[g_item_count].rel, rel, ENTRY_NAME_MAX);
        g_items[g_item_count].size = size;
        g_items[g_item_count].is_dir = is_dir;
        g_item_count++;
    }
}

static void collect(const char* path, const char* rel, int depth) {
    if (depth > MAX_TREE_DEPTH) {
        return;
    }
    for (int slot = 0;; slot++) {
        char name[NAME_MAX];
        uint32_t size;
        bool is_dir;
        if (!gt_fs_list((char*) path, slot, name, &size, &is_dir)) {
            if (slot >= MINIFS_SLOTS - 1) {
                return;
            }
            continue;
        }
        char child[PATH_MAX_LEN];
        join_path(child, path, name);
        char child_rel[ENTRY_NAME_MAX];
        copy_text(child_rel, rel, sizeof(child_rel));
        append_text(child_rel, sizeof(child_rel), "/");
        append_text(child_rel, sizeof(child_rel), name);
        add_item(child_rel, size, is_dir);
        if (is_dir) {
            collect(child, child_rel, depth + 1);
        }
    }
}

static void dos_time(uint32_t* time_out, uint32_t* date_out) {
    gt_clock_cfg cfg;
    gt_clock_load(&cfg);
    gt_datetime t;
    if (!gt_clock_now(&cfg, &t) || t.year < 1980) {
        *time_out = 0;
        *date_out = (1 << 5) | 1;  // 1980-01-01
        return;
    }
    *time_out = (t.hour << 11) | (t.minute << 5);
    *date_out = ((t.year - 1980) << 9) | (t.month << 5) | t.day;
}

// "<path>" (a file or a folder) -> "<name>.zip" beside it.
static bool compress_to_zip(const char* path) {
    uint32_t size = 0;
    bool is_dir = false;
    if (!stat_size(path, &size, &is_dir)) {
        set_status(name_of(path), ": not found.");
        return false;
    }
    char dir[PATH_MAX_LEN];
    parent_of(path, dir);
    char zip_name[NAME_MAX];
    char base[NAME_MAX];
    copy_text(base, name_of(path), sizeof(base));
    // "notes.txt" -> "notes.zip"
    for (int i = (int) length_of(base) - 1; i > 0; i--) {
        if (base[i] == '.' && !is_dir) {
            base[i] = '\0';
            break;
        }
    }
    if (!gt_vfs_writable(dir) || !free_name_in(dir, base, ".zip", zip_name)) {
        set_status("Can't create the archive: ", "the folder is read-only or full.");
        return false;
    }
    g_item_count = 0;
    add_item(name_of(path), size, is_dir);
    if (is_dir) {
        collect(path, name_of(path), 0);
    }
    // Worst case: every file stored, plus its two headers and the end record.
    uint64_t cap = 22;
    for (int i = 0; i < g_item_count; i++) {
        cap += (uint64_t) g_items[i].size + 30 + 46 + 2 * (length_of(g_items[i].rel) + 1);
    }
    if (cap > MAX_DATA_BYTES) {
        gt_widget_set_text(g_status, "Too much to put in one archive (64 MB max).");
        return false;
    }
    uint8_t* out = (uint8_t*) map_bytes(cap);
    uint32_t* offsets = (uint32_t*) map_bytes((uint64_t) g_item_count * 16);
    deflate_state* st = (deflate_state*) map_bytes(sizeof(deflate_state));
    if (out == NULL || offsets == NULL || st == NULL) {
        unmap_bytes(out, cap);
        unmap_bytes(offsets, (uint64_t) g_item_count * 16);
        unmap_bytes(st, sizeof(deflate_state));
        gt_widget_set_text(g_status, "Not enough memory.");
        return false;
    }
    gt_widget_set_text(g_status, "Compressing...");
    uint32_t dtime;
    uint32_t ddate;
    dos_time(&dtime, &ddate);
    uint32_t pos = 0;
    bool ok = true;
    // Per item: [0] local header offset, [1] crc, [2] packed, [3] method.
    for (int i = 0; i < g_item_count && ok; i++) {
        source_item* it = &g_items[i];
        char name[ENTRY_NAME_MAX];
        copy_text(name, it->rel, sizeof(name));
        if (it->is_dir) {
            append_text(name, sizeof(name), "/");
        }
        uint32_t name_len = length_of(name);
        uint32_t crc = 0;
        uint32_t packed = 0;
        uint32_t method = 0;
        uint8_t* header = &out[pos];
        uint32_t data_pos = pos + 30 + name_len;
        if (!it->is_dir) {
            char src[PATH_MAX_LEN];
            // it->rel starts with the top item's name: rebuild its real path.
            join_path(src, dir, it->rel);
            uint32_t got = 0;
            uint64_t bytes = 0;
            uint8_t* data = read_whole(src, &got, &bytes);
            if (data == NULL) {
                ok = false;
                break;
            }
            it->size = got;
            crc = crc32_of(data, got);
            uint32_t clen = 0;
            if (got > 0 && deflate_compress(st, data, got, &out[data_pos], got, &clen) && clen < got) {
                method = 8;
                packed = clen;
            } else {
                for (uint32_t k = 0; k < got; k++) {
                    out[data_pos + k] = data[k];
                }
                packed = got;
            }
            unmap_bytes(data, bytes);
        }
        wr32(&header[0], 0x04034B50u);
        wr16(&header[4], 20);
        wr16(&header[6], 0);
        wr16(&header[8], method);
        wr16(&header[10], dtime);
        wr16(&header[12], ddate);
        wr32(&header[14], crc);
        wr32(&header[18], packed);
        wr32(&header[22], it->is_dir ? 0 : it->size);
        wr16(&header[26], name_len);
        wr16(&header[28], 0);
        for (uint32_t k = 0; k < name_len; k++) {
            header[30 + k] = (uint8_t) name[k];
        }
        offsets[i * 4 + 0] = pos;
        offsets[i * 4 + 1] = crc;
        offsets[i * 4 + 2] = packed;
        offsets[i * 4 + 3] = method;
        pos = data_pos + packed;
    }
    uint32_t cd_start = pos;
    for (int i = 0; i < g_item_count && ok; i++) {
        source_item* it = &g_items[i];
        char name[ENTRY_NAME_MAX];
        copy_text(name, it->rel, sizeof(name));
        if (it->is_dir) {
            append_text(name, sizeof(name), "/");
        }
        uint32_t name_len = length_of(name);
        uint8_t* c = &out[pos];
        wr32(&c[0], 0x02014B50u);
        wr16(&c[4], 20);
        wr16(&c[6], 20);
        wr16(&c[8], 0);
        wr16(&c[10], offsets[i * 4 + 3]);
        wr16(&c[12], dtime);
        wr16(&c[14], ddate);
        wr32(&c[16], offsets[i * 4 + 1]);
        wr32(&c[20], offsets[i * 4 + 2]);
        wr32(&c[24], it->is_dir ? 0 : it->size);
        wr16(&c[28], name_len);
        wr16(&c[30], 0);
        wr16(&c[32], 0);
        wr16(&c[34], 0);
        wr16(&c[36], 0);
        wr32(&c[38], it->is_dir ? 0x10 : 0);  // MS-DOS directory attribute
        wr32(&c[42], offsets[i * 4 + 0]);
        for (uint32_t k = 0; k < name_len; k++) {
            c[46 + k] = (uint8_t) name[k];
        }
        pos += 46 + name_len;
    }
    if (ok) {
        uint8_t* end = &out[pos];
        wr32(&end[0], 0x06054B50u);
        wr16(&end[4], 0);
        wr16(&end[6], 0);
        wr16(&end[8], (uint32_t) g_item_count);
        wr16(&end[10], (uint32_t) g_item_count);
        wr32(&end[12], pos - cd_start);
        wr32(&end[16], cd_start);
        wr16(&end[20], 0);
        pos += 22;
    }
    char zip_path[PATH_MAX_LEN];
    join_path(zip_path, dir, zip_name);
    ok = ok && write_whole(zip_path, out, pos);
    unmap_bytes(out, cap);
    unmap_bytes(offsets, (uint64_t) g_item_count * 16);
    unmap_bytes(st, sizeof(deflate_state));
    if (!ok) {
        set_status(name_of(path), " couldn't be compressed.");
        return false;
    }
    gt_debug_print("archive: zip bytes ", pos);
    gt_debug_print("archive: zip entries ", (uint64_t) g_item_count);
    open_archive(zip_path);
    char s[96];
    copy_text(s, "Created ", sizeof(s));
    append_text(s, sizeof(s), zip_name);
    append_text(s, sizeof(s), ".");
    gt_widget_set_text(g_status, s);
    return true;
}

// ---- drawing and input ----

static int visible_rows(void) {
    int rows = ((int) g_canvas->r.height - HEADER_H) / ROW_H;
    return rows < 1 ? 1 : rows;
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    int32_t size_x = r.x + (int32_t) r.width - PACKED_COL_W - SIZE_COL_W;
    int32_t packed_x = r.x + (int32_t) r.width - PACKED_COL_W;
    gt_batch_begin(id);
    gt_fill(id, r, ROW_COLOR);
    gt_fill(id, gt_make_rect(r.x, r.y, r.width, HEADER_H), HEADER_COLOR);
    gt_text_in_box(id, r.x + 36, r.y, HEADER_H, TEXT_COLOR, "Name");
    gt_text_in_box(id, size_x + 8, r.y, HEADER_H, TEXT_COLOR, "Size");
    gt_text_in_box(id, packed_x + 8, r.y, HEADER_H, TEXT_COLOR, "Packed");
    int rows = visible_rows();
    for (int row = 0; row < rows && g_scroll + row < g_count; row++) {
        int i = g_scroll + row;
        const entry* e = &g_entries[i];
        gt_rect rr = gt_make_rect(r.x, r.y + HEADER_H + row * ROW_H, r.width, ROW_H);
        bool selected = i == g_selected;
        gt_fill(id, rr, selected ? SELECTED_COLOR : ((i & 1) ? ROW_ALT_COLOR : ROW_COLOR));
        uint32_t fg = selected ? 0xFFFFFFu : TEXT_COLOR;
        uint32_t dim = selected ? 0xFFFFFFu : DIM_COLOR;
        gt_icon_draw(id, rr.x + 8, rr.y + (ROW_H - 20) / 2, e->is_dir ? GT_ICON_FOLDER : GT_ICON_FILE, 20);
        gt_text_in_box(id, rr.x + 36, rr.y, ROW_H, fg, e->name);
        if (!e->is_dir) {
            char s[16];
            format_size(e->size, s, sizeof(s));
            gt_text_in_box(id, size_x + 8, rr.y, ROW_H, dim, s);
            if (g_kind == KIND_ZIP) {
                format_size(e->packed, s, sizeof(s));
                gt_text_in_box(id, packed_x + 8, rr.y, ROW_H, dim, s);
            }
        }
    }
    if (g_kind == KIND_NONE) {
        gt_text_in_box(id, r.x + 36, r.y + HEADER_H + 8, ROW_H, DIM_COLOR,
                       "Open a ZIP, TAR, TAR.GZ or GZ archive, or compress something from Files.");
    }
    gt_batch_end(id);
}

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) x;
    (void) buttons;
    (void) ctx;
    if (y < HEADER_H) {
        return;
    }
    int i = g_scroll + (y - HEADER_H) / ROW_H;
    g_selected = i < g_count ? i : -1;
    gt_widget_redraw(w);
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        g_scroll -= evt->wheel_delta * 3;
        int max_scroll = g_count - visible_rows();
        g_scroll = g_scroll > max_scroll ? max_scroll : g_scroll;
        g_scroll = g_scroll < 0 ? 0 : g_scroll;
        gt_widget_redraw(w);
        return;
    }
    if (evt->type == GT_INPUT_EVENT_KEY_DOWN && (evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0 && g_count > 0) {
        int next = g_selected;
        if (evt->scancode == GT_KEY_UP) next = g_selected <= 0 ? 0 : g_selected - 1;
        if (evt->scancode == GT_KEY_DOWN) next = g_selected + 1 >= g_count ? g_count - 1 : g_selected + 1;
        if (next != g_selected) {
            g_selected = next;
            if (next < g_scroll) g_scroll = next;
            if (next >= g_scroll + visible_rows()) g_scroll = next - visible_rows() + 1;
            gt_widget_redraw(w);
        }
    }
}

static void on_open(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    char dir[PATH_MAX_LEN];
    parent_of(g_path, dir);
    char chosen[PATH_MAX_LEN];
    bool picked = gt_file_dialog(false, dir, chosen, sizeof(chosen));
    gt_window_activate(g_window->id, true);
    if (picked) {
        open_archive(chosen);
    }
}

static void on_extract_all(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    extract(-1);
}

static void on_extract_selected(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    if (g_selected < 0) {
        gt_widget_set_text(g_status, "Select an item to extract first.");
        return;
    }
    extract(g_selected);
}

// "open|extract|compress <path>"; the reply is "ok" or "err".
static void on_message(gt_app* app, const uint8_t* msg, uint32_t len, int sender_process, uint8_t* reply,
                       uint32_t* reply_len) {
    (void) app;
    (void) sender_process;
    char text[16 + PATH_MAX_LEN];
    uint32_t n = len < sizeof(text) - 1 ? len : sizeof(text) - 1;
    for (uint32_t i = 0; i < n; i++) {
        text[i] = (char) msg[i];
    }
    text[n] = '\0';
    bool ok = false;
    if (n > 5 && text[0] == 'o' && text[1] == 'p' && text[2] == 'e' && text[3] == 'n' && text[4] == ' ') {
        ok = open_archive(&text[5]);
    } else if (n > 8 && text[0] == 'e' && text[1] == 'x' && text[2] == 't' && text[7] == ' ') {
        ok = open_archive(&text[8]) && extract(-1);
    } else if (n > 9 && text[0] == 'c' && text[1] == 'o' && text[2] == 'm' && text[8] == ' ') {
        ok = compress_to_zip(&text[9]);
    }
    gt_window_activate(g_window->id, true);
    const char* answer = ok ? "ok" : "err";
    uint32_t k = length_of(answer) < *reply_len ? length_of(answer) : *reply_len;
    for (uint32_t i = 0; i < k; i++) {
        reply[i] = (uint8_t) answer[i];
    }
    *reply_len = k;
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "archive");
    gt_app_on_message(&g_app, on_message);
    g_window = gt_app_window_create(&g_app, "Archive Manager", WINDOW_W, WINDOW_H);
    if (g_window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(g_window, GT_ICON_ARCHIVE);
    gt_widget* root = gt_app_window_root(g_window);
    gt_widget* toolbar = gt_row(root);
    gt_button(toolbar, "Open...", on_open, NULL);
    gt_widget* gap = gt_label(toolbar, "");
    gt_widget_stretch(gap);
    gt_button(toolbar, "Extract selected", on_extract_selected, NULL);
    gt_button(toolbar, "Extract all", on_extract_all, NULL);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, NULL, NULL);
    g_status = gt_label(root, "No archive open.");
    copy_text(g_path, "/ext2/x", sizeof(g_path));  // the Open dialog starts in /ext2
    gt_app_window_show(g_window);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
