#pragma once
#include "widgets/layout.h"
#include "widgets/text_box.h"
#include "widgets/menu.h"
#include "port.h"
#include "sync.h"

// MiniC application framework (Faza II point 28) - the plan's
//
//     App app = App.create();
//     Window window = Window.create("Hello", 800, 600);
//     Button button = Button.create("Click me");
//     window.add(button);
//     window.show();
//     app.run();
//
// in C:
//
//     static gt_app app;
//     gt_app_init(&app, "hello");
//     gt_app_window* w = gt_app_window_create(&app, "Hello", 400, 300);
//     gt_button(gt_app_window_root(w), "Click me", on_click, NULL);
//     gt_app_window_show(w);
//     gt_app_run(&app);
//
// The framework owns the event loop (mouse presses -> buttons and text
// box focus, keys -> the focused text box, window close detection),
// layout (each window is a vertical box; gt_row() nests a horizontal
// one), timers, application-to-application messages (every app listens
// on the named port "app.<name>"; gt_app_send() talks to another app),
// and cleanup (windows and the port are released when run() returns).
// Permissions stay where they always were: the kernel enforces the
// app's signed manifest on every syscall the framework makes for it.

#define GT_APP_MAX_WINDOWS 4
#define GT_APP_MAX_WIDGETS 48
#define GT_APP_MAX_CHILDREN 12
#define GT_APP_MAX_TIMERS 4
#define GT_APP_TEXT_MAX 64
#define GT_APP_NAME_MAX 16
#define GT_APP_MSG_MAX GT_PORT_MSG_MAX

#define GT_W_COLUMN 0   // vertical container (each window's root)
#define GT_W_ROW 1      // horizontal container
#define GT_W_LABEL 2
#define GT_W_BUTTON 3
#define GT_W_TEXTBOX 4
#define GT_W_CANVAS 5   // the app draws it and handles its input itself

typedef struct gt_widget gt_widget;
typedef struct gt_app_window gt_app_window;
typedef struct gt_app gt_app;

typedef void (*gt_click_fn)(gt_widget* widget, void* ctx);
// Canvas callbacks. draw: paint the whole of widget->r. key: a keyboard
// or wheel event while the canvas has focus. press: a left/right button
// press at (x, y) relative to the canvas; drag: mouse moved to (x, y)
// with the left button still held after a press on the canvas.
typedef void (*gt_canvas_draw_fn)(gt_widget* widget, void* ctx);
typedef void (*gt_canvas_event_fn)(gt_widget* widget, const gt_input_event_t* evt, void* ctx);
typedef void (*gt_canvas_point_fn)(gt_widget* widget, int32_t x, int32_t y, uint8_t buttons, void* ctx);
// A menu bar item: GT_MENU_PICK(menu, item).
typedef void (*gt_menu_fn)(gt_app_window* window, int pick, void* ctx);
typedef void (*gt_timer_fn)(gt_app* app, void* ctx);
// An incoming message from another app. Fill reply (up to *reply_len,
// set it to what was written); sender_process is the kernel's word for
// who sent it.
typedef void (*gt_message_fn)(gt_app* app, const uint8_t* msg, uint32_t len, int sender_process, uint8_t* reply,
                              uint32_t* reply_len);

struct gt_widget {
    int kind;
    gt_app_window* window;
    gt_widget* parent;
    gt_widget* children[GT_APP_MAX_CHILDREN];
    int child_count;
    gt_rect r;
    bool stretch;
    uint32_t fixed_height;  // 0 = the kind's own preferred height
    int32_t padding;        // a container's inner margin; -1 = the default
    char text[GT_APP_TEXT_MAX];
    uint32_t color;         // text color
    uint32_t background;    // a button's face
    uint32_t font_size;
    gt_click_fn on_click;
    void* ctx;
    bool was_down;
    text_box box;
    gt_canvas_draw_fn draw;
    gt_canvas_event_fn on_event;
    gt_canvas_point_fn on_press;
    gt_canvas_point_fn on_drag;
    bool dragging;
    int32_t last_drag_x;
    int32_t last_drag_y;
};

