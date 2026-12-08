// Terminal (Faza II point 23, rebuilt on the application framework for
// Faza II point 30): the console shell in a window. Output is the
// console's own text (kernel/drivers/io.c's g_term_scrollback, read with
// syscall 36); input needs nothing from this app - the window registers
// itself as the terminal (syscall 58), and while it has focus the kernel
// hands keystrokes straight to the console shell (kernel/isr/isr.c), so
// every one of run_command()'s commands, history and line editing work
// exactly as on the console.
//
// On top of that, the window's own features:
//   - select text with the mouse, copy it (Ctrl+Shift+C or the right-
//     click menu); paste (Ctrl+Shift+V or the menu) types the clipboard
//     into the shell's input line (syscall 160 - only this window's
//     owner may; line breaks become spaces, so a paste never runs a
//     command by itself);
//   - zoom: Ctrl+Shift+= / Ctrl+Shift+- / Ctrl+Shift+0, Ctrl+mouse wheel,
//     or the menu;
//   - Select all, Clear (the window's scrollback; the prompt line stays).
// The kernel passes Ctrl+Shift keys to this window instead of the shell,
// which never uses them.
//
// Monospace TrueType text (DejaVu Sans Mono), a scrollback of
// SCROLLBACK lines (mouse wheel), long lines wrapped at the window width.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 720
#define WINDOW_H 460
#define FONT_DEFAULT 14
#define FONT_MIN 9
#define FONT_MAX 28
#define PAD 8
#define SCROLLBACK 400
#define LINE_MAX 240
#define READ_CHUNK 1024
#define WHEEL_LINES 3
#define TAB_WIDTH 8
#define COPY_MAX 16384
#define PASTE_MAX 4096

// Scancodes of the Ctrl+Shift shortcuts (ascii depends on Shift).
#define KEY_A 0x1E
#define KEY_C 0x2E
#define KEY_V 0x2F
#define KEY_0 0x0B
#define KEY_MINUS 0x0C
#define KEY_EQUALS 0x0D

#define BG_COLOR 0x1E2229u
#define TEXT_COLOR 0xD8DEE9u
#define CURSOR_COLOR 0x8FBCBBu
#define SCROLLBAR_COLOR 0x4C566Au
#define SELECTION_COLOR 0x3B5B8Cu

// Context menu actions.
#define ACT_COPY 0
#define ACT_PASTE 1
#define ACT_SELECT_ALL 2
#define ACT_CLEAR 3
#define ACT_ZOOM_IN 4
#define ACT_ZOOM_OUT 5
#define ACT_ZOOM_RESET 6

typedef struct {
    int line;  // 0 = the oldest line kept
    int col;
} text_pos;

static gt_app g_app;
static gt_app_window* g_window;
static gt_widget* g_canvas;

static char g_lines[SCROLLBACK][LINE_MAX + 1];
static int g_first;  // ring index of the oldest line
static int g_count = 1;
static int g_col;    // cursor column on the last line
static int g_view;   // lines scrolled back from the bottom (0 = following output)
static int g_top;    // first line shown, as of the last draw
static int g_cols = 80;
static uint32_t g_font_px = FONT_DEFAULT;
static uint32_t g_ten_w = 84;  // width of 10 characters (one is fractional)
static uint32_t g_line_h = 17;
static uint64_t g_read_pos;

// Selection: from anchor to head (either order); none while equal.
static text_pos g_anchor;
static text_pos g_head;
static bool g_selecting;

static gt_context_menu g_context;
static int g_context_actions[GT_MENU_MAX_ITEMS];

static uint32_t font(void) {
    return GT_FONT_MONO(g_font_px);
}

static char* line_at(int i) {
    return g_lines[(g_first + i) % SCROLLBACK];
}

static char* last_line(void) {
    return line_at(g_count - 1);
}

static int line_len(int i) {
    const char* l = line_at(i);
    int n = 0;
    while (l[n] != '\0') {
        n++;
    }
    return n;
}

// ---- selection ----

static bool has_selection(void) {
    return g_anchor.line != g_head.line || g_anchor.col != g_head.col;
}

static void clear_selection(void) {
    g_anchor.line = 0;
    g_anchor.col = 0;
    g_head = g_anchor;
    g_selecting = false;
}

static bool pos_before(text_pos a, text_pos b) {
    return a.line < b.line || (a.line == b.line && a.col < b.col);
}

