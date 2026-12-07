// The desktop shell (Faza II point 22): the wallpaper, a taskbar with a
// start button, one button per open window and a clock, the start menu,
// and notification toasts. Auto-spawned by kmain.c at boot (Mechanism A -
// a fixed blob linked into kernel.elf, not a runtime-registered service).
//
// Follows the screen mode: /system/display.cfg (written by Settings) is
// applied once at boot, and whenever the mode changes later the wallpaper
// and taskbar are re-fitted to the new size.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WALLPAPER_COLOR 0x001A3A5Cu

#define TASKBAR_HEIGHT 40
#define START_WIDTH 48
#define BUTTONS_X 56
#define BUTTON_MAX_WIDTH 200
#define BUTTON_GAP 4
#define MAX_BUTTONS 32

#define BAR_COLOR 0x1B202Au
#define BAR_LINE_COLOR 0x2C3444u
#define HOVER_COLOR 0x2A3242u
#define ACTIVE_COLOR 0x34405Au
#define BUTTON_COLOR 0x232A36u
#define ACCENT_COLOR 0x4C8DF6u
#define TEXT_COLOR 0xF2F5F9u
#define DIM_TEXT_COLOR 0x9AA6B8u

// Start menu: a header with the user, a 4-column grid of the apps
// (syscall 41's ids, in order), and a footer with the power buttons.
#define APP_COUNT 11
#define APP_SETTINGS 2
#define MENU_COLUMNS 4
#define MENU_PAD 16
#define CELL_WIDTH 104
#define CELL_HEIGHT 88
#define MENU_WIDTH (MENU_PAD * 2 + MENU_COLUMNS * CELL_WIDTH)
#define MENU_HEADER 64
#define MENU_GRID_Y 100
#define MENU_ROWS ((APP_COUNT + MENU_COLUMNS - 1) / MENU_COLUMNS)
#define MENU_FOOTER_Y (MENU_GRID_Y + MENU_ROWS * CELL_HEIGHT + 8)
#define MENU_FOOTER 52
#define MENU_HEIGHT (MENU_FOOTER_Y + MENU_FOOTER)
#define MENU_BG 0x222936u
#define MENU_FOOTER_BG 0x1A1F29u
#define MENU_BORDER 0x3A4558u
#define POWER_BUTTON_HEIGHT 32
#define SHUTDOWN_WIDTH 120
#define RESTART_WIDTH 108

// Menu hit-test results besides an app index.
#define ITEM_NONE (-1)
#define ITEM_SHUTDOWN 100
#define ITEM_RESTART 101

// Taskbar hit-test results besides a window button index.
#define HOT_NONE (-2)
#define HOT_START (-1)

#define TOAST_WIDTH 320
#define TOAST_HEIGHT 64
#define TOAST_TICKS 300

// How often (in ticks) the window list and screen size, and the clock,
// are re-read. The mouse is polled every tick.
#define LIST_INTERVAL 10
#define CLOCK_INTERVAL 50

static uint32_t g_sw;
static uint32_t g_sh;
static int g_wallpaper = -1;
static int g_bar = -1;
static int g_menu = -1;
static int g_toast = -1;
static uint64_t g_toast_until;
static uint32_t g_wallpaper_color = WALLPAPER_COLOR;
static bool g_has_saved_color;

static gt_window_info g_list[MAX_BUTTONS];
static int g_list_count;
static uint64_t g_list_hash;
static gt_window_info g_scratch;
static int32_t g_button_w;
static int32_t g_clock_x;

static int g_bar_hot = HOT_NONE;
static int g_menu_hot = ITEM_NONE;
static int g_app_pid[APP_COUNT];

static char g_time_text[8];
static char g_date_text[12];

// ---- small helpers ----

static uint32_t text_width(uint32_t size, const char* text) {
    uint32_t width = 0;
    uint32_t line = 0;
    if (!gt_text_measure(size, text, &width, &line)) {
        return 0;
    }
    return width;
}

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static bool same_text(const char* a, const char* b) {
    uint32_t i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        i++;
    }
    return a[i] == b[i];
}