struct gt_app_window {
    bool used;
    bool shown;
    bool closed;
    int id;
    gt_app* app;
    gt_widget* root;
    gt_widget* focused;  // the text box keys go to
    uint32_t width;
    uint32_t height;
    uint32_t body_w;   // the body size the widgets are laid out for
    uint32_t body_h;
    bool was_down;
    bool has_menu;
    gt_menu_bar menu;
    gt_menu_fn on_menu;
    void* menu_ctx;
};

typedef struct {
    bool used;
    uint32_t interval;
    uint64_t next;
    gt_timer_fn fn;
    void* ctx;
} gt_app_timer;

struct gt_app {
    char name[GT_APP_NAME_MAX];
    int port;  // receive side of "app.<name>", -1 if the name was taken
    gt_message_fn on_message;
    gt_app_window windows[GT_APP_MAX_WINDOWS];
    gt_widget widgets[GT_APP_MAX_WIDGETS];
    int widget_count;
    gt_app_timer timers[GT_APP_MAX_TIMERS];
    bool quit;
};

static __attribute__((unused)) void gt_app_copy(char* dst, const char* src, uint32_t max) {
    uint32_t i = 0;
    while (i < max - 1 && src[i] != '\0') {
        dst[i] = src[i];
        i = i + 1;
    }
    dst[i] = '\0';
}

// "app." + name into out.
static __attribute__((unused)) void gt_app_port_name(char* out, const char* name) {
    out[0] = 'a';
    out[1] = 'p';
    out[2] = 'p';
    out[3] = '.';
    gt_app_copy(&out[4], name, GT_APP_NAME_MAX);
}

static __attribute__((unused)) bool gt_app_init(gt_app* app, const char* name) {
    gt_app_copy(app->name, name, GT_APP_NAME_MAX);
    char port_name[4 + GT_APP_NAME_MAX];
    gt_app_port_name(port_name, name);
    app->port = gt_port_create(port_name, 0);
    app->on_message = NULL;
    app->widget_count = 0;
    app->quit = false;
    int i = 0;
    while (i < GT_APP_MAX_WINDOWS) {
        app->windows[i].used = false;
        i = i + 1;
    }
    i = 0;
    while (i < GT_APP_MAX_TIMERS) {
        app->timers[i].used = false;
        i = i + 1;
    }
    return app->port >= 0;
}

static __attribute__((unused)) gt_widget* gt_app_new_widget(gt_app_window* w, gt_widget* parent, int kind) {
    gt_app* app = w->app;
    if (app->widget_count >= GT_APP_MAX_WIDGETS || (parent != NULL && parent->child_count >= GT_APP_MAX_CHILDREN)) {
        return NULL;
    }
    gt_widget* g = &app->widgets[app->widget_count];
    app->widget_count = app->widget_count + 1;
    g->kind = kind;
    g->window = w;
    g->parent = parent;
    g->child_count = 0;
    g->stretch = false;
    g->fixed_height = 0;
    g->padding = -1;
    g->text[0] = '\0';
    g->color = kind == GT_W_BUTTON ? 0xFFFFFF : 0x202020;
    g->background = 0x3875D7;
    g->font_size = GT_UI_TEXT_SIZE;
    g->on_click = NULL;
    g->ctx = NULL;
    g->was_down = false;
    g->r = gt_make_rect(0, 0, 0, 0);
    g->draw = NULL;
    g->on_event = NULL;
    g->on_press = NULL;
    g->on_drag = NULL;
    g->dragging = false;
    if (parent != NULL) {
        parent->children[parent->child_count] = g;
        parent->child_count = parent->child_count + 1;
    }
    return g;
}

