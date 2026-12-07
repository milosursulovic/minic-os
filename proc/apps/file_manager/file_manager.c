// File Manager (Faza II point 30): browses the whole VFS namespace (the
// mount table at "/", MiniFS under /system, devfs, procfs, tmpfs, FAT32,
// ext2) through syscall 37, with an icon per entry. Built on the
// application framework (gui_toolkit/app.h).
//
// Double-click (or Enter) opens a folder, or a PNG/BMP image in the
// Image Viewer; Up (or Backspace) goes back.
// New file / New folder / Delete work under /system only - the other
// mounts either reflect live kernel state (/devices, /processes) or are
// read-only here. The MiniFS create/delete calls (syscalls 38/39) take
// MiniFS-relative paths, hence the /system prefix stripping.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 640
#define WINDOW_H 460
#define MAX_PATH_LEN 128
#define NAME_MAX 20  // kernel/fs/vfs/vfs.h's VFS_LIST_NAME_MAX
#define MAX_ENTRIES 64
#define HEADER_H 24
#define ROW_H 28
#define SIZE_COL_W 90
#define TYPE_COL_W 130
#define DOUBLE_CLICK_TICKS 50
#define SYSTEM_PREFIX "/system"

#define ROW_COLOR 0xFFFFFFu
#define ROW_ALT_COLOR 0xF3F6FAu
#define SELECTED_COLOR 0x3875D7u
#define HEADER_COLOR 0xDCE3ECu
#define TEXT_COLOR 0x202020u
#define DIM_COLOR 0x6B7785u

typedef struct {
    char name[NAME_MAX];
    uint32_t size;
    bool is_dir;
} entry;

static gt_app g_app;
static gt_widget* g_path_label;
static gt_widget* g_canvas;
static gt_widget* g_status;

static char g_path[MAX_PATH_LEN];  // "" = the namespace root
static entry g_entries[MAX_ENTRIES];
static int g_count;
static int g_selected = -1;
static int g_scroll;
static int g_last_click_row = -1;
static uint64_t g_last_click_tick;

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

static void append_uint(char* out, uint32_t max, uint32_t value) {
    char digits[12];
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

// Case-insensitive order, for sorting names.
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
    if (n <= e) {
        return false;
    }
    for (uint32_t i = 0; i < e; i++) {
        if (lower(name[n - e + i]) != ext[i]) {
            return false;
        }
    }
    return name[n - e - 1] == '.';
}

static bool starts_with(const char* s, const char* prefix) {
    while (*prefix != '\0') {
        if (*s++ != *prefix++) {
            return false;
        }
    }
    return true;
}

static void join_path(char* out, const char* base, const char* name) {
    copy_text(out, base, MAX_PATH_LEN);
    append_text(out, MAX_PATH_LEN, "/");
    append_text(out, MAX_PATH_LEN, name);
}

static bool writable_here(void) {
    return starts_with(g_path, SYSTEM_PREFIX) && (g_path[7] == '\0' || g_path[7] == '/');
}

// "/system/a/b" -> "a/b": the MiniFS-relative form syscalls 38/39 take.
static const char* minifs_relative(const char* path) {
    const char* rest = path + 7;  // strlen("/system")
    return rest[0] == '/' ? rest + 1 : rest;
}

// ---- entries ----

static int entry_icon(const entry* e) {
    if (e->is_dir) {
        return GT_ICON_FOLDER;
    }
    if (has_extension(e->name, "png") || has_extension(e->name, "bmp")) {
        return GT_ICON_IMAGE;
    }
    if (has_extension(e->name, "elf") || has_extension(e->name, "app")) {
        return GT_ICON_APP;
    }
    return GT_ICON_FILE;
}

static const char* entry_type(const entry* e) {
    if (e->is_dir) {
        return "Folder";
    }
    if (has_extension(e->name, "png")) {
        return "PNG image";
    }
    if (has_extension(e->name, "bmp")) {
        return "BMP image";
    }
    if (has_extension(e->name, "txt")) {
        return "Text document";
    }
    if (has_extension(e->name, "cfg")) {
        return "Settings file";
    }
    if (has_extension(e->name, "elf") || has_extension(e->name, "app")) {
        return "Program";
    }
    return "File";
}

