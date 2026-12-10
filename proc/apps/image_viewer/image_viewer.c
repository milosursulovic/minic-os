// Image Viewer (Faza II point 30): opens PNG and BMP files from any VFS
// mount, fits them to the window, zooms (buttons, +/-, mouse wheel),
// pans by dragging, and steps through the other images of the same
// folder (Previous/Next, Left/Right). Built on the application framework
// (gui_toolkit/app.h).
//
// The PNG decoder is the kernel's own allocation-free core
// (proc/lib/png + proc/lib/inflate), linked
// straight into this app's image: an untrusted file is parsed here in
// ring3, never by the kernel on the app's behalf. BMP (uncompressed
// 24/32-bit) is simple enough to read inline below. Every big buffer -
// the file, the decoder's scratch, the decoded pixels, the window-sized
// view - is its own gt_mem_map region, released as soon as it's done.
//
// Other apps open a file here by sending "open <path>" to "app.viewer"
// (File Manager does on double-click); the reply is "ok" or "err".
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start")))+ ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../lib/png/png_core.h"

#define WINDOW_W 800
#define WINDOW_H 580
#define PATH_MAX_LEN 128
#define NAME_MAX 20  // kernel/fs/vfs/vfs.h's VFS_LIST_NAME_MAX
#define MAX_SIBLINGS 128
#define MINIFS_SLOTS 16  // kernel/fs/minifs/minifs.h's MINIFS_MAX_FILES
#define MAX_PIXELS_BYTES (64u * 1024 * 1024)  // one gt_mem_map region
#define MAX_FILE_BYTES (32u * 1024 * 1024)
#define ZOOM_ONE 1000  // zoom is in thousandths
#define ZOOM_MIN 20
#define ZOOM_MAX 16000
#define VIEW_MAX_SIDE 4096  // window_blit's own limit

#define BACKGROUND 0x1F2229u
#define CHECKER_LIGHT 0xFFFFFFu
#define CHECKER_DARK 0xD6D9DEu
#define HINT_COLOR 0xA9B1BDu

static gt_app g_app;
static gt_app_window* g_window;
static gt_widget* g_canvas;
static gt_widget* g_status;

// The decoded image (0xAARRGGBB), a mapped region of g_pixels_bytes.
static uint32_t* g_pixels;
static uint64_t g_pixels_bytes;
static uint32_t g_width;
static uint32_t g_height;
static char g_path[PATH_MAX_LEN];
static char g_format[24];

// The view: a window-sized ARGB buffer blitted in one go.
static uint32_t* g_view;
static uint64_t g_view_bytes;

static bool g_fit = true;
static uint32_t g_zoom = ZOOM_ONE;
static int32_t g_pan_x;  // scaled-image pixels scrolled off the left/top
static int32_t g_pan_y;
static int32_t g_drag_x;
static int32_t g_drag_y;

// Images in the open file's folder, sorted by name, for Previous/Next.
static char g_siblings[MAX_SIBLINGS][NAME_MAX];
static int g_sibling_count;
static int g_sibling_index = -1;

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

static void append_number(char* out, uint32_t max, uint32_t value) {
    char digits[12];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    char s[12];
    for (int i = 0; i < n; i++) {
        s[i] = digits[n - 1 - i];
    }
    s[n] = '\0';
    append_text(out, max, s);
}

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : c;
}

static int compare_names(const char* a, const char* b) {
    while (*a != '\0' && lower(*a) == lower(*b)) {
        a++;
        b++;
    }
    return (int) (uint8_t) lower(*a) - (int) (uint8_t) lower(*b);
}

static bool has_extension(const char* name, const char* ext) {
    uint32_t n = length_of(name);
    uint32_t e = length_of(ext);
    if (n <= e + 1 || name[n - e - 1] != '.') {
        return false;
    }
    for (uint32_t i = 0; i < e; i++) {
        if (lower(name[n - e + i]) != ext[i]) {
            return false;
        }
    }
    return true;
}

static bool is_image_name(const char* name) {
    return has_extension(name, "png") || has_extension(name, "bmp");
}