static __attribute__((unused)) gt_app_window* gt_app_window_create(gt_app* app, const char* title, uint32_t width,
                                                                   uint32_t height) {
    int i = 0;
    while (i < GT_APP_MAX_WINDOWS && app->windows[i].used) {
        i = i + 1;
    }
    if (i == GT_APP_MAX_WINDOWS) {
        return NULL;
    }
    gt_app_window* w = &app->windows[i];
    // Cascade new windows so they don't stack exactly.
    w->id = gt_window_create(60 + i * 30, 50 + i * 30, width, height, 0xF5F6F8, 0x2D5A9E);
    if (w->id < 0) {
        return NULL;
    }
    gt_window_set_title(w->id, title);
    w->used = true;
    w->shown = false;
    w->closed = false;
    w->app = app;
    w->focused = NULL;
    w->was_down = false;
    w->width = width;
    w->height = height;
    w->has_menu = false;
    w->on_menu = NULL;
    w->menu_ctx = NULL;
    w->root = gt_app_new_widget(w, NULL, GT_W_COLUMN);
    return w;
}

static __attribute__((unused)) gt_widget* gt_app_window_root(gt_app_window* w) {
    return w->root;
}

static __attribute__((unused)) gt_widget* gt_row(gt_widget* parent) {
    return gt_app_new_widget(parent->window, parent, GT_W_ROW);
}

static __attribute__((unused)) gt_widget* gt_label(gt_widget* parent, const char* text) {
    gt_widget* g = gt_app_new_widget(parent->window, parent, GT_W_LABEL);
    if (g != NULL) {
        gt_app_copy(g->text, text, GT_APP_TEXT_MAX);
    }
    return g;
}

static __attribute__((unused)) gt_widget* gt_button(gt_widget* parent, const char* text, gt_click_fn on_click,
                                                    void* ctx) {
    gt_widget* g = gt_app_new_widget(parent->window, parent, GT_W_BUTTON);
    if (g != NULL) {
        gt_app_copy(g->text, text, GT_APP_TEXT_MAX);
        g->on_click = on_click;
        g->ctx = ctx;
    }
    return g;
}

static __attribute__((unused)) gt_widget* gt_textbox(gt_widget* parent, const char* initial) {
    gt_widget* g = gt_app_new_widget(parent->window, parent, GT_W_TEXTBOX);
    if (g != NULL) {
        gt_app_copy(g->text, initial, GT_APP_TEXT_MAX);
        if (parent->window->focused == NULL) {
            parent->window->focused = g;
        }
    }
    return g;
}

// A container's inner margin (a column's default is 10, a row's 0) - 0
// lets a canvas fill the whole window body.
static __attribute__((unused)) void gt_widget_set_padding(gt_widget* g, uint32_t padding) {
    g->padding = (int32_t) padding;
}

// Makes a text box a password field (shown as '*', not copyable).
static __attribute__((unused)) void gt_textbox_set_password(gt_widget* g) {
    if (g != NULL && g->kind == GT_W_TEXTBOX) {
        g->box.masked = true;
    }
}

// A widget the app paints and drives itself (an editor's text area, a
// chart...). Stretches by default; takes keyboard focus when clicked.
static __attribute__((unused)) gt_widget* gt_canvas(gt_widget* parent, gt_canvas_draw_fn draw,
                                                    gt_canvas_event_fn on_event, gt_canvas_point_fn on_press,
                                                    gt_canvas_point_fn on_drag, void* ctx) {
    gt_widget* g = gt_app_new_widget(parent->window, parent, GT_W_CANVAS);
    if (g != NULL) {
        g->stretch = true;
        g->draw = draw;
        g->on_event = on_event;
        g->on_press = on_press;
        g->on_drag = on_drag;
        g->ctx = ctx;
        parent->window->focused = g;
    }
    return g;
}

// Repaints one widget now (a canvas after its content changed, say).
static __attribute__((unused)) void gt_widget_redraw(gt_widget* g);

