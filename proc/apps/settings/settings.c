// Settings (Faza II point 30): screen resolution, wallpaper, and a page
// about the system. Built on the application framework (gui_toolkit/
// app.h) - one canvas with a sidebar of pages.
//
// Saved state:
//   /system/display.cfg  - two uint32 (width, height); the desktop shell
//                          applies it at boot. Changed modes apply live.
//   /system/settings.cfg - one uint32 wallpaper color; absent = the
//                          default wallpaper image. The desktop shell
//                          follows it while Settings runs.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 640
#define WINDOW_H 460

#define DISPLAY_PATH "/system/display.cfg"
#define DISPLAY_NAME "display.cfg"  // gt_fs_delete takes the MiniFS-relative name
#define WALLPAPER_PATH "/system/settings.cfg"
#define WALLPAPER_NAME "settings.cfg"

#define SIDEBAR_W 176
#define NAV_Y 12
#define NAV_H 40
#define CONTENT_X (SIDEBAR_W + 24)

#define BG_COLOR 0xF5F6F8u
#define SIDEBAR_COLOR 0xEAEEF3u
#define SELECTED_COLOR 0xD9E4F5u
#define ACCENT_COLOR 0x2D5A9Eu
#define TEXT_COLOR 0x1F2933u
#define DIM_COLOR 0x6B7785u
#define LINE_COLOR 0xD5DBE3u
#define BUTTON_TEXT_COLOR 0xFFFFFFu
#define DISABLED_COLOR 0xA9B4C2u

#define PAGE_DISPLAY 0
#define PAGE_WALLPAPER 1
#define PAGE_ABOUT 2
#define PAGE_COUNT 3

// Display page: the mode list (two columns) and the Apply button.
#define MODE_COUNT 11
#define MODE_ROWS 6
#define MODE_COL_W 200
#define MODE_ROW_H 30
#define MODE_Y 96
#define APPLY_Y (MODE_Y + MODE_ROWS * MODE_ROW_H + 16)
#define APPLY_W 120
#define APPLY_H 32

// Wallpaper page: tile 0 is the default image, 1.. solid colors.
#define TILE_COUNT 7
#define TILE_COLUMNS 4
#define TILE_W 90
#define TILE_H 60
#define TILE_GAP 12
#define TILE_Y 96
#define TILE_ROW_H (TILE_H + 36)

#define ABOUT_REFRESH_TICKS 50

static gt_app g_app;
static gt_widget* g_canvas;
static int g_page;

static uint32_t g_max_w;
static uint32_t g_max_h;
static uint32_t g_vram;  // bytes, 0 = unknown
static int g_mode_selected = -1;
static char g_status[64];
static bool g_status_error;

static bool g_wallpaper_custom;
static uint32_t g_wallpaper_color;

// ---- small helpers ----

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

// Appends the decimal value at out[*len].
static void append_uint(char* out, uint32_t* len, uint64_t value) {
    char digits[20];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n > 0) {
        out[(*len)++] = digits[--n];
    }
    out[*len] = '\0';
}

static void append_text(char* out, uint32_t* len, const char* text) {
    while (*text != '\0') {
        out[(*len)++] = *text++;
    }
    out[*len] = '\0';
}

static void text(int id, int32_t x, int32_t y, uint32_t size, uint32_t color, const char* s) {
    gt_window_draw_text_ttf(id, x, y, size, color, s);
}

static uint32_t text_width(uint32_t size, const char* s) {
    uint32_t width = 0;
    uint32_t line = 0;
    gt_text_measure(size, s, &width, &line);
    return width;
}

// A filled circle of radius r centered at (cx, cy).
static void fill_circle(int id, int32_t cx, int32_t cy, int32_t r, uint32_t color) {
    for (int32_t dy = -r; dy <= r; dy++) {
        int32_t dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r * r) {
            dx++;
        }
        gt_fill(id, gt_make_rect(cx - dx, cy + dy, (uint32_t) (dx * 2 + 1), 1), color);
    }
}

static void frame(int id, gt_rect r, uint32_t thickness, uint32_t color) {
    gt_fill(id, gt_make_rect(r.x, r.y, r.width, thickness), color);
    gt_fill(id, gt_make_rect(r.x, r.y + (int32_t) r.height - (int32_t) thickness, r.width, thickness), color);
    gt_fill(id, gt_make_rect(r.x, r.y, thickness, r.height), color);
    gt_fill(id, gt_make_rect(r.x + (int32_t) r.width - (int32_t) thickness, r.y, thickness, r.height), color);
}

static void set_status(const char* s, bool error) {
    copy_text(g_status, s, sizeof(g_status));
    g_status_error = error;
}

// Replaces a whole small file (gt_vfs_write only creates).
static bool save_file(char* path, char* name, void* data, uint32_t len) {
    gt_fs_delete(name);
    return gt_vfs_write(path, (uint8_t*) data, len);
}

