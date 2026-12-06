#pragma once
#include "widget_common.h"

// Menus (Faza II point 21): a menu bar with drop-down menus, and context
// menus opened by a right click. Both show their items in a popup - a
// borderless window of its own, so it draws above everything, outside
// the owner window's bounds too. A click on an item picks it; a click
// anywhere else just closes the popup.

#define GT_MENU_MAX_ITEMS 12
#define GT_MENU_MAX_MENUS 6
#define GT_MENU_BAR_HEIGHT 24
#define GT_MENU_NONE (-1)

typedef struct {
    int window_id;   // -1 = closed
    int32_t screen_x;
    int32_t screen_y;
    uint32_t width;
    int count;
    const char* items[GT_MENU_MAX_ITEMS];
    int hover;
} gt_popup;

static __attribute__((unused)) void gt_popup_draw_item(gt_popup* p, int i) {
    gt_rect r = gt_make_rect(1, 1 + i * GT_UI_ROW_HEIGHT, p->width - 2, GT_UI_ROW_HEIGHT);
    bool hot = i == p->hover;
    gt_fill(p->window_id, r, hot ? 0x3875D7 : 0xFAFAFA);
    gt_text_in_box(p->window_id, 12, r.y, r.height, hot ? 0xFFFFFF : 0x202020, p->items[i]);
}

static __attribute__((unused)) void gt_popup_open(gt_popup* p, int32_t screen_x, int32_t screen_y,
                                                  const char** items, int count) {
    p->count = count > GT_MENU_MAX_ITEMS ? GT_MENU_MAX_ITEMS : count;
    uint32_t width = 120;
    int i = 0;
    while (i < p->count) {
        p->items[i] = items[i];
        uint32_t w = gt_text_width(items[i]) + 32;
        width = w > width ? w : width;
        i = i + 1;
    }
    p->width = width;
    p->screen_x = screen_x;
    p->screen_y = screen_y;
    p->hover = -1;
    uint32_t height = (uint32_t) p->count * GT_UI_ROW_HEIGHT + 2;
    p->window_id = gt_window_create_borderless(screen_x, screen_y, width, height, 0x8A8A8A);
    if (p->window_id < 0) {
        return;
    }
    gt_batch_begin(p->window_id);
    gt_fill(p->window_id, gt_make_rect(0, 0, width, height), 0x8A8A8A);  // 1px border
    i = 0;
    while (i < p->count) {
        gt_popup_draw_item(p, i);
        i = i + 1;
    }
    gt_batch_end(p->window_id);
}

static __attribute__((unused)) void gt_popup_close(gt_popup* p) {
    if (p->window_id >= 0) {
        gt_window_close(p->window_id);
        p->window_id = -1;
    }
}

// Item under the screen point, or -1.
static __attribute__((unused)) int gt_popup_item_at(const gt_popup* p, int32_t sx, int32_t sy) {
    int32_t x = sx - p->screen_x;
    int32_t y = sy - p->screen_y - 1;
    if (x < 0 || x >= (int32_t) p->width || y < 0) {
        return -1;
    }
    int i = y / GT_UI_ROW_HEIGHT;
    return i < p->count ? i : -1;
}

// Hover highlight + click handling for an open popup. Returns the picked
// item, GT_MENU_NONE when a click landed outside (popup closed), or -2
// while it's still open and nothing was picked.
static __attribute__((unused)) int gt_popup_poll(gt_popup* p, bool pressed) {
    int32_t mx;
    int32_t my;
    uint8_t buttons;
    gt_mouse_query(&mx, &my, &buttons);
    int at = gt_popup_item_at(p, mx, my);
    if (at != p->hover) {
        int old = p->hover;
        p->hover = at;
        gt_batch_begin(p->window_id);
        if (old >= 0) {
            gt_popup_draw_item(p, old);
        }
        if (at >= 0) {
            gt_popup_draw_item(p, at);
        }
        gt_batch_end(p->window_id);
    }
    if (!pressed) {
        return -2;
    }
    gt_popup_close(p);
    gt_consume_press();
    return at >= 0 ? at : GT_MENU_NONE;
}

// --- menu bar ---

typedef struct {
    const char* title;
    const char* items[GT_MENU_MAX_ITEMS];
    int item_count;
    int32_t x;        // computed by gt_menu_bar_draw()
    uint32_t width;
} gt_menu;

typedef struct {
    int window_id;
    gt_rect r;
    int menu_count;
    gt_menu menus[GT_MENU_MAX_MENUS];
    int open_menu;   // -1 = none
    gt_popup popup;
    bool was_down;
} gt_menu_bar;

static __attribute__((unused)) void gt_menu_bar_draw(gt_menu_bar* b) {
    gt_batch_begin(b->window_id);
    gt_fill(b->window_id, b->r, 0xECEFF3);
    int32_t x = b->r.x + 4;
    int i = 0;
    while (i < b->menu_count) {
        gt_menu* m = &b->menus[i];
        m->x = x;
        m->width = gt_text_width(m->title) + 20;
        if (i == b->open_menu) {
            gt_fill(b->window_id, gt_make_rect(x, b->r.y, m->width, b->r.height), 0x3875D7);
        }
        gt_text_in_box(b->window_id, x + 10, b->r.y, b->r.height, i == b->open_menu ? 0xFFFFFF : 0x202020,
                       m->title);
        x = x + (int32_t) m->width;
        i = i + 1;
    }
    gt_fill(b->window_id, gt_make_rect(b->r.x, b->r.y + (int32_t) b->r.height - 1, b->r.width, 1), 0xC8CDD4);
    gt_batch_end(b->window_id);
}