// Index of the last '/' in path (the folder/name split), or -1.
static int last_slash(const char* path) {
    int cut = -1;
    for (int i = 0; path[i] != '\0'; i++) {
        if (path[i] == '/') {
            cut = i;
        }
    }
    return cut;
}

// "/ext2/pictures/a.png" -> "/ext2/pictures"; a file right under the
// root -> "" (the VFS root's own name, as gt_fs_list and the file dialog
// take it).
static void folder_of(const char* path, char* out, uint32_t max) {
    copy_text(out, path, max);
    int cut = last_slash(out);
    out[cut > 0 ? cut : 0] = '\0';
}

static const char* name_of(const char* path) {
    return path + last_slash(path) + 1;
}

// ---- memory ----

static void* map_bytes(uint64_t bytes) {
    return (void*) gt_mem_map(bytes, GT_MEM_READ | GT_MEM_WRITE);
}

static void unmap_bytes(void* base, uint64_t bytes) {
    if (base != NULL) {
        gt_mem_unmap((uint64_t) base, bytes);
    }
}

// ---- decoders ----

static uint32_t read_u16le(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8);
}

static uint32_t read_u32le(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

// Uncompressed (BI_RGB) 24- or 32-bit BMP, bottom-up or top-down. The
// fourth byte of a 32-bit BI_RGB pixel is reserved, not alpha.
static bool bmp_header(const uint8_t* data, uint32_t size, uint32_t* width, uint32_t* height) {
    if (size < 54 || data[0] != 'B' || data[1] != 'M' || read_u32le(&data[14]) < 40) {
        return false;
    }
    int32_t w = (int32_t) read_u32le(&data[18]);
    int32_t h = (int32_t) read_u32le(&data[22]);
    uint32_t bpp = read_u16le(&data[28]);
    if (w <= 0 || h == 0 || h == (int32_t) 0x80000000 || read_u16le(&data[26]) != 1
        || (bpp != 24 && bpp != 32) || read_u32le(&data[30]) != 0) {
        return false;
    }
    *width = (uint32_t) w;
    *height = (uint32_t) (h < 0 ? -h : h);
    return *width <= PNG_MAX_DIMENSION && *height <= PNG_MAX_DIMENSION;
}

static bool bmp_decode(const uint8_t* data, uint32_t size, uint32_t width, uint32_t height, uint32_t* out) {
    uint32_t bytes_pp = read_u16le(&data[28]) / 8;
    bool top_down = (int32_t) read_u32le(&data[22]) < 0;
    uint64_t stride = ((uint64_t) width * bytes_pp + 3) & ~(uint64_t) 3;
    uint64_t offset = read_u32le(&data[10]);
    if (offset + stride * height > size) {
        return false;
    }
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = &data[offset + stride * (top_down ? y : height - 1 - y)];
        uint32_t* dst = &out[(uint64_t) y * width];
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t* p = &row[x * bytes_pp];
            dst[x] = 0xFF000000u | ((uint32_t) p[2] << 16) | ((uint32_t) p[1] << 8) | p[0];
        }
    }
    return true;
}

// ---- loading ----

static void show_status(void);
static void reset_view(void);

static void free_image(void) {
    unmap_bytes(g_pixels, g_pixels_bytes);
    g_pixels = NULL;
    g_pixels_bytes = 0;
    g_width = 0;
    g_height = 0;
}

// Reads the whole file into a fresh region. Returns NULL with *why set.
static uint8_t* read_file(const char* path, uint32_t* size_out, const char** why) {
    char p[PATH_MAX_LEN];
    copy_text(p, path, sizeof(p));
    uint32_t size = 0;
    bool is_dir = false;
    uint8_t uid;
    uint8_t mode;
    if (!gt_vfs_stat(p, &size, &is_dir, &uid, &mode) || is_dir) {
        *why = "Cannot open the file.";
        return NULL;
    }
    if (size == 0 || size > MAX_FILE_BYTES) {
        *why = size == 0 ? "The file is empty." : "The file is too big (32 MB max).";
        return NULL;
    }
    // One byte more than the file: a short read means a truncated file.
    uint8_t* data = (uint8_t*) map_bytes((uint64_t) size + 1);
    if (data == NULL) {
        *why = "Not enough memory.";
        return NULL;
    }
    int n = gt_vfs_read(p, data, size + 1);
    if (n != (int) size) {
        unmap_bytes(data, (uint64_t) size + 1);
        *why = "Cannot read the file.";
        return NULL;
    }
    *size_out = size;
    return data;
}