// A menu bar across the top of the window; on_menu gets every pick.
// Add menus with gt_app_window_menu_add() before showing the window.
static __attribute__((unused)) void gt_app_window_set_menu(gt_app_window* w, gt_menu_fn on_menu, void* ctx) {
    w->has_menu = true;
    w->on_menu = on_menu;
    w->menu_ctx = ctx;
    gt_menu_bar_init(&w->menu, w->id, w->width);
}

static __attribute__((unused)) int gt_app_window_menu_add(gt_app_window* w, const char* title, const char** items,
                                                          int count) {
    return gt_menu_bar_add(&w->menu, title, items, count);
}

static __attribute__((unused)) void gt_app_window_set_title(gt_app_window* w, const char* title) {
    gt_window_set_title(w->id, title);
}

// One of gui_toolkit/icons.h's GT_ICON_* as the window's titlebar (and
// taskbar) icon.
static __attribute__((unused)) void gt_app_window_set_icon(gt_app_window* w, int icon) {
    gt_window_set_icon(w->id, icon);
}

// Takes the leftover space along its container's axis.
static __attribute__((unused)) void gt_widget_stretch(gt_widget* g) {
    g->stretch = true;
}

// A fixed height instead of the kind's default (a canvas no longer
// stretches in a column once it has one).
static __attribute__((unused)) void gt_widget_set_height(gt_widget* g, uint32_t height) {
    g->fixed_height = height;
    if (g->kind == GT_W_CANVAS) {
        g->stretch = false;
    }
}

// Text color, and (for a button) its face color.
static __attribute__((unused)) void gt_widget_set_colors(gt_widget* g, uint32_t background, uint32_t text) {
    g->background = background;
    g->color = text;
}

static __attribute__((unused)) void gt_widget_set_font_size(gt_widget* g, uint32_t pixel_size) {
    g->font_size = pixel_size;
}

// --- sizes, layout, drawing ---

static __attribute__((unused)) uint32_t gt_widget_pref_height(gt_widget* g) {
    if (g->fixed_height != 0) {
        return g->fixed_height;
    }
    if (g->kind == GT_W_LABEL) {
        return 22;
    }
    if (g->kind == GT_W_BUTTON) {
        return 30;
    }
    if (g->kind == GT_W_TEXTBOX) {
        return 26;
    }
    uint32_t h = 0;
    int i = 0;
    while (i < g->child_count) {  // a row is as tall as its tallest child
        uint32_t c = gt_widget_pref_height(g->children[i]);
        h = c > h ? c : h;
        i = i + 1;
    }
    return h;
}

static __attribute__((unused)) uint32_t gt_widget_pref_width(gt_widget* g) {
    if (g->kind == GT_W_LABEL) {
        return gt_text_width(g->text) + 4;
    }
    if (g->kind == GT_W_BUTTON) {
        uint32_t w;
        uint32_t line;
        gt_text_measure(g->font_size, g->text, &w, &line);
        return w + 28;
    }
    return 120;
}

static __attribute__((unused)) void gt_widget_layout(gt_widget* g, gt_rect area) {
    g->r = area;
    if (g->kind != GT_W_COLUMN && g->kind != GT_W_ROW) {
        return;
    }
    bool vertical = g->kind == GT_W_COLUMN;
    gt_layout l;
    uint32_t padding = g->padding >= 0 ? (uint32_t) g->padding : (vertical ? 10 : 0);
    gt_layout_init(&l, area, vertical, padding, 8);
    int i = 0;
    while (i < g->child_count) {
        gt_widget* c = g->children[i];
        // A text box always fills the width it's given: in a column that's
        // automatic (children fill the cross axis), in a row it stretches.
        if (c->stretch || (!vertical && c->kind == GT_W_TEXTBOX)) {
            gt_layout_add_stretch(&l, 1);
        } else {
            gt_layout_add_fixed(&l, vertical ? gt_widget_pref_height(c) : gt_widget_pref_width(c));
        }
        i = i + 1;
    }
    gt_layout_compute(&l);
    i = 0;
    while (i < g->child_count) {
        gt_rect r = l.item[i];
        if (!vertical) {  // in a row, children keep their own height, centered
            uint32_t h = gt_widget_pref_height(g->children[i]);
            if (h < r.height) {
                r.y = r.y + (int32_t) (r.height - h) / 2;
                r.height = h;
            }
        }
        gt_widget_layout(g->children[i], r);
        i = i + 1;
    }
}

