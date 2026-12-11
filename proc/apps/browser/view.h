#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The page area for B1: the raw response - header block, then the
// decoded body - as monospace text, wrapped at the canvas width, with a
// scroll bar. Invalid UTF-8 and control characters show as '?' and '.'.

#define VIEW_BODY_MAX (8u << 20)  // only this much of a bigger body is laid out

typedef struct {
    const uint8_t* head;
    size_t head_len;
    const uint8_t* body;
    size_t body_len;      // what is shown (at most VIEW_BODY_MAX)
    bool cut;             // the body was longer
    uint32_t* rows;       // start offset of each wrapped row, + one past the end
    size_t row_count;
    size_t rows_bytes;    // mapped size of rows
    uint32_t cols;        // wrap width in characters
    size_t top;           // first visible row
} text_view;

// Shows head + body (the view only borrows them).
void view_set(text_view* v, const uint8_t* head, size_t head_len, const uint8_t* body, size_t body_len);
void view_clear(text_view* v);

// Paints the view into window_id at (x, y, w, h).
void view_draw(text_view* v, int window_id, int32_t x, int32_t y, uint32_t w, uint32_t h);

// Scrolling, in rows; clamped. True if the view moved.
bool view_scroll(text_view* v, int64_t rows, uint32_t h);
bool view_scroll_to(text_view* v, size_t top, uint32_t h);
// Rows visible in a page area h pixels tall.
uint32_t view_page_rows(uint32_t h);
// A click or drag at y on the scroll bar (x within VIEW_SCROLLBAR_W of the
// right edge): jumps there.
bool view_scrollbar_drag(text_view* v, int32_t y, uint32_t h);

#define VIEW_SCROLLBAR_W 12

#pragma GCC visibility pop
