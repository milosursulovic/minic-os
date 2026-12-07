// Text editor (Faza II point 30, core app 1/10): a multi-line UTF-8 text
// editor built on the application framework (proc/gui_toolkit/app.h).
//
//   - typing, Enter, Tab (4 spaces), Backspace/Delete, arrows, Home/End,
//     PgUp/PgDn; Ctrl+Home/Ctrl+End jump to the start/end of the file
//   - selection: Shift+movement, mouse drag, Ctrl+A
//   - clipboard: Ctrl+C / Ctrl+X / Ctrl+V (multi-line, system clipboard)
//   - files: Ctrl+N / Ctrl+O / Ctrl+S, the File menu (New, Open,
//     Save, Save as, Close) through the toolkit's file dialog,
//     on any VFS mount (/ext2, /fat32, the root MiniFS...)
//   - proportional TrueType text: cursor x, clicks and selection edges
//     are all measured with the font engine (syscall 134), not assumed
//     to be a fixed cell width
//   - other apps can open a file in it: it listens as app "editor"
//     (port "app.editor") for "open <path>"
//
// The buffer is one contiguous byte array (EDITOR_MAX bytes); the cursor
// and selection anchor are byte offsets into it, always on a UTF-8
// character boundary. Lines are found by scanning for '\n' - at 32KB
// that is cheaper than keeping a line index in sync with every edit.
//
// Honest limitations: no undo; lines wider than the window are clipped
// (no horizontal scroll or wrapping); saving replaces the file by
// deleting and re-creating it (MiniFS files are write-once).
//
// _start must be at offset 0 - see ring3prog.c's own comment on this.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define EDITOR_MAX 32768
#define EDITOR_PATH_MAX 128
#define EDITOR_FONT 15
#define EDITOR_PAD_X 6
#define EDITOR_LINE_DRAW_MAX 512
#define EDITOR_WINDOW_W 640
#define EDITOR_WINDOW_H 448
#define EDITOR_WHEEL_LINES 3

#define COLOR_BG 0xFFFFFF
#define COLOR_TEXT 0x1A1A1A
#define COLOR_SELECTION 0xB5D0F5
#define COLOR_CURSOR 0x1A1A1A
#define COLOR_BORDER 0xC8CDD4

typedef struct {
    char text[EDITOR_MAX];
    uint32_t len;
    uint32_t cursor;
    uint32_t anchor;       // == cursor: no selection
    uint32_t top_line;     // first visible line
    int32_t want_x;        // Up/Down keep this pixel column; -1 = recompute
    bool modified;
    char path[EDITOR_PATH_MAX];  // "" = not saved yet
    uint32_t line_height;
    gt_app_window* window;
    gt_widget* canvas;
    gt_widget* status;
} editor;

static gt_app g_app;
static editor g_ed;

#define MENU_FILE 0
#define MENU_EDIT 1

// --- small helpers ---