// "512 B", "4.5 KB", "1.2 MB" - one decimal, '.' separator.
static void format_size(uint32_t bytes, char* out, uint32_t max) {
    out[0] = '\0';
    if (bytes < 1024) {
        append_uint(out, max, bytes);
        append_text(out, max, " B");
        return;
    }
    uint32_t unit = bytes < 1024 * 1024 ? 1024 : 1024 * 1024;
    uint32_t tenths = (uint32_t) (((uint64_t) bytes * 10 + unit / 2) / unit);
    append_uint(out, max, tenths / 10);
    append_text(out, max, ".");
    append_uint(out, max, tenths % 10);
    append_text(out, max, unit == 1024 ? " KB" : " MB");
}

// Folders first, then by name.
static bool entry_before(const entry* a, const entry* b) {
    if (a->is_dir != b->is_dir) {
        return a->is_dir;
    }
    return compare_names(a->name, b->name) < 0;
}

static void show_count(void) {
    char s[64];
    s[0] = '\0';
    append_uint(s, sizeof(s), (uint32_t) g_count);
    append_text(s, sizeof(s), g_count == 1 ? " item" : " items");
    if (g_path[0] != '\0' && !writable_here()) {
        append_text(s, sizeof(s), "  (read-only)");
    }
    gt_widget_set_text(g_status, s);
}

static void load(void) {
    g_count = 0;
    for (int slot = 0; slot < MAX_ENTRIES && g_count < MAX_ENTRIES; slot++) {
        entry e;
        if (!gt_fs_list(g_path, slot, e.name, &e.size, &e.is_dir)) {
            continue;  // MiniFS directories can have gaps
        }
        int at = g_count;
        while (at > 0 && entry_before(&e, &g_entries[at - 1])) {
            g_entries[at] = g_entries[at - 1];
            at--;
        }
        g_entries[at] = e;
        g_count++;
    }
    g_selected = -1;
    g_scroll = 0;
    gt_widget_set_text(g_path_label, g_path[0] != '\0' ? g_path : "/");
    show_count();
}

static void reload_keep_selection(const char* select_name) {
    load();
    for (int i = 0; i < g_count; i++) {
        if (select_name != NULL && compare_names(g_entries[i].name, select_name) == 0) {
            g_selected = i;
        }
    }
    gt_widget_redraw(g_canvas);
}

// ---- drawing ----

static int visible_rows(void) {
    int rows = ((int) g_canvas->r.height - HEADER_H) / ROW_H;
    return rows < 1 ? 1 : rows;
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    int32_t size_x = r.x + (int32_t) r.width - TYPE_COL_W - SIZE_COL_W;
    int32_t type_x = r.x + (int32_t) r.width - TYPE_COL_W;

    gt_batch_begin(id);
    gt_fill(id, r, ROW_COLOR);
    gt_fill(id, gt_make_rect(r.x, r.y, r.width, HEADER_H), HEADER_COLOR);
    gt_text_in_box(id, r.x + 36, r.y, HEADER_H, TEXT_COLOR, "Name");
    gt_text_in_box(id, size_x + 8, r.y, HEADER_H, TEXT_COLOR, "Size");
    gt_text_in_box(id, type_x + 8, r.y, HEADER_H, TEXT_COLOR, "Type");

    int rows = visible_rows();
    for (int row = 0; row < rows && g_scroll + row < g_count; row++) {
        int i = g_scroll + row;
        const entry* e = &g_entries[i];
        gt_rect rr = gt_make_rect(r.x, r.y + HEADER_H + row * ROW_H, r.width, ROW_H);
        bool selected = i == g_selected;
        gt_fill(id, rr, selected ? SELECTED_COLOR : ((i & 1) ? ROW_ALT_COLOR : ROW_COLOR));
        uint32_t fg = selected ? 0xFFFFFFu : TEXT_COLOR;
        uint32_t dim = selected ? 0xFFFFFFu : DIM_COLOR;
        gt_icon_draw(id, rr.x + 8, rr.y + (ROW_H - 20) / 2, entry_icon(e), 20);
        gt_text_in_box(id, rr.x + 36, rr.y, ROW_H, fg, e->name);
        if (!e->is_dir) {
            char size[16];
            format_size(e->size, size, sizeof(size));
            gt_text_in_box(id, size_x + 8, rr.y, ROW_H, dim, size);
        }
        gt_text_in_box(id, type_x + 8, rr.y, ROW_H, dim, entry_type(e));
    }
    if (g_count == 0) {
        gt_text_in_box(id, r.x + 36, r.y + HEADER_H + 8, ROW_H, DIM_COLOR, "This folder is empty.");
    }
    gt_batch_end(id);
}

