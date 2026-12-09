#include "../../gfx/ttf/ttf.h"
#include "../user_ptr.h"
#include "../../gfx/desktop_ipc/desktop_ipc.h"
#include "../../sched/task.h"
#include "window.h"
#include "../../gfx/window/window.h"
#include "../../drivers/mouse/mouse.h"
#include "../../drivers/vbe/vbe.h"
#include "../../gfx/icons/icons.h"
#include "../../../proc/process.h"
#include "../../isr/isr.h"
#include "../../../shell/editor/editor.h"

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

// Faza II point 27 - clipboard (137-139), drag & drop (140-141),
// notifications (142-143). Argument structs mirror
// proc/gui_toolkit/desktop.h.
typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t max;
    uint32_t type;   // out
    int32_t x;       // out (drag & drop only)
    int32_t y;       // out
} desktop_read_args;

typedef struct __attribute__((packed)) {
    uint32_t id;
    int32_t sender_process;
    char title[NOTIFY_TITLE_MAX];
    char body[NOTIFY_BODY_MAX];
} notification_out;

typedef struct __attribute__((packed)) {
    uint32_t id;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    const uint32_t* pixels;
} window_blit_args;

// window_list's per-window record (proc/gui_toolkit mirrors it).
#define WINDOW_INFO_FOCUSED 0x01
#define WINDOW_INFO_MINIMIZED 0x02
#define WINDOW_INFO_HAS_ICON 0x04
#define WINDOW_INFO_FULLSCREEN 0x08
typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t flags;
    int32_t owner_pid;  // -1 = a kernel-owned window
    char title[WINDOW_TITLE_MAX];
    uint32_t icon[WINDOW_ICON_SIZE * WINDOW_ICON_SIZE];
} window_info_out;

static bool caller_owns_window(int id) {
    return id >= 0 && id < WINDOW_SLOTS && g_windows[id].used
        && g_windows[id].owner_process == g_tasks[g_current_task].process_index;
}

static bool syscall_desktop_ipc(uint64_t num, uint64_t a1, uint64_t a2, uint64_t* result) {
    int caller = g_tasks[g_current_task].process_index;
    *result = (uint64_t) -1;
    if (num == 137) {  // clipboard_set(type, args{buf=data, max=length}) -> new sequence number
        desktop_read_args* args = user_ptr(a2) ? (desktop_read_args*) a2 : NULL;  // type/x/y go back here
        uint64_t dbuf = args != NULL ? args->buf : 0;  // read once: another thread can't swap it after its check
        uint32_t dmax = args != NULL ? args->max : 0;
        if (args != NULL && user_buf(dbuf, dmax) && clipboard_set((uint32_t) a1, (const uint8_t*) dbuf, dmax, caller)) {
            *result = clipboard_sequence();
        }
    } else if (num == 138) {  // clipboard_get(args) -> full length
        desktop_read_args* args = user_ptr(a1) ? (desktop_read_args*) a1 : NULL;  // type/x/y go back here
        uint64_t dbuf = args != NULL ? args->buf : 0;  // read once: another thread can't swap it after its check
        uint32_t dmax = args != NULL ? args->max : 0;
        if (args != NULL && user_buf(dbuf, dmax)) {
            uint32_t type = 0;
            int len = clipboard_get(&type, (uint8_t*) dbuf, dmax);
            if (len >= 0) {
                args->type = type;
                *result = (uint64_t) len;
            }
        }
    } else if (num == 139) {
        *result = clipboard_sequence();
    } else if (num == 140) {  // dnd_begin(window, args{buf=data, max=len, type})
        desktop_read_args* args = user_ptr(a2) ? (desktop_read_args*) a2 : NULL;  // type/x/y go back here
        uint64_t dbuf = args != NULL ? args->buf : 0;  // read once: another thread can't swap it after its check
        uint32_t dmax = args != NULL ? args->max : 0;
        if (args != NULL && user_buf(dbuf, dmax) && caller_owns_window((int) a1)
            && dnd_begin((int) a1, args->type, (const uint8_t*) dbuf, dmax)) {
            *result = 0;
        }
    } else if (num == 141) {  // dnd_take(window, args) -> length
        desktop_read_args* args = user_ptr(a2) ? (desktop_read_args*) a2 : NULL;  // type/x/y go back here
        uint64_t dbuf = args != NULL ? args->buf : 0;  // read once: another thread can't swap it after its check
        uint32_t dmax = args != NULL ? args->max : 0;
        if (args != NULL && user_buf(dbuf, dmax) && caller_owns_window((int) a1)) {
            uint32_t type = 0;
            int32_t x = 0;
            int32_t y = 0;
            int len = dnd_take((int) a1, &type, (uint8_t*) dbuf, dmax, &x, &y);
            if (len >= 0) {
                args->type = type;
                args->x = x;
                args->y = y;
                *result = (uint64_t) len;
            }
        }
    } else if (num == 142) {  // notify_post(title, body) -> id
        if (user_ptr(a1) && user_ptr(a2)) {
            *result = notify_post((const char*) a1, (const char*) a2, caller);
        }
    } else if (num == 143) {  // notify_next(after_id, out) -> 1 if one was copied
        notification n;
        notification_out* out = (notification_out*) a2;
        if (user_ptr(a2) && notify_next((uint32_t) a1, &n)) {
            out->id = n.id;
            out->sender_process = n.sender_process;
            int i = 0;
            while (i < NOTIFY_TITLE_MAX) {
                out->title[i] = n.title[i];
                i = i + 1;
            }
            i = 0;
            while (i < NOTIFY_BODY_MAX) {
                out->body[i] = n.body[i];
                i = i + 1;
            }
            *result = 1;
        } else {
            *result = 0;
        }
    }
    return true;
}