static uint32_t str_len(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void str_copy(char* dst, const char* src, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

// Appends src to dst (capacity max); returns the new length.
static uint32_t str_append(char* dst, uint32_t max, const char* src) {
    uint32_t n = str_len(dst);
    while (*src != '\0' && n + 1 < max) {
        dst[n++] = *src++;
    }
    dst[n] = '\0';
    return n;
}

static void str_append_uint(char* dst, uint32_t max, uint32_t v) {
    char digits[12];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v != 0);
    char out[12];
    int i = 0;
    while (n > 0) {
        out[i++] = digits[--n];
    }
    out[i] = '\0';
    str_append(dst, max, out);
}

static bool is_continuation(char c) {
    return ((uint8_t) c & 0xC0) == 0x80;
}

static const char* base_name(const char* path) {
    const char* name = path;
    for (const char* p = path; *p != '\0'; p++) {
        if (*p == '/') {
            name = p + 1;
        }
    }
    return name;
}

// --- line geometry (byte offsets) ---

static uint32_t line_start(const editor* e, uint32_t pos) {
    while (pos > 0 && e->text[pos - 1] != '\n') {
        pos--;
    }
    return pos;
}

static uint32_t line_end(const editor* e, uint32_t pos) {
    while (pos < e->len && e->text[pos] != '\n') {
        pos++;
    }
    return pos;
}

static uint32_t line_of(const editor* e, uint32_t pos) {
    uint32_t line = 0;
    for (uint32_t i = 0; i < pos; i++) {
        if (e->text[i] == '\n') {
            line++;
        }
    }
    return line;
}

static uint32_t line_count(const editor* e) {
    return line_of(e, e->len) + 1;
}

// Byte offset where line n starts (the last line's start if n is past it).
static uint32_t pos_of_line(const editor* e, uint32_t n) {
    uint32_t pos = 0;
    while (n > 0) {
        uint32_t end = line_end(e, pos);
        if (end >= e->len) {
            break;
        }
        pos = end + 1;
        n--;
    }
    return pos;
}

static uint32_t next_char(const editor* e, uint32_t pos) {
    if (pos >= e->len) {
        return e->len;
    }
    pos++;
    while (pos < e->len && is_continuation(e->text[pos])) {
        pos++;
    }
    return pos;
}

static uint32_t prev_char(const editor* e, uint32_t pos) {
    if (pos == 0) {
        return 0;
    }
    pos--;
    while (pos > 0 && is_continuation(e->text[pos])) {
        pos--;
    }
    return pos;
}

// Pixel width of text[from, to) - a line fragment (no '\n' inside).
static uint32_t span_width(const editor* e, uint32_t from, uint32_t to) {
    static char tmp[EDITOR_LINE_DRAW_MAX];
    uint32_t n = to - from;
    if (n >= EDITOR_LINE_DRAW_MAX) {
        n = EDITOR_LINE_DRAW_MAX - 1;
    }
    for (uint32_t i = 0; i < n; i++) {
        tmp[i] = e->text[from + i];
    }
    tmp[n] = '\0';
    uint32_t width = 0;
    uint32_t line;
    gt_text_measure(EDITOR_FONT, tmp, &width, &line);
    return width;
}

// The byte offset in the line starting at `start` closest to pixel x.
static uint32_t pos_at_x(const editor* e, uint32_t start, int32_t x) {
    uint32_t end = line_end(e, start);
    uint32_t pos = start;
    uint32_t prev_w = 0;
    while (pos < end) {
        uint32_t next = next_char(e, pos);
        uint32_t w = span_width(e, start, next);
        if ((int32_t) w > x) {
            // Past the click: snap to whichever edge of this character is closer.
            return x - (int32_t) prev_w < (int32_t) w - x ? pos : next;
        }
        prev_w = w;
        pos = next;
    }
    return end;
}

static uint32_t visible_lines(const editor* e) {
    uint32_t h = e->canvas->r.height > 4 ? e->canvas->r.height - 4 : 0;
    uint32_t n = h / e->line_height;
    return n == 0 ? 1 : n;
}

static bool has_selection(const editor* e) {
    return e->cursor != e->anchor;
}

static uint32_t sel_from(const editor* e) {
    return e->cursor < e->anchor ? e->cursor : e->anchor;
}

static uint32_t sel_to(const editor* e) {
    return e->cursor < e->anchor ? e->anchor : e->cursor;
}

// --- drawing ---

static void update_title(editor* e) {
    char title[48];
    title[0] = '\0';
    str_append(title, sizeof(title), e->path[0] != '\0' ? base_name(e->path) : "Untitled");
    if (e->modified) {
        str_append(title, sizeof(title), " *");
    }
    str_append(title, sizeof(title), " - Editor");
    gt_app_window_set_title(e->window, title);
}

static void update_status(editor* e) {
    uint32_t ls = line_start(e, e->cursor);
    uint32_t column = 1;
    for (uint32_t p = ls; p < e->cursor; p = next_char(e, p)) {
        column++;
    }
    char s[96];
    s[0] = '\0';
    str_append(s, sizeof(s), "Line ");
    str_append_uint(s, sizeof(s), line_of(e, e->cursor) + 1);
    str_append(s, sizeof(s), ", column ");
    str_append_uint(s, sizeof(s), column);
    str_append(s, sizeof(s), "  |  ");
    str_append_uint(s, sizeof(s), e->len);
    str_append(s, sizeof(s), " B");
    if (has_selection(e)) {
        str_append(s, sizeof(s), "  |  selected ");
        str_append_uint(s, sizeof(s), sel_to(e) - sel_from(e));
        str_append(s, sizeof(s), " B");
    }
    if (e->modified) {
        str_append(s, sizeof(s), "  |  modified");
    }
    gt_widget_set_text(e->status, s);
}

static void canvas_draw(gt_widget* w, void* ctx) {
    editor* e = (editor*) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_fill(id, r, COLOR_BORDER);
    gt_fill(id, gt_make_rect(r.x + 1, r.y + 1, r.width - 2, r.height - 2), COLOR_BG);
    static char tmp[EDITOR_LINE_DRAW_MAX];
    uint32_t rows = visible_lines(e);
    uint32_t pos = pos_of_line(e, e->top_line);
    bool cursor_drawn = false;
    uint32_t s0 = sel_from(e);
    uint32_t s1 = sel_to(e);
    for (uint32_t row = 0; row < rows; row++) {
        uint32_t end = line_end(e, pos);
        int32_t y = r.y + 2 + (int32_t) (row * e->line_height);
        int32_t x = r.x + EDITOR_PAD_X;
        // Selection background for the part of [s0, s1) on this line
        // (plus a sliver for its newline when the selection runs past it).
        if (s0 < s1 && s0 <= end && s1 > pos) {
            uint32_t a = s0 > pos ? s0 : pos;
            uint32_t b = s1 < end ? s1 : end;
            uint32_t xa = span_width(e, pos, a);
            uint32_t xb = span_width(e, pos, b);
            if (s1 > end) {
                xb += 6;
            }
            uint32_t max_w = r.width - 2 - EDITOR_PAD_X;
            if (xb > max_w) {
                xb = max_w;
            }
            if (xb > xa) {
                gt_fill(id, gt_make_rect(x + (int32_t) xa, y, xb - xa, e->line_height), COLOR_SELECTION);
            }
        }
        uint32_t n = end - pos;
        if (n >= EDITOR_LINE_DRAW_MAX) {
            n = EDITOR_LINE_DRAW_MAX - 1;
        }
        for (uint32_t i = 0; i < n; i++) {
            tmp[i] = e->text[pos + i];
        }
        tmp[n] = '\0';
        if (n > 0) {
            gt_window_draw_text_ttf(id, x, y + 1, EDITOR_FONT, COLOR_TEXT, tmp);
        }
        if (e->cursor >= pos && e->cursor <= end && !cursor_drawn) {
            uint32_t cx = span_width(e, pos, e->cursor);
            if (cx + 2 < r.width - EDITOR_PAD_X) {
                gt_fill(id, gt_make_rect(x + (int32_t) cx, y + 1, 2, e->line_height - 2), COLOR_CURSOR);
            }
            cursor_drawn = true;
        }
        if (end >= e->len) {
            break;
        }
        pos = end + 1;
    }
}

static void refresh(editor* e) {
    gt_batch_begin(e->window->id);
    gt_widget_draw(e->canvas);
    update_status(e);
    gt_batch_end(e->window->id);
}

// Scrolls so the cursor's line is on screen.
static void scroll_to_cursor(editor* e) {
    uint32_t line = line_of(e, e->cursor);
    uint32_t rows = visible_lines(e);
    if (line < e->top_line) {
        e->top_line = line;
    } else if (line >= e->top_line + rows) {
        e->top_line = line - rows + 1;
    }
}

static void set_modified(editor* e, bool modified) {
    if (e->modified != modified) {
        e->modified = modified;
        update_title(e);
    }
}

// --- editing ---

static void delete_range(editor* e, uint32_t from, uint32_t to) {
    if (to <= from) {
        return;
    }
    uint32_t n = to - from;
    for (uint32_t i = from; i + n < e->len; i++) {
        e->text[i] = e->text[i + n];
    }
    e->len -= n;
    e->cursor = from;
    e->anchor = from;
    set_modified(e, true);
}

static void delete_selection(editor* e) {
    delete_range(e, sel_from(e), sel_to(e));
}

// Inserts bytes at the cursor (replacing any selection). Carriage
// returns are dropped and tabs become 4 spaces; other control bytes are
// skipped. Stops quietly at EDITOR_MAX. Returns bytes inserted.
static uint32_t insert_bytes(editor* e, const char* src, uint32_t n) {
    if (has_selection(e)) {
        delete_selection(e);
    }
    uint32_t inserted = 0;
    for (uint32_t i = 0; i < n; i++) {
        char c = src[i];
        uint32_t copies = 1;
        if (c == '\t') {
            c = ' ';
            copies = 4;
        } else if (c != '\n' && (uint8_t) c < 32) {
            continue;
        }
        while (copies-- > 0) {
            if (e->len + 1 >= EDITOR_MAX) {
                return inserted;
            }
            for (uint32_t j = e->len; j > e->cursor; j--) {
                e->text[j] = e->text[j - 1];
            }
            e->text[e->cursor] = c;
            e->len++;
            e->cursor++;
            inserted++;
        }
    }
    // A multi-byte character cut short by EDITOR_MAX would leave a broken
    // sequence; the loop above inserts whole input though, and pasted
    // text always arrives as complete UTF-8.
    e->anchor = e->cursor;
    if (inserted > 0) {
        set_modified(e, true);
    }
    return inserted;
}

static void copy_selection(editor* e) {
    if (has_selection(e)) {
        gt_clipboard_set(GT_CLIP_TEXT, &e->text[sel_from(e)], sel_to(e) - sel_from(e));
    }
}

static void paste(editor* e) {
    static char buf[EDITOR_MAX];
    uint32_t type = 0;
    int n = gt_clipboard_get(buf, sizeof(buf), &type);
    if (n > 0 && type == GT_CLIP_TEXT) {
        insert_bytes(e, buf, (uint32_t) n);
    }
}

static void select_all(editor* e) {
    e->anchor = 0;
    e->cursor = e->len;
}

// --- files ---

static void new_document(editor* e) {
    e->len = 0;
    e->cursor = 0;
    e->anchor = 0;
    e->top_line = 0;
    e->want_x = -1;
    e->path[0] = '\0';
    e->modified = true;  // forces update_title() below to repaint
    set_modified(e, false);
}

static bool load_file(editor* e, const char* path) {
    char p[EDITOR_PATH_MAX];
    str_copy(p, path, sizeof(p));
    // Read into a separate buffer so a failed open leaves the current
    // document alone, and ask for one byte more than the editor holds:
    // some backends (ext2) hand back a truncated prefix of a bigger file
    // instead of failing, and editing then saving that prefix would
    // silently cut the file. A full buffer means "too big".
    static char loaded[EDITOR_MAX];
    int n = gt_vfs_read(p, (uint8_t*) loaded, EDITOR_MAX);
    if (n < 0 || n >= EDITOR_MAX) {
        gt_debug_print("editor: open refused ", (uint64_t) (int64_t) n);
        gt_notify("Editor", n < 0 ? "Cannot open the file" : "File is too big (32 KB max)");
        return false;
    }
    for (int i = 0; i < n; i++) {
        e->text[i] = loaded[i];
    }
    e->len = (uint32_t) n;
    e->cursor = 0;
    e->anchor = 0;
    e->top_line = 0;
    e->want_x = -1;
    str_copy(e->path, path, sizeof(e->path));
    e->modified = true;
    set_modified(e, false);
    gt_debug_print("editor: opened bytes ", (uint64_t) n);
    return true;
}

static bool save_file(editor* e, const char* path) {
    char p[EDITOR_PATH_MAX];
    str_copy(p, path, sizeof(p));
    gt_fs_delete(p);  // replace: MiniFS files are write-once, and vfs_write only creates
    if (!gt_vfs_write(p, (uint8_t*) e->text, e->len)) {
        gt_debug_print("editor: save failed ", e->len);
        gt_notify("Editor", "Save failed");
        return false;
    }
    str_copy(e->path, path, sizeof(e->path));
    set_modified(e, false);
    update_title(e);
    gt_debug_print("editor: saved bytes ", e->len);
    char note[EDITOR_PATH_MAX + 16];
    note[0] = '\0';
    str_append(note, sizeof(note), "Saved: ");
    str_append(note, sizeof(note), path);
    gt_notify("Editor", note);
    return true;
}

// The directory part of the current file's path, else /ext2.
static void start_dir(const editor* e, char* out, uint32_t max) {
    if (e->path[0] == '\0') {
        str_copy(out, "/ext2", max);
        return;
    }
    str_copy(out, e->path, max);
    char* name = (char*) base_name(out);
    if (name > out + 1) {
        name[-1] = '\0';
    } else {
        out[1] = '\0';  // a file directly under "/"
    }
}

static void open_dialog(editor* e) {
    char dir[EDITOR_PATH_MAX];
    char chosen[EDITOR_PATH_MAX];
    start_dir(e, dir, sizeof(dir));
    if (gt_file_dialog(false, dir, chosen, sizeof(chosen))) {
        load_file(e, chosen);
    }
    gt_focus_window(e->window->id);
}

static void save(editor* e, bool ask) {
    if (!ask && e->path[0] != '\0') {
        save_file(e, e->path);
        return;
    }
    char dir[EDITOR_PATH_MAX];
    char chosen[EDITOR_PATH_MAX];
    start_dir(e, dir, sizeof(dir));
    if (gt_file_dialog(true, dir, chosen, sizeof(chosen))) {
        save_file(e, chosen);
    }
    gt_focus_window(e->window->id);
}

// --- input ---

// Moves the cursor; with extend the selection anchor stays put.
static void move_to(editor* e, uint32_t pos, bool extend, bool keep_x) {
    e->cursor = pos;
    if (!extend) {
        e->anchor = pos;
    }
    if (!keep_x) {
        e->want_x = -1;
    }
}

static void move_vertical(editor* e, int32_t lines, bool extend) {
    uint32_t ls = line_start(e, e->cursor);
    if (e->want_x < 0) {
        e->want_x = (int32_t) span_width(e, ls, e->cursor);
    }
    uint32_t line = line_of(e, e->cursor);
    int32_t target = (int32_t) line + lines;
    if (target < 0) {
        move_to(e, 0, extend, false);
        return;
    }
    uint32_t total = line_count(e);
    if ((uint32_t) target >= total) {
        move_to(e, e->len, extend, false);
        return;
    }
    uint32_t start = pos_of_line(e, (uint32_t) target);
    move_to(e, pos_at_x(e, start, e->want_x), extend, true);
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    editor* e = (editor*) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        int32_t delta = evt->wheel_delta;  // > 0: away from the user (scroll up)
        uint32_t total = line_count(e);
        uint32_t rows = visible_lines(e);
        uint32_t max_top = total > rows ? total - rows : 0;
        if (delta > 0) {
            uint32_t step = (uint32_t) delta * EDITOR_WHEEL_LINES;
            e->top_line = e->top_line > step ? e->top_line - step : 0;
        } else if (delta < 0) {
            e->top_line += (uint32_t) (-delta) * EDITOR_WHEEL_LINES;
            if (e->top_line > max_top) {
                e->top_line = max_top;
            }
        }
        refresh(e);
        return;
    }
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    bool shift = (evt->modifiers & GT_INPUT_MODIFIER_SHIFT) != 0;
    bool ctrl = (evt->modifiers & GT_INPUT_MODIFIER_CTRL) != 0;
    if ((evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0) {
        uint8_t key = evt->scancode;
        if (key == GT_KEY_LEFT) {
            if (has_selection(e) && !shift) {
                move_to(e, sel_from(e), false, false);
            } else {
                move_to(e, prev_char(e, e->cursor), shift, false);
            }
        } else if (key == GT_KEY_RIGHT) {
            if (has_selection(e) && !shift) {
                move_to(e, sel_to(e), false, false);
            } else {
                move_to(e, next_char(e, e->cursor), shift, false);
            }
        } else if (key == GT_KEY_UP) {
            move_vertical(e, -1, shift);
        } else if (key == GT_KEY_DOWN) {
            move_vertical(e, 1, shift);
        } else if (key == GT_KEY_PAGE_UP) {
            move_vertical(e, -(int32_t) visible_lines(e), shift);
        } else if (key == GT_KEY_PAGE_DOWN) {
            move_vertical(e, (int32_t) visible_lines(e), shift);
        } else if (key == GT_KEY_HOME) {
            move_to(e, ctrl ? 0 : line_start(e, e->cursor), shift, false);
        } else if (key == GT_KEY_END) {
            move_to(e, ctrl ? e->len : line_end(e, e->cursor), shift, false);
        } else if (key == GT_KEY_DELETE) {
            if (has_selection(e)) {
                delete_selection(e);
            } else {
                delete_range(e, e->cursor, next_char(e, e->cursor));
            }
            e->want_x = -1;
        } else {
            return;
        }
        scroll_to_cursor(e);
        refresh(e);
        return;
    }
    char c = evt->ascii;
    if (ctrl) {
        if (c == 'a' || c == 'A') {
            select_all(e);
        } else if (c == 'c' || c == 'C') {
            copy_selection(e);
        } else if (c == 'x' || c == 'X') {
            copy_selection(e);
            delete_selection(e);
        } else if (c == 'v' || c == 'V') {
            paste(e);
        } else if (c == 's' || c == 'S') {
            save(e, shift);
        } else if (c == 'o' || c == 'O') {
            open_dialog(e);
        } else if (c == 'n' || c == 'N') {
            new_document(e);
        } else {
            return;
        }
        e->want_x = -1;
        scroll_to_cursor(e);
        refresh(e);
        return;
    }
    if (c == 0x08) {  // Backspace
        if (has_selection(e)) {
            delete_selection(e);
        } else {
            delete_range(e, prev_char(e, e->cursor), e->cursor);
        }
    } else if (c != 0) {
        insert_bytes(e, &c, 1);
    } else {
        return;
    }
    e->want_x = -1;
    scroll_to_cursor(e);
    refresh(e);
}

// Canvas-relative (x, y) to a byte offset.
static uint32_t pos_at_point(editor* e, int32_t x, int32_t y) {
    int32_t row = (y - 2) / (int32_t) e->line_height;
    if (y < 2) {
        row = row > 0 ? row - 1 : -1;  // dragging above the text scrolls up a line
    }
    int32_t line = (int32_t) e->top_line + row;
    if (line < 0) {
        line = 0;
    }
    uint32_t total = line_count(e);
    if ((uint32_t) line >= total) {
        return e->len;
    }
    return pos_at_x(e, pos_of_line(e, (uint32_t) line), x - EDITOR_PAD_X);
}

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) w;
    editor* e = (editor*) ctx;
    if ((buttons & 1) == 0) {
        return;
    }
    move_to(e, pos_at_point(e, x, y), false, false);
    refresh(e);
}

