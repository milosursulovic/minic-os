// File Manager (Faza II point 30): browses the whole VFS namespace (the
// mount table at "/", MiniFS under /system, /apps and /users, devfs,
// procfs, tmpfs, FAT32, ext2) through syscall 37, with an icon per entry.
// Built on the application framework (gui_toolkit/app.h).
//
//   - a sidebar of places (each mount the root lists) and Back/Forward/Up;
//   - double-click or Enter opens: a folder in place, an image in the
//     Image Viewer, a text file in the Editor (both started if needed,
//     then sent "open <path>" on their app port);
//   - New file / New folder, Rename in place (F2), Delete (a folder that
//     isn't empty asks for a second Delete first), Cut/Copy/Paste
//     (Ctrl+X/C/V), from the menu bar, the keyboard or a right click.
//
// Changes go through the generic VFS calls (vfs_write, unlink, syscall
// 158's vfs_mkdir), so they work on every mount that takes writes
// (syscall 159 tells which). The VFS has no rename or overwrite, so a
// rename or a move is a copy followed by deleting the original - and the
// original is only deleted once the whole copy succeeded.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 760
#define WINDOW_H 500
#define MAX_PATH_LEN 128
#define NAME_MAX 20  // kernel/fs/vfs/vfs.h's VFS_LIST_NAME_MAX
#define MAX_ENTRIES 256
#define MINIFS_SLOTS 16  // kernel/fs/minifs/minifs.h's MINIFS_MAX_FILES
#define HISTORY_MAX 16
#define MAX_PLACES 8
#define MAX_TREE_DEPTH 8
#define MAX_COPY_BYTES (64u * 1024 * 1024)  // one gt_mem_map region
#define SIDEBAR_W 150
#define HEADER_H 24
#define ROW_H 28
#define PLACE_H 30
#define SIZE_COL_W 90
#define TYPE_COL_W 130
#define DOUBLE_CLICK_TICKS 50
#define CONFIRM_TICKS 300

#define KEY_ESCAPE 0x01
#define KEY_F2 0x3C
#define KEY_F5 0x3F

#define ROW_COLOR 0xFFFFFFu
#define ROW_ALT_COLOR 0xF3F6FAu
#define SELECTED_COLOR 0x3875D7u
#define HEADER_COLOR 0xDCE3ECu
#define SIDEBAR_COLOR 0xEEF1F5u
#define PLACE_ACTIVE_COLOR 0xD5E2F6u
#define TEXT_COLOR 0x202020u
#define DIM_COLOR 0x6B7785u
#define CUT_COLOR 0x9AA3AEu

// Apps a file is handed to (syscall 41 ids, "app.<port>" names).
#define EDITOR_APP_ID 6
#define VIEWER_APP_ID 10
#define ARCHIVE_APP_ID 12
#define PLAYER_APP_ID 14
#define APP_START_TICKS 300

// Menu bar.
#define MENU_FILE 0
#define MENU_EDIT 1
#define MENU_GO 2

// Actions, shared by the menus, the context menu and the keyboard.
#define ACT_OPEN 0
#define ACT_OPEN_EDITOR 1
#define ACT_NEW_FILE 2
#define ACT_NEW_FOLDER 3
#define ACT_RENAME 4
#define ACT_DELETE 5
#define ACT_CUT 6
#define ACT_COPY 7
#define ACT_PASTE 8
#define ACT_BACK 9
#define ACT_FORWARD 10
#define ACT_UP 11
#define ACT_REFRESH 12
#define ACT_EXTRACT 13
#define ACT_COMPRESS 14

typedef struct {
    char name[NAME_MAX];
    uint32_t size;
    bool is_dir;
} entry;

typedef struct {
    char label[16];
    char path[16];
    int icon;
} place;

static gt_app g_app;
static gt_app_window* g_window;
static gt_widget* g_path_label;
static gt_widget* g_canvas;
static gt_widget* g_status;

static char g_path[MAX_PATH_LEN];  // "" = the namespace root
static bool g_writable;
static entry g_entries[MAX_ENTRIES];
static int g_count;
static int g_selected = -1;
static int g_scroll;
static int g_last_click_row = -1;
static uint64_t g_last_click_tick;

static char g_back[HISTORY_MAX][MAX_PATH_LEN];
static int g_back_count;
static char g_forward[HISTORY_MAX][MAX_PATH_LEN];
static int g_forward_count;

static place g_places[MAX_PLACES];
static int g_place_count;

// Clipboard: one file or folder, copied or cut.
static char g_clip_path[MAX_PATH_LEN];
static bool g_clip_cut;

// In-place rename (or naming a new item): the row being edited.
static int g_rename_index = -1;
static char g_rename_text[NAME_MAX];

// A non-empty folder is deleted on a second Delete within CONFIRM_TICKS.
static char g_confirm_path[MAX_PATH_LEN];
static uint64_t g_confirm_tick;

static gt_context_menu g_context;
static int g_context_actions[GT_MENU_MAX_ITEMS];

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

// Entry names compare without case: FAT32 lists its short names upper-
// cased ("NEWDIR" for a folder created as "newdir").
static bool names_equal(const char* a, const char* b) {
    return compare_names(a, b) == 0;
}