static __attribute__((unused)) void gt_menu_bar_init(gt_menu_bar* b, int window_id, uint32_t width) {
    b->window_id = window_id;
    b->r = gt_make_rect(0, 0, width, GT_MENU_BAR_HEIGHT);
    b->menu_count = 0;
    b->open_menu = -1;
    b->popup.window_id = -1;
    b->was_down = false;
}

// Returns the menu's index, or -1.
static __attribute__((unused)) int gt_menu_bar_add(gt_menu_bar* b, const char* title, const char** items, int count) {
    if (b->menu_count >= GT_MENU_MAX_MENUS) {
        return -1;
    }
    gt_menu* m = &b->menus[b->menu_count];
    m->title = title;
    m->item_count = count > GT_MENU_MAX_ITEMS ? GT_MENU_MAX_ITEMS : count;
    int i = 0;
    while (i < m->item_count) {
        m->items[i] = items[i];
        i = i + 1;
    }
    b->menu_count = b->menu_count + 1;
    return b->menu_count - 1;
}

#define GT_MENU_PICK(menu, item) (((menu) << 8) | (item))

// Returns GT_MENU_PICK(menu, item) when an item is chosen, else
// GT_MENU_NONE.
static __attribute__((unused)) int gt_menu_bar_poll(gt_menu_bar* b) {
    int32_t x;
    int32_t y;
    uint8_t buttons;
    if (!gt_mouse_local(b->window_id, &x, &y, &buttons)) {
        return GT_MENU_NONE;
    }
    bool down = (buttons & 1) != 0;
    bool was_down = b->was_down;
    bool pressed = down && !was_down;
    b->was_down = down;
    if (b->open_menu >= 0) {
        int menu = b->open_menu;
        int picked = gt_popup_poll(&b->popup, pressed);
        if (picked == -2) {
            return GT_MENU_NONE;
        }
        b->open_menu = -1;
        gt_menu_bar_draw(b);
        return picked >= 0 ? GT_MENU_PICK(menu, picked) : GT_MENU_NONE;
    }
    if (!gt_widget_press(b->window_id, down, was_down) || !gt_rect_contains(b->r, x, y)) {
        return GT_MENU_NONE;
    }
    int i = 0;
    while (i < b->menu_count) {
        gt_menu* m = &b->menus[i];
        if (x >= m->x && x < m->x + (int32_t) m->width) {
            int32_t body_x;
            int32_t body_y;
            uint32_t body_w;
            uint32_t body_h;
            gt_window_query(b->window_id, &body_x, &body_y, &body_w, &body_h);
            b->open_menu = i;
            gt_menu_bar_draw(b);
            gt_popup_open(&b->popup, body_x + m->x, body_y + b->r.y + (int32_t) b->r.height, m->items,
                          m->item_count);
            return GT_MENU_NONE;
        }
        i = i + 1;
    }
    return GT_MENU_NONE;
}

// --- context menu ---

typedef struct {
    int window_id;
    gt_rect r;        // where a right click opens it
    const char* items[GT_MENU_MAX_ITEMS];
    int item_count;
    gt_popup popup;
    bool was_right_down;
    bool was_left_down;
} gt_context_menu;

static __attribute__((unused)) void gt_context_menu_init(gt_context_menu* c, int window_id, gt_rect r,
                                                         const char** items, int count) {
    c->window_id = window_id;
    c->r = r;
    c->item_count = count > GT_MENU_MAX_ITEMS ? GT_MENU_MAX_ITEMS : count;
    int i = 0;
    while (i < c->item_count) {
        c->items[i] = items[i];
        i = i + 1;
    }
    c->popup.window_id = -1;
    c->was_right_down = false;
    c->was_left_down = false;
}

static __attribute__((unused)) bool gt_context_menu_is_open(const gt_context_menu* c) {
    return c->popup.window_id >= 0;
}

// Returns the picked item index, else GT_MENU_NONE.
static __attribute__((unused)) int gt_context_menu_poll(gt_context_menu* c) {
    int32_t x;
    int32_t y;
    uint8_t buttons;
    if (!gt_mouse_local(c->window_id, &x, &y, &buttons)) {
        return GT_MENU_NONE;
    }
    bool left = (buttons & 1) != 0;
    bool right = (buttons & 2) != 0;
    if (!left && !right) {
        g_gt_press_consumed = false;
    }
    bool left_pressed = left && !c->was_left_down;
    bool right_pressed = right && !c->was_right_down;
    c->was_left_down = left;
    c->was_right_down = right;
    if (gt_context_menu_is_open(c)) {
        int picked = gt_popup_poll(&c->popup, left_pressed || right_pressed);
        return picked >= 0 ? picked : GT_MENU_NONE;
    }
    if (right_pressed && !g_gt_press_consumed && gt_rect_contains(c->r, x, y) && gt_mouse_over(c->window_id)) {
        int32_t mx;
        int32_t my;
        uint8_t b;
        gt_mouse_query(&mx, &my, &b);
        gt_popup_open(&c->popup, mx, my, c->items, c->item_count);
    }
    return GT_MENU_NONE;
}