// Decodes data into a new pixel region. Returns NULL with *why set.
static uint32_t* decode_image(const uint8_t* data, uint32_t size, uint32_t* w, uint32_t* h, uint64_t* bytes,
                              const char** why) {
    static png_info info;
    bool png = png_parse(data, size, &info);
    bool bmp = !png && bmp_header(data, size, w, h);
    if (!png && !bmp) {
        *why = "Not a supported image (PNG or 24/32-bit BMP).";
        return NULL;
    }
    if (png) {
        *w = info.width;
        *h = info.height;
    }
    *bytes = (uint64_t) *w * *h * 4;
    if (*bytes > MAX_PIXELS_BYTES || (png && png_scratch_size(&info) > MAX_PIXELS_BYTES)) {
        *why = "The image is too large to show.";
        return NULL;
    }
    uint32_t* pixels = (uint32_t*) map_bytes(*bytes);
    if (pixels == NULL) {
        *why = "Not enough memory.";
        return NULL;
    }
    bool ok;
    if (png) {
        uint8_t* scratch = (uint8_t*) map_bytes(png_scratch_size(&info));
        ok = scratch != NULL && png_decode_into(data, size, &info, scratch, pixels);
        unmap_bytes(scratch, png_scratch_size(&info));
        copy_text(g_format, "PNG", sizeof(g_format));
    } else {
        ok = bmp_decode(data, size, *w, *h, pixels);
        copy_text(g_format, "BMP", sizeof(g_format));
    }
    if (!ok) {
        unmap_bytes(pixels, *bytes);
        *why = "The image data is damaged.";
        return NULL;
    }
    return pixels;
}

static void load_siblings(void) {
    char folder[PATH_MAX_LEN];
    folder_of(g_path, folder, sizeof(folder));
    g_sibling_count = 0;
    g_sibling_index = -1;
    for (int slot = 0; g_sibling_count < MAX_SIBLINGS; slot++) {
        char name[NAME_MAX];
        uint32_t size;
        bool is_dir;
        if (!gt_fs_list(folder, slot, name, &size, &is_dir)) {
            // Only MiniFS (16 slots per folder) leaves gaps; every other
            // mount lists densely, so a miss past that means the end.
            if (slot >= MINIFS_SLOTS) {
                break;
            }
            continue;
        }
        if (is_dir || !is_image_name(name)) {
            continue;
        }
        int at = g_sibling_count;
        while (at > 0 && compare_names(name, g_siblings[at - 1]) < 0) {
            copy_text(g_siblings[at], g_siblings[at - 1], NAME_MAX);
            at--;
        }
        copy_text(g_siblings[at], name, NAME_MAX);
        g_sibling_count++;
    }
    for (int i = 0; i < g_sibling_count; i++) {
        if (compare_names(g_siblings[i], name_of(g_path)) == 0) {
            g_sibling_index = i;
        }
    }
}

