// Software (Faza II point 29): the application & package manager's
// window. "Installed" lists the packages in /apps with their versions;
// "Available" what the repositories offer (kernel/pkg/pkg.h - /ext2/repo
// and http://10.0.2.2:8000 unless /system/mpkg.cfg says otherwise),
// marking installed ones and newer versions. Install, Update, Remove and
// Open act on the selected package; installing and refreshing run on a
// worker thread (a repository can be the network), so the window stays
// responsive. `mpkg` in the Terminal does the same from the command line.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 640
#define WINDOW_H 460
#define MAX_ROWS 32
#define ROW_H 52
#define ICON 36

#define ROW_COLOR 0xFFFFFFu
#define ROW_ALT_COLOR 0xF3F6FAu
#define SELECTED_COLOR 0x3875D7u
#define TEXT_COLOR 0x202020u
#define DIM_COLOR 0x6B7785u
#define UPDATE_COLOR 0xD9822Bu
#define OK_COLOR 0x2E7D32u

#define JOB_NONE 0
#define JOB_REFRESH 1
#define JOB_INSTALL 2
#define JOB_REMOVE 3

static gt_app g_app;
static gt_widget* g_canvas;
static gt_widget* g_status;
static gt_widget* g_tab_installed;
static gt_widget* g_tab_available;

static bool g_show_available;
static gt_pkg_info g_rows[MAX_ROWS];
static uint32_t g_icons[MAX_ROWS][ICON * ICON];
static bool g_has_icon[MAX_ROWS];
static int g_count;
static int g_selected = -1;
static int g_scroll;

// The worker: the UI fills g_job_name and starts it; it posts a status
// line and clears g_busy. g_done tells the UI to reload its lists.
static volatile int g_job;
static volatile bool g_busy;
static int g_worker = -1;  // the last worker thread's handle
static volatile bool g_done;
static char g_job_name[32];
static char g_job_status[96];
static int g_available_total = -1;

// ---- strings ----

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static void append_text(char* out, uint32_t max, const char* text) {
    uint32_t len = 0;
    while (out[len] != '\0') {
        len++;
    }
    while (*text != '\0' && len + 1 < max) {
        out[len++] = *text++;
    }
    out[len] = '\0';
}

// ---- lists ----

static void load_rows(void) {
    g_count = 0;
    int which = g_show_available ? GT_PKG_AVAILABLE : GT_PKG_INSTALLED;
    while (g_count < MAX_ROWS && gt_pkg_list(which, g_count, &g_rows[g_count])) {
        // Icons come from installed packages only (an available one's icon
        // is inside its .mapp, not read until it's installed).
        g_has_icon[g_count] = g_rows[g_count].installed && gt_pkg_icon(g_rows[g_count].name, ICON, g_icons[g_count]);
        g_count++;
    }
    if (g_selected >= g_count) {
        g_selected = g_count - 1;
    }
    g_scroll = 0;
}

static void show_tab(bool available) {
    g_show_available = available;
    g_selected = -1;
    load_rows();
    gt_widget_set_colors(g_tab_installed, available ? 0xA9B4C2u : 0x3875D7u, 0xFFFFFFu);
    gt_widget_set_colors(g_tab_available, available ? 0x3875D7u : 0xA9B4C2u, 0xFFFFFFu);
    gt_widget_redraw(g_tab_installed);
    gt_widget_redraw(g_tab_available);
    gt_widget_redraw(g_canvas);
}

// ---- the worker thread ----

static void worker_entry(void) {
    char why[GT_PKG_WHY_MAX];
    why[0] = '\0';
    char status[96];
    if (g_job == JOB_REFRESH) {
        int n = gt_pkg_refresh();
        g_available_total = n;
        copy_text(status, n < 0 ? "No repository could be read." : "Repositories read.", sizeof(status));
    } else if (g_job == JOB_INSTALL) {
        bool ok = gt_pkg_install(g_job_name, why);
        copy_text(status, g_job_name, sizeof(status));
        append_text(status, sizeof(status), ok ? " installed." : ": ");
        if (!ok) {
            append_text(status, sizeof(status), why);
        }
        if (ok) {
            gt_pkg_refresh();  // its "installed" mark changes
        }
    } else {
        bool ok = gt_pkg_remove(g_job_name, why);
        copy_text(status, g_job_name, sizeof(status));
        append_text(status, sizeof(status), ok ? " removed." : ": ");
        if (!ok) {
            append_text(status, sizeof(status), why);
        }
        if (ok) {
            gt_pkg_refresh();
        }
    }
    copy_text(g_job_status, status, sizeof(g_job_status));
    g_job = JOB_NONE;
    g_done = true;
    g_busy = false;
    gt_thread_exit();
}

static void start_job(int job, const char* name, const char* working) {
    if (g_busy) {
        gt_widget_set_text(g_status, "Still working on the last request...");
        return;
    }
    copy_text(g_job_name, name, sizeof(g_job_name));
    g_job = job;
    g_busy = true;
    gt_widget_set_text(g_status, working);
    // The last worker has cleared g_busy and is exiting: wait for it and
    // close its handle (a process has 64; each thread holds one).
    if (g_worker >= 0) {
        gt_thread_join(g_worker);
        gt_handle_close(g_worker);
    }
    g_worker = gt_thread_create((uint64_t) &worker_entry);
    if (g_worker < 0) {
        g_busy = false;
        g_job = JOB_NONE;
        gt_widget_set_text(g_status, "Couldn't start the request.");
    }
}

// ---- drawing ----

