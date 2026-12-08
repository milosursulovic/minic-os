// Settings (Faza II point 30): screen resolution, wallpaper, date and
// time, mouse, and a page about the system. Built on the application
// framework (gui_toolkit/app.h) - one canvas with a sidebar of pages.
//
// Saved state:
//   /system/display.cfg  - two uint32 (width, height); the desktop shell
//                          applies it at boot. Changed modes apply live.
//   /system/settings.cfg - one uint32 wallpaper color; absent = the
//                          default wallpaper image. The desktop shell
//                          follows it while Settings runs.
//   /system/clock.cfg    - time zone and clock format (gui_toolkit/
//                          clock.h); the taskbar clock follows it too.
//   /system/mouse.cfg    - pointer speed level (gui_toolkit/input.h),
//                          applied right away and by the desktop at boot.
//   /system/sound.cfg    - master volume and mute (gui_toolkit/audio.h),
//                          applied right away and by the desktop at boot.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 700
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
#define PAGE_DATETIME 2
#define PAGE_MOUSE 3
#define PAGE_SOUND 4
#define PAGE_ABOUT 5
#define PAGE_COUNT 6

// Sound page: the volume slider, mute box, meters and test button.
#define VOLUME_Y 112
#define VOLUME_W 300
#define VOLUME_H 24
#define MUTE_Y (VOLUME_Y + 40)
#define METER_Y (MUTE_Y + 56)
#define METER_W 300
#define METER_H 10
#define TEST_Y (METER_Y + 80)
#define TEST_W 150
#define CHIME_RATE 22050
#define CHIME_NOTE_SAMPLES 6615  // 0.3 s
#define METER_REFRESH_TICKS 5

// Date & Time page: the zone list (two columns) and the clock format.
#define ZONE_COUNT 15
#define ZONE_ROWS 8
#define ZONE_COL_W 236
#define ZONE_ROW_H 26
#define ZONE_Y 112
#define FORMAT_Y (ZONE_Y + ZONE_ROWS * ZONE_ROW_H + 40)
#define FORMAT_W 200

// Mouse page: one segment per speed level.
#define SPEED_Y 104
#define SPEED_W 88
#define SPEED_H 34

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

static gt_clock_cfg g_clock;
static uint32_t g_speed = GT_MOUSE_SPEED_DEFAULT;

static gt_audio_info g_audio;
static int g_chime_stream = -1;
static int g_recorder = -1;
static bool g_dragging_volume;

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

// Time zones: standard offset from UTC in minutes, and the summer-time rule.
static int32_t zone_offset(int zone) {
    switch (zone) {
    case 0: return 0;
    case 1: return 0;
    case 2: return 60;
    case 3: return 120;
    case 4: return 180;
    case 5: return 240;
    case 6: return 330;
    case 7: return 480;
    case 8: return 540;
    case 9: return 600;
    case 10: return -180;
    case 11: return -300;
    case 12: return -360;
    case 13: return -420;
    default: return -480;
    }
}

static uint32_t zone_dst(int zone) {
    switch (zone) {
    case 1: case 2: case 3: return GT_DST_EU;
    case 11: case 12: case 13: case 14: return GT_DST_US;
    default: return GT_DST_NONE;
    }
}

static const char* zone_name(int zone) {
    switch (zone) {
    case 0: return "UTC";
    case 1: return "London, Lisbon";
    case 2: return "Belgrade, Berlin, Paris";
    case 3: return "Athens, Helsinki, Kyiv";
    case 4: return "Istanbul, Moscow";
    case 5: return "Dubai";
    case 6: return "New Delhi";
    case 7: return "Beijing, Singapore";
    case 8: return "Tokyo, Seoul";
    case 9: return "Brisbane";
    case 10: return "Sao Paulo";
    case 11: return "New York";
    case 12: return "Chicago";
    case 13: return "Denver";
    default: return "Los Angeles";
    }
}

static int current_zone(void) {
    for (int zone = 0; zone < ZONE_COUNT; zone++) {
        if (zone_offset(zone) == g_clock.offset_minutes && zone_dst(zone) == g_clock.dst) {
            return zone;
        }
    }
    return -1;
}

