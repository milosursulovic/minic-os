#pragma once
#include "widget_common.h"

// ScrollView (Faza II point 21): a vertically scrolling list of
// fixed-height rows inside a rect, with a scrollbar on the right. Only
// the rows that are visible get drawn (through the owner's callback), so
// it scales to any row count. Scrolls with the mouse wheel (3 rows per
// notch), by clicking the track above/below the thumb (a page), or by
// dragging the thumb. Table and TreeView are built on it.

#define GT_SCROLLBAR_WIDTH 12
#define GT_SCROLL_ROWS_PER_NOTCH 3

#define GT_SV_NONE 0
#define GT_SV_SELECTED 1   // a row was clicked: see ->selected
#define GT_SV_SCROLLED 2

typedef void (*gt_row_draw_fn)(void* ctx, int row, gt_rect r, bool selected);

typedef struct {
    int window_id;
    gt_rect r;
    uint32_t row_height;
    int row_count;
    int first_row;   // index of the topmost visible row
    int selected;    // -1 = none
    gt_row_draw_fn draw_row;
    void* ctx;
    uint32_t bg_color;
    uint32_t track_color;
    uint32_t thumb_color;
    bool was_down;
    bool dragging;
    int32_t drag_grab;  // mouse y within the thumb when the drag started
} gt_scroll_view;

static __attribute__((unused)) int gt_scroll_view_visible_rows(const gt_scroll_view* sv) {
    return (int) (sv->r.height / sv->row_height);
}

static __attribute__((unused)) int gt_scroll_view_max_first(const gt_scroll_view* sv) {
    int max_first = sv->row_count - gt_scroll_view_visible_rows(sv);
    return max_first > 0 ? max_first : 0;
}

static __attribute__((unused)) void gt_scroll_view_thumb(const gt_scroll_view* sv, int32_t* top, uint32_t* height) {
    uint32_t track = sv->r.height;
    int visible = gt_scroll_view_visible_rows(sv);
    uint32_t h = sv->row_count > visible ? track * (uint32_t) visible / (uint32_t) sv->row_count : track;
    if (h < 16) {
        h = 16;
    }
    int max_first = gt_scroll_view_max_first(sv);
    *top = max_first > 0 ? (int32_t) ((track - h) * (uint32_t) sv->first_row / (uint32_t) max_first) : 0;
    *height = h;
}

static __attribute__((unused)) void gt_scroll_view_draw(gt_scroll_view* sv) {
    gt_batch_begin(sv->window_id);
    uint32_t content_width = sv->r.width - GT_SCROLLBAR_WIDTH;
    int visible = gt_scroll_view_visible_rows(sv);
    int i = 0;
    while (i < visible) {
        int row = sv->first_row + i;
        gt_rect rr = gt_make_rect(sv->r.x, sv->r.y + i * (int32_t) sv->row_height, content_width, sv->row_height);
        if (row < sv->row_count) {
            sv->draw_row(sv->ctx, row, rr, row == sv->selected);
        } else {
            gt_fill(sv->window_id, rr, sv->bg_color);
        }
        i = i + 1;
    }
    uint32_t used = (uint32_t) visible * sv->row_height;
    if (used < sv->r.height) {  // the partial row at the bottom
        gt_fill(sv->window_id, gt_make_rect(sv->r.x, sv->r.y + (int32_t) used, content_width, sv->r.height - used),
                sv->bg_color);
    }
    gt_rect track = gt_make_rect(sv->r.x + (int32_t) content_width, sv->r.y, GT_SCROLLBAR_WIDTH, sv->r.height);
    gt_fill(sv->window_id, track, sv->track_color);
    int32_t thumb_top;
    uint32_t thumb_height;
    gt_scroll_view_thumb(sv, &thumb_top, &thumb_height);
    gt_fill(sv->window_id, gt_make_rect(track.x + 2, track.y + thumb_top, GT_SCROLLBAR_WIDTH - 4, thumb_height),
            sv->thumb_color);
    gt_batch_end(sv->window_id);
}

static __attribute__((unused)) void gt_scroll_view_init(gt_scroll_view* sv, int window_id, gt_rect r,
                                                        uint32_t row_height, gt_row_draw_fn draw_row, void* ctx) {
    sv->window_id = window_id;
    sv->r = r;
    sv->row_height = row_height;
    sv->row_count = 0;
    sv->first_row = 0;
    sv->selected = -1;
    sv->draw_row = draw_row;
    sv->ctx = ctx;
    sv->bg_color = 0xFFFFFF;
    sv->track_color = 0xE4E4E4;
    sv->thumb_color = 0x9A9A9A;
    sv->was_down = false;
    sv->dragging = false;
    sv->drag_grab = 0;
}