// ---- data ----

static void mode_size(int mode, uint32_t* w, uint32_t* h) {
    switch (mode) {
    case 0: *w = 800; *h = 600; break;
    case 1: *w = 1024; *h = 768; break;
    case 2: *w = 1152; *h = 864; break;
    case 3: *w = 1280; *h = 720; break;
    case 4: *w = 1280; *h = 800; break;
    case 5: *w = 1280; *h = 1024; break;
    case 6: *w = 1360; *h = 768; break;
    case 7: *w = 1440; *h = 900; break;
    case 8: *w = 1600; *h = 900; break;
    case 9: *w = 1680; *h = 1050; break;
    default: *w = 1920; *h = 1080; break;
    }
}

static bool mode_supported(int mode) {
    uint32_t w;
    uint32_t h;
    mode_size(mode, &w, &h);
    return w <= g_max_w && h <= g_max_h && (g_vram == 0 || (uint64_t) w * h * 4 <= g_vram);
}

static bool mode_current(int mode) {
    uint32_t w;
    uint32_t h;
    mode_size(mode, &w, &h);
    return w == gt_screen_width() && h == gt_screen_height();
}

static void mode_label(int mode, char* out) {
    uint32_t w;
    uint32_t h;
    mode_size(mode, &w, &h);
    uint32_t len = 0;
    out[0] = '\0';
    append_uint(out, &len, w);
    append_text(out, &len, " x ");
    append_uint(out, &len, h);
}

static uint32_t tile_color(int tile) {
    switch (tile) {
    case 1: return 0x1A3A5Cu;  // navy - the original default color
    case 2: return 0x203A1Cu;  // forest
    case 3: return 0x3A1C1Cu;  // maroon
    case 4: return 0x2A2A2Au;  // graphite
    case 5: return 0x3B3355u;  // plum
    default: return 0x2E4A52u; // teal
    }
}

static const char* tile_name(int tile) {
    switch (tile) {
    case 0: return "Default image";
    case 1: return "Navy";
    case 2: return "Forest";
    case 3: return "Maroon";
    case 4: return "Graphite";
    case 5: return "Plum";
    default: return "Teal";
    }
}

static const char* page_name(int page) {
    switch (page) {
    case PAGE_DISPLAY: return "Display";
    case PAGE_WALLPAPER: return "Wallpaper";
    default: return "About";
    }
}

static int page_icon(int page) {
    switch (page) {
    case PAGE_DISPLAY: return GT_ICON_SYSMON;
    case PAGE_WALLPAPER: return GT_ICON_IMAGE;
    default: return GT_ICON_LOGO;
    }
}

static int selected_tile(void) {
    if (!g_wallpaper_custom) {
        return 0;
    }
    for (int tile = 1; tile < TILE_COUNT; tile++) {
        if (tile_color(tile) == g_wallpaper_color) {
            return tile;
        }
    }
    return -1;
}

static void read_wallpaper(void) {
    uint32_t color;
    g_wallpaper_custom = gt_vfs_read(WALLPAPER_PATH, (uint8_t*) &color, sizeof(color)) == (int) sizeof(color);
    g_wallpaper_color = g_wallpaper_custom ? color : 0;
}

// ---- layout ----

static gt_rect nav_rect(gt_rect area, int page) {
    return gt_make_rect(area.x + 8, area.y + NAV_Y + page * NAV_H, SIDEBAR_W - 16, NAV_H - 4);
}

static gt_rect mode_rect(gt_rect area, int mode) {
    return gt_make_rect(area.x + CONTENT_X + (mode / MODE_ROWS) * MODE_COL_W, area.y + MODE_Y + (mode % MODE_ROWS) * MODE_ROW_H,
                        MODE_COL_W - 8, MODE_ROW_H);
}

static gt_rect apply_rect(gt_rect area) {
    return gt_make_rect(area.x + CONTENT_X, area.y + APPLY_Y, APPLY_W, APPLY_H);
}

static gt_rect tile_rect(gt_rect area, int tile) {
    return gt_make_rect(area.x + CONTENT_X + (tile % TILE_COLUMNS) * (TILE_W + TILE_GAP),
                        area.y + TILE_Y + (tile / TILE_COLUMNS) * TILE_ROW_H, TILE_W, TILE_H);
}

// ---- drawing ----

static void draw_heading(int id, gt_rect area, const char* title, const char* subtitle) {
    text(id, area.x + CONTENT_X, area.y + 20, 22, TEXT_COLOR, title);
    text(id, area.x + CONTENT_X, area.y + 54, 13, DIM_COLOR, subtitle);
}