static __attribute__((unused)) void gt_widget_draw(gt_widget* g) {
    int id = g->window->id;
    if (g->kind == GT_W_LABEL) {
        gt_fill(id, g->r, 0xF5F6F8);
        gt_text_in_box(id, g->r.x + 2, g->r.y, g->r.height, g->color, g->text);
    } else if (g->kind == GT_W_BUTTON) {
        gt_fill(id, g->r, g->background);
        uint32_t w = 0;
        uint32_t line = 0;
        gt_text_measure(g->font_size, g->text, &w, &line);
        gt_window_draw_text_ttf(id, g->r.x + ((int32_t) g->r.width - (int32_t) w) / 2,
                                g->r.y + ((int32_t) g->r.height - (int32_t) line) / 2, g->font_size, g->color,
                                g->text);
    } else if (g->kind == GT_W_TEXTBOX) {
        bool focused = g->window->focused == g;
        text_box_init(&g->box, id, (uint32_t) g->r.x, (uint32_t) g->r.y, g->r.width, g->r.height, 0xFFFFFF, 0x101010,
                      focused ? 0x3875D7 : 0x9AA5B5, g->text);
    } else if (g->kind == GT_W_CANVAS) {
        if (g->draw != NULL) {
            g->draw(g, g->ctx);
        }
    } else {
        int i = 0;
        while (i < g->child_count) {
            gt_widget_draw(g->children[i]);
            i = i + 1;
        }
    }
}

static __attribute__((unused)) void gt_widget_redraw(gt_widget* g) {
    if (!g->window->shown) {
        return;
    }
    gt_batch_begin(g->window->id);
    gt_widget_draw(g);
    gt_batch_end(g->window->id);
}

// Lays the widgets out for a body bw x bh and paints the whole window.
static __attribute__((unused)) void gt_app_window_layout(gt_app_window* w, uint32_t bw, uint32_t bh) {
    uint32_t top = w->has_menu ? GT_MENU_BAR_HEIGHT : 0;
    w->body_w = bw;
    w->body_h = bh;
    w->menu.r.width = bw;
    gt_widget_layout(w->root, gt_make_rect(0, (int32_t) top, bw, bh > top ? bh - top : 0));
    gt_batch_begin(w->id);
    gt_fill(w->id, gt_make_rect(0, 0, bw, bh), 0xF5F6F8);
    if (w->has_menu) {
        gt_menu_bar_draw(&w->menu);
    }
    gt_widget_draw(w->root);
    gt_batch_end(w->id);
}

static __attribute__((unused)) void gt_app_window_show(gt_app_window* w) {
    int32_t bx;
    int32_t by;
    uint32_t bw;
    uint32_t bh;
    if (!gt_window_query(w->id, &bx, &by, &bw, &bh)) {
        return;
    }
    w->shown = true;
    gt_app_window_layout(w, bw, bh);
    gt_focus_window(w->id);
}

// Changes a label's or button's text (redrawing it), or a text box's
// contents.
static __attribute__((unused)) void gt_widget_set_text(gt_widget* g, const char* text) {
    if (g->kind == GT_W_TEXTBOX) {
        gt_app_copy(g->box.text, text, TEXT_BOX_MAX_LEN);
        g->box.length = 0;
        while (g->box.text[g->box.length] != '\0') {
            g->box.length = g->box.length + 1;
        }
        text_box_draw(&g->box);
        return;
    }
    gt_app_copy(g->text, text, GT_APP_TEXT_MAX);
    if (g->window->shown) {
        gt_batch_begin(g->window->id);
        gt_widget_draw(g);
        gt_batch_end(g->window->id);
    }
}