// `text` cut down (on a UTF-8 character boundary) with "..." until it
// fits max_width at size.
static void fit_text(char* out, uint32_t out_max, const char* text, uint32_t size, uint32_t max_width) {
    copy_text(out, text, out_max);
    if (text_width(size, out) <= max_width) {
        return;
    }
    uint32_t len = 0;
    while (out[len] != '\0') {
        len++;
    }
    while (len > 0) {
        len--;
        while (len > 0 && ((uint8_t) out[len] & 0xC0) == 0x80) {
            len--;
        }
        if (len + 4 > out_max) {
            continue;
        }
        out[len] = '.';
        out[len + 1] = '.';
        out[len + 2] = '.';
        out[len + 3] = '\0';
        if (text_width(size, out) <= max_width) {
            return;
        }
    }
    out[0] = '\0';
}

static void text_centered(int id, int32_t x, int32_t y, uint32_t width, uint32_t size, uint32_t color,
                          const char* text) {
    char fitted[48];
    fit_text(fitted, sizeof(fitted), text, size, width);
    int32_t w = (int32_t) text_width(size, fitted);
    gt_window_draw_text_ttf(id, x + ((int32_t) width - w) / 2, y, size, color, fitted);
}

// A switch, not a static table: a table of string pointers needs 64-bit
// absolute relocations the ELF32 build container can't represent.
static const char* app_name(int app) {
    switch (app) {
    case 0: return "Terminal";
    case 1: return "Files";
    case 2: return "Settings";
    case 3: return "Devices";
    case 4: return "Services";
    case 5: return "Wi-Fi";
    case 6: return "Editor";
    case 7: return "Calculator";
    case 8: return "Task Manager";
    case 9: return "System Monitor";
    default: return "Image Viewer";
    }
}

// The editor and the calculator open a new window each time; the rest
// bring their running window back instead of starting a second copy.
static bool app_multi_instance(int app) {
    return app == 6 || app == 7;
}

// ---- clock (Europe/Belgrade: CET, CEST from the last Sunday of March to
// the last Sunday of October, both switches at 01:00 UTC; the RTC runs on
// UTC) ----