static void draw_display(int id, gt_rect area) {
    char line[48];
    uint32_t len = 0;
    line[0] = '\0';
    append_text(line, &len, "Current resolution: ");
    append_uint(line, &len, gt_screen_width());
    append_text(line, &len, " x ");
    append_uint(line, &len, gt_screen_height());
    draw_heading(id, area, "Display", line);

    for (int mode = 0; mode < MODE_COUNT; mode++) {
        gt_rect r = mode_rect(area, mode);
        bool supported = mode_supported(mode);
        int32_t cy = r.y + (int32_t) r.height / 2;
        fill_circle(id, r.x + 9, cy, 8, supported ? DIM_COLOR : DISABLED_COLOR);
        fill_circle(id, r.x + 9, cy, 7, BG_COLOR);
        if (mode == g_mode_selected) {
            fill_circle(id, r.x + 9, cy, 4, ACCENT_COLOR);
        }
        char label[32];
        mode_label(mode, label);
        uint32_t color = supported ? TEXT_COLOR : DISABLED_COLOR;
        text(id, r.x + 26, r.y + 7, 14, color, label);
        if (mode_current(mode)) {
            text(id, r.x + 26 + (int32_t) text_width(14, label) + 8, r.y + 8, 12, DIM_COLOR, "(current)");
        }
    }

    gt_rect apply = apply_rect(area);
    bool can_apply = g_mode_selected >= 0 && !mode_current(g_mode_selected);
    gt_fill(id, apply, can_apply ? ACCENT_COLOR : DISABLED_COLOR);
    const char* label = "Apply";
    text(id, apply.x + ((int32_t) APPLY_W - (int32_t) text_width(14, label)) / 2, apply.y + 8, 14, BUTTON_TEXT_COLOR,
         label);
    if (g_status[0] != '\0') {
        text(id, apply.x + APPLY_W + 16, apply.y + 9, 13, g_status_error ? 0xC0392Bu : DIM_COLOR, g_status);
    }
    text(id, area.x + CONTENT_X, apply.y + APPLY_H + 20, 12, DIM_COLOR,
         "Grayed-out modes don't fit this display adapter or its video memory.");
}

static void draw_wallpaper(int id, gt_rect area) {
    draw_heading(id, area, "Wallpaper", "Pick the desktop background. Changes apply right away.");
    int selected = selected_tile();
    for (int tile = 0; tile < TILE_COUNT; tile++) {
        gt_rect r = tile_rect(area, tile);
        if (tile == 0) {
            gt_fill(id, r, 0x0F1B2Du);
            gt_icon_draw(id, r.x + (TILE_W - 32) / 2, r.y + (TILE_H - 32) / 2, GT_ICON_LOGO, 32);
        } else {
            gt_fill(id, r, tile_color(tile));
        }
        if (tile == selected) {
            frame(id, gt_make_rect(r.x - 4, r.y - 4, r.width + 8, r.height + 8), 3, ACCENT_COLOR);
        }
        const char* name = tile_name(tile);
        text(id, r.x + ((int32_t) TILE_W - (int32_t) text_width(12, name)) / 2, r.y + TILE_H + 8, 12,
             tile == selected ? ACCENT_COLOR : TEXT_COLOR, name);
    }
}

static void about_row(int id, gt_rect area, int row, const char* key, const char* value) {
    int32_t y = area.y + 120 + row * 30;
    text(id, area.x + CONTENT_X, y, 14, DIM_COLOR, key);
    text(id, area.x + CONTENT_X + 150, y, 14, TEXT_COLOR, value);
    gt_fill(id, gt_make_rect(area.x + CONTENT_X, y + 24, area.width - CONTENT_X - 24, 1), LINE_COLOR);
}