static void selection_range(text_pos* from, text_pos* to) {
    bool forward = pos_before(g_anchor, g_head);
    *from = forward ? g_anchor : g_head;
    *to = forward ? g_head : g_anchor;
}

// The oldest line just left the ring: every remembered line index moves
// up one; a selection that started in the dropped line is gone.
static void lines_shifted(void) {
    if (g_anchor.line == 0 || g_head.line == 0) {
        clear_selection();
        return;
    }
    g_anchor.line--;
    g_head.line--;
}

// ---- output ----

static void new_line(void) {
    if (g_count < SCROLLBACK) {
        g_count++;
    } else {
        g_first = (g_first + 1) % SCROLLBACK;
        lines_shifted();
    }
    last_line()[0] = '\0';
    g_col = 0;
}

static void put_char(char c) {
    if (g_col >= g_cols || g_col >= LINE_MAX) {
        new_line();  // wrap
    }
    char* line = last_line();
    line[g_col] = c;
    g_col++;
    // Same as the console: writing at the cursor ends the line there (a
    // mid-line edit reprints the rest of the line after it).
    line[g_col] = '\0';
}

// Drops every line but the current (prompt) one.
static void clear_scrollback(void) {
    char keep[LINE_MAX + 1];
    const char* last = last_line();
    int i = 0;
    while (last[i] != '\0') {
        keep[i] = last[i];
        i++;
    }
    keep[i] = '\0';
    g_first = 0;
    g_count = 1;
    for (int j = 0; j <= i; j++) {
        g_lines[0][j] = keep[j];
    }
    g_view = 0;
    clear_selection();
}

static void feed(char c) {
    if (c == '\f') {  // `clear`
        g_first = 0;
        g_count = 1;
        g_lines[0][0] = '\0';
        g_col = 0;
        clear_selection();
    } else if (c == '\n') {
        new_line();
    } else if (c == (char) 0x02) {  // cursor left (no content change)
        if (g_col > 0) {
            g_col--;
        }
    } else if (c == (char) 0x03) {  // cursor right
        if (last_line()[g_col] != '\0') {
            g_col++;
        }
    } else if (c == '\b') {
        // Same-line only, like the console's own Backspace.
        if (g_col > 0) {
            g_col--;
            last_line()[g_col] = '\0';
        }
    } else if (c == '\t') {
        do {
            put_char(' ');
        } while (g_col % TAB_WIDTH != 0);
    } else if ((uint8_t) c >= 32 && c != 127) {
        put_char(c);
    }
}

// ---- drawing ----

static int visible_rows(gt_rect r) {
    int rows = ((int) r.height - PAD * 2) / (int) g_line_h;
    return rows < 1 ? 1 : rows;
}

static int32_t col_x(gt_rect r, int col) {
    // Text is laid out with fractional advances: column * (10 chars / 10).
    return r.x + PAD + (int32_t) ((uint32_t) col * g_ten_w / 10);
}

static void draw_selection(int id, gt_rect r, int rows) {
    if (!has_selection()) {
        return;
    }
    text_pos from;
    text_pos to;
    selection_range(&from, &to);
    for (int row = 0; row < rows && g_top + row < g_count; row++) {
        int line = g_top + row;
        if (line < from.line || line > to.line) {
            continue;
        }
        int start = line == from.line ? from.col : 0;
        int end = line == to.line ? to.col : line_len(line) + 1;  // + the line break
        if (end <= start) {
            continue;
        }
        int32_t x0 = col_x(r, start);
        int32_t x1 = col_x(r, end);
        gt_fill(id, gt_make_rect(x0, r.y + PAD + row * (int32_t) g_line_h, (uint32_t) (x1 - x0), g_line_h),
                SELECTION_COLOR);
    }
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    int cols = ((int) r.width - PAD * 2 - 8) * 10 / (int) g_ten_w;
    g_cols = cols < 20 ? 20 : (cols > LINE_MAX ? LINE_MAX : cols);
    int rows = visible_rows(r);
    int max_view = g_count > rows ? g_count - rows : 0;
    if (g_view > max_view) {
        g_view = max_view;
    }
    int top = g_count - rows - g_view;
    g_top = top < 0 ? 0 : top;

    gt_batch_begin(id);
    gt_fill(id, r, BG_COLOR);
    draw_selection(id, r, rows);
    for (int row = 0; row < rows && g_top + row < g_count; row++) {
        const char* line = line_at(g_top + row);
        if (line[0] != '\0') {
            gt_window_draw_text_ttf(id, r.x + PAD, r.y + PAD + row * (int32_t) g_line_h, font(), TEXT_COLOR, line);
        }
    }
    int cursor_row = g_count - 1 - g_top;
    if (g_view == 0 && cursor_row >= 0 && cursor_row < rows) {
        int32_t x = col_x(r, g_col);
        int32_t y = r.y + PAD + cursor_row * (int32_t) g_line_h;
        gt_fill(id, gt_make_rect(x, y + 1, (g_ten_w + 9) / 10, g_line_h - 2), CURSOR_COLOR);
        // The character under the block cursor, in the background color.
        char under[2];
        under[0] = last_line()[g_col];
        under[1] = '\0';
        if (under[0] != '\0') {
            gt_window_draw_text_ttf(id, x, y, font(), BG_COLOR, under);
        }
    }
    if (g_count > rows) {
        // Scrollbar: the visible window into the whole scrollback.
        uint32_t track = r.height - 8;
        uint32_t thumb = track * (uint32_t) rows / (uint32_t) g_count;
        if (thumb < 16) {
            thumb = 16;
        }
        uint32_t thumb_y = (track - thumb) * (uint32_t) g_top / (uint32_t) max_view;
        gt_fill(id, gt_make_rect(r.x + (int32_t) r.width - 7, r.y + 4 + (int32_t) thumb_y, 4, thumb), SCROLLBAR_COLOR);
    }
    gt_batch_end(id);
}

