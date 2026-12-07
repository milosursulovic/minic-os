// Terminal (Faza II point 23, rebuilt on the application framework for
// Faza II point 30): the console shell in a window. Output is the
// console's own text (kernel/drivers/io.c's g_term_scrollback, read with
// syscall 36); input needs nothing from this app - the window registers
// itself as the terminal (syscall 58), and while it has focus the kernel
// hands keystrokes straight to the console shell (kernel/isr/isr.c), so
// every one of run_command()'s commands, history and line editing work
// exactly as on the console.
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
#define FONT GT_FONT_MONO(14)
#define PAD 8
#define SCROLLBACK 400
#define LINE_MAX 240
#define READ_CHUNK 1024
#define WHEEL_LINES 3
#define TAB_WIDTH 8

#define BG_COLOR 0x1E2229u
#define TEXT_COLOR 0xD8DEE9u
#define CURSOR_COLOR 0x8FBCBBu
#define SCROLLBAR_COLOR 0x4C566Au

static gt_app g_app;
static gt_widget* g_canvas;

static char g_lines[SCROLLBACK][LINE_MAX + 1];
static int g_first;  // ring index of the oldest line
static int g_count = 1;
static int g_col;    // cursor column on the last line
static int g_view;   // lines scrolled back from the bottom (0 = following output)
static int g_cols = 80;
static uint32_t g_ten_w = 84;  // width of 10 characters (one is fractional)
static uint32_t g_line_h = 17;
static uint64_t g_read_pos;

static char* line_at(int i) {
    return g_lines[(g_first + i) % SCROLLBACK];
}

static char* last_line(void) {
    return line_at(g_count - 1);
}

static void new_line(void) {
    if (g_count < SCROLLBACK) {
        g_count++;
    } else {
        g_first = (g_first + 1) % SCROLLBACK;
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

static void feed(char c) {
    if (c == '\f') {  // `clear`
        g_first = 0;
        g_count = 1;
        g_lines[0][0] = '\0';
        g_col = 0;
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

static int visible_rows(gt_rect r) {
    int rows = ((int) r.height - PAD * 2) / (int) g_line_h;
    return rows < 1 ? 1 : rows;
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
    if (top < 0) {
        top = 0;
    }

    gt_batch_begin(id);
    gt_fill(id, r, BG_COLOR);
    for (int row = 0; row < rows && top + row < g_count; row++) {
        const char* line = line_at(top + row);
        if (line[0] != '\0') {
            gt_window_draw_text_ttf(id, r.x + PAD, r.y + PAD + row * (int32_t) g_line_h, FONT, TEXT_COLOR, line);
        }
    }
    int cursor_row = g_count - 1 - top;
    if (g_view == 0 && cursor_row >= 0 && cursor_row < rows) {
        // Text is laid out with fractional advances: column * (10 chars / 10).
        int32_t x = r.x + PAD + (int32_t) ((uint32_t) g_col * g_ten_w / 10);
        int32_t y = r.y + PAD + cursor_row * (int32_t) g_line_h;
        gt_fill(id, gt_make_rect(x, y + 1, (g_ten_w + 9) / 10, g_line_h - 2), CURSOR_COLOR);
        // The character under the block cursor, in the background color.
        char under[2];
        under[0] = last_line()[g_col];
        under[1] = '\0';
        if (under[0] != '\0') {
            gt_window_draw_text_ttf(id, x, y, FONT, BG_COLOR, under);
        }
    }
    if (g_count > rows) {
        // Scrollbar: the visible window into the whole scrollback.
        uint32_t track = r.height - 8;
        uint32_t thumb = track * (uint32_t) rows / (uint32_t) g_count;
        if (thumb < 16) {
            thumb = 16;
        }
        uint32_t thumb_y = (track - thumb) * (uint32_t) top / (uint32_t) max_view;
        gt_fill(id, gt_make_rect(r.x + (int32_t) r.width - 7, r.y + 4 + (int32_t) thumb_y, 4, thumb), SCROLLBAR_COLOR);
    }
    gt_batch_end(id);
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        g_view += evt->wheel_delta * WHEEL_LINES;  // up = back in time
        if (g_view < 0) {
            g_view = 0;
        }
        gt_widget_redraw(w);  // canvas_draw clamps the top end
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
    gt_app_window* w = gt_app_window_create(&g_app, "Terminal", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_TERMINAL);
    gt_register_terminal_window(w->id);
    uint32_t line_h = 0;
    uint32_t ten_w = 0;
    if (gt_text_measure(FONT, "0000000000", &ten_w, &line_h) && ten_w > 0) {
        g_ten_w = ten_w;
        g_line_h = line_h;
    }
    gt_widget* root = gt_app_window_root(w);
    gt_widget_set_padding(root, 0);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, NULL, NULL, NULL);
    gt_widget_stretch(g_canvas);
    gt_app_window_show(w);
    gt_focus_window(w->id);
    on_output_timer(&g_app, NULL);
    gt_app_add_timer(&g_app, 2, on_output_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