// Opens path; on failure the current image stays and the status says why.
static bool open_image(const char* path) {
    const char* why = "";
    uint32_t size = 0;
    uint8_t* data = read_file(path, &size, &why);
    uint32_t w = 0;
    uint32_t h = 0;
    uint64_t bytes = 0;
    uint32_t* pixels = data != NULL ? decode_image(data, size, &w, &h, &bytes, &why) : NULL;
    if (data != NULL) {
        unmap_bytes(data, (uint64_t) size + 1);
    }
    if (pixels == NULL) {
        char s[96];
        copy_text(s, name_of(path), sizeof(s));
        append_text(s, sizeof(s), ": ");
        append_text(s, sizeof(s), why);
        gt_widget_set_text(g_status, s);
        gt_debug_print("viewer: open failed ", 0);
        return false;
    }
    free_image();
    g_pixels = pixels;
    g_pixels_bytes = bytes;
    g_width = w;
    g_height = h;
    copy_text(g_path, path, sizeof(g_path));
    // A cheap, checkable fingerprint of what was decoded: dimensions and
    // the top-left / center pixels, on the serial log.
    gt_debug_print("viewer: opened width ", w);
    gt_debug_print("viewer: opened height ", h);
    gt_debug_print("viewer: pixel(0,0) ", pixels[0]);
    gt_debug_print("viewer: pixel(center) ", pixels[(uint64_t) (h / 2) * w + w / 2]);

    char title[64];
    copy_text(title, name_of(path), sizeof(title));
    append_text(title, sizeof(title), " - Image Viewer");
    gt_app_window_set_title(g_window, title);
    g_sibling_index = -1;
    reset_view();
    show_status();
    gt_widget_redraw(g_canvas);
    // After the first paint: listing a folder can be slow (ext2 reads it
    // from disk per entry), and the picture shouldn't wait for it.
    load_siblings();
    show_status();
    return true;
}

// ---- view geometry ----

static uint32_t scaled(uint32_t size) {
    uint64_t s = (uint64_t) size * g_zoom / ZOOM_ONE;
    return s < 1 ? 1 : (uint32_t) s;
}

static uint32_t fit_zoom(void) {
    if (g_width == 0) {
        return ZOOM_ONE;
    }
    uint64_t zx = (uint64_t) g_canvas->r.width * ZOOM_ONE / g_width;
    uint64_t zy = (uint64_t) g_canvas->r.height * ZOOM_ONE / g_height;
    uint64_t z = zx < zy ? zx : zy;
    if (z > ZOOM_ONE) {
        z = ZOOM_ONE;  // fit shrinks big images, never blows up small ones
    }
    return z < ZOOM_MIN ? ZOOM_MIN : (uint32_t) z;
}

static void clamp_pan(void) {
    int32_t max_x = (int32_t) scaled(g_width) - (int32_t) g_canvas->r.width;
    int32_t max_y = (int32_t) scaled(g_height) - (int32_t) g_canvas->r.height;
    g_pan_x = max_x <= 0 ? 0 : (g_pan_x < 0 ? 0 : (g_pan_x > max_x ? max_x : g_pan_x));
    g_pan_y = max_y <= 0 ? 0 : (g_pan_y < 0 ? 0 : (g_pan_y > max_y ? max_y : g_pan_y));
}

static void reset_view(void) {
    g_fit = true;
    g_zoom = fit_zoom();
    g_pan_x = 0;
    g_pan_y = 0;
}

// New zoom, keeping the canvas center on the same image point.
static void set_zoom(uint32_t zoom) {
    if (g_width == 0) {
        return;
    }
    zoom = zoom < ZOOM_MIN ? ZOOM_MIN : (zoom > ZOOM_MAX ? ZOOM_MAX : zoom);
    int64_t cx = g_pan_x + (int64_t) g_canvas->r.width / 2;
    int64_t cy = g_pan_y + (int64_t) g_canvas->r.height / 2;
    g_pan_x = (int32_t) (cx * zoom / g_zoom - (int64_t) g_canvas->r.width / 2);
    g_pan_y = (int32_t) (cy * zoom / g_zoom - (int64_t) g_canvas->r.height / 2);
    g_zoom = zoom;
    g_fit = false;
    clamp_pan();
    show_status();
    gt_widget_redraw(g_canvas);
}

static void zoom_in(void) {
    set_zoom(g_zoom * 5 / 4 + 1);
}

static void zoom_out(void) {
    set_zoom(g_zoom * 4 / 5);
}

static void zoom_fit(void) {
    reset_view();
    show_status();
    gt_widget_redraw(g_canvas);
}

