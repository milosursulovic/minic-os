// The desktop shell (Faza II point 22): the wallpaper, a taskbar with a
// start button, one button per open window and a clock, the start menu,
// and notification toasts. Auto-spawned by kmain.c at boot (Mechanism A -
// a fixed blob linked into kernel.elf, not a runtime-registered service).
//
// Follows the screen mode: /system/display.cfg (written by Settings) is
// applied once at boot, and whenever the mode changes later the wallpaper
// and taskbar are re-fitted to the new size. The clock shows the local
// time /system/clock.cfg describes; /system/mouse.cfg's pointer speed is
// applied at boot.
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
#define APP_COUNT 16
#define APP_SETTINGS 2
#define MENU_COLUMNS 4
#define MENU_PAD 16
#define CELL_WIDTH 104
#define CELL_HEIGHT 88
#define MENU_WIDTH (MENU_PAD * 2 + MENU_COLUMNS * CELL_WIDTH)
#define MENU_HEADER 64
#define MENU_GRID_Y 100
// Installed packages (Faza II point 29) follow the built-in apps.
#define MAX_PKGS 16
#define MENU_ICON 40
#define MENU_FOOTER 52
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
static gt_pkg_info g_pkgs[MAX_PKGS];
static int g_pkg_count;
static int g_pkg_pid[MAX_PKGS];
static uint32_t g_pkg_icons[MAX_PKGS][MENU_ICON * MENU_ICON];
static bool g_pkg_has_icon[MAX_PKGS];

static char g_time_text[12];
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
    case 10: return "Image Viewer";
    case 11: return "Network";
    case 12: return "Archives";
    case 13: return "Software";
    case 14: return "Media Player";
    default: return "Browser";
    }
}

// The editor and the calculator open a new window each time; the rest
// bring their running window back instead of starting a second copy.
static bool app_multi_instance(int app) {
    return app == 6 || app == 7;
}

// ---- clock (the RTC runs on UTC; gui_toolkit/clock.h turns it into
// the local time /system/clock.cfg describes - Settings > Date & Time) ----

static gt_clock_cfg g_clock;