static void ensure_visible(int i) {
    int rows = visible_rows();
    if (i < g_scroll) {
        g_scroll = i;
    } else if (i >= g_scroll + rows) {
        g_scroll = i - rows + 1;
    }
}

// ---- actions ----

// Hands an image to the Image Viewer (app id 10, port "app.viewer"),
// starting it first if it isn't running - its port appears once its
// _start has run gt_app_init, so retry for a moment.
#define VIEWER_APP_ID 10
#define VIEWER_START_TICKS 300

static void open_in_viewer(const char* name) {
    char msg[8 + MAX_PATH_LEN];
    copy_text(msg, "open ", sizeof(msg));
    char path[MAX_PATH_LEN];
    join_path(path, g_path, name);
    append_text(msg, sizeof(msg), path);
    char reply[8];
    int n = gt_app_send("viewer", msg, length_of(msg), reply, sizeof(reply));
    if (n < 0) {
        gt_widget_set_text(g_status, "Starting Image Viewer...");
        if (gt_spawn_app(VIEWER_APP_ID) < 0) {
            gt_widget_set_text(g_status, "Image Viewer couldn't start.");
            return;
        }
        uint64_t until = gt_get_ticks() + VIEWER_START_TICKS;
        while (n < 0 && gt_get_ticks() < until) {
            gt_sleep_ticks(2);
            n = gt_app_send("viewer", msg, length_of(msg), reply, sizeof(reply));
        }
    }
    bool ok = n == 2 && reply[0] == 'o' && reply[1] == 'k';
    char s[64];
    copy_text(s, name, sizeof(s));
    append_text(s, sizeof(s), ok ? " opened in Image Viewer." : " couldn't be opened.");
    gt_widget_set_text(g_status, s);
}

static void open_entry(int i) {
    if (i < 0 || i >= g_count) {
        return;
    }
    if (!g_entries[i].is_dir && entry_icon(&g_entries[i]) == GT_ICON_IMAGE) {
        open_in_viewer(g_entries[i].name);
        return;
    }
    if (!g_entries[i].is_dir) {
        char s[64];
        copy_text(s, g_entries[i].name, sizeof(s));
        append_text(s, sizeof(s), ": ");
        char size[16];
        format_size(g_entries[i].size, size, sizeof(size));
        append_text(s, sizeof(s), size);
        gt_widget_set_text(g_status, s);
        return;
    }
    char next[MAX_PATH_LEN];
    join_path(next, g_path, g_entries[i].name);
    copy_text(g_path, next, MAX_PATH_LEN);
    load();
    gt_widget_redraw(g_canvas);
}

static void go_up(void) {
    if (g_path[0] == '\0') {
        return;
    }
    char left[NAME_MAX];
    int cut = (int) length_of(g_path) - 1;
    while (cut >= 0 && g_path[cut] != '/') {
        cut--;
    }
    copy_text(left, &g_path[cut + 1], NAME_MAX);
    g_path[cut < 0 ? 0 : cut] = '\0';
    reload_keep_selection(left);  // the folder we came from stays selected
}

// "<base><n><ext>" - the first n (1..99) whose name isn't taken here.
static bool free_name(char* out, const char* base, const char* ext) {
    for (uint32_t n = 1; n < 100; n++) {
        out[0] = '\0';
        append_text(out, NAME_MAX, base);
        append_uint(out, NAME_MAX, n);
        append_text(out, NAME_MAX, ext);
        bool taken = false;
        for (int i = 0; i < g_count; i++) {
            if (compare_names(g_entries[i].name, out) == 0) {
                taken = true;
            }
        }
        if (!taken) {
            return true;
        }
    }
    return false;
}

static bool check_writable(void) {
    if (!writable_here()) {
        gt_widget_set_text(g_status, "Files can only be changed under /system.");
        return false;
    }
    return true;
}

static void new_file(void) {
    char name[NAME_MAX];
    if (!check_writable() || !free_name(name, "file", ".txt")) {
        return;
    }
    char path[MAX_PATH_LEN];
    join_path(path, g_path, name);
    uint8_t empty = 0;
    if (gt_vfs_write(path, &empty, 0) || gt_vfs_write(path, &empty, 1)) {
        reload_keep_selection(name);
        gt_widget_set_text(g_status, "File created.");
    } else {
        gt_widget_set_text(g_status, "The file couldn't be created (the folder may be full).");
    }
}