static const char* speed_name(uint32_t level) {
    switch (level) {
    case 1: return "Slowest";
    case 2: return "Slow";
    case 3: return "Normal";
    case 4: return "Fast";
    default: return "Fastest";
    }
}

static const char* page_name(int page) {
    switch (page) {
    case PAGE_DISPLAY: return "Display";
    case PAGE_WALLPAPER: return "Wallpaper";
    case PAGE_DATETIME: return "Date & Time";
    case PAGE_MOUSE: return "Mouse";
    case PAGE_SOUND: return "Sound";
    default: return "About";
    }
}

static int page_icon(int page) {
    switch (page) {
    case PAGE_DISPLAY: return GT_ICON_SYSMON;
    case PAGE_WALLPAPER: return GT_ICON_IMAGE;
    case PAGE_DATETIME: return GT_ICON_TASKMGR;
    case PAGE_MOUSE: return GT_ICON_DEVICES;
    case PAGE_SOUND: return GT_ICON_SYSMON;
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

static gt_rect zone_rect(gt_rect area, int zone) {
    return gt_make_rect(area.x + CONTENT_X + (zone / ZONE_ROWS) * ZONE_COL_W, area.y + ZONE_Y + (zone % ZONE_ROWS) * ZONE_ROW_H,
                        ZONE_COL_W - 8, ZONE_ROW_H);
}

static gt_rect format_rect(gt_rect area, int hour12) {
    return gt_make_rect(area.x + CONTENT_X + hour12 * FORMAT_W, area.y + FORMAT_Y, FORMAT_W - 8, ZONE_ROW_H);
}

static gt_rect volume_rect(gt_rect area) {
    return gt_make_rect(area.x + CONTENT_X, area.y + VOLUME_Y, VOLUME_W, VOLUME_H);
}

static gt_rect mute_rect(gt_rect area) {
    return gt_make_rect(area.x + CONTENT_X, area.y + MUTE_Y, 120, 24);
}

static gt_rect test_rect(gt_rect area) {
    return gt_make_rect(area.x + CONTENT_X, area.y + TEST_Y, TEST_W, APPLY_H);
}

static gt_rect speed_rect(gt_rect area, uint32_t level) {
    return gt_make_rect(area.x + CONTENT_X + (int32_t) (level - 1) * SPEED_W, area.y + SPEED_Y, SPEED_W, SPEED_H);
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

// A radio button: ring, dot when on, label.
static void radio(int id, gt_rect r, bool on, const char* label) {
    int32_t cy = r.y + (int32_t) r.height / 2;
    fill_circle(id, r.x + 9, cy, 8, DIM_COLOR);
    fill_circle(id, r.x + 9, cy, 7, BG_COLOR);
    if (on) {
        fill_circle(id, r.x + 9, cy, 4, ACCENT_COLOR);
    }
    text(id, r.x + 26, r.y + 5, 13, TEXT_COLOR, label);
}

// "+01:00" for an offset in minutes.
static void format_offset(int32_t minutes, char* out) {
    uint32_t a = (uint32_t) (minutes < 0 ? -minutes : minutes);
    out[0] = minutes < 0 ? '-' : '+';
    gt_clock_put2(&out[1], a / 60);
    out[3] = ':';
    gt_clock_put2(&out[4], a % 60);
    out[6] = '\0';
}

static void draw_datetime(int id, gt_rect area) {
    char line[64];
    uint32_t len = 0;
    line[0] = '\0';
    gt_datetime now;
    if (gt_clock_now(&g_clock, &now)) {
        char t[12];
        char d[12];
        gt_clock_format_time(&g_clock, &now, t);
        gt_clock_format_date(&now, d);
        append_text(line, &len, "Now: ");
        append_text(line, &len, t);
        append_text(line, &len, ", ");
        append_text(line, &len, d);
        if (gt_clock_dst_at(&g_clock, gt_days_from_civil(now.year, now.month, now.day) * 1440)) {
            append_text(line, &len, " (summer time)");
        }
    } else {
        append_text(line, &len, "The time service isn't answering.");
    }
    draw_heading(id, area, "Date & Time", line);

    text(id, area.x + CONTENT_X, area.y + ZONE_Y - 24, 14, TEXT_COLOR, "Time zone");
    int selected = current_zone();
    for (int zone = 0; zone < ZONE_COUNT; zone++) {
        char label[48];
        format_offset(zone_offset(zone), label);
        uint32_t n = 6;
        append_text(label, &n, "  ");
        append_text(label, &n, zone_name(zone));
        radio(id, zone_rect(area, zone), zone == selected, label);
    }
    text(id, area.x + CONTENT_X, area.y + FORMAT_Y - 24, 14, TEXT_COLOR, "Clock");
    radio(id, format_rect(area, 0), g_clock.hour12 == 0, "24-hour (20:05)");
    radio(id, format_rect(area, 1), g_clock.hour12 == 1, "12-hour (8:05 PM)");
}

static void draw_meter(int id, gt_rect area, int32_t y, const char* label, uint32_t peak) {
    text(id, area.x + CONTENT_X, area.y + y - 22, 13, DIM_COLOR, label);
    gt_rect bar = gt_make_rect(area.x + CONTENT_X, area.y + y, METER_W, METER_H);
    gt_fill(id, bar, LINE_COLOR);
    uint32_t w = peak * METER_W / 32767;
    if (w > 0) {
        gt_fill(id, gt_make_rect(bar.x, bar.y, w > METER_W ? METER_W : w, METER_H), peak > 30000 ? 0xC0392Bu : 0x2E9E5Bu);
    }
}

static void draw_sound(int id, gt_rect area) {
    gt_audio_get_info(&g_audio);
    if (!g_audio.present) {
        draw_heading(id, area, "Sound", "No sound card was found.");
        return;
    }
    char line[80];
    uint32_t len = 0;
    line[0] = '\0';
    append_text(line, &len, "Output: ");
    append_text(line, &len, g_audio.output_name);
    append_text(line, &len, "    Input: ");
    append_text(line, &len, g_audio.has_input ? g_audio.input_name : "none");
    draw_heading(id, area, "Sound", line);

    text(id, area.x + CONTENT_X, area.y + VOLUME_Y - 24, 14, TEXT_COLOR, "Volume");
    gt_rect track = volume_rect(area);
    int32_t mid = track.y + VOLUME_H / 2;
    gt_fill(id, gt_make_rect(track.x, mid - 2, VOLUME_W, 4), LINE_COLOR);
    uint32_t filled = g_audio.master_volume * VOLUME_W / GT_AUDIO_VOLUME_MAX;
    uint32_t knob_color = g_audio.muted ? DISABLED_COLOR : ACCENT_COLOR;
    gt_fill(id, gt_make_rect(track.x, mid - 2, filled, 4), knob_color);
    fill_circle(id, track.x + (int32_t) filled, mid, 8, knob_color);
    char value[16];
    uint32_t vlen = 0;
    value[0] = '\0';
    append_uint(value, &vlen, g_audio.master_volume);
    append_text(value, &vlen, "%");
    text(id, track.x + VOLUME_W + 20, track.y + 3, 14, TEXT_COLOR, value);

    gt_rect mute = mute_rect(area);
    gt_fill(id, gt_make_rect(mute.x, mute.y + 4, 16, 16), g_audio.muted ? ACCENT_COLOR : BG_COLOR);
    frame(id, gt_make_rect(mute.x, mute.y + 4, 16, 16), 1, g_audio.muted ? ACCENT_COLOR : DIM_COLOR);
    text(id, mute.x + 26, mute.y + 4, 13, TEXT_COLOR, "Mute");

    draw_meter(id, area, METER_Y, "Output level", g_audio.output_peak);
    if (g_audio.has_input) {
        draw_meter(id, area, METER_Y + 44, "Input level (microphone)", g_audio.input_peak);
    }
    gt_rect test = test_rect(area);
    gt_fill(id, test, ACCENT_COLOR);
    const char* label = "Play test sound";
    text(id, test.x + ((int32_t) TEST_W - (int32_t) text_width(14, label)) / 2, test.y + 8, 14, BUTTON_TEXT_COLOR, label);
}

static void draw_mouse(int id, gt_rect area) {
    draw_heading(id, area, "Mouse", "Pointer speed. Changes apply right away.");
    for (uint32_t level = GT_MOUSE_SPEED_MIN; level <= GT_MOUSE_SPEED_MAX; level++) {
        gt_rect r = speed_rect(area, level);
        bool on = level == g_speed;
        gt_fill(id, r, on ? ACCENT_COLOR : SIDEBAR_COLOR);
        frame(id, r, 1, on ? ACCENT_COLOR : LINE_COLOR);
        const char* name = speed_name(level);
        text(id, r.x + ((int32_t) SPEED_W - (int32_t) text_width(13, name)) / 2, r.y + 9, 13,
             on ? BUTTON_TEXT_COLOR : TEXT_COLOR, name);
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
    } else if (g_page == PAGE_DATETIME) {
        draw_datetime(id, area);
    } else if (g_page == PAGE_MOUSE) {
        draw_mouse(id, area);
    } else if (g_page == PAGE_SOUND) {
        draw_sound(id, area);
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

static void save_clock(void) {
    save_file(GT_CLOCK_PATH, GT_CLOCK_NAME, &g_clock, sizeof(g_clock));
}

static void pick_speed(uint32_t level) {
    if (gt_mouse_set_speed(level)) {
        g_speed = level;
        save_file(GT_MOUSE_PATH, GT_MOUSE_NAME, &level, sizeof(level));
    }
}

static void save_sound(void) {
    uint32_t saved[2];
    saved[0] = g_audio.master_volume;
    saved[1] = g_audio.muted;
    gt_audio_set_master(saved[0], saved[1] != 0);
    save_file(GT_AUDIO_SOUND_PATH, GT_AUDIO_SOUND_NAME, saved, sizeof(saved));
}

static void set_volume_at(gt_rect area, int32_t x) {
    int32_t rel = x - area.x - CONTENT_X;
    rel = rel < 0 ? 0 : (rel > VOLUME_W ? VOLUME_W : rel);
    g_audio.master_volume = (uint32_t) rel * GT_AUDIO_VOLUME_MAX / VOLUME_W;
    gt_audio_set_master(g_audio.master_volume, g_audio.muted != 0);
}

// sin/cos-free tones: the oscillator y[n] = c*y[n-1] - y[n-2] with
// c = 2*cos(2*pi*f/rate) (Q14), cos from its Taylor series - integer only
// (apps build with -mgeneral-regs-only: no floating point).
static int32_t cos_q14(uint32_t freq, uint32_t rate) {
    // x = 2*pi*f/rate in Q14 (pi ~ 51472/16384).
    int64_t x = (int64_t) freq * 2 * 51472 / rate;
    int64_t x2 = x * x >> 14;
    int64_t x4 = x2 * x2 >> 14;
    int64_t x6 = x4 * x2 >> 14;
    return (int32_t) (16384 - x2 / 2 + x4 / 24 - x6 / 720);
}

static void tone(int16_t* out, uint32_t count, uint32_t freq) {
    int32_t c = 2 * cos_q14(freq, CHIME_RATE);
    // y[-1] = 0, y[0] = A*sin(w) ~ start of a sine of amplitude A.
    int64_t prev = 0;
    int64_t cur = 0;
    int64_t amplitude = 12000;
    // sin(w) from cos(w): sqrt-free for small w, sin ~ w - w^3/6.
    int64_t w = (int64_t) freq * 2 * 51472 / CHIME_RATE;
    cur = amplitude * (w - (w * w >> 14) * w / 6 / 16384) >> 14;
    for (uint32_t i = 0; i < count; i++) {
        int64_t next = (c * cur >> 14) - prev;
        prev = cur;
        cur = next;
        // A short fade in and a linear fade out: no clicks.
        int64_t env = i < 200 ? (int64_t) i * 256 / 200 : (int64_t) (count - i) * 256 / count;
        out[i] = (int16_t) (prev * env / 256);
    }
}

static void play_test_sound(void) {
    static int16_t chime[2 * CHIME_NOTE_SAMPLES];
    tone(chime, CHIME_NOTE_SAMPLES, 660);
    tone(&chime[CHIME_NOTE_SAMPLES], CHIME_NOTE_SAMPLES, 880);
    if (g_chime_stream < 0) {
        g_chime_stream = gt_audio_open(CHIME_RATE, 1, 16);
    }
    if (g_chime_stream >= 0) {
        gt_audio_flush(g_chime_stream);
        gt_audio_write(g_chime_stream, chime, sizeof(chime));
    }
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
    } else if (g_page == PAGE_DATETIME) {
        for (int zone = 0; zone < ZONE_COUNT; zone++) {
            if (gt_rect_contains(zone_rect(area, zone), x, y)) {
                g_clock.offset_minutes = zone_offset(zone);
                g_clock.dst = zone_dst(zone);
                save_clock();
                gt_widget_redraw(w);
                return;
            }
        }
        for (int hour12 = 0; hour12 < 2; hour12++) {
            if (gt_rect_contains(format_rect(area, hour12), x, y)) {
                g_clock.hour12 = (uint32_t) hour12;
                save_clock();
                gt_widget_redraw(w);
                return;
            }
        }
    } else if (g_page == PAGE_SOUND && g_audio.present) {
        gt_rect track = volume_rect(area);
        if (x >= track.x - 10 && x <= track.x + VOLUME_W + 10 && y >= track.y && y < track.y + VOLUME_H) {
            g_dragging_volume = true;
            set_volume_at(area, x);
            save_sound();
            gt_widget_redraw(w);
            return;
        }
        if (gt_rect_contains(mute_rect(area), x, y)) {
            g_audio.muted = !g_audio.muted;
            save_sound();
            gt_widget_redraw(w);
            return;
        }
        if (gt_rect_contains(test_rect(area), x, y)) {
            play_test_sound();
            return;
        }
    } else if (g_page == PAGE_MOUSE) {
        for (uint32_t level = GT_MOUSE_SPEED_MIN; level <= GT_MOUSE_SPEED_MAX; level++) {
            if (gt_rect_contains(speed_rect(area, level), x, y)) {
                pick_speed(level);
                gt_widget_redraw(w);
                return;
            }
        }
    }
}

static void canvas_drag(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) y;
    (void) ctx;
    if (g_page != PAGE_SOUND || !g_dragging_volume) {
        return;
    }
    if ((buttons & 1) == 0) {
        g_dragging_volume = false;
        save_sound();
        return;
    }
    set_volume_at(gt_make_rect(0, 0, w->r.width, w->r.height), x);
    gt_widget_redraw(w);
}

// The meters: redrawn often while the Sound page shows. Reading the
// recorder keeps the input flowing (its peak is what the meter shows).
static void on_meter_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_page != PAGE_SOUND) {
        return;
    }
    if (g_recorder < 0 && g_audio.has_input) {
        g_recorder = gt_audio_record_open();
    }
    if (g_recorder >= 0) {
        static uint8_t discard[4096];
        while (gt_audio_record_read(g_recorder, discard, sizeof(discard)) > 0) {
        }
    }
    if (g_dragging_volume) {
        return;  // the drag redraws by itself
    }
    gt_widget_redraw(g_canvas);
}

static void on_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_page == PAGE_ABOUT || g_page == PAGE_DATETIME) {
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
    gt_clock_load(&g_clock);
    g_speed = gt_mouse_speed();
    gt_widget* root = gt_app_window_root(w);
    gt_widget_set_padding(root, 0);
    g_canvas = gt_canvas(root, canvas_draw, NULL, canvas_press, canvas_drag, NULL);
    gt_widget_stretch(g_canvas);
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, ABOUT_REFRESH_TICKS, on_timer, NULL);
    gt_app_add_timer(&g_app, METER_REFRESH_TICKS, on_meter_timer, NULL);
    gt_audio_get_info(&g_audio);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