static void show_status(void) {
    if (g_width == 0) {
        gt_widget_set_text(g_status, "No image open.");
        return;
    }
    char s[128];
    copy_text(s, g_format, sizeof(s));
    append_text(s, sizeof(s), "   ");
    append_number(s, sizeof(s), g_width);
    append_text(s, sizeof(s), " x ");
    append_number(s, sizeof(s), g_height);
    append_text(s, sizeof(s), "   Zoom ");
    append_number(s, sizeof(s), (g_zoom + 5) / 10);
    append_text(s, sizeof(s), "%");
    if (g_fit) {
        append_text(s, sizeof(s), " (fit)");
    }
    if (g_sibling_index >= 0) {
        append_text(s, sizeof(s), "   ");
        append_number(s, sizeof(s), (uint32_t) g_sibling_index + 1);
        append_text(s, sizeof(s), " of ");
        append_number(s, sizeof(s), (uint32_t) g_sibling_count);
    }
    gt_widget_set_text(g_status, s);
}

// ---- drawing ----

static uint32_t blend(uint32_t p, uint32_t bg) {
    uint32_t a = p >> 24;
    if (a == 255) {
        return p & 0x00FFFFFFu;
    }
    uint32_t r = (((p >> 16) & 0xFF) * a + ((bg >> 16) & 0xFF) * (255 - a)) / 255;
    uint32_t g = (((p >> 8) & 0xFF) * a + ((bg >> 8) & 0xFF) * (255 - a)) / 255;
    uint32_t b = ((p & 0xFF) * a + (bg & 0xFF) * (255 - a)) / 255;
    return (r << 16) | (g << 8) | b;
}

// The average of the source block [x0,x1) x [y0,y1) - a box filter, so a
// shrunk image doesn't shimmer the way nearest-neighbor would.
static uint32_t box_average(uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
    uint32_t sa = 0;
    uint32_t sr = 0;
    uint32_t sg = 0;
    uint32_t sb = 0;
    uint32_t n = 0;
    for (uint32_t y = y0; y < y1; y++) {
        const uint32_t* row = &g_pixels[(uint64_t) y * g_width];
        for (uint32_t x = x0; x < x1; x++) {
            uint32_t p = row[x];
            uint32_t a = p >> 24;
            sa += a;
            sr += ((p >> 16) & 0xFF) * a;
            sg += ((p >> 8) & 0xFF) * a;
            sb += (p & 0xFF) * a;
            n++;
        }
    }
    if (sa == 0) {
        return 0;
    }
    return ((sa / n) << 24) | ((sr / sa) << 16) | ((sg / sa) << 8) | (sb / sa);
}

// Source column/row range covered by scaled coordinate d (0-based).
static void source_span(int64_t d, uint32_t size, uint32_t* from, uint32_t* to) {
    uint64_t a = (uint64_t) d * ZOOM_ONE / g_zoom;
    uint64_t b = (uint64_t) (d + 1) * ZOOM_ONE / g_zoom;
    if (a >= size) {
        a = size - 1;
    }
    if (b <= a) {
        b = a + 1;
    }
    if (b > size) {
        b = size;
    }
    *from = (uint32_t) a;
    *to = (uint32_t) b;
}