static __attribute__((unused)) const char* gt_widget_text(gt_widget* g) {
    return g->kind == GT_W_TEXTBOX ? g->box.text : g->text;
}

// --- messages and timers ---

static __attribute__((unused)) void gt_app_on_message(gt_app* app, gt_message_fn fn) {
    app->on_message = fn;
}

// Sends to the app called `name`; blocks for its reply. Returns the
// reply length, or -1 if there's no such app (or it didn't answer).
static __attribute__((unused)) int gt_app_send(const char* name, const void* msg, uint32_t len, void* reply,
                                               uint32_t reply_max) {
    char port_name[4 + GT_APP_NAME_MAX];
    gt_app_port_name(port_name, name);
    int handle = gt_port_connect(port_name);
    if (handle < 0) {
        return -1;
    }
    int n = gt_port_call(handle, msg, len, reply, reply_max);
    gt_syscall(13, (uint64_t) handle, 0, 0);
    return n;
}

static __attribute__((unused)) bool gt_app_add_timer(gt_app* app, uint32_t interval_ticks, gt_timer_fn fn, void* ctx) {
    int i = 0;
    while (i < GT_APP_MAX_TIMERS) {
        if (!app->timers[i].used) {
            app->timers[i].used = true;
            app->timers[i].interval = interval_ticks;
            app->timers[i].next = gt_get_ticks() + interval_ticks;
            app->timers[i].fn = fn;
            app->timers[i].ctx = ctx;
            return true;
        }
        i = i + 1;
    }
    return false;
}

static __attribute__((unused)) void gt_app_quit(gt_app* app) {
    app->quit = true;
}

// --- the event loop ---

static __attribute__((unused)) gt_widget* gt_widget_at(gt_widget* g, int32_t x, int32_t y) {
    if (g->kind == GT_W_COLUMN || g->kind == GT_W_ROW) {
        int i = 0;
        while (i < g->child_count) {
            gt_widget* hit = gt_widget_at(g->children[i], x, y);
            if (hit != NULL) {
                return hit;
            }
            i = i + 1;
        }
        return NULL;
    }
    return gt_rect_contains(g->r, x, y) ? g : NULL;
}

