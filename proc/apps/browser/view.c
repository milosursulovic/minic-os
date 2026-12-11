// Raw response text: wrapping, scrolling, drawing (view.h). The wrapped
// rows are indexed once per width (two passes over the text: count, then
// fill), so drawing a screenful only touches the visible rows.

#include "view.h"
#include "../../gui_toolkit.h"

#define FONT GT_FONT_MONO(13)
#define PAD 6
#define HEAD_COLOR 0x3A5A8Cu
#define BODY_COLOR 0x1A1A1Au
#define LINE_MAX 4096

static uint32_t g_w10;  // width of ten characters (the advance isn't a whole pixel)
static uint32_t g_line_h;

static void metrics(void) {
    if (g_w10 == 0) {
        uint32_t w = 0, h = 0;
        gt_text_measure(FONT, "MMMMMMMMMM", &w, &h);
        g_w10 = w ? w : 80;
        g_line_h = h ? h : 16;
    }
}

static uint8_t at(const text_view* v, size_t i) {
    return i < v->head_len ? v->head[i] : v->body[i - v->head_len];
}

static void free_rows(text_view* v) {
    if (v->rows_bytes) {
        gt_mem_unmap((uint64_t) v->rows, v->rows_bytes);
    }
    v->rows = NULL;
    v->rows_bytes = 0;
    v->row_count = 0;
}

void view_clear(text_view* v) {
    free_rows(v);
    v->head = NULL;
    v->body = NULL;
    v->head_len = 0;
    v->body_len = 0;
    v->cut = false;
    v->cols = 0;
    v->top = 0;
}

void view_set(text_view* v, const uint8_t* head, size_t head_len, const uint8_t* body, size_t body_len) {
    view_clear(v);
    v->head = head;
    v->head_len = head_len;
    v->body = body;
    v->cut = body_len > VIEW_BODY_MAX;
    v->body_len = v->cut ? VIEW_BODY_MAX : body_len;
}

// One pass over the text: the start of every wrapped row into rows (if
// not NULL) plus a final end offset. Returns how many offsets that is.
static size_t layout_pass(const text_view* v, uint32_t* rows) {
    size_t total = v->head_len + v->body_len;
    size_t n = 0;
    uint32_t col = 0;
    if (rows) {
        rows[n] = 0;
    }
    n++;
    for (size_t i = 0; i < total; i++) {
        uint8_t c = at(v, i);
        if (c == '\n') {
            if (rows) {
                rows[n] = (uint32_t) (i + 1);
            }
            n++;
            col = 0;
            continue;
        }
        if (c == '\r' || (c & 0xC0) == 0x80) {
            continue;  // no width of their own
        }
        uint32_t w = c == '\t' ? 8 - col % 8 : 1;
        if (col > 0 && col + w > v->cols) {
            if (rows) {
                rows[n] = (uint32_t) i;
            }
            n++;
            col = 0;
            w = c == '\t' ? 8 : 1;
        }
        col += w;
    }
    if (rows) {
        rows[n] = (uint32_t) total;
    }
    return n + 1;
}

static void layout(text_view* v, uint32_t cols) {
    if (v->cols == cols && v->rows) {
        return;
    }
    free_rows(v);
    v->cols = cols;
    size_t count = layout_pass(v, NULL);
    size_t bytes = count * sizeof(uint32_t);
    v->rows = (uint32_t*) gt_mem_map(bytes, GT_MEM_READ | GT_MEM_WRITE);
    if (!v->rows) {
        return;
    }
    v->rows_bytes = bytes;
    layout_pass(v, v->rows);
    v->row_count = count - 1;
    if (v->top >= v->row_count) {
        v->top = v->row_count ? v->row_count - 1 : 0;
    }
}

uint32_t view_page_rows(uint32_t h) {
    metrics();
    uint32_t rows = h > 2 * PAD ? (h - 2 * PAD) / g_line_h : 0;
    return rows ? rows : 1;
}

static size_t max_top(const text_view* v, uint32_t h) {
    uint32_t page = view_page_rows(h);
    return v->row_count > page ? v->row_count - page : 0;
}

bool view_scroll_to(text_view* v, size_t top, uint32_t h) {
    size_t limit = max_top(v, h);
    if (top > limit) {
        top = limit;
    }
    if (top == v->top) {
        return false;
    }
    v->top = top;
    return true;
}

