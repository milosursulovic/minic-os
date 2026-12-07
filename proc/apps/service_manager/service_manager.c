// Service Manager (Faza II point 30): the kernel's supervised services
// (kernel/services/service_manager.h, syscalls 65-68) in a live table,
// with Start / Stop / Restart for the selected one. Built on the
// application framework (gui_toolkit/app.h).
//
// "Stop" means "don't respawn it after its next exit", not a forced kill
// (see service_manager.h on why) - the status column shows what the
// supervisor reports.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../../kernel/services/service_manager.h"

#define WINDOW_W 520
#define WINDOW_H 380
#define REFRESH_TICKS 50
#define NAME_MAX 32
#define CELL_MAX 16

#define FLAG_RUNNING 0x2
#define FLAG_AUTO_RESTART 0x4

typedef struct {
    char name[NAME_MAX];
    uint32_t flags;
    char restarts[CELL_MAX];
} row;

static gt_app g_app;
static gt_widget* g_canvas;
static gt_widget* g_summary;
static gt_widget* g_status;
static gt_table g_table;
static bool g_table_ready;

static row g_rows[SERVICE_SLOTS];
static int g_row_count;
static uint64_t g_shown_hash;
static char g_selected[NAME_MAX];  // by name: rows can come and go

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

static void append_text(char* out, uint32_t* len, uint32_t max, const char* text) {
    while (*text != '\0' && *len + 1 < max) {
        out[(*len)++] = *text++;
    }
    out[*len] = '\0';
}

static void append_uint(char* out, uint32_t* len, uint32_t max, uint32_t value) {
    char digits[12];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n > 0 && *len + 1 < max) {
        out[(*len)++] = digits[--n];
    }
    out[*len] = '\0';
}

static const char* cell_text(void* ctx, int r, int column) {
    (void) ctx;
    if (r < 0 || r >= g_row_count) {
        return NULL;
    }
    if (column == 0) {
        return g_rows[r].name;
    }
    if (column == 1) {
        return (g_rows[r].flags & FLAG_RUNNING) ? "Running" : "Stopped";
    }
    if (column == 2) {
        return (g_rows[r].flags & FLAG_AUTO_RESTART) ? "Yes" : "No";
    }
    return g_rows[r].restarts;
}

// Re-reads the registry; true if the rows changed.
static bool refresh(void) {
    g_row_count = 0;
    uint64_t hash = 1469598103934665603ull;
    int running = 0;
    for (int index = 0; index < SERVICE_SLOTS; index++) {
        char name[NAME_MAX];
        uint32_t flags;
        uint32_t restarts;
        if (!gt_service_list(index, name, &flags, &restarts)) {
            continue;
        }
        row* r = &g_rows[g_row_count++];
        copy_text(r->name, name, NAME_MAX);
        r->flags = flags;
        uint32_t len = 0;
        r->restarts[0] = '\0';
        append_uint(r->restarts, &len, CELL_MAX, restarts);
        if (flags & FLAG_RUNNING) {
            running++;
        }
        hash = (hash ^ flags ^ ((uint64_t) restarts << 8)) * 1099511628211ull;
        for (int i = 0; name[i] != '\0'; i++) {
            hash = (hash ^ (uint8_t) name[i]) * 1099511628211ull;
        }
    }
    char s[48];
    uint32_t len = 0;
    s[0] = '\0';
    append_uint(s, &len, sizeof(s), (uint32_t) g_row_count);
    append_text(s, &len, sizeof(s), " services, ");
    append_uint(s, &len, sizeof(s), (uint32_t) running);
    append_text(s, &len, sizeof(s), " running");
    gt_widget_set_text(g_summary, s);
    bool changed = hash != g_shown_hash;
    g_shown_hash = hash;
    return changed;
}

static void show_rows(void) {
    if (!g_table_ready) {
        return;
    }
    g_table.sv.selected = -1;
    for (int i = 0; i < g_row_count; i++) {
        if (g_selected[0] != '\0' && same_text(g_rows[i].name, g_selected)) {
            g_table.sv.selected = i;
        }
    }
    gt_table_set_rows(&g_table, g_row_count);
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    gt_rect r = w->r;
    if (!g_table_ready || g_table.r.x != r.x || g_table.r.y != r.y || g_table.r.width != r.width
        || g_table.r.height != r.height) {
        gt_table_init(&g_table, w->window->id, r, cell_text, NULL);
        uint32_t name_w = 180;
        uint32_t status_w = 100;
        uint32_t auto_w = 110;
        uint32_t rest_w = r.width > name_w + status_w + auto_w + 12 ? r.width - name_w - status_w - auto_w - 12 : 60;
        gt_table_add_column(&g_table, "Name", name_w);
        gt_table_add_column(&g_table, "Status", status_w);
        gt_table_add_column(&g_table, "Auto-restart", auto_w);
        gt_table_add_column(&g_table, "Restarts", rest_w);
        g_table_ready = true;
    }
    show_rows();
}

// One of Start / Stop / Restart on the selected service.
static void act(int action) {
    if (g_selected[0] == '\0') {
        gt_widget_set_text(g_status, "Select a service first.");
        return;
    }
    bool ok = action == 0 ? gt_service_start(g_selected)
                          : (action == 1 ? gt_service_stop(g_selected) : gt_service_restart(g_selected));
    char s[64];
    uint32_t len = 0;
    s[0] = '\0';
    append_text(s, &len, sizeof(s), action == 0 ? "Start " : (action == 1 ? "Stop " : "Restart "));
    append_text(s, &len, sizeof(s), g_selected);
    append_text(s, &len, sizeof(s), ok ? ": done." : ": failed.");
    gt_widget_set_text(g_status, s);
    refresh();
    show_rows();
}

static void on_start(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    act(0);
}

static void on_stop(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    act(1);
}

static void on_restart(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    act(2);
}

static void on_refresh_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (refresh()) {
        show_rows();
    }
}

static void poll_table(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (!g_table_ready) {
        return;
    }
    if (gt_table_poll(&g_table) == GT_TABLE_ROW_SELECTED) {
        int sel = g_table.sv.selected;
        if (sel >= 0 && sel < g_row_count) {
            copy_text(g_selected, g_rows[sel].name, NAME_MAX);
        }
    }
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        gt_scroll_view_on_event(&g_table.sv, evt);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "services");
    gt_app_window* w = gt_app_window_create(&g_app, "Service Manager", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_SERVICES);
    gt_widget* root = gt_app_window_root(w);
    g_summary = gt_label(root, "");
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, NULL, NULL, NULL);
    gt_widget* bottom = gt_row(root);
    g_status = gt_label(bottom, "");
    gt_widget_stretch(g_status);
    gt_button(bottom, "Start", on_start, NULL);
    gt_button(bottom, "Stop", on_stop, NULL);
    gt_button(bottom, "Restart", on_restart, NULL);
    refresh();
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, REFRESH_TICKS, on_refresh_timer, NULL);
    gt_app_add_timer(&g_app, 1, poll_table, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