bool syscall_window(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 26) {
        if (!g_fb_enabled) {
            graphics_init(DEFAULT_SCREEN_WIDTH, DEFAULT_SCREEN_HEIGHT);
        }
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        window_create_args* args = (window_create_args*) a1;
        int id = window_create(args->x, args->y, args->width, args->height,
                                args->body_color, args->title_color);
        if (id < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        g_windows[id].owner_process = g_tasks[g_current_task].process_index;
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
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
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
    if (num == 151) {
        // window_blit(args) - ARGB image into the caller's own window.
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        window_blit_args args_copy = *(window_blit_args*) a1;
        window_blit_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->pixels) || !caller_owns_window((int) args->id)
            || !window_blit((int) args->id, args->x, args->y, args->width, args->height, args->pixels)) {
            *result = (uint64_t) -1;
            return true;
        }
        window_content_changed((int) args->id);
        *result = 0;
        return true;
    }
    if (num == 157) {
        // window_set_bounds(id, x | y << 32, width | height << 32) - moves
        // and resizes the caller's own window (the desktop shell keeping
        // its wallpaper and taskbar matched to the screen mode).
        int32_t x = (int32_t) (uint32_t) a2;
        int32_t y = (int32_t) (uint32_t) (a2 >> 32);
        uint32_t width = (uint32_t) a3;
        uint32_t height = (uint32_t) (a3 >> 32);
        if (!caller_owns_window((int) a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Move first when shrinking toward the origin is needed, resize
        // first otherwise - each step alone must still fit the screen.
        bool ok = window_move((int) a1, x, y) ? window_resize((int) a1, width, height)
                                               : window_resize((int) a1, width, height) && window_move((int) a1, x, y);
        compositor_redraw();
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 152) {
        // window_set_icon(id, pixels) - the caller's own window.
        if (!caller_owns_window((int) a1) || !user_ptr(a2) || !window_set_icon((int) a1, (const uint32_t*) a2)) {
            *result = (uint64_t) -1;
            return true;
        }
        compositor_redraw();
        *result = 0;
        return true;
    }
    if (num == 153) {
        // window_list(slot, out) -> 1 = a titled (bordered) window, out
        // filled; 0 = free or borderless slot; -1 = past the last slot.
        // The taskbar's window buttons.
        int id = (int) a1;
        if (id < 0 || id >= WINDOW_SLOTS) {
            *result = (uint64_t) -1;
            return true;
        }
        window* w = &g_windows[id];
        if (!w->used || w->borderless) {
            *result = 0;
            return true;
        }
        if (!user_ptr(a2)) {
            *result = (uint64_t) -1;
            return true;
        }
        window_info_out* out = (window_info_out*) a2;
        out->id = (uint32_t) id;
        out->flags = (id == g_focused_window_id ? WINDOW_INFO_FOCUSED : 0)
            | (w->minimized ? WINDOW_INFO_MINIMIZED : 0) | (w->has_icon ? WINDOW_INFO_HAS_ICON : 0)
            | (w->fullscreen ? WINDOW_INFO_FULLSCREEN : 0);
        out->owner_pid = w->owner_process >= 0 ? (int32_t) g_processes[w->owner_process].pid : -1;
        for (int i = 0; i < WINDOW_TITLE_MAX; i++) {
            out->title[i] = w->title[i];
        }
        for (int i = 0; i < WINDOW_ICON_SIZE * WINDOW_ICON_SIZE; i++) {
            out->icon[i] = w->has_icon ? w->icon[i] : 0;
        }
        *result = 1;
        return true;
    }
    if (num == 154) {
        // window_activate(id, activate) - the taskbar: 1 = restore, raise
        // and focus, 0 = minimize.
        *result = window_activate((int) a1, a2 != 0) ? 0 : (uint64_t) -1;
        if (*result == 0) {
            compositor_redraw();
        }
        return true;
    }
    if (num == 155) {
        // icon_get(id, size, out) - size x size ARGB pixels of system icon
        // `id` (kernel/gfx/icons/icons.h) into the caller's buffer.
        *result = user_ptr(a3) && icon_get((int) a1, (uint32_t) a2, (uint32_t*) a3) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 149) {
        // display_info(field): 0 = width, 1 = height, 2/3 = the adapter's
        // largest mode's width/height, 4 = its video memory in bytes (0 =
        // unknown) - a mode needs width * height * 4 of it. Starts graphics mode if it isn't on
        // yet, so the answer is the screen apps will actually get.
        if (!g_fb_enabled) {
            graphics_init(DEFAULT_SCREEN_WIDTH, DEFAULT_SCREEN_HEIGHT);
        }
        uint32_t max_w;
        uint32_t max_h;
        vbe_max_mode(&max_w, &max_h);
        if (a1 == 0) {
            *result = g_fb_width;
        } else if (a1 == 1) {
            *result = g_fb_height;
        } else if (a1 == 2) {
            *result = max_w;
        } else if (a1 == 3) {
            *result = max_h;
        } else if (a1 == 4) {
            *result = vbe_vram_bytes();
        } else {
            *result = (uint64_t) -1;
        }
        return true;
    }
    if (num == 150) {
        // display_set_mode(width, height) -> 0, or -1 (mode unchanged).
        if (!g_fb_enabled) {
            graphics_init(DEFAULT_SCREEN_WIDTH, DEFAULT_SCREEN_HEIGHT);
        }
        if (!vbe_set_mode((uint32_t) a1, (uint32_t) a2)) {
            *result = (uint64_t) -1;
            return true;
        }
        window_display_changed();
        *result = 0;
        return true;
    }
    if (num == 144) {
        // window_set_title(id, utf8) - Faza II point 28. Owner only.
        if (user_ptr(a2) && caller_owns_window((int) a1) && window_set_title((int) a1, (const char*) a2)) {
            compositor_redraw();
            *result = 0;
        } else {
            *result = (uint64_t) -1;
        }
        return true;
    }
    if (num >= 137 && num <= 143) {
        return syscall_desktop_ipc(num, a1, a2, result);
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
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        window_draw_text_ttf_args args_copy = *(window_draw_text_ttf_args*) a1;
        window_draw_text_ttf_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->text)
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
        if (!user_ptr(a2) || TTF_SIZE_PIXELS(a1) < 6 || TTF_SIZE_PIXELS(a1) > 200 || TTF_SIZE_FACE(a1) >= TTF_FACE_COUNT) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = ((uint64_t) ttf_line_height((uint32_t) a1) << 32) | ttf_text_width(text, (uint32_t) a1);
        return true;
    }
    if (num == 32) {
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        window_draw_text_args args_copy = *(window_draw_text_args*) a1;
        window_draw_text_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->text)) {
            *result = (uint64_t) -1;
            return true;
        }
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
        // Only the window's own creator gets an answer: an app polling a
        // window it no longer has (closed from its titlebar) must see
        // "gone" even after another app's new window reuses the slot.
        bool ok = caller_owns_window((int) a1)
            && window_query((int) a1, &body_x, &body_y, &body_width, &body_height);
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
            graphics_init(DEFAULT_SCREEN_WIDTH, DEFAULT_SCREEN_HEIGHT);
        }
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        window_create_borderless_args* args = (window_create_borderless_args*) a1;
        int id = window_create_borderless(args->x, args->y, args->width, args->height,
                                           args->body_color);
        if (id < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        g_windows[id].owner_process = g_tasks[g_current_task].process_index;
        compositor_redraw();
        *result = (uint64_t) id;
        return true;
    }
    if (num == 58) {
        // register_terminal_window (window id via a1): the console shell's
        // GUI. Keys typed while it is focused go to the console shell
        // (kernel/isr/isr.c), so only the window's own creator may do
        // this, and sandboxed programs can't at all.
        if (!caller_owns_window((int) a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        g_terminal_window_id = (int) a1;
        *result = 0;
        return true;
    }
    if (num == 161) {
        // mouse_speed(level): 1..5 sets it (0 = just read); returns the
        // current level, or -1 for a bad level. A system setting: the
        // sandbox denies it, like display_set_mode.
        if (a1 != 0 && !mouse_set_speed((uint32_t) a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = mouse_speed();
        return true;
    }
    if (num == 160) {
        // term_input(text, len) - types text into the console shell's
        // input line (the Terminal's paste). The shell runs as root, so
        // only the registered terminal window's own owner may type into
        // it (sandboxed programs can't at all). Printable characters
        // only: a line break becomes a space, so a paste never submits a
        // command by itself.
        if (g_terminal_window_id < 0 || !caller_owns_window(g_terminal_window_id) || g_editor_active
            || a1 == 0 || a2 > 4096) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!user_buf(a1, a2)) {
            *result = (uint64_t) -1;
            return true;
        }
        const char* text = (const char*) a1;
        uint64_t saved_flags;
        __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
        for (uint64_t i = 0; i < a2; i++) {
            char c = text[i];
            if (c == '\n' || c == '\r' || c == '\t') {
                c = ' ';
            }
            if ((uint8_t) c >= 32 && (uint8_t) c < 127) {
                console_type_char(c);
            }
        }
        if ((saved_flags & 0x200) != 0) {
            __asm__ volatile("sti" : : : "memory");
        }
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
        if (!user_ptr(a2)) {
            *result = 0;
            return true;
        }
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