static bool ensure_view(uint64_t bytes) {
    if (bytes <= g_view_bytes) {
        return true;
    }
    unmap_bytes(g_view, g_view_bytes);
    g_view = (uint32_t*) map_bytes(bytes);
    g_view_bytes = g_view != NULL ? bytes : 0;
    return g_view != NULL;
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    if (g_width == 0) {
        gt_batch_begin(id);
        gt_fill(id, r, BACKGROUND);
        const char* hint = "Open an image, or double-click one in Files.";
        int32_t tx = r.x + ((int32_t) r.width - (int32_t) gt_text_width(hint)) / 2;
        gt_text_in_box(id, tx, r.y + (int32_t) r.height / 2 - 12, 24, HINT_COLOR, hint);
        gt_batch_end(id);
        return;
    }
    if (g_fit) {
        g_zoom = fit_zoom();  // the window may have changed size
    }
    clamp_pan();
    uint32_t vw = r.width > VIEW_MAX_SIDE ? VIEW_MAX_SIDE : r.width;
    uint32_t vh = r.height > VIEW_MAX_SIDE ? VIEW_MAX_SIDE : r.height;
    if (vw == 0 || vh == 0 || !ensure_view((uint64_t) vw * vh * 4)) {
        return;
    }
    uint32_t sw = scaled(g_width);
    uint32_t sh = scaled(g_height);
    // Where scaled-image pixel (0,0) lands in the view: centered while it
    // fits, scrolled by the pan once it doesn't.
    int32_t ox = sw < vw ? (int32_t) (vw - sw) / 2 : -g_pan_x;
    int32_t oy = sh < vh ? (int32_t) (vh - sh) / 2 : -g_pan_y;
    bool shrink = g_zoom < ZOOM_ONE;
    for (uint32_t y = 0; y < vh; y++) {
        uint32_t* out = &g_view[(uint64_t) y * vw];
        int64_t dy = (int64_t) y - oy;
        if (dy < 0 || dy >= sh) {
            for (uint32_t x = 0; x < vw; x++) {
                out[x] = 0xFF000000u | BACKGROUND;  // opaque: window_blit skips alpha 0
            }
            continue;
        }
        uint32_t y0;
        uint32_t y1;
        source_span(dy, g_height, &y0, &y1);
        for (uint32_t x = 0; x < vw; x++) {
            int64_t dx = (int64_t) x - ox;
            if (dx < 0 || dx >= sw) {
                out[x] = 0xFF000000u | BACKGROUND;  // opaque: window_blit skips alpha 0
                continue;
            }
            uint32_t x0;
            uint32_t x1;
            source_span(dx, g_width, &x0, &x1);
            uint32_t p = shrink ? box_average(x0, x1, y0, y1) : g_pixels[(uint64_t) y0 * g_width + x0];
            // Transparency shows as the usual light checkerboard.
            uint32_t bg = ((((uint32_t) dx >> 3) ^ ((uint32_t) dy >> 3)) & 1) ? CHECKER_DARK : CHECKER_LIGHT;
            out[x] = 0xFF000000u | blend(p, bg);
        }
    }
    gt_batch_begin(id);
    gt_window_blit(id, r.x, r.y, vw, vh, g_view);
    gt_batch_end(id);
}

// ---- navigation ----

static void open_sibling(int step) {
    if (g_sibling_count == 0 || g_sibling_index < 0) {
        return;
    }
    int i = (g_sibling_index + step + g_sibling_count) % g_sibling_count;
    char path[PATH_MAX_LEN];
    folder_of(g_path, path, sizeof(path));
    append_text(path, sizeof(path), "/");
    append_text(path, sizeof(path), g_siblings[i]);
    open_image(path);
}

static void open_with_dialog(void) {
    char dir[PATH_MAX_LEN];
    folder_of(g_path, dir, sizeof(dir));  // nothing open yet: "" = the root
    char chosen[PATH_MAX_LEN];
    bool picked = gt_file_dialog(false, dir, chosen, sizeof(chosen));
    gt_window_activate(g_window->id, true);  // focus comes back from the dialog's window
    if (picked) {
        open_image(chosen);
    }
}

// ---- input ----

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) w;
    (void) buttons;
    (void) ctx;
    g_drag_x = x;
    g_drag_y = y;
}

static void canvas_drag(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) buttons;
    (void) ctx;
    int32_t old_x = g_pan_x;
    int32_t old_y = g_pan_y;
    g_pan_x -= x - g_drag_x;
    g_pan_y -= y - g_drag_y;
    g_drag_x = x;
    g_drag_y = y;
    clamp_pan();
    if (g_pan_x != old_x || g_pan_y != old_y) {
        gt_widget_redraw(w);
    }
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        if (evt->wheel_delta > 0) {
            zoom_in();
        } else if (evt->wheel_delta < 0) {
            zoom_out();
        }
        return;
    }
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    if ((evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0) {
        if (evt->scancode == GT_KEY_LEFT || evt->scancode == GT_KEY_PAGE_UP) {
            open_sibling(-1);
        } else if (evt->scancode == GT_KEY_RIGHT || evt->scancode == GT_KEY_PAGE_DOWN) {
            open_sibling(1);
        }
        return;
    }
    char c = evt->ascii;
    if (c == '+' || c == '=') {
        zoom_in();
    } else if (c == '-') {
        zoom_out();
    } else if (c == '0') {
        zoom_fit();
    } else if (c == '1') {
        set_zoom(ZOOM_ONE);
    } else if (c == ' ') {
        open_sibling(1);
    } else if (c == 0x08) {
        open_sibling(-1);
    }
}