static bool same_text(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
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

// True if path is prefix itself or something inside it.
static bool path_within(const char* path, const char* prefix) {
    uint32_t n = length_of(prefix);
    for (uint32_t i = 0; i < n; i++) {
        if (path[i] != prefix[i]) {
            return false;
        }
    }
    return path[n] == '\0' || path[n] == '/';
}

static void join_path(char* out, const char* base, const char* name) {
    copy_text(out, base, MAX_PATH_LEN);
    append_text(out, MAX_PATH_LEN, "/");
    append_text(out, MAX_PATH_LEN, name);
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

// "/ext2/docs/a.txt" -> "/ext2/docs"; right under the root -> "".
static void parent_of(const char* path, char* out) {
    copy_text(out, path, MAX_PATH_LEN);
    int cut = last_slash(out);
    out[cut > 0 ? cut : 0] = '\0';
}

static void set_status(const char* a, const char* b) {
    char s[160];
    copy_text(s, a, sizeof(s));
    append_text(s, sizeof(s), b);
    gt_widget_set_text(g_status, s);
}

// ---- entries ----

static bool is_image_name(const char* name) {
    return has_extension(name, "png") || has_extension(name, "bmp");
}

static bool is_text_name(const char* name) {
    return has_extension(name, "txt") || has_extension(name, "cfg") || has_extension(name, "md")
        || has_extension(name, "log") || has_extension(name, "ini") || has_extension(name, "conf")
        || has_extension(name, "c") || has_extension(name, "h") || has_extension(name, "s")
        || has_extension(name, "sh") || has_extension(name, "json") || has_extension(name, "csv")
        || has_extension(name, "xml") || has_extension(name, "html") || has_extension(name, "css")
        || has_extension(name, "js") || has_extension(name, "py");
}

static bool is_archive_name(const char* name) {
    return has_extension(name, "zip") || has_extension(name, "tar") || has_extension(name, "gz")
        || has_extension(name, "tgz");
}

static bool is_audio_name(const char* name) {
    return has_extension(name, "mp3") || has_extension(name, "wav");
}

static int entry_icon(const entry* e) {
    if (e->is_dir) {
        return GT_ICON_FOLDER;
    }
    if (is_image_name(e->name)) {
        return GT_ICON_IMAGE;
    }
    if (is_archive_name(e->name)) {
        return GT_ICON_ARCHIVE;
    }
    if (is_audio_name(e->name)) {
        return GT_ICON_AUDIO;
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
    if (has_extension(e->name, "cfg")) {
        return "Settings file";
    }
    if (has_extension(e->name, "mp3")) {
        return "MP3 audio";
    }
    if (has_extension(e->name, "wav")) {
        return "WAV audio";
    }
    if (has_extension(e->name, "zip")) {
        return "ZIP archive";
    }
    if (has_extension(e->name, "tar")) {
        return "TAR archive";
    }
    if (has_extension(e->name, "gz") || has_extension(e->name, "tgz")) {
        return "GZIP archive";
    }
    if (has_extension(e->name, "elf") || has_extension(e->name, "app")) {
        return "Program";
    }
    if (is_text_name(e->name)) {
        return "Text document";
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

// Entry `index` of dir: the syscall-37 listing. Only MiniFS (16 slots per
// folder) leaves gaps; every other mount lists densely, so a miss past
// slot 16 means the end - *done tells the caller to stop.
static bool list_slot(const char* dir, int index, entry* out, bool* done) {
    *done = false;
    if (gt_fs_list((char*) dir, index, out->name, &out->size, &out->is_dir)) {
        return true;
    }
    *done = index >= MINIFS_SLOTS - 1;
    return false;
}

static void show_count(void) {
    char s[96];
    s[0] = '\0';
    append_uint(s, sizeof(s), (uint32_t) g_count);
    append_text(s, sizeof(s), g_count == 1 ? " item" : " items");
    if (!g_writable) {
        append_text(s, sizeof(s), "  (read-only)");
    }
    gt_widget_set_text(g_status, s);
}

static void load(void) {
    g_count = 0;
    bool done = false;
    for (int slot = 0; !done && g_count < MAX_ENTRIES; slot++) {
        entry e;
        if (!list_slot(g_path, slot, &e, &done)) {
            continue;
        }
        int at = g_count;
        while (at > 0 && entry_before(&e, &g_entries[at - 1])) {
            g_entries[at] = g_entries[at - 1];
            at--;
        }
        g_entries[at] = e;
        g_count++;
    }
    g_writable = g_path[0] != '\0' && gt_vfs_writable(g_path);
    g_selected = -1;
    g_scroll = 0;
    g_rename_index = -1;
    gt_widget_set_text(g_path_label, g_path[0] != '\0' ? g_path : "Computer");
    show_count();
}

static int find_entry(const char* name) {
    for (int i = 0; i < g_count; i++) {
        if (names_equal(g_entries[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static int visible_rows(void) {
    int rows = ((int) g_canvas->r.height - HEADER_H) / ROW_H;
    return rows < 1 ? 1 : rows;
}

static void ensure_visible(int i) {
    int rows = visible_rows();
    if (i < g_scroll) {
        g_scroll = i;
    } else if (i >= g_scroll + rows) {
        g_scroll = i - rows + 1;
    }
}

static void reload_select(const char* select_name) {
    load();
    if (select_name != NULL) {
        g_selected = find_entry(select_name);
        if (g_selected >= 0) {
            ensure_visible(g_selected);
        }
    }
    gt_widget_redraw(g_canvas);
}

// ---- navigation ----

static void push_history(char stack[HISTORY_MAX][MAX_PATH_LEN], int* count, const char* path) {
    if (*count == HISTORY_MAX) {
        for (int i = 1; i < HISTORY_MAX; i++) {
            copy_text(stack[i - 1], stack[i], MAX_PATH_LEN);
        }
        *count = HISTORY_MAX - 1;
    }
    copy_text(stack[*count], path, MAX_PATH_LEN);
    *count = *count + 1;
}

// Goes to path, remembering where we were; select = a name to select there.
static void navigate(const char* path, const char* select) {
    if (same_text(path, g_path)) {
        return;
    }
    push_history(g_back, &g_back_count, g_path);
    g_forward_count = 0;
    copy_text(g_path, path, MAX_PATH_LEN);
    reload_select(select);
}

static void go_back(void) {
    if (g_back_count == 0) {
        return;
    }
    char came_from[MAX_PATH_LEN];
    copy_text(came_from, g_path, MAX_PATH_LEN);
    push_history(g_forward, &g_forward_count, g_path);
    g_back_count--;
    copy_text(g_path, g_back[g_back_count], MAX_PATH_LEN);
    // Coming back out of a subfolder selects it.
    reload_select(path_within(came_from, g_path) && g_path[0] != '\0' ? name_of(came_from) : NULL);
}

static void go_forward(void) {
    if (g_forward_count == 0) {
        return;
    }
    push_history(g_back, &g_back_count, g_path);
    g_forward_count--;
    copy_text(g_path, g_forward[g_forward_count], MAX_PATH_LEN);
    reload_select(NULL);
}

static void go_up(void) {
    if (g_path[0] == '\0') {
        return;
    }
    char parent[MAX_PATH_LEN];
    char came_from[NAME_MAX];
    copy_text(came_from, name_of(g_path), NAME_MAX);
    parent_of(g_path, parent);
    navigate(parent, came_from);  // the folder we came from stays selected
}

// The sidebar: every well-known mount the root actually lists.
static void add_place(const char* label, const char* path, int icon) {
    if (g_place_count >= MAX_PLACES) {
        return;
    }
    copy_text(g_places[g_place_count].label, label, sizeof(g_places[0].label));
    copy_text(g_places[g_place_count].path, path, sizeof(g_places[0].path));
    g_places[g_place_count].icon = icon;
    g_place_count++;
}

static void load_places(void) {
    add_place("Computer", "", GT_ICON_LOGO);
    bool have[6] = {false, false, false, false, false, false};
    bool done = false;
    for (int slot = 0; !done; slot++) {
        entry e;
        if (!list_slot("", slot, &e, &done)) {
            continue;
        }
        if (names_equal(e.name, "system")) have[0] = true;
        if (names_equal(e.name, "apps")) have[1] = true;
        if (names_equal(e.name, "users")) have[2] = true;
        if (names_equal(e.name, "temp")) have[3] = true;
        if (names_equal(e.name, "ext2")) have[4] = true;
        if (names_equal(e.name, "fat32")) have[5] = true;
    }
    if (have[0]) add_place("System", "/system", GT_ICON_FOLDER);
    if (have[1]) add_place("Apps", "/apps", GT_ICON_FOLDER);
    if (have[2]) add_place("Users", "/users", GT_ICON_FOLDER);
    if (have[3]) add_place("Temp", "/temp", GT_ICON_FOLDER);
    if (have[4]) add_place("ext2 disk", "/ext2", GT_ICON_DEVICES);
    if (have[5]) add_place("FAT32 disk", "/fat32", GT_ICON_DEVICES);
}

// ---- opening files in other apps ----

// Hands path to the app on port `port` (syscall-41 id app_id), starting
// it first if it isn't running - its port appears once its _start has
// run gt_app_init, so retry for a moment.
// verb: "open" (the app shows path), or one it defines ("extract",
// "compress" for the Archive Manager). True if it answered "ok".
static bool send_to_app(int app_id, const char* port, const char* app_label, const char* verb, const char* path) {
    char msg[16 + MAX_PATH_LEN];
    copy_text(msg, verb, sizeof(msg));
    append_text(msg, sizeof(msg), " ");
    append_text(msg, sizeof(msg), path);
    char reply[8];
    int n = gt_app_send(port, msg, length_of(msg), reply, sizeof(reply));
    if (n < 0) {
        set_status("Starting ", app_label);
        if (gt_spawn_app(app_id) < 0) {
            set_status(app_label, " couldn't start.");
            return false;
        }
        uint64_t until = gt_get_ticks() + APP_START_TICKS;
        while (n < 0 && gt_get_ticks() < until) {
            gt_sleep_ticks(2);
            n = gt_app_send(port, msg, length_of(msg), reply, sizeof(reply));
        }
    }
    return n == 2 && reply[0] == 'o' && reply[1] == 'k';
}

static void open_with(int app_id, const char* port, const char* app_label, const char* path) {
    bool ok = send_to_app(app_id, port, app_label, "open", path);
    char s[96];
    copy_text(s, name_of(path), sizeof(s));
    append_text(s, sizeof(s), ok ? " opened in " : " couldn't be opened in ");
    append_text(s, sizeof(s), app_label);
    append_text(s, sizeof(s), ".");
    gt_widget_set_text(g_status, s);
}

// "Extract here" / "Compress to ZIP": the Archive Manager does the work
// (and shows the result); the new folder or .zip appears here after.
static bool check_writable(void);

static void archive_action(bool compress) {
    if (!check_writable() || g_selected < 0 || g_selected >= g_count) {
        return;
    }
    char name[NAME_MAX];
    copy_text(name, g_entries[g_selected].name, NAME_MAX);
    char path[MAX_PATH_LEN];
    join_path(path, g_path, name);
    gt_widget_set_text(g_status, compress ? "Compressing..." : "Extracting...");
    bool ok = send_to_app(ARCHIVE_APP_ID, "archive", "Archive Manager", compress ? "compress" : "extract", path);
    reload_select(name);
    set_status(name, ok ? (compress ? ": compressed." : ": extracted.") : ": failed - see Archive Manager.");
}

static void open_entry(int i, bool force_editor) {
    if (i < 0 || i >= g_count) {
        return;
    }
    entry* e = &g_entries[i];
    char path[MAX_PATH_LEN];
    join_path(path, g_path, e->name);
    if (e->is_dir) {
        if (!force_editor) {
            navigate(path, NULL);
        }
        return;
    }
    if (!force_editor && is_image_name(e->name)) {
        open_with(VIEWER_APP_ID, "viewer", "Image Viewer", path);
    } else if (!force_editor && is_archive_name(e->name)) {
        open_with(ARCHIVE_APP_ID, "archive", "Archive Manager", path);
    } else if (!force_editor && is_audio_name(e->name)) {
        open_with(PLAYER_APP_ID, "player", "Media Player", path);
    } else if (force_editor || is_text_name(e->name)) {
        open_with(EDITOR_APP_ID, "editor", "Editor", path);
    } else {
        set_status(e->name, ": no app opens this kind of file (right-click > Open in Editor).");
    }
}

// ---- file operations ----

static bool exists(const char* path) {
    uint32_t size;
    bool is_dir;
    uint8_t uid;
    uint8_t mode;
    char p[MAX_PATH_LEN];
    copy_text(p, path, sizeof(p));
    if (gt_vfs_stat(p, &size, &is_dir, &uid, &mode)) {
        return true;
    }
    // Not every mount implements stat: fall back to its folder's listing.
    char dir[MAX_PATH_LEN];
    parent_of(path, dir);
    bool done = false;
    for (int slot = 0; !done; slot++) {
        entry e;
        if (list_slot(dir, slot, &e, &done) && names_equal(e.name, name_of(path))) {
            return true;
        }
    }
    return false;
}

// A name in dir that isn't taken: `name` itself, else "base_2.ext",
// "base_3.ext"..., the base shortened to fit NAME_MAX. No spaces or
// parentheses: a FAT32 short name can't hold the former.
static bool free_name_in(const char* dir, const char* name, char* out) {
    char path[MAX_PATH_LEN];
    join_path(path, dir, name);
    if (!exists(path)) {
        copy_text(out, name, NAME_MAX);
        return true;
    }
    int dot = -1;
    for (int i = 1; name[i] != '\0'; i++) {  // a leading dot isn't an extension
        if (name[i] == '.') {
            dot = i;
        }
    }
    const char* ext = dot > 0 ? &name[dot] : "";
    uint32_t base_len = dot > 0 ? (uint32_t) dot : length_of(name);
    for (uint32_t n = 2; n < 100; n++) {
        char suffix[8];
        copy_text(suffix, "_", sizeof(suffix));
        append_uint(suffix, sizeof(suffix), n);
        uint32_t room = NAME_MAX - 1 - length_of(suffix) - length_of(ext);
        uint32_t keep = base_len < room ? base_len : room;
        for (uint32_t i = 0; i < keep; i++) {
            out[i] = name[i];
        }
        out[keep] = '\0';
        append_text(out, NAME_MAX, suffix);
        append_text(out, NAME_MAX, ext);
        join_path(path, dir, out);
        if (!exists(path)) {
            return true;
        }
    }
    return false;
}

static bool copy_file(const char* src, const char* dst) {
    char s[MAX_PATH_LEN];
    char d[MAX_PATH_LEN];
    copy_text(s, src, sizeof(s));
    copy_text(d, dst, sizeof(d));
    uint32_t size = 0;
    bool is_dir = false;
    uint8_t uid;
    uint8_t mode;
    if (!gt_vfs_stat(s, &size, &is_dir, &uid, &mode)) {
        // A mount without stat: its listing has the size.
        char dir[MAX_PATH_LEN];
        parent_of(src, dir);
        bool found = false;
        bool done = false;
        for (int slot = 0; !done && !found; slot++) {
            entry e;
            if (list_slot(dir, slot, &e, &done) && names_equal(e.name, name_of(src))) {
                size = e.size;
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    if (size > MAX_COPY_BYTES) {
        return false;
    }
    // One byte more than the file: a short read means a truncated file.
    uint64_t bytes = (uint64_t) size + 1;
    uint8_t* buf = (uint8_t*) gt_mem_map(bytes, GT_MEM_READ | GT_MEM_WRITE);
    if (buf == NULL) {
        return false;
    }
    int n = gt_vfs_read(s, buf, size + 1);
    bool ok = n == (int) size;
    if (ok) {
        // Some backends refuse a zero-length create; a 1-byte one then.
        ok = gt_vfs_write(d, buf, size) || (size == 0 && gt_vfs_write(d, buf, 1));
    }
    gt_mem_unmap((uint64_t) buf, bytes);
    return ok;
}

static bool copy_tree(const char* src, const char* dst, bool is_dir, int depth) {
    if (!is_dir) {
        return copy_file(src, dst);
    }
    if (depth > MAX_TREE_DEPTH || !gt_vfs_mkdir(dst)) {
        return false;
    }
    bool done = false;
    for (int slot = 0; !done; slot++) {
        entry e;
        if (!list_slot(src, slot, &e, &done)) {
            continue;
        }
        char s[MAX_PATH_LEN];
        char d[MAX_PATH_LEN];
        join_path(s, src, e.name);
        join_path(d, dst, e.name);
        if (!copy_tree(s, d, e.is_dir, depth + 1)) {
            return false;
        }
    }
    return true;
}

static bool delete_tree(const char* path, bool is_dir, int depth) {
    if (is_dir) {
        if (depth > MAX_TREE_DEPTH) {
            return false;
        }
        // Always the first child left, until none are.
        bool more = true;
        while (more) {
            more = false;
            bool done = false;
            for (int slot = 0; !done && !more; slot++) {
                entry e;
                if (!list_slot(path, slot, &e, &done)) {
                    continue;
                }
                char child[MAX_PATH_LEN];
                join_path(child, path, e.name);
                if (!delete_tree(child, e.is_dir, depth + 1)) {
                    return false;
                }
                more = true;
            }
        }
    }
    char p[MAX_PATH_LEN];
    copy_text(p, path, sizeof(p));
    return gt_vfs_unlink(p);
}

static bool folder_empty(const char* path) {
    bool done = false;
    for (int slot = 0; !done; slot++) {
        entry e;
        if (list_slot(path, slot, &e, &done)) {
            return false;
        }
    }
    return true;
}

static bool check_writable(void) {
    if (!g_writable) {
        gt_widget_set_text(g_status, g_path[0] == '\0' ? "The top level only lists the disks and folders."
                                                       : "This folder is read-only.");
        return false;
    }
    return true;
}

static bool check_selection(const char* what) {
    if (g_selected < 0 || g_selected >= g_count) {
        set_status("Select something to ", what);
        return false;
    }
    return true;
}

static void start_rename(int i) {
    g_rename_index = i;
    copy_text(g_rename_text, g_entries[i].name, NAME_MAX);
    ensure_visible(i);
    gt_widget_set_text(g_status, "Type the new name, then Enter (Esc cancels).");
    gt_widget_redraw(g_canvas);
}

// New items get a friendly name, or a FAT32-safe short one (8.3, no
// spaces) where the disk refuses the first.
static bool create_file(const char* base, char* name) {
    if (!free_name_in(g_path, base, name)) {
        return false;
    }
    char path[MAX_PATH_LEN];
    join_path(path, g_path, name);
    uint8_t empty = 0;
    return gt_vfs_write(path, &empty, 0) || gt_vfs_write(path, &empty, 1);
}

static bool create_folder(const char* base, char* name) {
    if (!free_name_in(g_path, base, name)) {
        return false;
    }
    char path[MAX_PATH_LEN];
    join_path(path, g_path, name);
    return gt_vfs_mkdir(path);
}

static void new_file(void) {
    char name[NAME_MAX];
    if (!check_writable()) {
        return;
    }
    if (create_file("New file.txt", name) || create_file("newfile.txt", name)) {
        reload_select(name);
        if (g_selected >= 0) {
            start_rename(g_selected);
        }
    } else {
        gt_widget_set_text(g_status, "The file couldn't be created here.");
    }
}

static void new_folder(void) {
    char name[NAME_MAX];
    if (!check_writable()) {
        return;
    }
    if (create_folder("New folder", name) || create_folder("newdir", name)) {
        reload_select(name);
        if (g_selected >= 0) {
            start_rename(g_selected);
        }
    } else {
        gt_widget_set_text(g_status, "This disk can't make folders here.");
    }
}

static void finish_rename(bool apply) {
    int i = g_rename_index;
    g_rename_index = -1;
    if (!apply || i < 0 || i >= g_count) {
        show_count();
        gt_widget_redraw(g_canvas);
        return;
    }
    entry e = g_entries[i];
    if (same_text(g_rename_text, e.name)) {
        show_count();
        gt_widget_redraw(g_canvas);
        return;
    }
    if (g_rename_text[0] == '\0' || g_rename_text[0] == '.') {
        gt_widget_set_text(g_status, "That name can't be used.");
        gt_widget_redraw(g_canvas);
        return;
    }
    char from[MAX_PATH_LEN];
    char to[MAX_PATH_LEN];
    join_path(from, g_path, e.name);
    join_path(to, g_path, g_rename_text);
    if (exists(to)) {
        set_status(g_rename_text, " already exists.");
        gt_widget_redraw(g_canvas);
        return;
    }
    if (!copy_tree(from, to, e.is_dir, 0)) {
        delete_tree(to, e.is_dir, 0);  // don't leave half a copy behind
        set_status(e.name, " couldn't be renamed.");
        reload_select(e.name);
        return;
    }
    delete_tree(from, e.is_dir, 0);
    char name[NAME_MAX];
    copy_text(name, g_rename_text, NAME_MAX);
    reload_select(name);
    set_status(name, ": renamed.");
}

static void delete_selected(void) {
    if (!check_writable() || !check_selection("delete.")) {
        return;
    }
    entry e = g_entries[g_selected];
    char path[MAX_PATH_LEN];
    join_path(path, g_path, e.name);
    if (e.is_dir && !folder_empty(path)) {
        uint64_t now = gt_get_ticks();
        if (!same_text(g_confirm_path, path) || now - g_confirm_tick > CONFIRM_TICKS) {
            copy_text(g_confirm_path, path, MAX_PATH_LEN);
            g_confirm_tick = now;
            set_status(e.name, " isn't empty: press Delete again to delete it all.");
            return;
        }
    }
    g_confirm_path[0] = '\0';
    bool ok = delete_tree(path, e.is_dir, 0);
    int keep = g_selected;
    reload_select(NULL);
    if (g_count > 0) {
        g_selected = keep < g_count ? keep : g_count - 1;
        gt_widget_redraw(g_canvas);
    }
    set_status(e.name, ok ? " deleted." : " couldn't be (completely) deleted.");
}

static void clip_selected(bool cut) {
    if (!check_selection(cut ? "cut." : "copy.")) {
        return;
    }
    join_path(g_clip_path, g_path, g_entries[g_selected].name);
    g_clip_cut = cut;
    if (cut && !g_writable) {
        g_clip_cut = false;  // nothing can be removed from here: a copy then
    }
    set_status(g_entries[g_selected].name, g_clip_cut ? " cut - paste it in another folder." : " copied.");
    gt_widget_redraw(g_canvas);
}

static void paste(void) {
    if (g_clip_path[0] == '\0') {
        gt_widget_set_text(g_status, "Nothing to paste - cut or copy something first.");
        return;
    }
    if (!check_writable()) {
        return;
    }
    char src[MAX_PATH_LEN];
    copy_text(src, g_clip_path, MAX_PATH_LEN);
    char src_dir[MAX_PATH_LEN];
    parent_of(src, src_dir);
    if (path_within(g_path, src)) {
        gt_widget_set_text(g_status, "A folder can't be pasted inside itself.");
        return;
    }
    if (g_clip_cut && same_text(src_dir, g_path)) {
        return;  // moving into the folder it's already in
    }
    // Is it a folder? Its own folder's listing says.
    bool is_dir = false;
    bool found = false;
    bool done = false;
    for (int slot = 0; !done && !found; slot++) {
        entry e;
        if (list_slot(src_dir, slot, &e, &done) && names_equal(e.name, name_of(src))) {
            is_dir = e.is_dir;
            found = true;
        }
    }
    if (!found) {
        set_status(name_of(src), " isn't there any more.");
        g_clip_path[0] = '\0';
        return;
    }
    char name[NAME_MAX];
    if (!free_name_in(g_path, name_of(src), name)) {
        gt_widget_set_text(g_status, "No free name to paste under.");
        return;
    }
    char dst[MAX_PATH_LEN];
    join_path(dst, g_path, name);
    gt_widget_set_text(g_status, "Pasting...");
    if (!copy_tree(src, dst, is_dir, 0)) {
        delete_tree(dst, is_dir, 0);
        reload_select(NULL);
        set_status(name_of(src), " couldn't be pasted here (too big, or a name this disk can't hold).");
        return;
    }
    if (g_clip_cut) {
        delete_tree(src, is_dir, 0);
        g_clip_path[0] = '\0';
    }
    reload_select(name);
    set_status(name, " pasted.");
}

static void run_action(int action) {
    if (g_rename_index >= 0) {
        finish_rename(true);
    }
    switch (action) {
    case ACT_OPEN: open_entry(g_selected, false); break;
    case ACT_OPEN_EDITOR: open_entry(g_selected, true); break;
    case ACT_NEW_FILE: new_file(); break;
    case ACT_NEW_FOLDER: new_folder(); break;
    case ACT_RENAME:
        if (check_writable() && check_selection("rename.")) {
            start_rename(g_selected);
        }
        break;
    case ACT_DELETE: delete_selected(); break;
    case ACT_CUT: clip_selected(true); break;
    case ACT_COPY: clip_selected(false); break;
    case ACT_PASTE: paste(); break;
    case ACT_BACK: go_back(); break;
    case ACT_FORWARD: go_forward(); break;
    case ACT_UP: go_up(); break;
    case ACT_REFRESH: reload_select(g_selected >= 0 ? g_entries[g_selected].name : NULL); break;
    case ACT_EXTRACT: archive_action(false); break;
    case ACT_COMPRESS: archive_action(true); break;
    default: break;
    }
}

// ---- drawing ----

static int place_at_path(void) {
    int best = 0;
    uint32_t best_len = 0;
    for (int i = 1; i < g_place_count; i++) {
        uint32_t n = length_of(g_places[i].path);
        if (n > best_len && path_within(g_path, g_places[i].path)) {
            best = i;
            best_len = n;
        }
    }
    return g_path[0] == '\0' ? 0 : (best_len > 0 ? best : -1);
}

static void draw_sidebar(int id, gt_rect r) {
    gt_fill(id, gt_make_rect(r.x, r.y, SIDEBAR_W, r.height), SIDEBAR_COLOR);
    gt_fill(id, gt_make_rect(r.x + SIDEBAR_W - 1, r.y, 1, r.height), HEADER_COLOR);
    int active = place_at_path();
    for (int i = 0; i < g_place_count; i++) {
        gt_rect pr = gt_make_rect(r.x + 6, r.y + 8 + i * PLACE_H, SIDEBAR_W - 12, PLACE_H - 2);
        if (i == active) {
            gt_fill(id, pr, PLACE_ACTIVE_COLOR);
        }
        gt_icon_draw(id, pr.x + 6, pr.y + (pr.height - 18) / 2, g_places[i].icon, 18);
        gt_text_in_box(id, pr.x + 32, pr.y, pr.height, TEXT_COLOR, g_places[i].label);
    }
}

static void draw_rename_box(int id, gt_rect rr, int32_t x, int32_t width) {
    gt_rect box = gt_make_rect(x - 4, rr.y + 3, (uint32_t) width, ROW_H - 6);
    gt_fill(id, box, SELECTED_COLOR);
    gt_fill(id, gt_make_rect(box.x + 1, box.y + 1, box.width - 2, box.height - 2), 0xFFFFFFu);
    gt_text_in_box(id, x, rr.y, ROW_H, TEXT_COLOR, g_rename_text);
    int32_t caret = x + (int32_t) gt_text_width(g_rename_text) + 1;
    gt_fill(id, gt_make_rect(caret, box.y + 4, 1, box.height - 8), TEXT_COLOR);
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect all = w->r;
    gt_rect r = gt_make_rect(all.x + SIDEBAR_W, all.y, all.width - SIDEBAR_W, all.height);
    int32_t size_x = r.x + (int32_t) r.width - TYPE_COL_W - SIZE_COL_W;
    int32_t type_x = r.x + (int32_t) r.width - TYPE_COL_W;

    gt_batch_begin(id);
    draw_sidebar(id, all);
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
        char path[MAX_PATH_LEN];
        join_path(path, g_path, e->name);
        bool cut = g_clip_cut && same_text(path, g_clip_path);
        uint32_t fg = selected ? 0xFFFFFFu : (cut ? CUT_COLOR : TEXT_COLOR);
        uint32_t dim = selected ? 0xFFFFFFu : DIM_COLOR;
        gt_icon_draw(id, rr.x + 8, rr.y + (ROW_H - 20) / 2, entry_icon(e), 20);
        if (i == g_rename_index) {
            draw_rename_box(id, rr, rr.x + 36, size_x - rr.x - 40);
        } else {
            gt_text_in_box(id, rr.x + 36, rr.y, ROW_H, fg, e->name);
        }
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

// ---- input ----

static void open_context_menu(bool on_item) {
    const char* items[GT_MENU_MAX_ITEMS];
    int n = 0;
    if (on_item) {
        items[n] = "Open";
        g_context_actions[n++] = ACT_OPEN;
        if (!g_entries[g_selected].is_dir) {
            items[n] = "Open in Editor";
            g_context_actions[n++] = ACT_OPEN_EDITOR;
        }
        items[n] = "Cut";
        g_context_actions[n++] = ACT_CUT;
        items[n] = "Copy";
        g_context_actions[n++] = ACT_COPY;
        if (g_writable) {
            items[n] = "Rename";
            g_context_actions[n++] = ACT_RENAME;
            items[n] = "Delete";
            g_context_actions[n++] = ACT_DELETE;
            if (!g_entries[g_selected].is_dir && is_archive_name(g_entries[g_selected].name)) {
                items[n] = "Extract here";
                g_context_actions[n++] = ACT_EXTRACT;
            }
            items[n] = "Compress to ZIP";
            g_context_actions[n++] = ACT_COMPRESS;
        }
    } else {
        if (g_writable) {
            items[n] = "New file";
            g_context_actions[n++] = ACT_NEW_FILE;
            items[n] = "New folder";
            g_context_actions[n++] = ACT_NEW_FOLDER;
        }
        items[n] = "Refresh";
        g_context_actions[n++] = ACT_REFRESH;
    }
    if (g_writable && g_clip_path[0] != '\0') {
        items[n] = "Paste";
        g_context_actions[n++] = ACT_PASTE;
    }
    // Re-armed on every right press: the poll (a timer, next loop turn)
    // sees the button as newly down and opens the popup at the mouse.
    gt_rect list = gt_make_rect(g_canvas->r.x + SIDEBAR_W, g_canvas->r.y, g_canvas->r.width - SIDEBAR_W,
                                g_canvas->r.height);
    gt_context_menu_init(&g_context, g_window->id, list, items, n);
}

static void context_tick(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    int pick = gt_context_menu_poll(&g_context);
    if (pick >= 0 && pick < g_context.item_count) {
        run_action(g_context_actions[pick]);
    }
}

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) ctx;
    bool right = (buttons & 2) != 0;
    if (x < SIDEBAR_W) {
        int i = (y - 8) / PLACE_H;
        if (!right && y >= 8 && i < g_place_count) {
            if (g_rename_index >= 0) {
                finish_rename(true);
            }
            navigate(g_places[i].path, NULL);
        }
        return;
    }
    if (y < HEADER_H) {
        return;
    }
    int i = g_scroll + (y - HEADER_H) / ROW_H;
    if (g_rename_index >= 0 && i != g_rename_index) {
        finish_rename(true);
    }
    if (i >= g_count) {
        g_selected = -1;
        gt_widget_redraw(w);
        if (right) {
            open_context_menu(false);
        }
        return;
    }
    if (right) {
        g_selected = i;
        gt_widget_redraw(w);
        open_context_menu(true);
        return;
    }
    if (i == g_rename_index) {
        return;
    }
    uint64_t now = gt_get_ticks();
    bool double_click = i == g_last_click_row && now - g_last_click_tick <= DOUBLE_CLICK_TICKS;
    g_last_click_row = double_click ? -1 : i;
    g_last_click_tick = now;
    g_selected = i;
    if (double_click) {
        open_entry(i, false);
    } else {
        gt_widget_redraw(w);
    }
}

static void rename_key(const gt_input_event_t* evt) {
    bool extended = (evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0;
    if (!extended && evt->scancode == KEY_ESCAPE) {
        finish_rename(false);
        return;
    }
    char c = evt->ascii;
    if (c == '\n') {
        finish_rename(true);
        return;
    }
    uint32_t len = length_of(g_rename_text);
    if (c == 0x08) {
        if (len > 0) {
            g_rename_text[len - 1] = '\0';
        }
    } else if (c >= 0x20 && c < 0x7F && c != '/' && len + 1 < NAME_MAX) {
        g_rename_text[len] = c;
        g_rename_text[len + 1] = '\0';
    } else {
        return;
    }
    gt_widget_redraw(g_canvas);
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
    if (g_rename_index >= 0) {
        rename_key(evt);
        return;
    }
    bool ctrl = (evt->modifiers & GT_INPUT_MODIFIER_CTRL) != 0;
    bool alt = (evt->modifiers & GT_INPUT_MODIFIER_ALT) != 0;
    if ((evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0) {
        uint8_t key = evt->scancode;
        if (alt && key == GT_KEY_LEFT) {
            go_back();
        } else if (alt && key == GT_KEY_RIGHT) {
            go_forward();
        } else if (alt && key == GT_KEY_UP) {
            go_up();
        } else if (key == GT_KEY_DELETE) {
            delete_selected();
        } else if (g_count > 0) {
            int next = g_selected;
            int page = visible_rows();
            if (key == GT_KEY_UP) next = g_selected < 0 ? 0 : g_selected - 1;
            if (key == GT_KEY_DOWN) next = g_selected + 1;
            if (key == GT_KEY_PAGE_UP) next = g_selected - page;
            if (key == GT_KEY_PAGE_DOWN) next = g_selected < 0 ? page - 1 : g_selected + page;
            if (key == GT_KEY_HOME) next = 0;
            if (key == GT_KEY_END) next = g_count - 1;
            next = next < 0 ? 0 : (next >= g_count ? g_count - 1 : next);
            if (next != g_selected) {
                g_selected = next;
                ensure_visible(next);
                gt_widget_redraw(w);
            }
        }
        return;
    }
    if (evt->scancode == KEY_F2) {
        run_action(ACT_RENAME);
        return;
    }
    if (evt->scancode == KEY_F5) {
        run_action(ACT_REFRESH);
        return;
    }
    char c = evt->ascii;
    if (ctrl) {
        if (c == 'c' || c == 'C') {
            run_action(ACT_COPY);
        } else if (c == 'x' || c == 'X') {
            run_action(ACT_CUT);
        } else if (c == 'v' || c == 'V') {
            run_action(ACT_PASTE);
        } else if (c == 'n' || c == 'N') {
            run_action((evt->modifiers & GT_INPUT_MODIFIER_SHIFT) != 0 ? ACT_NEW_FOLDER : ACT_NEW_FILE);
        }
        return;
    }
    if (c == '\n') {
        open_entry(g_selected, false);
    } else if (c == 0x08) {
        go_up();
    }
}

static void on_menu(gt_app_window* window, int pick, void* ctx) {
    (void) window;
    (void) ctx;
    int menu = pick >> 8;
    int item = pick & 0xFF;
    if (menu == MENU_FILE) {
        if (item == 5) {
            gt_app_quit(&g_app);
            return;
        }
        int file_actions[5] = {ACT_OPEN, ACT_NEW_FILE, ACT_NEW_FOLDER, ACT_RENAME, ACT_DELETE};
        run_action(file_actions[item]);
    } else if (menu == MENU_EDIT) {
        int edit_actions[3] = {ACT_CUT, ACT_COPY, ACT_PASTE};
        run_action(edit_actions[item]);
    } else if (menu == MENU_GO) {
        if (item == 4) {
            navigate("", NULL);
            return;
        }
        int go_actions[4] = {ACT_BACK, ACT_FORWARD, ACT_UP, ACT_REFRESH};
        run_action(go_actions[item]);
    }
}

static void on_back(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    run_action(ACT_BACK);
}

static void on_forward(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    run_action(ACT_FORWARD);
}

static void on_up(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    run_action(ACT_UP);
}

static void on_new_folder(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    run_action(ACT_NEW_FOLDER);
}

static void on_delete(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    run_action(ACT_DELETE);
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "files");
    g_window = gt_app_window_create(&g_app, "Files", WINDOW_W, WINDOW_H);
    if (g_window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(g_window, GT_ICON_FILES);
    gt_app_window_set_menu(g_window, on_menu, NULL);
    // Local arrays, not static data: a static table of string pointers
    // needs 64-bit absolute relocations the ELF32 container can't hold.
    const char* file_items[] = {"Open", "New file", "New folder", "Rename", "Delete", "Close"};
    const char* edit_items[] = {"Cut", "Copy", "Paste"};
    const char* go_items[] = {"Back", "Forward", "Up", "Refresh", "Computer"};
    gt_app_window_menu_add(g_window, "File", file_items, 6);
    gt_app_window_menu_add(g_window, "Edit", edit_items, 3);
    gt_app_window_menu_add(g_window, "Go", go_items, 5);
    gt_widget* root = gt_app_window_root(g_window);
    gt_widget* toolbar = gt_row(root);
    gt_button(toolbar, "Back", on_back, NULL);
    gt_button(toolbar, "Forward", on_forward, NULL);
    gt_button(toolbar, "Up", on_up, NULL);
    g_path_label = gt_label(toolbar, "Computer");
    gt_widget_stretch(g_path_label);
    gt_button(toolbar, "New folder", on_new_folder, NULL);
    gt_button(toolbar, "Delete", on_delete, NULL);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, NULL, NULL);
    g_status = gt_label(root, "");
    g_context.window_id = -1;
    g_context.popup.window_id = -1;
    gt_app_add_timer(&g_app, 1, context_tick, NULL);
    load_places();
    g_path[0] = '\0';
    load();
    gt_app_window_show(g_window);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