static uint32_t days_in_month(uint32_t month, uint32_t year) {
    switch (month) {
    case 2: return (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 29 : 28;
    case 4: case 6: case 9: case 11: return 30;
    default: return 31;
    }
}

// 0 = Sunday (Sakamoto's method).
static uint32_t weekday(uint32_t year, uint32_t month, uint32_t day) {
    uint32_t t;
    switch (month) {
    case 1: t = 0; break;
    case 2: t = 3; break;
    case 3: t = 2; break;
    case 4: t = 5; break;
    case 5: t = 0; break;
    case 6: t = 3; break;
    case 7: t = 5; break;
    case 8: t = 1; break;
    case 9: t = 4; break;
    case 10: t = 6; break;
    case 11: t = 2; break;
    default: t = 4; break;
    }
    if (month < 3) {
        year--;
    }
    return (year + year / 4 - year / 100 + year / 400 + t + day) % 7;
}

static uint32_t last_sunday(uint32_t year, uint32_t month) {
    uint32_t last = days_in_month(month, year);
    return last - weekday(year, month, last);
}

static bool summer_time(uint32_t year, uint32_t month, uint32_t day, uint32_t hour) {
    // (month, day, hour) as one comparable number.
    uint32_t now = month * 10000 + day * 100 + hour;
    uint32_t start = 3 * 10000 + last_sunday(year, 3) * 100 + 1;
    uint32_t end = 10 * 10000 + last_sunday(year, 10) * 100 + 1;
    return now >= start && now < end;
}

static void put2(char* out, uint32_t value) {
    out[0] = (char) ('0' + (value / 10) % 10);
    out[1] = (char) ('0' + value % 10);
}

// Re-reads the time service; true if the shown text changed.
static bool update_clock(void) {
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t day8;
    uint8_t month8;
    uint16_t year16;
    if (!gt_get_time(&hour, &minute, &second) || !gt_get_date(&day8, &month8, &year16)) {
        return false;
    }
    uint32_t day = day8;
    uint32_t month = month8;
    uint32_t year = year16;
    uint32_t h = hour + (summer_time(year, month, day, hour) ? 2 : 1);
    if (h >= 24) {
        h -= 24;
        day++;
        if (day > days_in_month(month, year)) {
            day = 1;
            month++;
            if (month > 12) {
                month = 1;
                year++;
            }
        }
    }
    char time_text[8];
    put2(&time_text[0], h);
    time_text[2] = ':';
    put2(&time_text[3], minute);
    time_text[5] = '\0';
    char date_text[12];
    put2(&date_text[0], day);
    date_text[2] = '.';
    put2(&date_text[3], month);
    date_text[5] = '.';
    put2(&date_text[6], year / 100);
    put2(&date_text[8], year % 100);
    date_text[10] = '\0';
    bool changed = !same_text(time_text, g_time_text) || !same_text(date_text, g_date_text);
    copy_text(g_time_text, time_text, sizeof(g_time_text));
    copy_text(g_date_text, date_text, sizeof(g_date_text));
    return changed;
}

// ---- window list ----

// Re-reads every titled window; true if anything the taskbar shows
// changed (order, title, state, icon).
static bool refresh_list(void) {
    uint64_t hash = 1469598103934665603ull;
    int count = 0;
    for (int slot = 0; count < MAX_BUTTONS; slot++) {
        int r = gt_window_list(slot, &g_scratch);
        if (r < 0) {
            break;
        }
        if (r == 0) {
            continue;
        }
        g_list[count] = g_scratch;
        count++;
        const uint8_t* bytes = (const uint8_t*) &g_scratch;
        for (uint32_t i = 0; i < sizeof(g_scratch); i++) {
            hash = (hash ^ bytes[i]) * 1099511628211ull;
        }
    }
    hash ^= (uint64_t) count;
    bool changed = hash != g_list_hash || count != g_list_count;
    g_list_count = count;
    g_list_hash = hash;
    return changed;
}

// ---- taskbar ----

static void layout_bar(void) {
    uint32_t tw = text_width(15, g_time_text);
    uint32_t dw = text_width(12, g_date_text);
    uint32_t clock_w = (tw > dw ? tw : dw) + 24;
    g_clock_x = (int32_t) g_sw - (int32_t) clock_w;
    int32_t avail = g_clock_x - 8 - BUTTONS_X;
    g_button_w = BUTTON_MAX_WIDTH;
    if (g_list_count > 0) {
        int32_t each = (avail - BUTTON_GAP * (g_list_count - 1)) / g_list_count;
        if (each < g_button_w) {
            g_button_w = each;
        }
    }
    if (g_button_w < 40) {
        g_button_w = 40;
    }
}

static void draw_bar(void) {
    layout_bar();
    int id = g_bar;
    gt_batch_begin(id);
    gt_fill(id, gt_make_rect(0, 0, g_sw, TASKBAR_HEIGHT), BAR_COLOR);
    gt_fill(id, gt_make_rect(0, 0, g_sw, 1), BAR_LINE_COLOR);

    uint32_t start_bg = g_menu >= 0 ? ACTIVE_COLOR : (g_bar_hot == HOT_START ? HOVER_COLOR : BAR_COLOR);
    gt_fill(id, gt_make_rect(0, 1, START_WIDTH, TASKBAR_HEIGHT - 1), start_bg);
    gt_icon_draw(id, (START_WIDTH - 28) / 2, (TASKBAR_HEIGHT - 28) / 2, GT_ICON_LOGO, 28);

    for (int i = 0; i < g_list_count; i++) {
        int32_t x = BUTTONS_X + i * (g_button_w + BUTTON_GAP);
        if (x + g_button_w > g_clock_x) {
            break;
        }
        gt_window_info* w = &g_list[i];
        bool minimized = (w->flags & GT_WINDOW_INFO_MINIMIZED) != 0;
        bool active = (w->flags & GT_WINDOW_INFO_FOCUSED) != 0 && !minimized;
        uint32_t bg = active ? ACTIVE_COLOR : (g_bar_hot == i ? HOVER_COLOR : BUTTON_COLOR);
        gt_fill(id, gt_make_rect(x, 4, (uint32_t) g_button_w, 32), bg);
        if (active) {
            gt_fill(id, gt_make_rect(x, 34, (uint32_t) g_button_w, 2), ACCENT_COLOR);
        }
        if (w->flags & GT_WINDOW_INFO_HAS_ICON) {
            // icon sits at a 4-byte-aligned offset of the packed record.
            const uint32_t* icon = (const uint32_t*) ((const uint8_t*) w + offsetof(gt_window_info, icon));
            gt_window_blit(id, x + 8, 12, GT_WINDOW_ICON_SIZE, GT_WINDOW_ICON_SIZE, icon);
        } else {
            gt_icon_draw(id, x + 8, 12, GT_ICON_APP, 16);
        }
        if (g_button_w > 40) {
            char title[GT_WINDOW_TITLE_MAX];
            fit_text(title, sizeof(title), w->title[0] ? w->title : "Window", 13, (uint32_t) g_button_w - 38);
            gt_window_draw_text_ttf(id, x + 30, 11, 13, minimized ? DIM_TEXT_COLOR : TEXT_COLOR, title);
        }
    }

    uint32_t clock_w = g_sw - (uint32_t) g_clock_x;
    text_centered(id, g_clock_x, 4, clock_w, 15, TEXT_COLOR, g_time_text);
    text_centered(id, g_clock_x, 22, clock_w, 12, DIM_TEXT_COLOR, g_date_text);
    gt_batch_end(id);
}

// HOT_START, a window button index, or HOT_NONE, for a point in the
// taskbar's own coordinates.
static int bar_hit(int32_t x, int32_t y) {
    if (x < START_WIDTH) {
        return HOT_START;
    }
    if (y < 4 || y >= 36) {
        return HOT_NONE;
    }
    for (int i = 0; i < g_list_count; i++) {
        int32_t bx = BUTTONS_X + i * (g_button_w + BUTTON_GAP);
        if (bx + g_button_w > g_clock_x) {
            break;
        }
        if (x >= bx && x < bx + g_button_w) {
            return i;
        }
    }
    return HOT_NONE;
}

// ---- start menu ----

static int32_t menu_x(void) {
    return 8;
}

static int32_t menu_y(void) {
    return (int32_t) g_sh - TASKBAR_HEIGHT - MENU_HEIGHT - 6;
}

static gt_rect cell_rect(int app) {
    return gt_make_rect(MENU_PAD + (app % MENU_COLUMNS) * CELL_WIDTH, MENU_GRID_Y + (app / MENU_COLUMNS) * CELL_HEIGHT,
                        CELL_WIDTH, CELL_HEIGHT);
}

static gt_rect shutdown_rect(void) {
    return gt_make_rect(MENU_WIDTH - MENU_PAD - SHUTDOWN_WIDTH, MENU_FOOTER_Y + (MENU_FOOTER - POWER_BUTTON_HEIGHT) / 2,
                        SHUTDOWN_WIDTH, POWER_BUTTON_HEIGHT);
}

static gt_rect restart_rect(void) {
    return gt_make_rect(MENU_WIDTH - MENU_PAD - SHUTDOWN_WIDTH - 8 - RESTART_WIDTH,
                        MENU_FOOTER_Y + (MENU_FOOTER - POWER_BUTTON_HEIGHT) / 2, RESTART_WIDTH, POWER_BUTTON_HEIGHT);
}

static int menu_hit(int32_t x, int32_t y) {
    for (int app = 0; app < APP_COUNT; app++) {
        if (gt_rect_contains(cell_rect(app), x, y)) {
            return app;
        }
    }
    if (gt_rect_contains(shutdown_rect(), x, y)) {
        return ITEM_SHUTDOWN;
    }
    if (gt_rect_contains(restart_rect(), x, y)) {
        return ITEM_RESTART;
    }
    return ITEM_NONE;
}

static void draw_power_button(int id, gt_rect r, bool hot, const char* label) {
    gt_fill(id, r, hot ? HOVER_COLOR : MENU_FOOTER_BG);
    gt_icon_draw(id, r.x + 8, r.y + 6, GT_ICON_POWER, 20);
    gt_window_draw_text_ttf(id, r.x + 34, r.y + 8, 13, TEXT_COLOR, label);
}

static void draw_menu(void) {
    int id = g_menu;
    gt_batch_begin(id);
    gt_fill(id, gt_make_rect(0, 0, MENU_WIDTH, MENU_HEIGHT), MENU_BG);

    gt_icon_draw(id, MENU_PAD, 14, GT_ICON_USER, 36);
    gt_window_draw_text_ttf(id, MENU_PAD + 48, 15, 15, TEXT_COLOR, "root");
    gt_window_draw_text_ttf(id, MENU_PAD + 48, 35, 12, DIM_TEXT_COLOR, "Administrator");
    gt_fill(id, gt_make_rect(0, MENU_HEADER, MENU_WIDTH, 1), MENU_BORDER);
    gt_window_draw_text_ttf(id, MENU_PAD + 4, MENU_HEADER + 12, 12, DIM_TEXT_COLOR, "All apps");

    for (int app = 0; app < APP_COUNT; app++) {
        gt_rect r = cell_rect(app);
        if (g_menu_hot == app) {
            gt_fill(id, gt_make_rect(r.x + 2, r.y + 2, r.width - 4, r.height - 4), HOVER_COLOR);
        }
        gt_icon_draw(id, r.x + (CELL_WIDTH - 40) / 2, r.y + 10, gt_app_icon(app), 40);
        text_centered(id, r.x + 2, r.y + 58, CELL_WIDTH - 4, 12, TEXT_COLOR, app_name(app));
    }

    gt_fill(id, gt_make_rect(0, MENU_FOOTER_Y, MENU_WIDTH, MENU_FOOTER), MENU_FOOTER_BG);
    gt_fill(id, gt_make_rect(0, MENU_FOOTER_Y, MENU_WIDTH, 1), MENU_BORDER);
    gt_window_draw_text_ttf(id, MENU_PAD + 4, MENU_FOOTER_Y + 18, 13, DIM_TEXT_COLOR, "MiniC-OS");
    draw_power_button(id, restart_rect(), g_menu_hot == ITEM_RESTART, "Restart");
    draw_power_button(id, shutdown_rect(), g_menu_hot == ITEM_SHUTDOWN, "Shut down");

    // 1-pixel frame.
    gt_fill(id, gt_make_rect(0, 0, MENU_WIDTH, 1), MENU_BORDER);
    gt_fill(id, gt_make_rect(0, MENU_HEIGHT - 1, MENU_WIDTH, 1), MENU_BORDER);
    gt_fill(id, gt_make_rect(0, 0, 1, MENU_HEIGHT), MENU_BORDER);
    gt_fill(id, gt_make_rect(MENU_WIDTH - 1, 0, 1, MENU_HEIGHT), MENU_BORDER);
    gt_batch_end(id);
}

static void open_menu(void) {
    g_menu = gt_window_create_borderless(menu_x(), menu_y(), MENU_WIDTH, MENU_HEIGHT, MENU_BG);
    if (g_menu >= 0) {
        g_menu_hot = ITEM_NONE;
        draw_menu();
    }
}

static void close_menu(void) {
    if (g_menu >= 0) {
        gt_window_close(g_menu);
        g_menu = -1;
    }
}

// ---- actions ----

static void launch(int app) {
    if (!app_multi_instance(app) && g_app_pid[app] >= 0 && gt_process_alive(g_app_pid[app])) {
        refresh_list();
        for (int i = 0; i < g_list_count; i++) {
            if (g_list[i].owner_pid == g_app_pid[app]) {
                gt_window_activate((int) g_list[i].id, true);
                return;
            }
        }
        return;
    }
    g_app_pid[app] = gt_spawn_app(app);
}

// Like a window button anywhere else: the active window minimizes, any
// other one is restored, raised and focused.
static void click_window_button(int index) {
    gt_window_info* w = &g_list[index];
    bool active = (w->flags & GT_WINDOW_INFO_FOCUSED) != 0 && (w->flags & GT_WINDOW_INFO_MINIMIZED) == 0;
    gt_window_activate((int) w->id, !active);
}

static void close_toast(void) {
    if (g_toast >= 0) {
        gt_window_close(g_toast);
        g_toast = -1;
    }
}

static void show_toast(const char* title, const char* body) {
    close_toast();
    g_toast = gt_window_create_borderless((int32_t) g_sw - TOAST_WIDTH - 12,
                                          (int32_t) g_sh - TASKBAR_HEIGHT - TOAST_HEIGHT - 12, TOAST_WIDTH,
                                          TOAST_HEIGHT, MENU_BG);
    if (g_toast < 0) {
        return;
    }
    gt_batch_begin(g_toast);
    gt_fill(g_toast, gt_make_rect(0, 0, TOAST_WIDTH, TOAST_HEIGHT), MENU_BG);
    gt_fill(g_toast, gt_make_rect(0, 0, 4, TOAST_HEIGHT), ACCENT_COLOR);
    char line[GT_NOTIFY_BODY_MAX];
    fit_text(line, sizeof(line), title, 15, TOAST_WIDTH - 28);
    gt_window_draw_text_ttf(g_toast, 16, 10, 15, TEXT_COLOR, line);
    fit_text(line, sizeof(line), body, 13, TOAST_WIDTH - 28);
    gt_window_draw_text_ttf(g_toast, 16, 34, 13, DIM_TEXT_COLOR, line);
    gt_batch_end(g_toast);
    g_toast_until = gt_get_ticks() + TOAST_TICKS;
}

static void power(int action) {
    close_menu();
    if (!gt_power(action)) {
        show_toast("Power", action == GT_POWER_OFF ? "This machine can't be shut down from here."
                                                   : "Restart failed.");
    }
}

// ---- wallpaper and screen mode ----

static void read_wallpaper_setting(void) {
    uint32_t saved;
    g_has_saved_color = gt_vfs_read("/system/settings.cfg", (uint8_t*) &saved, sizeof(saved)) == (int) sizeof(saved);
    g_wallpaper_color = g_has_saved_color ? saved : WALLPAPER_COLOR;
}

static void draw_wallpaper(void) {
    // A color chosen in Settings wins over the default wallpaper image.
    if (g_has_saved_color) {
        gt_fill(g_wallpaper, gt_make_rect(0, 0, g_sw, g_sh), g_wallpaper_color);
    } else {
        gt_window_draw_wallpaper(g_wallpaper);
    }
}

// The mode Settings saved last (two uint32: width, height), if any.
static void apply_saved_mode(void) {
    uint32_t mode[2];
    if (gt_vfs_read("/system/display.cfg", (uint8_t*) mode, sizeof(mode)) == (int) sizeof(mode)) {
        if (mode[0] != gt_screen_width() || mode[1] != gt_screen_height()) {
            gt_set_screen_mode(mode[0], mode[1]);
        }
    }
}

// Re-fits everything after a screen mode change.
static void relayout(void) {
    close_menu();
    close_toast();
    gt_window_set_bounds(g_wallpaper, 0, 0, g_sw, g_sh);
    gt_window_set_bounds(g_bar, 0, (int32_t) g_sh - TASKBAR_HEIGHT, g_sw, TASKBAR_HEIGHT);
    draw_wallpaper();
    draw_bar();
}

// Keeps the taskbar above ordinary windows dragged over it - but not above
// a fullscreen one, which is meant to cover it.
static void keep_bar_on_top(void) {
    int32_t y = (int32_t) g_sh - TASKBAR_HEIGHT / 2;
    for (int i = 0; i < 3; i++) {
        int32_t x = i == 0 ? START_WIDTH / 2 : (i == 1 ? (int32_t) g_sw / 2 : (int32_t) g_sw - 20);
        int top = gt_window_at(x, y);
        if (top == g_bar || top < 0) {
            continue;
        }
        for (int j = 0; j < g_list_count; j++) {
            if ((int) g_list[j].id == top && (g_list[j].flags & GT_WINDOW_INFO_FULLSCREEN)) {
                return;
            }
        }
        gt_window_raise(g_bar);
        return;
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    for (int i = 0; i < APP_COUNT; i++) {
        g_app_pid[i] = -1;
    }
    apply_saved_mode();
    g_sw = gt_screen_width();
    g_sh = gt_screen_height();
    read_wallpaper_setting();

    g_wallpaper = gt_window_create_borderless(0, 0, g_sw, g_sh, g_wallpaper_color);
    draw_wallpaper();
    g_bar = gt_window_create_borderless(0, (int32_t) g_sh - TASKBAR_HEIGHT, g_sw, TASKBAR_HEIGHT, BAR_COLOR);
    update_clock();
    refresh_list();
    draw_bar();

    uint32_t last_note_id = 0;
    uint64_t next_list = 0;
    uint64_t next_clock = 0;
    bool was_down = true;  // a button already held at boot isn't a click
    bool settings_running = false;

    for (;;) {
        uint64_t now = gt_get_ticks();
        bool bar_dirty = false;

        int32_t mx;
        int32_t my;
        uint8_t buttons;
        gt_mouse_query(&mx, &my, &buttons);
        bool down = (buttons & 1) != 0;
        bool press = down && !was_down;
        was_down = down;
        int top = gt_window_at(mx, my);

        int bar_hot = top == g_bar ? bar_hit(mx, my - ((int32_t) g_sh - TASKBAR_HEIGHT)) : HOT_NONE;
        if (bar_hot != g_bar_hot) {
            g_bar_hot = bar_hot;
            bar_dirty = true;
        }
        if (g_menu >= 0) {
            int menu_hot = top == g_menu ? menu_hit(mx - menu_x(), my - menu_y()) : ITEM_NONE;
            if (menu_hot != g_menu_hot) {
                g_menu_hot = menu_hot;
                draw_menu();
            }
        }

        if (press) {
            if (top == g_bar && bar_hot == HOT_START) {
                if (g_menu >= 0) {
                    close_menu();
                } else {
                    open_menu();
                }
                bar_dirty = true;
            } else if (top == g_bar && bar_hot >= 0) {
                close_menu();
                click_window_button(bar_hot);
                next_list = 0;
                bar_dirty = true;
            } else if (g_menu >= 0 && top == g_menu) {
                int item = g_menu_hot;
                if (item >= 0 && item < APP_COUNT) {
                    close_menu();
                    launch(item);
                    if (item == APP_SETTINGS) {
                        settings_running = true;
                    }
                    bar_dirty = true;
                } else if (item == ITEM_SHUTDOWN) {
                    power(GT_POWER_OFF);
                    bar_dirty = true;
                } else if (item == ITEM_RESTART) {
                    power(GT_POWER_REBOOT);
                    bar_dirty = true;
                }
            } else if (g_menu >= 0) {
                close_menu();
                bar_dirty = true;
            }
        }

        if (now >= next_list) {
            next_list = now + LIST_INTERVAL;
            if (refresh_list()) {
                bar_dirty = true;
            }
            uint32_t sw = gt_screen_width();
            uint32_t sh = gt_screen_height();
            if (sw != g_sw || sh != g_sh) {
                g_sw = sw;
                g_sh = sh;
                relayout();
                bar_dirty = false;
            }
            keep_bar_on_top();
        }

        if (now >= next_clock) {
            next_clock = now + CLOCK_INTERVAL;
            if (update_clock()) {
                bar_dirty = true;
            }
            // Settings may change the wallpaper color while it runs:
            // follow it, then once more after it exits.
            if (settings_running) {
                settings_running = g_app_pid[APP_SETTINGS] >= 0 && gt_process_alive(g_app_pid[APP_SETTINGS]);
                uint32_t old_color = g_wallpaper_color;
                bool old_saved = g_has_saved_color;
                read_wallpaper_setting();
                if (old_color != g_wallpaper_color || old_saved != g_has_saved_color) {
                    draw_wallpaper();
                }
            }
        }

        if (bar_dirty) {
            draw_bar();
        }

        // Desktop notifications (Faza II point 27): each new one is shown
        // as a toast above the taskbar's right end for TOAST_TICKS.
        gt_notification note;
        if (gt_notify_next(last_note_id, &note)) {
            last_note_id = note.id;
            show_toast(note.title, note.body);
        }
        if (g_toast >= 0 && gt_get_ticks() >= g_toast_until) {
            close_toast();
        }

        // Poll at the timer's rate, not flat out: a spinning loop kept a
        // whole CPU busy for a UI that only needs ~100 checks/second.
        gt_sleep_ticks(1);
    }
}