static void on_open(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    open_with_dialog();
}

static void on_previous(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    open_sibling(-1);
}

static void on_next(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    open_sibling(1);
}

static void on_zoom_out(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    zoom_out();
}

static void on_zoom_in(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    zoom_in();
}

static void on_fit(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    zoom_fit();
}

static void on_actual_size(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    set_zoom(ZOOM_ONE);
}

// "<width> <height> <FNV-1a 64 of the pixels, hex>" of the open image:
// lets a test check what was decoded (pixels are 0xAARRGGBB, little-endian
// in memory - the same bytes png_decode_into() wrote).
static uint32_t check_reply(char* out, uint32_t cap) {
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t* p = (const uint8_t*) g_pixels;
    uint64_t n = g_pixels != NULL ? (uint64_t) g_width * g_height * 4 : 0;
    for (uint64_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    char text[64];
    uint32_t k = 0;
    uint32_t dims[2] = {g_width, g_height};
    for (int d = 0; d < 2; d++) {
        char digits[12];
        int nd = 0;
        uint32_t v = dims[d];
        do {
            digits[nd++] = (char) ('0' + v % 10);
            v /= 10;
        } while (v != 0);
        while (nd > 0) {
            text[k++] = digits[--nd];
        }
        text[k++] = ' ';
    }
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint32_t nib = (uint32_t) (h >> shift) & 15;
        text[k++] = (char) (nib < 10 ? '0' + nib : 'a' + nib - 10);
    }
    uint32_t len = k < cap ? k : cap;
    for (uint32_t i = 0; i < len; i++) {
        out[i] = text[i];
    }
    return len;
}

// "open <path>" from another app: "ok" or "err". "check": see check_reply.
static void on_message(gt_app* app, const uint8_t* msg, uint32_t len, int sender_process, uint8_t* reply,
                       uint32_t* reply_len) {
    (void) app;
    (void) sender_process;
    if (len == 5 && msg[0] == 'c' && msg[1] == 'h' && msg[2] == 'e' && msg[3] == 'c' && msg[4] == 'k') {
        *reply_len = check_reply((char*) reply, *reply_len);
        return;
    }
    bool ok = false;
    if (len > 5 && msg[0] == 'o' && msg[1] == 'p' && msg[2] == 'e' && msg[3] == 'n' && msg[4] == ' ') {
        char path[PATH_MAX_LEN];
        uint32_t n = len - 5 < PATH_MAX_LEN - 1 ? len - 5 : PATH_MAX_LEN - 1;
        for (uint32_t i = 0; i < n; i++) {
            path[i] = (char) msg[5 + i];
        }
        path[n] = '\0';
        ok = open_image(path);
        gt_window_activate(g_window->id, true);
    }
    const char* answer = ok ? "ok" : "err";
    uint32_t n = length_of(answer);
    if (n > *reply_len) {
        n = *reply_len;
    }
    for (uint32_t i = 0; i < n; i++) {
        reply[i] = (uint8_t) answer[i];
    }
    *reply_len = n;
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "viewer");
    gt_app_on_message(&g_app, on_message);
    g_window = gt_app_window_create(&g_app, "Image Viewer", WINDOW_W, WINDOW_H);
    if (g_window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(g_window, GT_ICON_IMAGE);
    gt_widget* root = gt_app_window_root(g_window);
    gt_widget* toolbar = gt_row(root);
    gt_button(toolbar, "Open", on_open, NULL);
    gt_button(toolbar, "Previous", on_previous, NULL);
    gt_button(toolbar, "Next", on_next, NULL);
    gt_widget* gap = gt_label(toolbar, "");
    gt_widget_stretch(gap);
    gt_button(toolbar, "Zoom out", on_zoom_out, NULL);
    gt_button(toolbar, "Zoom in", on_zoom_in, NULL);
    gt_button(toolbar, "Fit", on_fit, NULL);
    gt_button(toolbar, "1:1", on_actual_size, NULL);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, canvas_drag, NULL);
    g_status = gt_label(root, "No image open.");
    gt_app_window_show(g_window);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