static int visible_rows(void) {
    int rows = (int) g_canvas->r.height / ROW_H;
    return rows < 1 ? 1 : rows;
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, ROW_COLOR);
    int rows = visible_rows();
    for (int row = 0; row < rows && g_scroll + row < g_count; row++) {
        int i = g_scroll + row;
        const gt_pkg_info* p = &g_rows[i];
        gt_rect rr = gt_make_rect(r.x, r.y + row * ROW_H, r.width, ROW_H);
        bool selected = i == g_selected;
        gt_fill(id, rr, selected ? SELECTED_COLOR : ((i & 1) ? ROW_ALT_COLOR : ROW_COLOR));
        uint32_t fg = selected ? 0xFFFFFFu : TEXT_COLOR;
        uint32_t dim = selected ? 0xFFFFFFu : DIM_COLOR;
        int32_t iy = rr.y + (ROW_H - ICON) / 2;
        if (g_has_icon[i]) {
            gt_window_blit(id, rr.x + 10, iy, ICON, ICON, g_icons[i]);
        } else {
            gt_icon_draw(id, rr.x + 10, iy, GT_ICON_APP, ICON);
        }
        gt_window_draw_text_ttf(id, rr.x + 58, rr.y + 8, 15, fg, p->title);
        char line[64];
        copy_text(line, p->name, sizeof(line));
        append_text(line, sizeof(line), "  ");
        append_text(line, sizeof(line), p->version);
        gt_window_draw_text_ttf(id, rr.x + 58, rr.y + 28, 12, dim, line);
        const char* state = NULL;
        uint32_t state_color = dim;
        char update[48];
        if (g_show_available && p->update) {
            copy_text(update, "Update (", sizeof(update));
            append_text(update, sizeof(update), p->installed_version);
            append_text(update, sizeof(update), " installed)");
            state = update;
            state_color = selected ? 0xFFFFFFu : UPDATE_COLOR;
        } else if (g_show_available && p->installed) {
            state = "Installed";
            state_color = selected ? 0xFFFFFFu : OK_COLOR;
        }
        if (state != NULL) {
            uint32_t tw = 0;
            uint32_t th = 0;
            gt_text_measure(13, state, &tw, &th);
            gt_window_draw_text_ttf(id, rr.x + (int32_t) rr.width - (int32_t) tw - 16, rr.y + 18, 13, state_color, state);
        }
    }
    if (g_count == 0) {
        const char* empty = g_show_available
            ? (g_available_total < 0 ? "No repository could be read - see /system/mpkg.cfg." : "The repositories offer nothing.")
            : "No packages installed yet - see Available.";
        gt_text_in_box(id, r.x + 16, r.y + 12, 24, DIM_COLOR, empty);
    }
    gt_batch_end(id);
}

// ---- input ----

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) x;
    (void) buttons;
    (void) ctx;
    int i = g_scroll + y / ROW_H;
    g_selected = i < g_count ? i : -1;
    gt_widget_redraw(w);
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        g_scroll -= evt->wheel_delta;
        int max_scroll = g_count - visible_rows();
        g_scroll = g_scroll > max_scroll ? max_scroll : g_scroll;
        g_scroll = g_scroll < 0 ? 0 : g_scroll;
        gt_widget_redraw(w);
    }
}

static const gt_pkg_info* selected_row(void) {
    if (g_selected < 0 || g_selected >= g_count) {
        gt_widget_set_text(g_status, "Select a package first.");
        return NULL;
    }
    return &g_rows[g_selected];
}

static void on_installed(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    show_tab(false);
}

static void on_available(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    show_tab(true);
    start_job(JOB_REFRESH, "", "Reading the repositories...");
}

static void on_install(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    const gt_pkg_info* p = selected_row();
    if (p == NULL) {
        return;
    }
    if (!g_show_available) {
        gt_widget_set_text(g_status, "Pick a package under Available to install or update.");
        return;
    }
    if (p->installed && !p->update) {
        gt_widget_set_text(g_status, "That version is already installed.");
        return;
    }
    start_job(JOB_INSTALL, p->name, p->update ? "Updating..." : "Installing...");
}

static void on_remove(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    const gt_pkg_info* p = selected_row();
    if (p == NULL) {
        return;
    }
    if (!p->installed) {
        gt_widget_set_text(g_status, "It isn't installed.");
        return;
    }
    start_job(JOB_REMOVE, p->name, "Removing...");
}

static void on_open(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    const gt_pkg_info* p = selected_row();
    if (p == NULL) {
        return;
    }
    if (!p->installed) {
        gt_widget_set_text(g_status, "Install it first.");
        return;
    }
    gt_widget_set_text(g_status, gt_pkg_launch(p->name) >= 0 ? "Started." : "It couldn't start.");
}

static void on_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_done) {
        g_done = false;
        gt_widget_set_text(g_status, g_job_status);
        load_rows();
        gt_widget_redraw(g_canvas);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "software");
    gt_app_window* w = gt_app_window_create(&g_app, "Software", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_SOFTWARE);
    gt_widget* root = gt_app_window_root(w);
    gt_widget* tabs = gt_row(root);
    g_tab_installed = gt_button(tabs, "Installed", on_installed, NULL);
    g_tab_available = gt_button(tabs, "Available", on_available, NULL);
    gt_widget* gap = gt_label(tabs, "");
    gt_widget_stretch(gap);
    gt_button(tabs, "Open", on_open, NULL);
    gt_button(tabs, "Install / Update", on_install, NULL);
    gt_button(tabs, "Remove", on_remove, NULL);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, NULL, NULL);
    g_status = gt_label(root, "Installed packages. Available shows what the repositories offer.");
    show_tab(false);
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, 5, on_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