static __attribute__((unused)) void gt_scroll_view_set_rows(gt_scroll_view* sv, int row_count) {
    sv->row_count = row_count;
    if (sv->selected >= row_count) {
        sv->selected = -1;
    }
    if (sv->first_row > gt_scroll_view_max_first(sv)) {
        sv->first_row = gt_scroll_view_max_first(sv);
    }
    gt_scroll_view_draw(sv);
}

// Clamped; redraws only on a real change. True if it moved.
static __attribute__((unused)) bool gt_scroll_view_scroll_to(gt_scroll_view* sv, int first_row) {
    int max_first = gt_scroll_view_max_first(sv);
    if (first_row > max_first) {
        first_row = max_first;
    }
    if (first_row < 0) {
        first_row = 0;
    }
    if (first_row == sv->first_row) {
        return false;
    }
    sv->first_row = first_row;
    gt_scroll_view_draw(sv);
    return true;
}

// Feed it the window's input events: wheel notches over the view scroll
// it. True if the event was consumed.
static __attribute__((unused)) bool gt_scroll_view_on_event(gt_scroll_view* sv, const gt_input_event_t* evt) {
    if (evt->type != GT_INPUT_EVENT_MOUSE_WHEEL) {
        return false;
    }
    int32_t x;
    int32_t y;
    uint8_t buttons;
    if (!gt_mouse_local(sv->window_id, &x, &y, &buttons) || !gt_rect_contains(sv->r, x, y)) {
        return false;
    }
    // Wheel up (positive) shows earlier rows.
    gt_scroll_view_scroll_to(sv, sv->first_row - evt->wheel_delta * GT_SCROLL_ROWS_PER_NOTCH);
    return true;
}

// Call every loop iteration: row clicks, track clicks, thumb drags.
static __attribute__((unused)) int gt_scroll_view_poll(gt_scroll_view* sv) {
    int32_t x;
    int32_t y;
    uint8_t buttons;
    if (!gt_mouse_local(sv->window_id, &x, &y, &buttons)) {
        return GT_SV_NONE;
    }
    bool down = (buttons & 1) != 0;
    bool pressed = gt_widget_press(sv->window_id, down, sv->was_down);
    sv->was_down = down;
    uint32_t content_width = sv->r.width - GT_SCROLLBAR_WIDTH;
    int32_t thumb_top;
    uint32_t thumb_height;
    gt_scroll_view_thumb(sv, &thumb_top, &thumb_height);
    if (sv->dragging) {
        if (!down) {
            sv->dragging = false;
            return GT_SV_NONE;
        }
        uint32_t track_room = sv->r.height - thumb_height;
        int32_t new_top = y - sv->r.y - sv->drag_grab;
        if (new_top < 0) {
            new_top = 0;
        }
        if (track_room == 0) {
            return GT_SV_NONE;
        }
        int first = (int) (((uint32_t) new_top * (uint32_t) gt_scroll_view_max_first(sv) + track_room / 2) / track_room);
        return gt_scroll_view_scroll_to(sv, first) ? GT_SV_SCROLLED : GT_SV_NONE;
    }
    if (!pressed || !gt_rect_contains(sv->r, x, y)) {
        return GT_SV_NONE;
    }
    if (x >= sv->r.x + (int32_t) content_width) {  // scrollbar
        int32_t local_y = y - sv->r.y;
        int page = gt_scroll_view_visible_rows(sv);
        if (local_y < thumb_top) {
            return gt_scroll_view_scroll_to(sv, sv->first_row - page) ? GT_SV_SCROLLED : GT_SV_NONE;
        }
        if (local_y >= thumb_top + (int32_t) thumb_height) {
            return gt_scroll_view_scroll_to(sv, sv->first_row + page) ? GT_SV_SCROLLED : GT_SV_NONE;
        }
        sv->dragging = true;
        sv->drag_grab = local_y - thumb_top;
        return GT_SV_NONE;
    }
    int row = sv->first_row + (y - sv->r.y) / (int32_t) sv->row_height;
    if (row >= sv->row_count || (y - sv->r.y) / (int32_t) sv->row_height >= gt_scroll_view_visible_rows(sv)) {
        return GT_SV_NONE;
    }
    sv->selected = row;
    gt_scroll_view_draw(sv);
    return GT_SV_SELECTED;
}
