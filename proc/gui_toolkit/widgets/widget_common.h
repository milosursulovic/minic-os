#pragma once
#include "../core.h"
#include "../window.h"

// Shared plumbing for the Faza II point 21 widgets (layout, scroll view,
// table, tree view, menus): rectangles, TrueType text, batched drawing
// and mouse hit-testing in window-body coordinates.

#define GT_UI_TEXT_SIZE 14
#define GT_UI_ROW_HEIGHT 22

typedef struct {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
} gt_rect;

static __attribute__((unused)) gt_rect gt_make_rect(int32_t x, int32_t y, uint32_t width, uint32_t height) {
    gt_rect r;
    r.x = x;
    r.y = y;
    r.width = width;
    r.height = height;
    return r;
}

static __attribute__((unused)) bool gt_rect_contains(gt_rect r, int32_t x, int32_t y) {
    return x >= r.x && y >= r.y && x < r.x + (int32_t) r.width && y < r.y + (int32_t) r.height;
}

static __attribute__((unused)) void gt_fill(int window_id, gt_rect r, uint32_t color) {
    if (r.x < 0 || r.y < 0 || r.width == 0 || r.height == 0) {
        return;
    }
    gt_window_fill_rect_args args;
    args.id = window_id;
    args.x = (uint32_t) r.x;
    args.y = (uint32_t) r.y;
    args.width = r.width;
    args.height = r.height;
    args.color = color;
    gt_syscall(30, (uint64_t) &args, 0, 0);
}

// UI text, vertically centered in a box of height box_height at (x, y).
static __attribute__((unused)) void gt_text_in_box(int window_id, int32_t x, int32_t y, uint32_t box_height,
                                                   uint32_t color, const char* text) {
    uint32_t width;
    uint32_t line;
    if (!gt_text_measure(GT_UI_TEXT_SIZE, text, &width, &line)) {
        return;
    }
    int32_t top = y + ((int32_t) box_height - (int32_t) line) / 2;
    gt_window_draw_text_ttf(window_id, x, top, GT_UI_TEXT_SIZE, color, text);
}

static __attribute__((unused)) uint32_t gt_text_width(const char* text) {
    uint32_t width = 0;
    uint32_t line;
    gt_text_measure(GT_UI_TEXT_SIZE, text, &width, &line);
    return width;
}

// Drawing between begin and end composites the screen once, at the end.
static __attribute__((unused)) void gt_batch_begin(int window_id) {
    gt_syscall(135, (uint64_t) window_id, 1, 0);
}

static __attribute__((unused)) void gt_batch_end(int window_id) {
    gt_syscall(135, (uint64_t) window_id, 0, 0);
}

// A press a popup menu already handled (picking an item, or closing it by
// clicking elsewhere) must not also reach the widget that's under the
// mouse once the popup is gone. Set by the popup, cleared when the button
// is released.
static __attribute__((unused)) bool g_gt_press_consumed;

static __attribute__((unused)) void gt_consume_press(void) {
    g_gt_press_consumed = true;
}

// The press edge a widget may act on: a fresh press (down now, not on its
// last poll), not already consumed, landing on the widget's own window.
static __attribute__((unused)) bool gt_widget_press(int window_id, bool down, bool was_down);

// True if window_id is the topmost window under the mouse - a press only
// belongs to a widget when it actually lands on the widget's window (not
// on a popup menu or another window covering it).
static __attribute__((unused)) bool gt_mouse_over(int window_id) {
    int32_t mx;
    int32_t my;
    uint8_t buttons;
    gt_mouse_query(&mx, &my, &buttons);
    return (int) (int64_t) gt_syscall(136, (uint64_t) (int64_t) mx, (uint64_t) (int64_t) my, 0) == window_id;
}

static __attribute__((unused)) bool gt_widget_press(int window_id, bool down, bool was_down) {
    if (!down) {
        g_gt_press_consumed = false;
        return false;
    }
    return !was_down && !g_gt_press_consumed && gt_mouse_over(window_id);
}

// Mouse position relative to the window's body, and the button bits
// (bit 0 left, bit 1 right).
static __attribute__((unused)) bool gt_mouse_local(int window_id, int32_t* x, int32_t* y, uint8_t* buttons) {
    int32_t body_x;
    int32_t body_y;
    uint32_t body_width;
    uint32_t body_height;
    if (!gt_window_query(window_id, &body_x, &body_y, &body_width, &body_height)) {
        return false;
    }
    int32_t mx;
    int32_t my;
    gt_mouse_query(&mx, &my, buttons);
    *x = mx - body_x;
    *y = my - body_y;
    return true;
}