static __attribute__((unused)) void gt_app_window_poll(gt_app_window* w) {
    int32_t bx;
    int32_t by;
    uint32_t bw;
    uint32_t bh;
    if (!gt_window_query(w->id, &bx, &by, &bw, &bh)) {
        w->closed = true;  // closed from its titlebar
        w->used = false;
        return;
    }
    if (w->shown && bw != 0 && bh != 0 && (bw != w->body_w || bh != w->body_h)
        && (!w->has_menu || w->menu.open_menu < 0)) {
        // Maximized, restored or resized: lay out again for the new body.
        gt_app_window_layout(w, bw, bh);
    }
    if (w->has_menu) {
        int pick = gt_menu_bar_poll(&w->menu);
        if (pick != GT_MENU_NONE && w->on_menu != NULL) {
            w->on_menu(w, pick, w->menu_ctx);
        }
        if (w->menu.open_menu >= 0) {
            return;  // a drop-down owns the mouse while it's open
        }
    }
    int32_t x;
    int32_t y;
    uint8_t buttons;
    if (gt_mouse_local(w->id, &x, &y, &buttons)) {
        bool down = (buttons & 1) != 0;
        bool press = gt_widget_press(w->id, down, w->was_down);
        bool right_press = (buttons & 2) != 0 && !w->was_down && gt_mouse_over(w->id);
        w->was_down = down || (buttons & 2) != 0;
        gt_widget* focused = w->focused;
        if (focused != NULL && focused->kind == GT_W_CANVAS && focused->dragging) {
            if (!down) {
                focused->dragging = false;
            } else if ((x != focused->last_drag_x || y != focused->last_drag_y) && focused->on_drag != NULL) {
                focused->last_drag_x = x;
                focused->last_drag_y = y;
                focused->on_drag(focused, x - focused->r.x, y - focused->r.y, buttons, focused->ctx);
            }
        }
        if (press || right_press) {
            gt_widget* hit = gt_widget_at(w->root, x, y);
            if (hit != NULL && hit->kind == GT_W_CANVAS) {
                w->focused = hit;
                hit->dragging = press;
                hit->last_drag_x = x;
                hit->last_drag_y = y;
                if (hit->on_press != NULL) {
                    hit->on_press(hit, x - hit->r.x, y - hit->r.y, buttons, hit->ctx);
                }
            } else if (!press) {
                // a right press elsewhere: nothing to do
            } else if (hit != NULL && hit->kind == GT_W_BUTTON && hit->on_click != NULL) {
                hit->on_click(hit, hit->ctx);
            } else if (hit != NULL && hit->kind == GT_W_TEXTBOX && w->focused != hit) {
                gt_widget* old = w->focused;
                w->focused = hit;
                gt_batch_begin(w->id);
                if (old != NULL && old->kind == GT_W_TEXTBOX) {  // redraw both borders (focus shows as a blue border)
                    gt_app_copy(old->text, old->box.text, GT_APP_TEXT_MAX);
                    gt_widget_draw(old);
                }
                gt_app_copy(hit->text, hit->box.text, GT_APP_TEXT_MAX);
                gt_widget_draw(hit);
                gt_batch_end(w->id);
            }
        }
    }
    gt_input_event_t evt;
    while (gt_read_event(w->id, &evt)) {
        gt_widget* f = w->focused;
        if (f == NULL) {
            continue;
        }
        if (f->kind == GT_W_CANVAS) {
            if (f->on_event != NULL) {
                f->on_event(f, &evt, f->ctx);
            }
        } else if (f->kind == GT_W_TEXTBOX) {
            text_box_on_event(&f->box, &evt);
        }
    }
}

// Runs until gt_app_quit() or every window is closed. Then releases the
// app's windows and its "app.<name>" port.
static __attribute__((unused)) void gt_app_run(gt_app* app) {
    while (!app->quit) {
        int open = 0;
        int i = 0;
        while (i < GT_APP_MAX_WINDOWS) {
            if (app->windows[i].used) {
                gt_app_window_poll(&app->windows[i]);
                if (app->windows[i].used) {
                    open = open + 1;
                }
            }
            i = i + 1;
        }
        if (open == 0) {
            break;
        }
        if (app->port >= 0) {
            uint8_t msg[GT_APP_MSG_MAX];
            uint32_t call_id;
            int sender;
            int n = gt_port_receive_nb(app->port, msg, sizeof(msg), &call_id, &sender);
            if (n >= 0) {
                uint8_t reply[GT_APP_MSG_MAX];
                uint32_t reply_len = 0;
                if (app->on_message != NULL) {
                    reply_len = sizeof(reply);
                    app->on_message(app, msg, (uint32_t) n, sender, reply, &reply_len);
                }
                gt_port_reply(app->port, call_id, reply, reply_len);
            }
        }
        uint64_t now = gt_get_ticks();
        i = 0;
        while (i < GT_APP_MAX_TIMERS) {
            gt_app_timer* t = &app->timers[i];
            if (t->used && now >= t->next) {
                t->next = now + t->interval;
                t->fn(app, t->ctx);
            }
            i = i + 1;
        }
        gt_sleep_ticks(1);
    }
    int i = 0;
    while (i < GT_APP_MAX_WINDOWS) {
        if (app->windows[i].used) {
            gt_window_close(app->windows[i].id);
            app->windows[i].used = false;
        }
        i = i + 1;
    }
    if (app->port >= 0) {
        gt_syscall(13, (uint64_t) app->port, 0, 0);  // closing the receive handle destroys the port
        app->port = -1;
    }
}
