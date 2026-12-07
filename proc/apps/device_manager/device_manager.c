// Device Manager (Faza II point 30): a live table over the kernel's
// device registry (kernel/drivers/device_manager/, Faza I point 9),
// reached through syscall 64 (gt_device_list). Built on the application
// framework (gui_toolkit/app.h).
//
// Read-only by design: the registry only ever gets populated as a side
// effect of a driver's own successful init, so there is nothing for this
// app to write. A device can appear mid-session (a USB stick, or the
// console shell running `pci`), so the table refreshes on a timer.
//
// device_manager.h is included only for its MAX_DEVICES/DEVICE_CATEGORY_*
// constants - this app never touches g_devices directly.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../../kernel/drivers/device_manager/device_manager.h"

#define WINDOW_W 580
#define WINDOW_H 420
#define REFRESH_TICKS 100
#define COLUMNS 3
#define NAME_MAX 32
#define CELL_MAX 32

typedef struct {
    char name[NAME_MAX];
    int category;
    char details[CELL_MAX];
} row;

static gt_app g_app;
static gt_widget* g_canvas;
static gt_widget* g_summary;
static gt_table g_table;
static bool g_table_ready;

static row g_rows[MAX_DEVICES];
static int g_row_count;
static uint64_t g_shown_hash;

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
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

// Fixed-width uppercase hex (digits = 4 for a PCI id).
static void append_hex(char* out, uint32_t* len, uint32_t max, uint32_t value, int digits) {
    for (int shift = (digits - 1) * 4; shift >= 0 && *len + 1 < max; shift -= 4) {
        uint32_t nibble = (value >> shift) & 0xF;
        out[(*len)++] = (char) (nibble < 10 ? '0' + nibble : 'A' + nibble - 10);
    }
    out[*len] = '\0';
}

static int compare_text(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return (int) (uint8_t) *a - (int) (uint8_t) *b;
}

static const char* category_name(int category) {
    switch (category) {
    case DEVICE_CATEGORY_PCI: return "PCI";
    case DEVICE_CATEGORY_PLATFORM: return "Platform";
    case DEVICE_CATEGORY_INPUT: return "Input";
    case DEVICE_CATEGORY_BUS: return "Bus";
    case DEVICE_CATEGORY_USB: return "USB";
    case DEVICE_CATEGORY_CPU: return "Processor";
    case DEVICE_CATEGORY_STORAGE: return "Storage";
    default: return "Other";
    }
}

static void format_details(int category, uint32_t info, char* out) {
    uint32_t len = 0;
    out[0] = '\0';
    if (category == DEVICE_CATEGORY_PCI) {
        // vendor << 16 | device (kernel/drivers/pci/pci.c)
        append_text(out, &len, CELL_MAX, "Vendor ");
        append_hex(out, &len, CELL_MAX, info >> 16, 4);
        append_text(out, &len, CELL_MAX, ", device ");
        append_hex(out, &len, CELL_MAX, info & 0xFFFF, 4);
    } else if (category == DEVICE_CATEGORY_INPUT) {
        append_text(out, &len, CELL_MAX, "IRQ ");
        append_uint(out, &len, CELL_MAX, info);
    } else if (info != 0) {
        append_text(out, &len, CELL_MAX, "0x");
        append_hex(out, &len, CELL_MAX, info, 8);
    } else {
        append_text(out, &len, CELL_MAX, "-");
    }
}

// Grouped by category, then by name.
static bool row_before(const row* a, const row* b) {
    if (a->category != b->category) {
        return a->category < b->category;
    }
    return compare_text(a->name, b->name) < 0;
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
        return category_name(g_rows[r].category);
    }
    return g_rows[r].details;
}

// Re-reads the registry; true if the rows changed.
static bool refresh(void) {
    g_row_count = 0;
    uint64_t hash = 1469598103934665603ull;
    for (int index = 0; index < MAX_DEVICES; index++) {
        char name[NAME_MAX];
        int category;
        uint32_t info;
        if (!gt_device_list(index, name, &category, &info)) {
            continue;
        }
        row next;
        copy_text(next.name, name, NAME_MAX);
        next.category = category;
        format_details(category, info, next.details);
        int at = g_row_count;
        while (at > 0 && row_before(&next, &g_rows[at - 1])) {
            g_rows[at] = g_rows[at - 1];
            at--;
        }
        g_rows[at] = next;
        g_row_count++;
        hash = (hash ^ (uint64_t) (uint32_t) category ^ ((uint64_t) info << 8)) * 1099511628211ull;
        for (int i = 0; name[i] != '\0'; i++) {
            hash = (hash ^ (uint8_t) name[i]) * 1099511628211ull;
        }
    }
    bool changed = hash != g_shown_hash;
    g_shown_hash = hash;
    return changed;
}

static void show_rows(void) {
    char s[48];
    uint32_t len = 0;
    s[0] = '\0';
    append_uint(s, &len, sizeof(s), (uint32_t) g_row_count);
    append_text(s, &len, sizeof(s), g_row_count == 1 ? " device" : " devices");
    gt_widget_set_text(g_summary, s);
    if (g_table_ready) {
        gt_table_set_rows(&g_table, g_row_count);
    }
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    gt_rect r = w->r;
    if (!g_table_ready || g_table.r.x != r.x || g_table.r.y != r.y || g_table.r.width != r.width
        || g_table.r.height != r.height) {
        gt_table_init(&g_table, w->window->id, r, cell_text, NULL);
        // The last column takes what's left after the scrollbar's 12.
        uint32_t name_w = 250;
        uint32_t type_w = 100;
        uint32_t details_w = r.width > name_w + type_w + 12 ? r.width - name_w - type_w - 12 : 80;
        gt_table_add_column(&g_table, "Name", name_w);
        gt_table_add_column(&g_table, "Type", type_w);
        gt_table_add_column(&g_table, "Details", details_w);
        g_table_ready = true;
    }
    gt_table_set_rows(&g_table, g_row_count);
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
    if (g_table_ready) {
        gt_table_poll(&g_table);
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
    gt_app_init(&g_app, "devices");
    gt_app_window* w = gt_app_window_create(&g_app, "Device Manager", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_DEVICES);
    gt_widget* root = gt_app_window_root(w);
    g_summary = gt_label(root, "");
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, NULL, NULL, NULL);
    refresh();
    show_rows();
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, REFRESH_TICKS, on_refresh_timer, NULL);
    gt_app_add_timer(&g_app, 1, poll_table, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