// ---- actions ----

static void copy_selection(void) {
    if (!has_selection()) {
        return;
    }
    static char text[COPY_MAX];
    uint32_t n = 0;
    text_pos from;
    text_pos to;
    selection_range(&from, &to);
    for (int line = from.line; line <= to.line && line < g_count; line++) {
        const char* l = line_at(line);
        int len = line_len(line);
        int start = line == from.line ? from.col : 0;
        int end = line == to.line ? to.col : len;
        for (int c = start; c < end && c < len && n + 2 < COPY_MAX; c++) {
            text[n++] = l[c];
        }
        if (line != to.line && n + 2 < COPY_MAX) {
            text[n++] = '\n';
        }
    }
    text[n] = '\0';
    gt_clipboard_set_text(text);
}

static void paste(void) {
    static char text[PASTE_MAX + 1];
    uint32_t type = 0;
    int n = gt_clipboard_get(text, PASTE_MAX, &type);
    if (n > 0 && type == GT_CLIP_TEXT) {
        gt_term_input(text, (uint32_t) n);
    }
}

static void select_all(void) {
    g_anchor.line = 0;
    g_anchor.col = 0;
    g_head.line = g_count - 1;
    g_head.col = line_len(g_count - 1);
}

static void set_font(uint32_t px) {
    px = px < FONT_MIN ? FONT_MIN : (px > FONT_MAX ? FONT_MAX : px);
    uint32_t line_h = 0;
    uint32_t ten_w = 0;
    if (gt_text_measure(GT_FONT_MONO(px), "0000000000", &ten_w, &line_h) && ten_w > 0) {
        g_font_px = px;
        g_ten_w = ten_w;
        g_line_h = line_h;
    }
}

static void run_action(int action) {
    switch (action) {
    case ACT_COPY: copy_selection(); break;
    case ACT_PASTE: paste(); break;
    case ACT_SELECT_ALL: select_all(); break;
    case ACT_CLEAR: clear_scrollback(); break;
    case ACT_ZOOM_IN: set_font(g_font_px + 2); break;
    case ACT_ZOOM_OUT: set_font(g_font_px - 2); break;
    case ACT_ZOOM_RESET: set_font(FONT_DEFAULT); break;
    default: break;
    }
    gt_widget_redraw(g_canvas);
}

// ---- input ----

static text_pos pos_at(int32_t x, int32_t y) {
    text_pos p;
    int row = y < PAD ? -1 : (y - PAD) / (int) g_line_h;
    p.line = g_top + row;
    if (p.line < 0) {
        p.line = 0;
        p.col = 0;
        return p;
    }
    if (p.line >= g_count) {
        p.line = g_count - 1;
        p.col = line_len(p.line);
        return p;
    }
    // Nearest character boundary.
    int col = ((x - PAD) * 10 + (int) g_ten_w / 2) / (int) g_ten_w;
    int len = line_len(p.line);
    p.col = col < 0 ? 0 : (col > len ? len : col);
    return p;
}

