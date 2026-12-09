#pragma once
#include "core.h"

// Window/mouse/focus wrappers - syscalls 26-34, 31, 58, 69, 70. Split out
// of the former single gui_toolkit.h.

typedef struct __attribute__((packed)) {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t body_color;
    uint32_t title_color;
} gt_window_create_args;

typedef struct __attribute__((packed)) {
    int id;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t color;
} gt_window_fill_rect_args;

typedef struct __attribute__((packed)) {
    int id;
    uint32_t x;
    uint32_t y;
    uint32_t fg_color;
    uint32_t bg_color;
    char* text;
} gt_window_draw_text_args;

typedef struct __attribute__((packed)) {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t body_color;
} gt_window_create_borderless_args;

// Ordinary bordered window - same as ring3prog.c's own window_create()
// wrapper, duplicated here so this toolkit stays self-contained. Returns
// -1 on failure.
static __attribute__((unused)) int gt_window_create(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t body_color, uint32_t title_color) {
    gt_window_create_args args;
    args.x = x;
    args.y = y;
    args.width = width;
    args.height = height;
    args.body_color = body_color;
    args.title_color = title_color;
    uint64_t result = gt_syscall(26, (uint64_t) &args, 0, 0);
    if (result == (uint64_t) -1) {
        return -1;
    }
    return (int) result;
}

// Returns false if id is invalid. body_x/body_y/body_width/body_height are
// screen coordinates/dims of the window's body (past the titlebar) -
// matches window_fill_content_rect/window_draw_text's own coordinate
// origin, so callers here never need to know TITLEBAR_HEIGHT.
static __attribute__((unused)) bool gt_window_query(int id, int32_t* body_x, int32_t* body_y, uint32_t* body_width, uint32_t* body_height) {
    uint64_t packed = gt_syscall(33, (uint64_t) id, 0, 0);
    if (packed == (uint64_t) -1) {
        // Defined outputs even on failure: callers that ignore the result
        // (a window that just closed) must not compute with stack garbage.
        *body_x = 0;
        *body_y = 0;
        *body_width = 0;
        *body_height = 0;
        return false;
    }
    *body_x = (int32_t) (packed & 0xFFFF);
    *body_y = (int32_t) ((packed >> 16) & 0xFFFF);
    *body_width = (uint32_t) ((packed >> 32) & 0xFFFF);
    *body_height = (uint32_t) ((packed >> 48) & 0xFFFF);
    return true;
}

static __attribute__((unused)) void gt_mouse_query(int32_t* x, int32_t* y, uint8_t* buttons) {
    uint64_t packed = gt_syscall(31, 0, 0, 0);
    *x = (int32_t) (packed & 0xFFFF);
    *y = (int32_t) ((packed >> 16) & 0xFFFF);
    *buttons = (uint8_t) ((packed >> 32) & 0xFF);
}

// Same slot/z-order rules as window_create, minus a titlebar - see
// kernel/gfx/window.h's window_create_borderless(). Returns -1 on failure.
// For an app whose whole life is one window: ends the process once that
// window is gone (closed from its titlebar). The kernel closes any other
// windows it still had.
static __attribute__((unused)) void gt_exit_if_window_closed(int id) {
    int32_t x;
    int32_t y;
    uint32_t w;
    uint32_t h;
    if (!gt_window_query(id, &x, &y, &w, &h)) {
        gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    }
}

static __attribute__((unused)) int gt_window_create_borderless(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t body_color) {
    gt_window_create_borderless_args args;
    args.x = x;
    args.y = y;
    args.width = width;
    args.height = height;
    args.body_color = body_color;
    uint64_t result = gt_syscall(34, (uint64_t) &args, 0, 0);
    if (result == (uint64_t) -1) {
        return -1;
    }
    return (int) result;
}

static __attribute__((unused)) bool gt_window_close(int id) {
    return gt_syscall(29, (uint64_t) id, 0, 0) != 0;
}

// Tells the kernel "this window id is the terminal" so the console
// shell's `exit` command can close it later.
static __attribute__((unused)) void gt_register_terminal_window(int window_id) {
    gt_syscall(58, (uint64_t) window_id, 0, 0);
}

// Types text into the console shell's input line (syscall 160) - only for
// the owner of the registered terminal window. Line breaks become spaces.
static __attribute__((unused)) bool gt_term_input(const char* text, uint32_t len) {
    return gt_syscall(160, (uint64_t) text, len, 0) == 0;
}

// Real window focus (Faza II point 18) - wraps syscall 69. A window can
// request its own focus directly (a real "grab focus on open" pattern),
// not just receive it via a real mouse click.
static __attribute__((unused)) bool gt_focus_window(int window_id) {
    return gt_syscall(69, (uint64_t) window_id, 0, 0) != 0;
}