static void new_folder(void) {
    char name[NAME_MAX];
    if (!check_writable() || !free_name(name, "folder", "")) {
        return;
    }
    char path[MAX_PATH_LEN];
    join_path(path, g_path, name);
    if (gt_fs_mkdir((char*) minifs_relative(path))) {
        reload_keep_selection(name);
        gt_widget_set_text(g_status, "Folder created.");
    } else {
        gt_widget_set_text(g_status, "The folder couldn't be created (the folder may be full).");
    }
}

static void delete_selected(void) {
    if (!check_writable()) {
        return;
    }
    if (g_selected < 0 || g_selected >= g_count) {
        gt_widget_set_text(g_status, "Select something to delete first.");
        return;
    }
    entry* e = &g_entries[g_selected];
    char path[MAX_PATH_LEN];
    join_path(path, g_path, e->name);
    if (e->is_dir) {
        // The MiniFS delete doesn't cascade: never orphan a folder's files.
        char name[NAME_MAX];
        uint32_t size;
        bool is_dir;
        for (int slot = 0; slot < MAX_ENTRIES; slot++) {
            if (gt_fs_list(path, slot, name, &size, &is_dir)) {
                gt_widget_set_text(g_status, "Only empty folders can be deleted.");
                return;
            }
        }
    }
    char s[64];
    copy_text(s, e->name, sizeof(s));
    bool ok = gt_fs_delete((char*) minifs_relative(path));
    append_text(s, sizeof(s), ok ? " deleted." : " couldn't be deleted.");
    reload_keep_selection(NULL);
    gt_widget_set_text(g_status, s);
}

// ---- input ----

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) x;
    (void) ctx;
    if ((buttons & 1) == 0 || y < HEADER_H) {
        return;
    }
    int i = g_scroll + (y - HEADER_H) / ROW_H;
    if (i >= g_count) {
        g_selected = -1;
        gt_widget_redraw(w);
        return;
    }
    uint64_t now = gt_get_ticks();
    bool double_click = i == g_last_click_row && now - g_last_click_tick <= DOUBLE_CLICK_TICKS;
    g_last_click_row = double_click ? -1 : i;
    g_last_click_tick = now;
    g_selected = i;
    if (double_click) {
        open_entry(i);
    } else {
        gt_widget_redraw(w);
    }
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        g_scroll -= evt->wheel_delta * 3;
        int max_scroll = g_count - visible_rows();
        if (g_scroll > max_scroll) {
            g_scroll = max_scroll;
        }
        if (g_scroll < 0) {
            g_scroll = 0;
        }
        gt_widget_redraw(w);
        return;
    }
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    if ((evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0) {
        if (evt->scancode == GT_KEY_UP || evt->scancode == GT_KEY_DOWN) {
            int next = g_selected + (evt->scancode == GT_KEY_DOWN ? 1 : -1);
            if (g_selected < 0) {
                next = 0;
            }
            if (next >= 0 && next < g_count) {
                g_selected = next;
                ensure_visible(next);
                gt_widget_redraw(w);
            }
        } else if (evt->scancode == GT_KEY_DELETE) {
            delete_selected();
        }
    } else if (evt->ascii == '\n') {
        open_entry(g_selected);
    } else if (evt->ascii == 0x08) {
        go_up();
    }
}

static void on_up(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    go_up();
}

static void on_new_file(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    new_file();
}

static void on_new_folder(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    new_folder();
}

static void on_delete(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    delete_selected();
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "files");
    gt_app_window* w = gt_app_window_create(&g_app, "Files", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_FILES);
    gt_widget* root = gt_app_window_root(w);
    gt_widget* toolbar = gt_row(root);
    gt_button(toolbar, "Up", on_up, NULL);
    g_path_label = gt_label(toolbar, "/");
    gt_widget_stretch(g_path_label);
    gt_button(toolbar, "New file", on_new_file, NULL);
    gt_button(toolbar, "New folder", on_new_folder, NULL);
    gt_button(toolbar, "Delete", on_delete, NULL);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, NULL, NULL);
    g_status = gt_label(root, "");
    g_path[0] = '\0';
    load();
    gt_app_window_show(w);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