static void draw_about(int id, gt_rect area) {
    gt_icon_draw(id, area.x + CONTENT_X, area.y + 20, GT_ICON_LOGO, 48);
    text(id, area.x + CONTENT_X + 64, area.y + 22, 22, TEXT_COLOR, "MiniC-OS");
    text(id, area.x + CONTENT_X + 64, area.y + 52, 13, DIM_COLOR, "A hand-written x86-64 operating system");

    char value[48];
    uint32_t len;

    len = 0;
    value[0] = '\0';
    append_uint(value, &len, (uint64_t) gt_cpu_count());
    about_row(id, area, 0, "Processors", value);

    uint32_t total = 0;
    uint32_t free_frames = 0;
    uint32_t files = 0;
    gt_sys_info(&total, &free_frames, &files);
    len = 0;
    value[0] = '\0';
    append_uint(value, &len, (uint64_t) (total - free_frames) * 4 / 1024);
    append_text(value, &len, " MB used of ");
    append_uint(value, &len, (uint64_t) total * 4 / 1024);
    append_text(value, &len, " MB");
    about_row(id, area, 1, "Memory", value);

    len = 0;
    value[0] = '\0';
    append_uint(value, &len, gt_screen_width());
    append_text(value, &len, " x ");
    append_uint(value, &len, gt_screen_height());
    about_row(id, area, 2, "Display", value);

    len = 0;
    value[0] = '\0';
    append_uint(value, &len, files);
    about_row(id, area, 3, "Files on disk", value);

    // The timer runs at a nominal 100 Hz.
    uint64_t seconds = gt_get_ticks() / 100;
    len = 0;
    value[0] = '\0';
    append_uint(value, &len, seconds / 3600);
    append_text(value, &len, " h ");
    append_uint(value, &len, (seconds / 60) % 60);
    append_text(value, &len, " min ");
    append_uint(value, &len, seconds % 60);
    append_text(value, &len, " s");
    about_row(id, area, 4, "Uptime", value);
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect area = w->r;
    gt_fill(id, area, BG_COLOR);
    gt_fill(id, gt_make_rect(area.x, area.y, SIDEBAR_W, area.height), SIDEBAR_COLOR);
    gt_fill(id, gt_make_rect(area.x + SIDEBAR_W, area.y, 1, area.height), LINE_COLOR);
    for (int page = 0; page < PAGE_COUNT; page++) {
        gt_rect r = nav_rect(area, page);
        if (page == g_page) {
            gt_fill(id, r, SELECTED_COLOR);
            gt_fill(id, gt_make_rect(r.x, r.y + 8, 3, r.height - 16), ACCENT_COLOR);
        }
        gt_icon_draw(id, r.x + 12, r.y + (int32_t) (r.height - 20) / 2, page_icon(page), 20);
        text(id, r.x + 42, r.y + 10, 14, TEXT_COLOR, page_name(page));
    }
    if (g_page == PAGE_DISPLAY) {
        draw_display(id, area);
    } else if (g_page == PAGE_WALLPAPER) {
        draw_wallpaper(id, area);
    } else {
        draw_about(id, area);
    }
}

// ---- actions ----

static void apply_mode(void) {
    if (g_mode_selected < 0 || mode_current(g_mode_selected)) {
        return;
    }
    uint32_t mode[2];
    mode_size(g_mode_selected, &mode[0], &mode[1]);
    if (!gt_set_screen_mode(mode[0], mode[1])) {
        set_status("This resolution isn't available.", true);
        return;
    }
    if (save_file(DISPLAY_PATH, DISPLAY_NAME, mode, sizeof(mode))) {
        set_status("Applied and saved.", false);
    } else {
        set_status("Applied, but it couldn't be saved.", true);
    }
}

static void pick_tile(int tile) {
    if (tile == 0) {
        gt_fs_delete(WALLPAPER_NAME);
    } else {
        uint32_t color = tile_color(tile);
        save_file(WALLPAPER_PATH, WALLPAPER_NAME, &color, sizeof(color));
    }
    read_wallpaper();
}

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) ctx;
    if ((buttons & 1) == 0) {
        return;
    }
    gt_rect area = gt_make_rect(0, 0, w->r.width, w->r.height);
    for (int page = 0; page < PAGE_COUNT; page++) {
        if (gt_rect_contains(nav_rect(area, page), x, y)) {
            g_page = page;
            set_status("", false);
            gt_widget_redraw(w);
            return;
        }
    }
    if (g_page == PAGE_DISPLAY) {
        for (int mode = 0; mode < MODE_COUNT; mode++) {
            if (mode_supported(mode) && gt_rect_contains(mode_rect(area, mode), x, y)) {
                g_mode_selected = mode;
                set_status("", false);
                gt_widget_redraw(w);
                return;
            }
        }
        if (gt_rect_contains(apply_rect(area), x, y)) {
            apply_mode();
            gt_widget_redraw(w);
        }
    } else if (g_page == PAGE_WALLPAPER) {
        for (int tile = 0; tile < TILE_COUNT; tile++) {
            if (gt_rect_contains(tile_rect(area, tile), x, y)) {
                pick_tile(tile);
                gt_widget_redraw(w);
                return;
            }
        }
    }
}

static void on_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_page == PAGE_ABOUT) {
        gt_widget_redraw(g_canvas);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "settings");
    gt_app_window* w = gt_app_window_create(&g_app, "Settings", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_SETTINGS);
    gt_screen_max(&g_max_w, &g_max_h);
    g_vram = gt_screen_memory();
    for (int mode = 0; mode < MODE_COUNT; mode++) {
        if (mode_current(mode)) {
            g_mode_selected = mode;
        }
    }
    read_wallpaper();
    gt_widget* root = gt_app_window_root(w);
    gt_widget_set_padding(root, 0);
    g_canvas = gt_canvas(root, canvas_draw, NULL, canvas_press, NULL, NULL);
    gt_widget_stretch(g_canvas);
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, ABOUT_REFRESH_TICKS, on_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