bool view_scroll(text_view* v, int64_t rows, uint32_t h) {
    int64_t top = (int64_t) v->top + rows;
    return view_scroll_to(v, top < 0 ? 0 : (size_t) top, h);
}

bool view_scrollbar_drag(text_view* v, int32_t y, uint32_t h) {
    if (v->row_count == 0 || h == 0) {
        return false;
    }
    if (y < 0) {
        y = 0;
    }
    size_t row = (size_t) ((uint64_t) (uint32_t) y * v->row_count / h);
    uint32_t page = view_page_rows(h);
    return view_scroll_to(v, row > page / 2 ? row - page / 2 : 0, h);
}

// Valid UTF-8 sequence starting at i (within end)? Its length, or 0.
static size_t utf8_len(const text_view* v, size_t i, size_t end) {
    uint8_t c = at(v, i);
    size_t n;
    uint32_t cp;
    if (c >= 0xC2 && c <= 0xDF) {
        n = 2;
        cp = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        n = 3;
        cp = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 4;
        cp = c & 0x07;
    } else {
        return 0;
    }
    if (i + n > end) {
        return 0;
    }
    for (size_t k = 1; k < n; k++) {
        uint8_t d = at(v, i + k);
        if ((d & 0xC0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (d & 0x3F);
    }
    // Overlong forms, surrogates and past U+10FFFF are invalid.
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    return n;
}

// Row k as drawable UTF-8 text.
static void row_text(const text_view* v, size_t k, char* out) {
    size_t i = v->rows[k];
    size_t end = v->rows[k + 1];
    size_t n = 0;
    uint32_t col = 0;
    while (i < end && n + 8 < LINE_MAX) {
        uint8_t c = at(v, i);
        if (c == '\n' || c == '\r') {
            i++;
            continue;
        }
        if (c == '\t') {
            do {
                out[n++] = ' ';
                col++;
            } while (col % 8 && n + 8 < LINE_MAX);
            i++;
            continue;
        }
        if (c < 0x20 || c == 0x7F) {
            out[n++] = '.';
            col++;
            i++;
            continue;
        }
        if (c < 0x80) {
            out[n++] = (char) c;
            col++;
            i++;
            continue;
        }
        size_t len = utf8_len(v, i, end);
        if (len == 0) {
            out[n++] = '?';
            i++;
            // skip the stray continuation bytes that layout gave no width
            while (i < end && (at(v, i) & 0xC0) == 0x80) {
                i++;
            }
        } else {
            for (size_t k2 = 0; k2 < len; k2++) {
                out[n++] = (char) at(v, i + k2);
            }
            i += len;
        }
        col++;
    }
    out[n] = 0;
}

void view_draw(text_view* v, int id, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    static char line[LINE_MAX];
    metrics();
    gt_fill(id, gt_make_rect(x, y, w, h), 0xFFFFFF);
    if (!v->head && !v->body) {
        return;
    }
    uint32_t text_w = w > 2 * PAD + VIEW_SCROLLBAR_W ? w - 2 * PAD - VIEW_SCROLLBAR_W : 1;
    uint32_t cols = text_w * 10 / g_w10;
    if (cols > 400) {
        cols = 400;
    }
    layout(v, cols ? cols : 1);
    if (!v->rows) {
        return;
    }
    uint32_t page = view_page_rows(h);
    if (v->top > max_top(v, h)) {
        v->top = max_top(v, h);
    }
    for (uint32_t r = 0; r < page && v->top + r < v->row_count; r++) {
        size_t k = v->top + r;
        row_text(v, k, line);
        if (line[0]) {
            uint32_t color = v->rows[k] < v->head_len ? HEAD_COLOR : BODY_COLOR;
            gt_window_draw_text_ttf(id, x + PAD, y + PAD + (int32_t) (r * g_line_h), FONT, color, line);
        }
    }
    // Scroll bar.
    if (v->row_count > page) {
        int32_t bx = x + (int32_t) w - VIEW_SCROLLBAR_W;
        gt_fill(id, gt_make_rect(bx, y, VIEW_SCROLLBAR_W, h), 0xEEF0F3);
        uint32_t thumb = (uint32_t) ((uint64_t) h * page / v->row_count);
        if (thumb < 20) {
            thumb = 20;
        }
        uint32_t ty = (uint32_t) ((uint64_t) (h - thumb) * v->top / max_top(v, h));
        gt_fill(id, gt_make_rect(bx + 2, y + (int32_t) ty, VIEW_SCROLLBAR_W - 4, thumb), 0xA9B4C2);
    }
}