static void open_context_menu(void) {
    const char* items[GT_MENU_MAX_ITEMS];
    int n = 0;
    if (has_selection()) {
        items[n] = "Copy";
        g_context_actions[n++] = ACT_COPY;
    }
    items[n] = "Paste";
    g_context_actions[n++] = ACT_PASTE;
    items[n] = "Select all";
    g_context_actions[n++] = ACT_SELECT_ALL;
    items[n] = "Clear";
    g_context_actions[n++] = ACT_CLEAR;
    items[n] = "Zoom in";
    g_context_actions[n++] = ACT_ZOOM_IN;
    items[n] = "Zoom out";
    g_context_actions[n++] = ACT_ZOOM_OUT;
    items[n] = "Reset zoom";
    g_context_actions[n++] = ACT_ZOOM_RESET;
    // Re-armed on every right press: the poll (a timer, next loop turn)
    // sees the button as newly down and opens the popup at the mouse.
    gt_context_menu_init(&g_context, g_window->id, g_canvas->r, items, n);
}

static void context_tick(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    bool was_open = gt_context_menu_is_open(&g_context);
    int pick = gt_context_menu_poll(&g_context);
    if (was_open && !gt_context_menu_is_open(&g_context)) {
        // The popup was a window of its own: take focus back, or the
        // Ctrl+Shift shortcuts would go nowhere.
        gt_focus_window(g_window->id);
    }
    if (pick >= 0 && pick < g_context.item_count) {
        run_action(g_context_actions[pick]);
    }
}

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) ctx;
    if ((buttons & 2) != 0) {
        open_context_menu();
        return;
    }
    g_anchor = pos_at(x, y);
    g_head = g_anchor;
    g_selecting = true;
    gt_widget_redraw(w);
}

static void canvas_drag(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) ctx;
    if ((buttons & 1) == 0 || !g_selecting) {
        return;
    }
    text_pos p = pos_at(x, y);
    if (p.line != g_head.line || p.col != g_head.col) {
        g_head = p;
        gt_widget_redraw(w);
    }
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) ctx;
    bool ctrl = (evt->modifiers & GT_INPUT_MODIFIER_CTRL) != 0;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        if (ctrl) {
            run_action(evt->wheel_delta > 0 ? ACT_ZOOM_IN : ACT_ZOOM_OUT);
            return;
        }
        g_view += evt->wheel_delta * WHEEL_LINES;  // up = back in time
        if (g_view < 0) {
            g_view = 0;
        }
        gt_widget_redraw(w);  // canvas_draw clamps the top end
        return;
    }
    // Only Ctrl+Shift keys reach this window; the rest go to the shell.
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN || !ctrl) {
        return;
    }
    switch (evt->scancode) {
    case KEY_C: run_action(ACT_COPY); break;
    case KEY_V: run_action(ACT_PASTE); break;
    case KEY_A: run_action(ACT_SELECT_ALL); break;
    case KEY_EQUALS: run_action(ACT_ZOOM_IN); break;
    case KEY_MINUS: run_action(ACT_ZOOM_OUT); break;
    case KEY_0: run_action(ACT_ZOOM_RESET); break;
    default: break;
    }
}

static void on_output_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    char buf[READ_CHUNK];
    bool changed = false;
    for (;;) {
        uint32_t n = gt_term_read(g_read_pos, buf, READ_CHUNK);
        if (n == 0) {
            break;
        }
        for (uint32_t i = 0; i < n; i++) {
            feed(buf[i]);
        }
        g_read_pos += n;
        changed = true;
    }
    if (changed) {
        g_view = 0;  // new output: follow it
        gt_widget_redraw(g_canvas);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "terminal");
    g_window = gt_app_window_create(&g_app, "Terminal", WINDOW_W, WINDOW_H);
    if (g_window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(g_window, GT_ICON_TERMINAL);
    gt_register_terminal_window(g_window->id);
    set_font(FONT_DEFAULT);
    gt_widget* root = gt_app_window_root(g_window);
    gt_widget_set_padding(root, 0);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, canvas_drag, NULL);
    gt_widget_stretch(g_canvas);
    g_context.window_id = -1;
    g_context.popup.window_id = -1;
    gt_app_window_show(g_window);
    gt_focus_window(g_window->id);
    on_output_timer(&g_app, NULL);
    gt_app_add_timer(&g_app, 2, on_output_timer, NULL);
    gt_app_add_timer(&g_app, 1, context_tick, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
