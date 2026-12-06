#pragma once
#include "scroll_view.h"

// Table (Faza II point 21): a header row of column titles over a
// ScrollView of rows. Cell text comes from the owner's callback, so the
// table holds no copy of the data. Clicking a header reports the column
// (sorting is the owner's call: re-order its data, then
// gt_table_refresh()); clicking a row selects it.

#define GT_TABLE_MAX_COLUMNS 8
#define GT_TABLE_HEADER_HEIGHT 24

#define GT_TABLE_NONE 0
#define GT_TABLE_ROW_SELECTED 1     // ->sv.selected
#define GT_TABLE_HEADER_CLICKED 2   // ->clicked_column
#define GT_TABLE_SCROLLED 3

typedef const char* (*gt_cell_text_fn)(void* ctx, int row, int column);

typedef struct {
    int window_id;
    gt_rect r;
    int column_count;
    const char* titles[GT_TABLE_MAX_COLUMNS];
    uint32_t widths[GT_TABLE_MAX_COLUMNS];
    gt_cell_text_fn cell_text;
    void* ctx;
    gt_scroll_view sv;
    int clicked_column;
    bool was_down;
} gt_table;

static __attribute__((unused)) void gt_table_draw_row(void* ctx, int row, gt_rect r, bool selected) {
    gt_table* t = (gt_table*) ctx;
    uint32_t bg = selected ? 0x3875D7 : ((row & 1) != 0 ? 0xF3F6FA : 0xFFFFFF);
    uint32_t fg = selected ? 0xFFFFFF : 0x202020;
    gt_fill(t->window_id, r, bg);
    int32_t x = r.x;
    int c = 0;
    while (c < t->column_count && x < r.x + (int32_t) r.width) {
        const char* text = t->cell_text(t->ctx, row, c);
        if (text != NULL) {
            gt_text_in_box(t->window_id, x + 6, r.y, r.height, fg, text);
        }
        x = x + (int32_t) t->widths[c];
        c = c + 1;
    }
}

static __attribute__((unused)) void gt_table_draw_header(gt_table* t) {
    gt_rect h = gt_make_rect(t->r.x, t->r.y, t->r.width, GT_TABLE_HEADER_HEIGHT);
    gt_fill(t->window_id, h, 0xDCE3EC);
    int32_t x = t->r.x;
    int c = 0;
    while (c < t->column_count) {
        gt_text_in_box(t->window_id, x + 6, h.y, h.height, 0x101010, t->titles[c]);
        if (c > 0) {
            gt_fill(t->window_id, gt_make_rect(x, h.y + 4, 1, h.height - 8), 0xA8B2C0);
        }
        x = x + (int32_t) t->widths[c];
        c = c + 1;
    }
}

static __attribute__((unused)) void gt_table_init(gt_table* t, int window_id, gt_rect r, gt_cell_text_fn cell_text,
                                                  void* ctx) {
    t->window_id = window_id;
    t->r = r;
    t->column_count = 0;
    t->cell_text = cell_text;
    t->ctx = ctx;
    t->clicked_column = -1;
    t->was_down = false;
    gt_scroll_view_init(&t->sv, window_id,
                        gt_make_rect(r.x, r.y + GT_TABLE_HEADER_HEIGHT, r.width, r.height - GT_TABLE_HEADER_HEIGHT),
                        GT_UI_ROW_HEIGHT, &gt_table_draw_row, t);
}

static __attribute__((unused)) bool gt_table_add_column(gt_table* t, const char* title, uint32_t width) {
    if (t->column_count >= GT_TABLE_MAX_COLUMNS) {
        return false;
    }
    t->titles[t->column_count] = title;
    t->widths[t->column_count] = width;
    t->column_count = t->column_count + 1;
    return true;
}

static __attribute__((unused)) void gt_table_set_rows(gt_table* t, int row_count) {
    gt_batch_begin(t->window_id);
    gt_table_draw_header(t);
    gt_scroll_view_set_rows(&t->sv, row_count);
    gt_batch_end(t->window_id);
}

static __attribute__((unused)) void gt_table_refresh(gt_table* t) {
    gt_scroll_view_draw(&t->sv);
}

static __attribute__((unused)) int gt_table_poll(gt_table* t) {
    int32_t x;
    int32_t y;
    uint8_t buttons;
    if (gt_mouse_local(t->window_id, &x, &y, &buttons)) {
        bool down = (buttons & 1) != 0;
        bool pressed = gt_widget_press(t->window_id, down, t->was_down);
        t->was_down = down;
        gt_rect header = gt_make_rect(t->r.x, t->r.y, t->r.width, GT_TABLE_HEADER_HEIGHT);
        if (pressed && gt_rect_contains(header, x, y)) {
            int32_t col_x = t->r.x;
            int c = 0;
            while (c < t->column_count) {
                if (x < col_x + (int32_t) t->widths[c]) {
                    t->clicked_column = c;
                    return GT_TABLE_HEADER_CLICKED;
                }
                col_x = col_x + (int32_t) t->widths[c];
                c = c + 1;
            }
            return GT_TABLE_NONE;
        }
    }
    int r = gt_scroll_view_poll(&t->sv);
    if (r == GT_SV_SELECTED) {
        return GT_TABLE_ROW_SELECTED;
    }
    return r == GT_SV_SCROLLED ? GT_TABLE_SCROLLED : GT_TABLE_NONE;
}