// Returns the next queued keystroke for window_id if it's the currently
// focused window, else -1 - wraps syscall 70. Real ASCII: printable
// chars via the same shift-aware scancode tables every console keystroke
// uses, '\n' for Enter, 0x08 for Backspace. Skips (drops) any real mouse
// event ahead of it in the shared queue - a caller that wants those too
// should use gt_read_event() below instead.
static __attribute__((unused)) int gt_read_key(int window_id) {
    return (int) gt_syscall(70, (uint64_t) window_id, 0, 0);
}

// Real input event queue (Faza II point 17) - mirrors kernel/gfx/window/
// window.h's own input_event_t field-for-field (packed on both sides, see
// that header's own comment on why). Carries real key-down (ascii+raw
// scancode+live modifiers), mouse button press/release edges, and mouse
// wheel notches through the one focused-window queue gt_read_key() above
// only sees the keystroke slice of.
typedef enum {
    GT_INPUT_EVENT_KEY_DOWN = 0,
    GT_INPUT_EVENT_MOUSE_BUTTON = 1,
    GT_INPUT_EVENT_MOUSE_WHEEL = 2,
    GT_INPUT_EVENT_DROP = 3  // a drag & drop landed on this window - gt_dnd_take() (desktop.h)
} gt_input_event_type;

#define GT_INPUT_MODIFIER_SHIFT 0x01
#define GT_INPUT_MODIFIER_CTRL 0x02
#define GT_INPUT_MODIFIER_ALT 0x04
// An 0xE0-prefixed key (ascii 0): scancode tells which.
#define GT_INPUT_MODIFIER_EXTENDED 0x08
#define GT_KEY_UP 0x48
#define GT_KEY_DOWN 0x50
#define GT_KEY_LEFT 0x4B
#define GT_KEY_RIGHT 0x4D
#define GT_KEY_HOME 0x47
#define GT_KEY_END 0x4F
#define GT_KEY_PAGE_UP 0x49
#define GT_KEY_PAGE_DOWN 0x51
#define GT_KEY_DELETE 0x53

typedef struct __attribute__((packed)) {
    uint8_t type;              // a gt_input_event_type value
    char ascii;
    uint8_t scancode;
    uint8_t modifiers;
    uint8_t button;
    bool pressed;
    int32_t wheel_delta;
} gt_input_event_t;

// Pops the next real input event for window_id into *out - wraps syscall
// 100. Returns false if window_id isn't currently focused or the queue is
// empty (matches gt_read_key()'s own focus-gating exactly).
static __attribute__((unused)) bool gt_read_event(int window_id, gt_input_event_t* out) {
    return gt_syscall(100, (uint64_t) window_id, (uint64_t) out, 0) != 0;
}

// Draws the real embedded default wallpaper image (kernel/gfx/wallpaper/)
// into window_id's content buffer - wraps syscall 94.
static __attribute__((unused)) bool gt_window_draw_wallpaper(int window_id) {
    return gt_syscall(94, (uint64_t) window_id, 0, 0) != 0;
}

// Anti-aliased TrueType text (Faza II point 20) - UTF-8, any size from 6
// to 200 pixels per em, blended over the window's existing content.
// (x, y) is the top-left of the first line's box; '\n' breaks lines.
typedef struct __attribute__((packed)) {
    int id;
    int32_t x;
    int32_t y;
    uint32_t pixel_size;
    uint32_t color;
    const char* text;
} gt_window_draw_text_ttf_args;

static __attribute__((unused)) bool gt_window_draw_text_ttf(int id, int32_t x, int32_t y, uint32_t pixel_size,
                                                            uint32_t color, const char* text) {
    gt_window_draw_text_ttf_args args;
    args.id = id;
    args.x = x;
    args.y = y;
    args.pixel_size = pixel_size;
    args.color = color;
    args.text = text;
    return gt_syscall(133, (uint64_t) &args, 0, 0) == 0;
}

// Width in pixels of `text` at pixel_size, and the font's line height.
// A pixel size for the monospace face (DejaVu Sans Mono) instead of the UI
// font - usable anywhere a TrueType pixel size is.
#define GT_FONT_MONO(pixels) ((1u << 16) | (uint32_t) (pixels))

static __attribute__((unused)) bool gt_text_measure(uint32_t pixel_size, const char* text, uint32_t* width_out,
                                                    uint32_t* line_height_out) {
    uint64_t r = gt_syscall(134, pixel_size, (uint64_t) text, 0);
    if (r == (uint64_t) -1) {
        *width_out = 0;
        *line_height_out = 0;
        return false;
    }
    *width_out = (uint32_t) r;
    *line_height_out = (uint32_t) (r >> 32);
    return true;
}