// Re-reads the time service; true if the shown text changed.
static bool update_clock(void) {
    gt_datetime now;
    if (!gt_clock_now(&g_clock, &now)) {
        return false;
    }
    char time_text[12];
    char date_text[12];
    gt_clock_format_time(&g_clock, &now, time_text);
    gt_clock_format_date(&now, date_text);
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

static int menu_items(void) {
    return APP_COUNT + g_pkg_count;
}

static int32_t menu_footer_y(void) {
    int rows = (menu_items() + MENU_COLUMNS - 1) / MENU_COLUMNS;
    return MENU_GRID_Y + rows * CELL_HEIGHT + 8;
}

static int32_t menu_height(void) {
    return menu_footer_y() + MENU_FOOTER;
}

static int32_t menu_y(void) {
    return (int32_t) g_sh - TASKBAR_HEIGHT - menu_height() - 6;
}

// The installed packages and their icons, re-read whenever the menu opens
// (one may have been installed or removed since).
static void load_packages(void) {
    int n = 0;
    while (n < MAX_PKGS && gt_pkg_list(GT_PKG_INSTALLED, n, &g_pkgs[n])) {
        g_pkg_has_icon[n] = gt_pkg_icon(g_pkgs[n].name, MENU_ICON, g_pkg_icons[n]);
        n++;
    }
    for (int i = n; i < MAX_PKGS; i++) {
        g_pkg_pid[i] = -1;
    }
    g_pkg_count = n;
}

static gt_rect cell_rect(int app) {
    return gt_make_rect(MENU_PAD + (app % MENU_COLUMNS) * CELL_WIDTH, MENU_GRID_Y + (app / MENU_COLUMNS) * CELL_HEIGHT,
                        CELL_WIDTH, CELL_HEIGHT);
}

static gt_rect shutdown_rect(void) {
    return gt_make_rect(MENU_WIDTH - MENU_PAD - SHUTDOWN_WIDTH, menu_footer_y() + (MENU_FOOTER - POWER_BUTTON_HEIGHT) / 2,
                        SHUTDOWN_WIDTH, POWER_BUTTON_HEIGHT);
}

static gt_rect restart_rect(void) {
    return gt_make_rect(MENU_WIDTH - MENU_PAD - SHUTDOWN_WIDTH - 8 - RESTART_WIDTH,
                        menu_footer_y() + (MENU_FOOTER - POWER_BUTTON_HEIGHT) / 2, RESTART_WIDTH, POWER_BUTTON_HEIGHT);
}

static int menu_hit(int32_t x, int32_t y) {
    for (int app = 0; app < menu_items(); app++) {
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
    int32_t height = menu_height();
    int32_t footer = menu_footer_y();
    gt_fill(id, gt_make_rect(0, 0, MENU_WIDTH, height), MENU_BG);

    gt_icon_draw(id, MENU_PAD, 14, GT_ICON_USER, 36);
    gt_window_draw_text_ttf(id, MENU_PAD + 48, 15, 15, TEXT_COLOR, "root");
    gt_window_draw_text_ttf(id, MENU_PAD + 48, 35, 12, DIM_TEXT_COLOR, "Administrator");
    gt_fill(id, gt_make_rect(0, MENU_HEADER, MENU_WIDTH, 1), MENU_BORDER);
    gt_window_draw_text_ttf(id, MENU_PAD + 4, MENU_HEADER + 12, 12, DIM_TEXT_COLOR, "All apps");

    for (int app = 0; app < menu_items(); app++) {
        gt_rect r = cell_rect(app);
        if (g_menu_hot == app) {
            gt_fill(id, gt_make_rect(r.x + 2, r.y + 2, r.width - 4, r.height - 4), HOVER_COLOR);
        }
        int32_t icon_x = r.x + (CELL_WIDTH - MENU_ICON) / 2;
        if (app < APP_COUNT) {
            gt_icon_draw(id, icon_x, r.y + 10, gt_app_icon(app), MENU_ICON);
            text_centered(id, r.x + 2, r.y + 58, CELL_WIDTH - 4, 12, TEXT_COLOR, app_name(app));
        } else {
            int p = app - APP_COUNT;
            if (g_pkg_has_icon[p]) {
                gt_window_blit(id, icon_x, r.y + 10, MENU_ICON, MENU_ICON, g_pkg_icons[p]);
            } else {
                gt_icon_draw(id, icon_x, r.y + 10, GT_ICON_APP, MENU_ICON);
            }
            text_centered(id, r.x + 2, r.y + 58, CELL_WIDTH - 4, 12, TEXT_COLOR, g_pkgs[p].title);
        }
    }

    gt_fill(id, gt_make_rect(0, footer, MENU_WIDTH, MENU_FOOTER), MENU_FOOTER_BG);
    gt_fill(id, gt_make_rect(0, footer, MENU_WIDTH, 1), MENU_BORDER);
    gt_window_draw_text_ttf(id, MENU_PAD + 4, footer + 18, 13, DIM_TEXT_COLOR, "MiniC-OS");
    draw_power_button(id, restart_rect(), g_menu_hot == ITEM_RESTART, "Restart");
    draw_power_button(id, shutdown_rect(), g_menu_hot == ITEM_SHUTDOWN, "Shut down");

    // 1-pixel frame.
    gt_fill(id, gt_make_rect(0, 0, MENU_WIDTH, 1), MENU_BORDER);
    gt_fill(id, gt_make_rect(0, height - 1, MENU_WIDTH, 1), MENU_BORDER);
    gt_fill(id, gt_make_rect(0, 0, 1, (uint32_t) height), MENU_BORDER);
    gt_fill(id, gt_make_rect(MENU_WIDTH - 1, 0, 1, (uint32_t) height), MENU_BORDER);
    gt_batch_end(id);
}

static void open_menu(void) {
    load_packages();
    g_menu = gt_window_create_borderless(menu_x(), menu_y(), MENU_WIDTH, (uint32_t) menu_height(), MENU_BG);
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

// Brings pid's window forward if it's still running; false if it isn't.
static bool activate_running(int pid) {
    if (pid < 0 || !gt_process_alive(pid)) {
        return false;
    }
    refresh_list();
    for (int i = 0; i < g_list_count; i++) {
        if (g_list[i].owner_pid == pid) {
            gt_window_activate((int) g_list[i].id, true);
            return true;
        }
    }
    return true;
}

// Menu item `app`: a built-in app (syscall 41's id) or, past those, an
// installed package. One window each, except the multi-instance apps.
static void launch(int app) {
    if (app >= APP_COUNT) {
        int p = app - APP_COUNT;
        if (!activate_running(g_pkg_pid[p])) {
            g_pkg_pid[p] = gt_pkg_launch(g_pkgs[p].name);
        }
        return;
    }
    if (!app_multi_instance(app) && activate_running(g_app_pid[app])) {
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
    for (int i = 0; i < MAX_PKGS; i++) {
        g_pkg_pid[i] = -1;
    }
    apply_saved_mode();
    g_sw = gt_screen_width();
    g_sh = gt_screen_height();
    read_wallpaper_setting();
    gt_clock_load(&g_clock);
    gt_mouse_apply_saved_speed();
    gt_audio_apply_saved_master();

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
                if (item >= 0 && item < menu_items()) {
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
            // Settings may change the wallpaper color and the clock while
            // it runs: follow them, then once more after it exits.
            if (settings_running) {
                settings_running = g_app_pid[APP_SETTINGS] >= 0 && gt_process_alive(g_app_pid[APP_SETTINGS]);
                gt_clock_load(&g_clock);
                uint32_t old_color = g_wallpaper_color;
                bool old_saved = g_has_saved_color;
                read_wallpaper_setting();
                if (old_color != g_wallpaper_color || old_saved != g_has_saved_color) {
                    draw_wallpaper();
                }
            }
            if (update_clock()) {
                bar_dirty = true;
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
