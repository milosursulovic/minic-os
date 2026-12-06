#include "../../gfx/ttf/ttf.h"
#include "window.h"
#include "../../gfx/window/window.h"
#include "../../drivers/mouse/mouse.h"
#include "../../drivers/vbe/vbe.h"

typedef struct __attribute__((packed)) {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t body_color;
    uint32_t title_color;
} window_create_args;

typedef struct __attribute__((packed)) {
    int id;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t color;
} window_fill_rect_args;

typedef struct __attribute__((packed)) {
    int id;
    uint32_t x;
    uint32_t y;
    uint32_t fg_color;
    uint32_t bg_color;
    char* text;
} window_draw_text_args;

typedef struct __attribute__((packed)) {
    int id;
    int32_t x;
    int32_t y;
    uint32_t pixel_size;
    uint32_t color;
    const char* text;
} window_draw_text_ttf_args;

typedef struct __attribute__((packed)) {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t body_color;
} window_create_borderless_args;

bool syscall_window(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 26) {
        if (!g_fb_enabled) {
            graphics_init(800, 600);
        }
        window_create_args* args = (window_create_args*) a1;
        int id = window_create(args->x, args->y, args->width, args->height,
                                args->body_color, args->title_color);
        if (id < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        compositor_redraw();
        *result = (uint64_t) id;
        return true;
    }
    if (num == 27) {
        bool ok = window_move((int) a1, (int32_t) a2, (int32_t) a3);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        compositor_redraw();
        *result = 0;
        return true;
    }
    if (num == 28) {
        bool ok = window_raise((int) a1);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        compositor_redraw();
        *result = 0;
        return true;
    }
    if (num == 29) {
        bool ok = window_close((int) a1);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        compositor_redraw();
        *result = 0;
        return true;
    }
    if (num == 30) {
        window_fill_rect_args* args = (window_fill_rect_args*) a1;
        bool ok = window_fill_content_rect(args->id, args->x, args->y, args->width,
                                            args->height, args->color);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        window_content_changed(args->id);
        *result = 0;
        return true;
    }
    if (num == 31) {
        mouse_init();  // idempotent - real init happens once, safe to call every time
        uint64_t packed = ((uint64_t) (uint32_t) g_mouse_x & 0xFFFF)
            | (((uint64_t) (uint32_t) g_mouse_y & 0xFFFF) << 16)
            | ((uint64_t) g_mouse_buttons << 32);
        *result = packed;
        return true;
    }
    if (num == 136) {
        // window_at(x, y) - which window a click there would land on.
        *result = (uint64_t) (int64_t) window_at((int32_t) a1, (int32_t) a2);
        return true;
    }
    if (num == 135) {
        // window_batch(id, begin) - Faza II point 21.
        *result = window_batch((int) a1, a2 != 0) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 133) {
        // window_draw_text_ttf(args) - Faza II point 20.
        window_draw_text_ttf_args* args = (window_draw_text_ttf_args*) a1;
        if (args == NULL || args->text == NULL
            || !window_draw_text_ttf(args->id, args->x, args->y, args->pixel_size, args->color, args->text)) {
            *result = (uint64_t) -1;
            return true;
        }
        window_content_changed(args->id);
        *result = 0;
        return true;
    }
    if (num == 134) {
        // text_measure(pixel_size, text) -> (line height << 32) | width.
        const char* text = (const char*) a2;
        if (text == NULL || a1 < 6 || a1 > 200) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = ((uint64_t) ttf_line_height((uint32_t) a1) << 32) | ttf_text_width(text, (uint32_t) a1);
        return true;
    }
    if (num == 32) {
        window_draw_text_args* args = (window_draw_text_args*) a1;
        bool ok = window_draw_text(args->id, args->x, args->y, args->text,
                                    args->fg_color, args->bg_color);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        window_content_changed(args->id);
        *result = 0;
        return true;
    }
    if (num == 33) {
        int32_t body_x, body_y;
        uint32_t body_width, body_height;
        bool ok = window_query((int) a1, &body_x, &body_y, &body_width, &body_height);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        uint64_t packed = ((uint64_t) (uint32_t) body_x & 0xFFFF)
            | (((uint64_t) (uint32_t) body_y & 0xFFFF) << 16)
            | ((uint64_t) body_width & 0xFFFF) << 32
            | (((uint64_t) body_height & 0xFFFF) << 48);
        *result = packed;
        return true;
    }
    if (num == 34) {
        if (!g_fb_enabled) {
            graphics_init(800, 600);
        }
        window_create_borderless_args* args = (window_create_borderless_args*) a1;
        int id = window_create_borderless(args->x, args->y, args->width, args->height,
                                           args->body_color);
        if (id < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        compositor_redraw();
        *result = (uint64_t) id;
        return true;
    }
    if (num == 58) {
        // register_terminal_window (window id via a1) - self-registration
        // convenience, same permissive tone as syscall 49's sys_setuid:
        // no check that the caller actually owns/created that window id.
        g_terminal_window_id = (int) a1;
        *result = 0;
        return true;
    }
    if (num == 69) {
        bool ok = window_focus((int) a1);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 70) {
        int key = window_pop_key((int) a1);
        *result = (uint64_t) key;
        return true;
    }
    if (num == 100) {
        // Real richer input event (Faza II point 17) - a2 points at the
        // caller's own input_event_t buffer; a1 is the window id, same
        // focus-gating window_pop_key() (syscall 70) already enforces.
        input_event_t* out = (input_event_t*) a2;
        bool ok = window_pop_event((int) a1, out);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 94) {
        bool ok = window_draw_wallpaper((int) a1);
        *result = (uint64_t) ok;
        return true;
    }
    return false;
}