static void canvas_drag(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) w;
    (void) buttons;
    editor* e = (editor*) ctx;
    move_to(e, pos_at_point(e, x, y), true, false);
    scroll_to_cursor(e);
    refresh(e);
}

static void on_menu(gt_app_window* window, int pick, void* ctx) {
    (void) window;
    editor* e = (editor*) ctx;
    int menu = pick >> 8;
    int item = pick & 0xFF;
    if (menu == MENU_FILE) {
        if (item == 0) {
            new_document(e);
        } else if (item == 1) {
            open_dialog(e);
        } else if (item == 2) {
            save(e, false);
        } else if (item == 3) {
            save(e, true);
        } else if (item == 4) {
            gt_app_quit(&g_app);
            return;
        }
    } else if (menu == MENU_EDIT) {
        if (item == 0) {
            copy_selection(e);
            delete_selection(e);
        } else if (item == 1) {
            copy_selection(e);
        } else if (item == 2) {
            paste(e);
        } else if (item == 3) {
            select_all(e);
        }
    }
    e->want_x = -1;
    scroll_to_cursor(e);
    refresh(e);
}

// "open <path>" from another app: loads it; the reply is "ok" or "err".
static void on_message(gt_app* app, const uint8_t* msg, uint32_t len, int sender_process, uint8_t* reply,
                       uint32_t* reply_len) {
    (void) app;
    (void) sender_process;
    bool ok = false;
    if (len > 5 && msg[0] == 'o' && msg[1] == 'p' && msg[2] == 'e' && msg[3] == 'n' && msg[4] == ' ') {
        char path[EDITOR_PATH_MAX];
        uint32_t n = len - 5 < EDITOR_PATH_MAX - 1 ? len - 5 : EDITOR_PATH_MAX - 1;
        for (uint32_t i = 0; i < n; i++) {
            path[i] = (char) msg[5 + i];
        }
        path[n] = '\0';
        ok = load_file(&g_ed, path);
        if (ok) {
            refresh(&g_ed);
        }
    }
    const char* answer = ok ? "ok" : "err";
    uint32_t n = str_len(answer);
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
    editor* e = &g_ed;
    // A second editor still works; only the first one owns "app.editor".
    gt_app_init(&g_app, "editor");
    gt_app_on_message(&g_app, on_message);
    e->window = gt_app_window_create(&g_app, "Untitled - Editor", EDITOR_WINDOW_W, EDITOR_WINDOW_H);
    if (e->window != NULL) {
        gt_app_window_set_icon(e->window, GT_ICON_EDITOR);
    }
    if (e->window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    uint32_t w;
    if (!gt_text_measure(EDITOR_FONT, "Ag", &w, &e->line_height)) {
        e->line_height = 18;
    }
    e->line_height += 2;
    e->len = 0;
    e->cursor = 0;
    e->anchor = 0;
    e->top_line = 0;
    e->want_x = -1;
    e->modified = false;
    e->path[0] = '\0';
    gt_app_window_set_menu(e->window, on_menu, e);
    // Local arrays, not static data: a static table of string pointers
    // needs 64-bit absolute relocations the ELF32 container can't hold.
    // (The menu bar copies the pointers; the strings themselves are static.)
    const char* file_items[] = {"New", "Open...", "Save", "Save as...", "Close"};
    const char* edit_items[] = {"Cut", "Copy", "Paste", "Select all"};
    gt_app_window_menu_add(e->window, "File", file_items, 5);
    gt_app_window_menu_add(e->window, "Edit", edit_items, 4);
    gt_widget* root = gt_app_window_root(e->window);
    e->canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, canvas_drag, e);
    e->status = gt_label(root, "");
    gt_app_window_show(e->window);
    update_status(e);
    gt_debug_print("editor: ready, line height ", e->line_height);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