// Faza II point 28: the text in a window's titlebar (UTF-8, up to 47
// bytes). Only the window's creator may set it.
static __attribute__((unused)) bool gt_window_set_title(int id, const char* title) {
    return gt_syscall(144, (uint64_t) id, (uint64_t) title, 0) == 0;
}

// --- screen mode (syscalls 149/150) ---

static __attribute__((unused)) uint32_t gt_screen_width(void) {
    return (uint32_t) gt_syscall(149, 0, 0, 0);
}

static __attribute__((unused)) uint32_t gt_screen_height(void) {
    return (uint32_t) gt_syscall(149, 1, 0, 0);
}

// The display adapter's largest mode.
static __attribute__((unused)) void gt_screen_max(uint32_t* width_out, uint32_t* height_out) {
    *width_out = (uint32_t) gt_syscall(149, 2, 0, 0);
    *height_out = (uint32_t) gt_syscall(149, 3, 0, 0);
}

// The display adapter's video memory in bytes (0 = unknown); a mode
// needs width * height * 4 of it.
static __attribute__((unused)) uint32_t gt_screen_memory(void) {
    return (uint32_t) gt_syscall(149, 4, 0, 0);
}

// Switches the screen to width x height; false if the adapter can't (the
// mode stays as it was). Every window is pulled back on screen.
static __attribute__((unused)) bool gt_set_screen_mode(uint32_t width, uint32_t height) {
    return gt_syscall(150, width, height, 0) == 0;
}

// --- images, icons, the taskbar's window list (syscalls 151-154) ---

typedef struct __attribute__((packed)) {
    uint32_t id;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    const uint32_t* pixels;
} gt_window_blit_args;

// Alpha-blends a width x height ARGB image into the caller's own window.
static __attribute__((unused)) bool gt_window_blit(int id, int32_t x, int32_t y, uint32_t width, uint32_t height,
                                                   const uint32_t* pixels) {
    gt_window_blit_args args;
    args.id = (uint32_t) id;
    args.x = x;
    args.y = y;
    args.width = width;
    args.height = height;
    args.pixels = pixels;
    return gt_syscall(151, (uint64_t) &args, 0, 0) == 0;
}

#define GT_WINDOW_ICON_SIZE 16

// 16x16 ARGB titlebar icon for the caller's own window.
static __attribute__((unused)) bool gt_window_set_icon_pixels(int id, const uint32_t* pixels) {
    return gt_syscall(152, (uint64_t) id, (uint64_t) pixels, 0) == 0;
}

#define GT_WINDOW_INFO_FOCUSED 0x01
#define GT_WINDOW_INFO_MINIMIZED 0x02
#define GT_WINDOW_INFO_HAS_ICON 0x04
#define GT_WINDOW_INFO_FULLSCREEN 0x08
#define GT_WINDOW_TITLE_MAX 48

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t flags;  // GT_WINDOW_INFO_*
    int32_t owner_pid;  // -1 = a kernel-owned window
    char title[GT_WINDOW_TITLE_MAX];
    uint32_t icon[GT_WINDOW_ICON_SIZE * GT_WINDOW_ICON_SIZE];
} gt_window_info;

// Window slot `slot`: 1 = a titled window (out filled), 0 = free or
// borderless, -1 = past the last slot.
static __attribute__((unused)) int gt_window_list(int slot, gt_window_info* out) {
    return (int) (int64_t) gt_syscall(153, (uint64_t) slot, (uint64_t) out, 0);
}

// Moves and resizes the caller's own window in one step.
static __attribute__((unused)) bool gt_window_set_bounds(int id, int32_t x, int32_t y, uint32_t width,
                                                         uint32_t height) {
    uint64_t pos = (uint64_t) (uint32_t) x | ((uint64_t) (uint32_t) y << 32);
    uint64_t size = (uint64_t) width | ((uint64_t) height << 32);
    return gt_syscall(157, (uint64_t) id, pos, size) == 0;
}

// Brings window id to the top of the stack (no focus change).
static __attribute__((unused)) bool gt_window_raise(int id) {
    return gt_syscall(28, (uint64_t) id, 0, 0) == 0;
}

// The window a click at screen (x, y) would land on, or -1.
static __attribute__((unused)) int gt_window_at(int32_t x, int32_t y) {
    return (int) (int64_t) gt_syscall(136, (uint64_t) (int64_t) x, (uint64_t) (int64_t) y, 0);
}

// activate: restore, raise and focus; !activate: minimize.
static __attribute__((unused)) bool gt_window_activate(int id, bool activate) {
    return gt_syscall(154, (uint64_t) id, activate ? 1 : 0, 0) == 0;
}


