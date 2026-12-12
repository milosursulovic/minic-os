// A real window table + Z-order stack + compositor on top of drivers/vbe.c's
// framebuffer. A window's body is either a flat body_color placeholder or,
// once something draws into it, a real per-window pixel buffer an
// application controls.

#include "window.h"
#include "../../drivers/vbe/vbe.h"
#include "../../drivers/mouse/mouse.h"
#include "../font/font.h"
#include "../../lib/strings.h"
#include "../image/image.h"
#include "../cursor_image/cursor_image.h"
#include "../wallpaper/wallpaper.h"
#include "../ttf/ttf.h"
#include "../desktop_ipc/desktop_ipc.h"
#include "../../mm/frames/frames.h"

int g_terminal_window_id = -1;
int g_focused_window_id = -1;

window g_windows[WINDOW_SLOTS];
int g_window_zorder[WINDOW_SLOTS];
int g_window_zorder_count;

static input_event_t g_window_event_queue[WINDOW_KEY_QUEUE_SIZE];
static int g_window_key_head;
static int g_window_key_tail;

bool window_focus(int id) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    g_focused_window_id = id;
    return true;
}

// Real ring-buffer push, same shape as proc/apps/terminal/terminal.c's
// own g_term_scrollback convention - silently drops the oldest unread
// event on overflow (a real, honest choice for a 16-slot demo queue, not
// a full flow-controlled input pipe) rather than blocking an IRQ handler.
bool window_push_event(input_event_t evt) {
    int next_tail = (g_window_key_tail + 1) % WINDOW_KEY_QUEUE_SIZE;
    if (next_tail == g_window_key_head) {
        g_window_key_head = (g_window_key_head + 1) % WINDOW_KEY_QUEUE_SIZE;
    }
    g_window_event_queue[g_window_key_tail] = evt;
    g_window_key_tail = next_tail;
    return true;
}

bool window_pop_event(int window_id, input_event_t* out) {
    if (window_id != g_focused_window_id) {
        return false;
    }
    if (g_window_key_head == g_window_key_tail) {
        return false;
    }
    *out = g_window_event_queue[g_window_key_head];
    g_window_key_head = (g_window_key_head + 1) % WINDOW_KEY_QUEUE_SIZE;
    return true;
}

int window_pop_key(int window_id) {
    input_event_t evt;
    while (window_pop_event(window_id, &evt)) {
        // Character keys only: F-keys, Esc, arrows... (ascii 0) are for
        // the richer event readers (syscall 100).
        if (evt.type == INPUT_EVENT_KEY_DOWN && evt.ascii != 0) {
            return (int) evt.ascii;
        }
    }
    return -1;
}

// Off-screen composite buffer, sized to the current screen mode and
// reallocated when it changes (ensure_backbuffer). compositor_redraw() draws
// every window into this plain array first, then blits it to the real
// framebuffer in one tight pass at the end - drivers/vbe.c's fb_put_pixel
// touches live MMIO-backed video memory directly, so without a back
// buffer, a mid-redraw timer preemption (or, just as much, an external
// observer - a real display, or QEMU's own screendump - sampling
// asynchronously, which no amount of guest-side cli/sti can prevent)
// shows a torn frame: background color on rows the multi-stage,
// branchy draw hadn't reached yet, sitting above already-drawn ones.
// This is the "double buffering" piece of Faza II point 16 (Graphics
// subsystem, "kasnije") - pulled in now because without it, point 22's
// desktop shell doesn't render correctly on a live display, only when
// sampled between redraws by luck.
static uint32_t* g_backbuffer;
static uint32_t g_bb_width;
static uint32_t g_bb_height;
static uint32_t g_bb_pages;

static bool ensure_backbuffer(void) {
    if (g_backbuffer != NULL && g_bb_width == g_fb_width && g_bb_height == g_fb_height) {
        return true;
    }
    uint32_t pages = (g_fb_width * g_fb_height * 4 + 4095) / 4096;
    if (g_backbuffer != NULL && pages <= g_bb_pages) {
        g_bb_width = g_fb_width;
        g_bb_height = g_fb_height;
        return true;
    }
    uint32_t* buf = (uint32_t*) alloc_frames_contiguous(pages);
    if (buf == NULL) {
        return false;
    }
    if (g_backbuffer != NULL) {
        free_frames_contiguous(g_backbuffer, g_bb_pages);
    }
    g_backbuffer = buf;
    g_bb_pages = pages;
    g_bb_width = g_fb_width;
    g_bb_height = g_fb_height;
    return true;
}

void bb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (x >= g_bb_width || y >= g_bb_height) {
        return;
    }
    g_backbuffer[y * g_bb_width + x] = color;
}

// Row fills and copies with one string instruction each: the kernel builds
// at -O0, where a bb_put_pixel() call per pixel made a full redraw (several
// screen-sized passes) cost tens of milliseconds.
static void fill32(uint32_t* dst, uint32_t value, uint64_t n) {
    __asm__ volatile("rep stosl" : "+D"(dst), "+c"(n) : "a"(value) : "memory");
}

static void copy32(void* dst, const uint32_t* src, uint64_t n) {
    __asm__ volatile("rep movsl" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
}

// Clips [x, x + w) to [0, limit) - x is a signed screen coordinate passed
// as uint32_t (a window partly off the left edge). Returns the visible
// width; *skip is how many columns were cut off at the start.
static uint32_t clip_span(uint32_t x, uint32_t w, uint32_t limit, uint32_t* skip) {
    int64_t start = (int32_t) x;
    int64_t end = start + (int64_t) w;
    *skip = 0;
    if (start < 0) {
        *skip = (uint32_t) -start;
        start = 0;
    }
    if (end > (int64_t) limit) {
        end = limit;
    }
    return end > start ? (uint32_t) (end - start) : 0;
}

static void bb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    uint32_t skip_x, skip_y;
    uint32_t cols = clip_span(x, w, g_bb_width, &skip_x);
    uint32_t rows = clip_span(y, h, g_bb_height, &skip_y);
    uint32_t x0 = (uint32_t) ((int32_t) x + (int32_t) skip_x);
    uint32_t y0 = (uint32_t) ((int32_t) y + (int32_t) skip_y);
    for (uint32_t row = 0; row < rows && cols > 0; row++) {
        fill32(&g_backbuffer[(uint64_t) (y0 + row) * g_bb_width + x0], color, cols);
    }
}

// Save/restore IF (not a bare cli/sti pair, so this is correct regardless
// of whether interrupts were already off in the caller) - used to make a
// critical section atomic with respect to the timer ISR's preemption.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static bool fits_on_screen(int32_t x, int32_t y, uint32_t width, uint32_t height) {
    if (x < 0 || y < 0) {
        return false;
    }
    if ((uint32_t) x + width > g_fb_width || (uint32_t) y + height > g_fb_height) {
        return false;
    }
    return true;
}

// A borderless window has no titlebar drawn or reserved - the whole
// height is body, and its screen origin is its own (x,y) directly. A
// bordered window's body starts TITLEBAR_HEIGHT below (x,y). Every place
// that used to inline `height - TITLEBAR_HEIGHT` / `y + TITLEBAR_HEIGHT`
// goes through these two instead, so bordered-window behavior is
// unchanged and borderless windows fall out of the same code paths.
static uint32_t window_body_height(window* w) {
    return (w->borderless || w->fullscreen) ? w->height : w->height - TITLEBAR_HEIGHT;
}

static uint32_t window_body_screen_y(window* w) {
    return (w->borderless || w->fullscreen) ? (uint32_t) w->y : (uint32_t) w->y + TITLEBAR_HEIGHT;
}

// Makes w's content buffer at least need_w x need_h. A new buffer starts
// zeroed (a fresh window must never show stale pixels - a reused slot
// once showed the previous popup's button labels inside Terminal), and
// a grown one keeps the old pixels in its top-left. False if out of
// memory - the buffer is unchanged then.
static bool ensure_content(window* w, uint32_t need_w, uint32_t need_h) {
    if (need_w == 0) {
        need_w = 1;
    }
    if (need_h == 0) {
        need_h = 1;
    }
    if (w->content != NULL && w->content_w >= need_w && w->content_h >= need_h) {
        return true;
    }
    uint32_t new_w = w->content_w > need_w ? w->content_w : need_w;
    uint32_t new_h = w->content_h > need_h ? w->content_h : need_h;
    uint32_t pages = (new_w * new_h * 4 + 4095) / 4096;
    uint32_t* buf = (uint32_t*) alloc_frames_contiguous(pages);
    if (buf == NULL) {
        return false;
    }
    uint32_t i = 0;
    while (i < new_w * new_h) {
        buf[i] = 0;
        i = i + 1;
    }
    if (w->content != NULL) {
        uint32_t row = 0;
        while (row < w->content_h) {
            uint32_t col = 0;
            while (col < w->content_w) {
                buf[row * new_w + col] = w->content[row * w->content_w + col];
                col = col + 1;
            }
            row = row + 1;
        }
        free_frames_contiguous(w->content, w->content_pages);
    }
    w->content = buf;
    w->content_w = new_w;
    w->content_h = new_h;
    w->content_pages = pages;
    return true;
}

static void free_content(window* w) {
    if (w->content != NULL) {
        free_frames_contiguous(w->content, w->content_pages);
    }
    w->content = NULL;
    w->content_w = 0;
    w->content_h = 0;
    w->content_pages = 0;
}

// True if a shown titled window already has its corner at (x, y).
static bool corner_taken(int32_t x, int32_t y) {
    for (int id = 0; id < WINDOW_SLOTS; id++) {
        window* w = &g_windows[id];
        if (w->used && !w->borderless && !w->minimized && w->x == x && w->y == y) {
            return true;
        }
    }
    return false;
}

int window_create(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t body_color, uint32_t title_color) {
    if (height <= TITLEBAR_HEIGHT) {
        return -1;  // no room for a body at all
    }
    if (!fits_on_screen(x, y, width, height)) {
        return -1;
    }
    // Cascade: a window opened exactly over another one moves down-right
    // (while it still fits), so it never hides the one below completely.
    for (int step = 0; step < 10 && corner_taken(x, y) && fits_on_screen(x + 30, y + 30, width, height); step++) {
        x = x + 30;
        y = y + 30;
    }
    // Find-a-free-slot-then-mark-it-used is a real critical section: two
    // ring3 tasks can both call a window_create* syscall around the same
    // moment (e.g. at boot, desktop_shell.c and terminal.c both do) and
    // the timer ISR can preempt between the scan and the write below -
    // without this, both tasks can see the same slot as free and one's
    // window silently clobbers the other's (found via a real symptom: a
    // window that visually existed but never showed the content its own
    // owning task kept writing - a second task's window_create had
    // stomped the same slot after the fact).
    uint64_t saved_flags = disable_interrupts();
    int id = 0;
    while (id < WINDOW_SLOTS && g_windows[id].used) {
        id = id + 1;
    }
    if (id >= WINDOW_SLOTS) {
        restore_interrupts(saved_flags);
        return -1;
    }

    g_windows[id].used = true;
    g_windows[id].batch_depth = 0;
    g_windows[id].owner_process = -1;
    g_windows[id].title[0] = '\0';
    g_windows[id].redraw_pending = false;
    g_windows[id].x = x;
    g_windows[id].y = y;
    g_windows[id].width = width;
    g_windows[id].height = height;
    g_windows[id].body_color = body_color;
    g_windows[id].title_color = title_color;
    g_windows[id].has_content = false;
    g_windows[id].borderless = false;
    g_windows[id].minimized = false;
    g_windows[id].maximized = false;
    g_windows[id].fullscreen = false;
    g_windows[id].has_icon = false;
    if (!ensure_content(&g_windows[id], width, height - TITLEBAR_HEIGHT)) {
        g_windows[id].used = false;
        restore_interrupts(saved_flags);
        return -1;
    }

    g_window_zorder[g_window_zorder_count] = id;
    g_window_zorder_count = g_window_zorder_count + 1;
    restore_interrupts(saved_flags);
    return id;
}

int window_create_borderless(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t body_color) {
    if (!fits_on_screen(x, y, width, height)) {
        return -1;
    }
    // Same slot-allocation race as window_create() above - see its comment.
    uint64_t saved_flags = disable_interrupts();
    int id = 0;
    while (id < WINDOW_SLOTS && g_windows[id].used) {
        id = id + 1;
    }
    if (id >= WINDOW_SLOTS) {
        restore_interrupts(saved_flags);
        return -1;
    }

    g_windows[id].used = true;
    g_windows[id].batch_depth = 0;
    g_windows[id].owner_process = -1;
    g_windows[id].title[0] = '\0';
    g_windows[id].redraw_pending = false;
    g_windows[id].x = x;
    g_windows[id].y = y;
    g_windows[id].width = width;
    g_windows[id].height = height;
    g_windows[id].body_color = body_color;
    g_windows[id].title_color = 0;
    g_windows[id].has_content = false;
    g_windows[id].borderless = true;
    g_windows[id].minimized = false;
    g_windows[id].maximized = false;
    g_windows[id].fullscreen = false;
    g_windows[id].has_icon = false;
    if (!ensure_content(&g_windows[id], width, height)) {
        g_windows[id].used = false;
        restore_interrupts(saved_flags);
        return -1;
    }

    g_window_zorder[g_window_zorder_count] = id;
    g_window_zorder_count = g_window_zorder_count + 1;
    restore_interrupts(saved_flags);
    return id;
}

static int zorder_index_of(int id) {
    int i = 0;
    while (i < g_window_zorder_count) {
        if (g_window_zorder[i] == id) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

bool window_move(int id, int32_t x, int32_t y) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    if (!fits_on_screen(x, y, g_windows[id].width, g_windows[id].height)) {
        return false;
    }
    g_windows[id].x = x;
    g_windows[id].y = y;
    return true;
}

bool window_resize(int id, uint32_t width, uint32_t height) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    if (g_windows[id].maximized || g_windows[id].fullscreen) {
        return false;
    }
    if (!g_windows[id].borderless && height <= TITLEBAR_HEIGHT) {
        return false;
    }
    if (!fits_on_screen(g_windows[id].x, g_windows[id].y, width, height)) {
        return false;
    }
    if (!ensure_content(&g_windows[id], width, g_windows[id].borderless ? height : height - TITLEBAR_HEIGHT)) {
        return false;
    }
    g_windows[id].width = width;
    g_windows[id].height = height;
    return true;
}

// window_close()/window_raise() both mutate the shared g_window_zorder
// array (a shift-then-place, not a single atomic write) - same real
// hazard window_create()'s own comment already documents for slot
// allocation, just newly reachable here too: compositor_handle_mouse()
// (kernel/isr/isr.c's timer tick) now calls both of these directly from
// INTERRUPT context, so without disabling interrupts, a ring3 task's own
// window_close/window_raise syscall (kernel/syscall/syscall.c, runs with
// interrupts enabled, preemptible) could be caught mid-shift by the timer
// ISR, which would then mutate the same array out from under it. Neither
// function had this real caller before this session (window_raise's only
// prior caller was an old demo trigger, window_close's real UI trigger -
// a titlebar close icon - didn't exist at all), so the race was never
// actually exercised until now.
bool window_close(int id) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    if (g_terminal_window_id == id) {
        g_terminal_window_id = -1;  // the slot may be reused by anything
    }
    uint64_t saved_flags = disable_interrupts();
    int zi = zorder_index_of(id);
    if (zi < 0) {
        // Not actually in the z-order - g_windows[id].used said otherwise,
        // a real inconsistency, not something to paper over by guessing.
        restore_interrupts(saved_flags);
        return false;
    }
    while (zi < g_window_zorder_count - 1) {
        g_window_zorder[zi] = g_window_zorder[zi + 1];
        zi = zi + 1;
    }
    g_window_zorder_count = g_window_zorder_count - 1;
    g_windows[id].used = false;
    g_windows[id].has_content = false;
    free_content(&g_windows[id]);
    restore_interrupts(saved_flags);
    return true;
}

bool window_close_owned(int process_index) {
    bool any = false;
    int id = 0;
    while (id < WINDOW_SLOTS) {
        if (g_windows[id].used && g_windows[id].owner_process == process_index) {
            if (g_focused_window_id == id) {
                g_focused_window_id = -1;
            }
            window_close(id);
            any = true;
        }
        id = id + 1;
    }
    return any;
}

bool window_raise(int id) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    uint64_t saved_flags = disable_interrupts();
    int zi = zorder_index_of(id);
    if (zi < 0) {
        restore_interrupts(saved_flags);
        return false;
    }
    while (zi < g_window_zorder_count - 1) {
        g_window_zorder[zi] = g_window_zorder[zi + 1];
        zi = zi + 1;
    }
    g_window_zorder[g_window_zorder_count - 1] = id;
    restore_interrupts(saved_flags);
    return true;
}

bool window_fill_content_rect(int id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    uint32_t body_height = window_body_height(&g_windows[id]);
    uint32_t row = 0;
    while (row < h && y + row < body_height) {
        uint32_t col = 0;
        while (col < w && x + col < g_windows[id].width) {
            g_windows[id].content[(y + row) * g_windows[id].content_w + (x + col)] = color;
            col = col + 1;
        }
        row = row + 1;
    }
    g_windows[id].has_content = true;
    return true;
}

bool window_draw_wallpaper(int id) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    wallpaper_image_init();
    if (g_wallpaper_image.pixels == NULL) {
        return false;
    }
    // "Cover" scaling: the image fills the whole body at one scale factor
    // (the larger of the two axes' ratios), centered, the overflow on the
    // other axis cropped - no stretching whatever the screen's aspect
    // ratio. Bilinear sampling, 16.16 fixed point.
    window* w = &g_windows[id];
    uint32_t dst_w = w->width;
    uint32_t dst_h = window_body_height(w);
    uint32_t src_w = g_wallpaper_image.width;
    uint32_t src_h = g_wallpaper_image.height;
    uint64_t scale_x = ((uint64_t) dst_w << 16) / src_w;
    uint64_t scale_y = ((uint64_t) dst_h << 16) / src_h;
    uint64_t scale = scale_x > scale_y ? scale_x : scale_y;  // dst pixels per src pixel
    uint64_t scaled_w = ((uint64_t) src_w * scale) >> 16;
    uint64_t scaled_h = ((uint64_t) src_h * scale) >> 16;
    uint64_t off_x = scaled_w > dst_w ? (scaled_w - dst_w) / 2 : 0;
    uint64_t off_y = scaled_h > dst_h ? (scaled_h - dst_h) / 2 : 0;
    const uint32_t* src = g_wallpaper_image.pixels;
    uint32_t row = 0;
    while (row < dst_h) {
        // Source position of this pixel's center, minus half a source pixel.
        int64_t sy = (int64_t) (((((uint64_t) row + off_y) << 32) + ((uint64_t) 1 << 31)) / scale) - 32768;
        if (sy < 0) {
            sy = 0;
        }
        uint32_t y0 = (uint32_t) (sy >> 16);
        uint32_t fy = (uint32_t) (sy & 0xFFFF) >> 8;  // 0..255
        if (y0 >= src_h - 1) {
            y0 = src_h - 1;
            fy = 0;
        }
        uint32_t y1 = y0 + 1 < src_h ? y0 + 1 : y0;
        uint32_t col = 0;
        while (col < dst_w) {
            int64_t sx = (int64_t) (((((uint64_t) col + off_x) << 32) + ((uint64_t) 1 << 31)) / scale) - 32768;
            if (sx < 0) {
                sx = 0;
            }
            uint32_t x0 = (uint32_t) (sx >> 16);
            uint32_t fx = (uint32_t) (sx & 0xFFFF) >> 8;
            if (x0 >= src_w - 1) {
                x0 = src_w - 1;
                fx = 0;
            }
            uint32_t x1 = x0 + 1 < src_w ? x0 + 1 : x0;
            uint32_t p00 = src[y0 * src_w + x0];
            uint32_t p01 = src[y0 * src_w + x1];
            uint32_t p10 = src[y1 * src_w + x0];
            uint32_t p11 = src[y1 * src_w + x1];
            uint32_t out = 0;
            for (int shift = 0; shift <= 16; shift += 8) {
                uint32_t top = ((p00 >> shift) & 0xFF) * (256 - fx) + ((p01 >> shift) & 0xFF) * fx;
                uint32_t bottom = ((p10 >> shift) & 0xFF) * (256 - fx) + ((p11 >> shift) & 0xFF) * fx;
                uint32_t v = (top * (256 - fy) + bottom * fy) >> 16;
                out = out | ((v > 255 ? 255 : v) << shift);
            }
            w->content[row * w->content_w + col] = out;
            col = col + 1;
        }
        row = row + 1;
    }
    w->has_content = true;
    return true;
}

// Same clipping shape as window_fill_content_rect - body-local coordinates,
// clamped to the body size. Single line only, no wrapping (same limitation
// fb_draw_string has). Unsupported characters (see gfx/font.h) render blank.
bool window_draw_text(int id, uint32_t x, uint32_t y, const char* text, uint32_t fg, uint32_t bg) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    uint32_t body_height = window_body_height(&g_windows[id]);
    uint32_t cursor = x;
    int i = 0;
    int len = strlen_(text);
    while (i < len) {
        uint8_t rows[FONT_GLYPH_HEIGHT];
        // Unsupported characters (font_get_glyph returns false) leave the
        // content buffer untouched at this cell - same as fb_draw_char.
        if (font_get_glyph(text[i], rows)) {
            uint32_t row = 0;
            while (row < FONT_GLYPH_HEIGHT && y + row < body_height) {
                uint32_t col = 0;
                while (col < FONT_GLYPH_WIDTH && cursor + col < g_windows[id].width) {
                    bool on = (rows[row] >> (FONT_GLYPH_WIDTH - 1 - col)) & 1;
                    g_windows[id].content[(y + row) * g_windows[id].content_w + (cursor + col)] = on ? fg : bg;
                    col = col + 1;
                }
                row = row + 1;
            }
        }
        cursor = cursor + FONT_GLYPH_WIDTH + 1;
        i = i + 1;
    }
    g_windows[id].has_content = true;
    return true;
}

static uint32_t blend_channel(uint32_t fg, uint32_t bg, uint32_t alpha) {
    return (fg * alpha + bg * (255 - alpha) + 127) / 255;
}

// Anti-aliased TrueType text (Faza II point 20): each glyph's coverage
// is alpha-blended over whatever the content buffer already holds, so
// text sits cleanly on any background. (x, y) is the top-left of the
// first line box; '\n' starts a new line.
bool window_draw_text_ttf(int id, int32_t x, int32_t y, uint32_t size, uint32_t color, const char* text) {
    uint32_t pixel_size = TTF_SIZE_PIXELS(size);  // size may name a face too
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used || pixel_size < 6 || pixel_size > 200) {
        return false;
    }
    const ttf_font* font = ttf_face(TTF_SIZE_FACE(size));
    if (font == NULL) {
        return false;
    }
    int32_t body_height = (int32_t) window_body_height(&g_windows[id]);
    int32_t width = (int32_t) g_windows[id].width;
    int32_t ascent = (int32_t) (((int64_t) font->ascender * pixel_size + font->units_per_em - 1) / font->units_per_em);
    int32_t baseline = y + ascent;
    int64_t pen = (int64_t) x << 16;
    uint32_t fr = (color >> 16) & 0xFF;
    uint32_t fgc = (color >> 8) & 0xFF;
    uint32_t fb = color & 0xFF;
    while (*text != '\0') {
        uint32_t codepoint = utf8_next(&text);
        if (codepoint == '\n') {
            pen = (int64_t) x << 16;
            baseline = baseline + (int32_t) ttf_line_height(size);
            continue;
        }
        uint32_t glyph = ttf_glyph_index(font, codepoint);
        const ttf_bitmap* bm = ttf_cached_glyph(glyph, size);
        if (bm != NULL && bm->coverage != NULL) {
            int32_t gx = (int32_t) (pen >> 16) + bm->left;
            int32_t gy = baseline - bm->top;
            uint32_t row = 0;
            while (row < bm->height) {
                int32_t py = gy + (int32_t) row;
                uint32_t col = 0;
                while (col < bm->width && py >= 0 && py < body_height) {
                    int32_t px = gx + (int32_t) col;
                    uint32_t alpha = bm->coverage[row * bm->width + col];
                    if (alpha != 0 && px >= 0 && px < width) {
                        uint32_t* dst = &g_windows[id].content[py * g_windows[id].content_w + px];
                        uint32_t bg = *dst;
                        *dst = (blend_channel(fr, (bg >> 16) & 0xFF, alpha) << 16)
                            | (blend_channel(fgc, (bg >> 8) & 0xFF, alpha) << 8)
                            | blend_channel(fb, bg & 0xFF, alpha);
                    }
                    col = col + 1;
                }
                row = row + 1;
            }
        }
        pen = pen + (((int64_t) ttf_advance_width(font, glyph) * pixel_size) << 16) / font->units_per_em;
    }
    g_windows[id].has_content = true;
    return true;
}

bool window_query(int id, int32_t* body_x, int32_t* body_y, uint32_t* body_width, uint32_t* body_height) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    *body_x = g_windows[id].x;
    *body_y = (int32_t) window_body_screen_y(&g_windows[id]);
    *body_width = g_windows[id].width;
    *body_height = window_body_height(&g_windows[id]);
    return true;
}

static void draw_window_content(window* w) {
    uint32_t skip_x, skip_y;
    uint32_t cols = clip_span((uint32_t) w->x, w->width, g_bb_width, &skip_x);
    uint32_t rows = clip_span(window_body_screen_y(w), window_body_height(w), g_bb_height, &skip_y);
    uint32_t x0 = (uint32_t) (w->x + (int32_t) skip_x);
    uint32_t y0 = (uint32_t) ((int32_t) window_body_screen_y(w) + (int32_t) skip_y);
    for (uint32_t row = 0; row < rows && cols > 0; row++) {
        copy32(&g_backbuffer[(uint64_t) (y0 + row) * g_bb_width + x0],
               &w->content[(uint64_t) (skip_y + row) * w->content_w + skip_x], cols);
    }
}

// The cursor is a real image asset now (gfx/cursor_image.c), drawn by the
// generic gfx/image.c renderer - the compositor itself no longer knows
// anything about the cursor's shape, only that it draws "an image" at the
// live mouse position.
static void draw_cursor(void) {
    cursor_image_init();
    draw_image((uint32_t) g_mouse_x, (uint32_t) g_mouse_y, &g_cursor_image);
}

// Titlebar chrome: three buttons at the titlebar's right end, each the
// titlebar's full height and TITLEBAR_BUTTON_WIDTH wide, with a small
// hand-drawn glyph centered in it. index_from_right: 0=close (rightmost),
// 1=maximize, 2=minimize. Shared by drawing and hit-testing
// (compositor_handle_mouse() below) so they can never drift apart. The
// button under the mouse is highlighted - red for close.
#define TITLEBAR_BUTTON_WIDTH 34
#define TITLEBAR_GLYPH_SIZE 10
#define TITLEBAR_GLYPH_COLOR 0x00F0F3F8u
#define TITLEBAR_CLOSE_HOVER_COLOR 0x00D93A3Au
// The focused window's titlebar keeps its own title_color; every other
// window's is this muted slate, so focus is obvious at a glance.
#define UNFOCUSED_TITLEBAR_COLOR 0x00687486u
#define RESIZE_HANDLE_SIZE 10

static void button_rect(window* w, int index_from_right, int32_t* out_x, int32_t* out_y) {
    *out_x = w->x + (int32_t) w->width - (index_from_right + 1) * TITLEBAR_BUTTON_WIDTH;
    *out_y = w->y;
}

static bool point_in_box(int32_t px, int32_t py, int32_t bx, int32_t by, uint32_t bw, uint32_t bh) {
    return px >= bx && px < bx + (int32_t) bw && py >= by && py < by + (int32_t) bh;
}

static uint32_t lighten(uint32_t color, uint32_t amount) {
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t v = ((color >> shift) & 0xFF) + amount;
        out = out | ((v > 255 ? 255 : v) << shift);
    }
    return out;
}

static void draw_close_glyph(int32_t x, int32_t y) {
    int i = 0;
    while (i < TITLEBAR_GLYPH_SIZE) {
        bb_put_pixel((uint32_t) (x + i), (uint32_t) (y + i), TITLEBAR_GLYPH_COLOR);
        bb_put_pixel((uint32_t) (x + i + 1), (uint32_t) (y + i), TITLEBAR_GLYPH_COLOR);
        bb_put_pixel((uint32_t) (x + i), (uint32_t) (y + TITLEBAR_GLYPH_SIZE - 1 - i), TITLEBAR_GLYPH_COLOR);
        bb_put_pixel((uint32_t) (x + i + 1), (uint32_t) (y + TITLEBAR_GLYPH_SIZE - 1 - i), TITLEBAR_GLYPH_COLOR);
        i = i + 1;
    }
}

static void draw_maximize_glyph(int32_t x, int32_t y, bool maximized) {
    uint32_t s = TITLEBAR_GLYPH_SIZE;
    if (maximized) {
        // Two overlapping squares: "restore".
        bb_fill_rect((uint32_t) x + 2, (uint32_t) y, s - 2, 1, TITLEBAR_GLYPH_COLOR);
        bb_fill_rect((uint32_t) x + s - 1, (uint32_t) y, 1, s - 2, TITLEBAR_GLYPH_COLOR);
        y = y + 2;
        s = s - 2;
    }
    bb_fill_rect((uint32_t) x, (uint32_t) y, s, 2, TITLEBAR_GLYPH_COLOR);
    bb_fill_rect((uint32_t) x, (uint32_t) y + s - 1, s, 1, TITLEBAR_GLYPH_COLOR);
    bb_fill_rect((uint32_t) x, (uint32_t) y, 1, s, TITLEBAR_GLYPH_COLOR);
    bb_fill_rect((uint32_t) x + s - 1, (uint32_t) y, 1, s, TITLEBAR_GLYPH_COLOR);
}

static void draw_minimize_glyph(int32_t x, int32_t y) {
    bb_fill_rect((uint32_t) x, (uint32_t) (y + TITLEBAR_GLYPH_SIZE / 2), TITLEBAR_GLYPH_SIZE, 2, TITLEBAR_GLYPH_COLOR);
}

static void draw_titlebar_buttons(window* w, uint32_t bar_color) {
    for (int i = 0; i < 3; i++) {
        int32_t bx, by;
        button_rect(w, i, &bx, &by);
        if (point_in_box(g_mouse_x, g_mouse_y, bx, by, TITLEBAR_BUTTON_WIDTH, TITLEBAR_HEIGHT)) {
            bb_fill_rect((uint32_t) bx, (uint32_t) by, TITLEBAR_BUTTON_WIDTH, TITLEBAR_HEIGHT,
                         i == 0 ? TITLEBAR_CLOSE_HOVER_COLOR : lighten(bar_color, 0x26));
        }
        int32_t gx = bx + (TITLEBAR_BUTTON_WIDTH - TITLEBAR_GLYPH_SIZE) / 2;
        int32_t gy = by + (TITLEBAR_HEIGHT - TITLEBAR_GLYPH_SIZE) / 2;
        if (i == 0) {
            draw_close_glyph(gx, gy);
        } else if (i == 1) {
            draw_maximize_glyph(gx, gy, w->maximized);
        } else {
            draw_minimize_glyph(gx, gy);
        }
    }
}

static void draw_titlebar_icon(window* w) {
    if (!w->has_icon) {
        return;
    }
    int32_t ox = w->x + 8;
    int32_t oy = w->y + (TITLEBAR_HEIGHT - WINDOW_ICON_SIZE) / 2;
    for (uint32_t row = 0; row < WINDOW_ICON_SIZE; row++) {
        for (uint32_t col = 0; col < WINDOW_ICON_SIZE; col++) {
            uint32_t p = w->icon[row * WINDOW_ICON_SIZE + col];
            uint32_t a = p >> 24;
            uint32_t px = (uint32_t) ox + col;
            uint32_t py = (uint32_t) oy + row;
            if (a == 0 || px >= g_bb_width || py >= g_bb_height) {
                continue;
            }
            uint32_t bg = g_backbuffer[py * g_bb_width + px];
            uint32_t out = 0;
            for (int shift = 0; shift <= 16; shift += 8) {
                uint32_t v = (((p >> shift) & 0xFF) * a + ((bg >> shift) & 0xFF) * (255 - a) + 127) / 255;
                out = out | (v << shift);
            }
            g_backbuffer[py * g_bb_width + px] = out;
        }
    }
}

// The window's title in the system TrueType font, white over the
// titlebar, clipped so it never runs under the titlebar icons.
static void draw_title_text(window* w) {
    if (w->title[0] == '\0') {
        return;
    }
    const ttf_font* font = ttf_system_font();
    if (font == NULL) {
        return;
    }
    const uint32_t size = 14;
    int32_t ascent = (int32_t) (((int64_t) font->ascender * size + font->units_per_em - 1) / font->units_per_em);
    int32_t baseline = w->y + ((int32_t) TITLEBAR_HEIGHT - (int32_t) ttf_line_height(size)) / 2 + ascent;
    int32_t limit = w->x + (int32_t) w->width - 3 * TITLEBAR_BUTTON_WIDTH - 8;
    int64_t pen = (int64_t) (w->x + (w->has_icon ? 8 + WINDOW_ICON_SIZE + 8 : 10)) << 16;
    const char* text = w->title;
    while (*text != '\0') {
        uint32_t glyph = ttf_glyph_index(font, utf8_next(&text));
        const ttf_bitmap* bm = ttf_cached_glyph(glyph, size);
        if (bm != NULL && bm->coverage != NULL) {
            int32_t gx = (int32_t) (pen >> 16) + bm->left;
            int32_t gy = baseline - bm->top;
            uint32_t row = 0;
            while (row < bm->height) {
                uint32_t col = 0;
                while (col < bm->width) {
                    int32_t px = gx + (int32_t) col;
                    int32_t py = gy + (int32_t) row;
                    uint32_t a = bm->coverage[row * bm->width + col];
                    if (a != 0 && px >= 0 && px < limit && py >= w->y && py < w->y + (int32_t) TITLEBAR_HEIGHT
                        && px < (int32_t) g_bb_width && py < (int32_t) g_bb_height) {
                        uint32_t bg = g_backbuffer[py * g_bb_width + px];
                        g_backbuffer[py * g_bb_width + px] =
                            (blend_channel(0xFF, (bg >> 16) & 0xFF, a) << 16)
                            | (blend_channel(0xFF, (bg >> 8) & 0xFF, a) << 8) | blend_channel(0xFF, bg & 0xFF, a);
                    }
                    col = col + 1;
                }
                row = row + 1;
            }
        }
        pen = pen + (((int64_t) ttf_advance_width(font, glyph) * size) << 16) / font->units_per_em;
    }
}

// Redraw timing for `syslat`: a redraw often runs from the timer ISR, so
// its time lands on whatever syscall that interrupted.
static uint64_t g_redraw_count;
static uint64_t g_redraw_cycles;
static uint64_t g_redraw_max_cycles;

static uint64_t redraw_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t) hi << 32) | lo;
}

static void compositor_redraw_frame(void);

void compositor_redraw(void) {
    if (!g_fb_enabled || !ensure_backbuffer()) {
        return;
    }
    uint64_t start = redraw_rdtsc();
    compositor_redraw_frame();
    uint64_t cycles = redraw_rdtsc() - start;
    g_redraw_count++;
    g_redraw_cycles += cycles;
    if (cycles > g_redraw_max_cycles) {
        g_redraw_max_cycles = cycles;
    }
}

void compositor_stats(uint64_t* count, uint64_t* total_cycles, uint64_t* max_cycles, bool reset) {
    *count = g_redraw_count;
    *total_cycles = g_redraw_cycles;
    *max_cycles = g_redraw_max_cycles;
    if (reset) {
        g_redraw_count = 0;
        g_redraw_cycles = 0;
        g_redraw_max_cycles = 0;
    }
}

static void compositor_redraw_frame(void) {
    bb_fill_rect(0, 0, g_fb_width, g_fb_height, WINDOW_BACKGROUND_COLOR);
    int i = 0;
    while (i < g_window_zorder_count) {
        int id = g_window_zorder[i];
        window* w = &g_windows[id];
        if (w->minimized) {
            // Hidden - only its taskbar button shows.
            i = i + 1;
            continue;
        }
        if (!w->borderless && !w->fullscreen) {
            uint32_t titlebar_color = (id == g_focused_window_id) ? w->title_color : UNFOCUSED_TITLEBAR_COLOR;
            bb_fill_rect((uint32_t) w->x, (uint32_t) w->y, w->width, TITLEBAR_HEIGHT, titlebar_color);
            draw_titlebar_icon(w);
            draw_title_text(w);
            draw_titlebar_buttons(w, titlebar_color);
        }
        if (w->has_content) {
            draw_window_content(w);
        } else {
            bb_fill_rect((uint32_t) w->x, window_body_screen_y(w), w->width, window_body_height(w),
                         w->body_color);
        }
        i = i + 1;
    }
    draw_cursor();

    // Publish: one tight, branch-light pass from the back buffer to the
    // real MMIO framebuffer - the only part of a redraw an external
    // observer can actually catch mid-flight, and now the smallest
    // possible window for that. Disabling interrupts additionally blocks
    // a guest-side timer preemption from landing here too - belt and
    // suspenders, not a substitute for the back buffer itself.
    uint64_t saved_flags = disable_interrupts();
    for (uint32_t y = 0; y < g_fb_height; y++) {
        copy32((void*) (g_fb_vaddr + (uint64_t) y * g_fb_pitch), &g_backbuffer[(uint64_t) y * g_bb_width], g_fb_width);
    }
    restore_interrupts(saved_flags);
}

// Real mouse-driven window interaction - entirely kernel-side, no ring3
// syscall involved (window x/y/width/height and the titlebar's own
// drawing already live here; the mouse's live position/buttons are
// kernel globals too - see kernel/gfx/window/window.h's
// compositor_handle_mouse() doc comment for why this needs no app-side
// changes at all). One global interaction state, not per-window - a
// single mouse can only manipulate one window at a time.
typedef enum { WM_IDLE, WM_DRAGGING, WM_RESIZING } wm_mode;

static wm_mode g_wm_mode = WM_IDLE;
static int g_wm_target = -1;
static int32_t g_wm_offset_x;
static int32_t g_wm_offset_y;
static int32_t g_wm_resize_start_mouse_x;
static int32_t g_wm_resize_start_mouse_y;
static uint32_t g_wm_resize_start_width;
static uint32_t g_wm_resize_start_height;
static uint8_t g_wm_prev_buttons;

#define WM_MIN_WIDTH 100
#define WM_MIN_HEIGHT (TITLEBAR_HEIGHT + 40)

// Real desktop fullscreen (Faza II point 18) - same shape as
// maximize_toggle() below, sharing its restore_x/y/width/height fields
// (never both states at once). If entering fullscreen while already
// maximized, restore_* already holds the real pre-maximize bounds from
// whenever maximize was first toggled - reused as-is rather than
// captured again, so `maximized` just clears; a real, stated
// simplification: exiting fullscreen afterward returns to the normal
// windowed size, not back to maximized.
bool window_fullscreen_toggle(int id) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    window* w = &g_windows[id];
    if (!w->fullscreen) {
        if (!ensure_content(w, g_fb_width, g_fb_height)) {
            return false;
        }
        if (w->maximized) {
            w->maximized = false;
        } else {
            w->restore_x = w->x;
            w->restore_y = w->y;
            w->restore_width = w->width;
            w->restore_height = w->height;
        }
        w->x = 0;
        w->y = 0;
        w->width = g_fb_width;
        w->height = g_fb_height;
        w->fullscreen = true;
    } else {
        w->x = w->restore_x;
        w->y = w->restore_y;
        w->width = w->restore_width;
        w->height = w->restore_height;
        w->fullscreen = false;
    }
    return true;
}

static void maximize_toggle(window* w) {
    if (!w->maximized) {
        uint32_t body = g_fb_height - MAXIMIZE_TASKBAR_RESERVE - (w->borderless ? 0 : TITLEBAR_HEIGHT);
        if (!ensure_content(w, g_fb_width, body)) {
            return;
        }
        w->restore_x = w->x;
        w->restore_y = w->y;
        w->restore_width = w->width;
        w->restore_height = w->height;
        w->x = 0;
        w->y = 0;
        w->width = g_fb_width;
        w->height = g_fb_height - MAXIMIZE_TASKBAR_RESERVE;
        w->maximized = true;
    } else {
        w->x = w->restore_x;
        w->y = w->restore_y;
        w->width = w->restore_width;
        w->height = w->restore_height;
        w->maximized = false;
    }
}

bool compositor_handle_mouse(void) {
    bool changed = false;
    uint8_t buttons = g_mouse_buttons;
    bool left_down_now = (buttons & 1) != 0;
    bool left_down_before = (g_wm_prev_buttons & 1) != 0;

    if (left_down_now && !left_down_before) {
        // A fresh left-button press - hit-test topmost window first (the
        // z-order array's last entry draws last, i.e. on top).
        int zi = g_window_zorder_count - 1;
        while (zi >= 0) {
            int id = g_window_zorder[zi];
            window* w = &g_windows[id];
            if (w->minimized) {
                zi = zi - 1;
                continue;
            }
            if (!w->borderless && !w->fullscreen) {
                int32_t icon_x, icon_y;
                button_rect(w, 0, &icon_x, &icon_y);
                if (point_in_box(g_mouse_x, g_mouse_y, icon_x, icon_y, TITLEBAR_BUTTON_WIDTH, TITLEBAR_HEIGHT)) {
                    window_close(id);
                    changed = true;
                    break;
                }
                button_rect(w, 1, &icon_x, &icon_y);
                if (point_in_box(g_mouse_x, g_mouse_y, icon_x, icon_y, TITLEBAR_BUTTON_WIDTH, TITLEBAR_HEIGHT)) {
                    maximize_toggle(w);
                    window_raise(id);
                    window_focus(id);
                    changed = true;
                    break;
                }
                button_rect(w, 2, &icon_x, &icon_y);
                if (point_in_box(g_mouse_x, g_mouse_y, icon_x, icon_y, TITLEBAR_BUTTON_WIDTH, TITLEBAR_HEIGHT)) {
                    window_activate(id, false);
                    changed = true;
                    break;
                }
                if (!w->maximized && !w->minimized) {
                    int32_t handle_x = w->x + (int32_t) w->width - RESIZE_HANDLE_SIZE;
                    int32_t handle_y = w->y + (int32_t) w->height - RESIZE_HANDLE_SIZE;
                    if (point_in_box(g_mouse_x, g_mouse_y, handle_x, handle_y,
                                      RESIZE_HANDLE_SIZE, RESIZE_HANDLE_SIZE)) {
                        g_wm_mode = WM_RESIZING;
                        g_wm_target = id;
                        g_wm_resize_start_mouse_x = g_mouse_x;
                        g_wm_resize_start_mouse_y = g_mouse_y;
                        g_wm_resize_start_width = w->width;
                        g_wm_resize_start_height = w->height;
                        window_raise(id);
                        window_focus(id);
                        changed = true;
                        break;
                    }
                }
                if (point_in_box(g_mouse_x, g_mouse_y, w->x, w->y, w->width, TITLEBAR_HEIGHT)) {
                    g_wm_mode = WM_DRAGGING;
                    g_wm_target = id;
                    g_wm_offset_x = g_mouse_x - w->x;
                    g_wm_offset_y = g_mouse_y - w->y;
                    window_raise(id);
                    window_focus(id);
                    changed = true;
                    break;
                }
                // Real window focus (Faza II point 18): a click anywhere
                // else within this window's own bounds (its body, since
                // every check above already handled the titlebar itself)
                // now claims the click for focus purposes - deliberately
                // does NOT raise (a plain body click still doesn't bring
                // a window to front, same stated scope the window-chrome
                // milestone already established; only titlebar/icon
                // clicks raise). Stops the scan either way so a window
                // fully occludes whatever real interaction area might
                // otherwise sit visually behind it.
                if (point_in_box(g_mouse_x, g_mouse_y, w->x, w->y, w->width, w->height)) {
                    window_focus(id);
                    changed = true;
                    break;
                }
            } else if (point_in_box(g_mouse_x, g_mouse_y, w->x, w->y, w->width, w->height)) {
                // A borderless window (the wallpaper or the taskbar - the
                // only two that exist) claims the click by returning
                // keyboard focus to the console/editor - clicking the
                // desktop background is a real, conventional way to
                // defocus whatever app currently has it.
                g_focused_window_id = -1;
                changed = true;
                break;
            }
            zi = zi - 1;
        }
    } else if (left_down_now && left_down_before) {
        if (g_wm_mode == WM_DRAGGING && g_wm_target >= 0 && g_windows[g_wm_target].used) {
            int32_t new_x = g_mouse_x - g_wm_offset_x;
            int32_t new_y = g_mouse_y - g_wm_offset_y;
            if (window_move(g_wm_target, new_x, new_y)) {
                changed = true;
            }
        } else if (g_wm_mode == WM_RESIZING && g_wm_target >= 0 && g_windows[g_wm_target].used) {
            int32_t dx = g_mouse_x - g_wm_resize_start_mouse_x;
            int32_t dy = g_mouse_y - g_wm_resize_start_mouse_y;
            int32_t new_w = (int32_t) g_wm_resize_start_width + dx;
            int32_t new_h = (int32_t) g_wm_resize_start_height + dy;
            if (new_w < WM_MIN_WIDTH) {
                new_w = WM_MIN_WIDTH;
            }
            if (new_h < WM_MIN_HEIGHT) {
                new_h = WM_MIN_HEIGHT;
            }
            if (window_resize(g_wm_target, (uint32_t) new_w, (uint32_t) new_h)) {
                changed = true;
            }
        }
    } else if (!left_down_now && left_down_before) {
        g_wm_mode = WM_IDLE;
        g_wm_target = -1;
        if (dnd_active()) {
            dnd_release(g_mouse_x, g_mouse_y);  // a drag & drop ends where the button comes up
            changed = true;
        }
    }

    g_wm_prev_buttons = buttons;
    return changed;
}

void window_content_changed(int id) {
    if (id >= 0 && id < WINDOW_SLOTS && g_windows[id].used && g_windows[id].batch_depth > 0) {
        g_windows[id].redraw_pending = true;
        return;
    }
    compositor_redraw();
}

bool window_batch(int id, bool begin) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    if (begin) {
        g_windows[id].batch_depth = g_windows[id].batch_depth + 1;
        return true;
    }
    if (g_windows[id].batch_depth == 0) {
        return false;
    }
    g_windows[id].batch_depth = g_windows[id].batch_depth - 1;
    if (g_windows[id].batch_depth == 0 && g_windows[id].redraw_pending) {
        g_windows[id].redraw_pending = false;
        compositor_redraw();
    }
    return true;
}

int window_at(int32_t x, int32_t y) {
    int zi = g_window_zorder_count - 1;
    while (zi >= 0) {  // last in the z-order draws last: on top
        int id = g_window_zorder[zi];
        window* w = &g_windows[id];
        if (w->used && !w->minimized && x >= w->x && x < w->x + (int32_t) w->width && y >= w->y
            && y < w->y + (int32_t) w->height) {
            return id;
        }
        zi = zi - 1;
    }
    return -1;
}

bool window_blit(int id, int32_t x, int32_t y, uint32_t w, uint32_t h, const uint32_t* pixels) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used || pixels == NULL || w > 4096 || h > 4096) {
        return false;
    }
    window* win = &g_windows[id];
    int32_t body_w = (int32_t) win->width;
    int32_t body_h = (int32_t) window_body_height(win);
    for (uint32_t row = 0; row < h; row++) {
        int32_t py = y + (int32_t) row;
        if (py < 0 || py >= body_h) {
            continue;
        }
        for (uint32_t col = 0; col < w; col++) {
            int32_t px = x + (int32_t) col;
            uint32_t p = pixels[row * w + col];
            uint32_t a = p >> 24;
            if (px < 0 || px >= body_w || a == 0) {
                continue;
            }
            uint32_t* dst = &win->content[py * win->content_w + px];
            if (a == 255) {
                *dst = p & 0x00FFFFFF;
                continue;
            }
            uint32_t bg = *dst;
            *dst = (blend_channel((p >> 16) & 0xFF, (bg >> 16) & 0xFF, a) << 16)
                | (blend_channel((p >> 8) & 0xFF, (bg >> 8) & 0xFF, a) << 8) | blend_channel(p & 0xFF, bg & 0xFF, a);
        }
    }
    win->has_content = true;
    return true;
}

bool window_set_icon(int id, const uint32_t* pixels) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used || pixels == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < WINDOW_ICON_SIZE * WINDOW_ICON_SIZE; i++) {
        g_windows[id].icon[i] = pixels[i];
    }
    g_windows[id].has_icon = true;
    return true;
}

bool window_activate(int id, bool activate) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used || g_windows[id].borderless) {
        return false;
    }
    if (activate) {
        g_windows[id].minimized = false;
        window_raise(id);
        window_focus(id);
    } else {
        g_windows[id].minimized = true;
        if (g_focused_window_id == id) {
            // Focus passes to the topmost window still showing.
            g_focused_window_id = -1;
            for (int zi = g_window_zorder_count - 1; zi >= 0; zi--) {
                window* w = &g_windows[g_window_zorder[zi]];
                if (w->used && !w->borderless && !w->minimized) {
                    window_focus(g_window_zorder[zi]);
                    break;
                }
            }
        }
    }
    return true;
}

// Pulls a restore rectangle (or a live one) onto a w x h screen: no wider
// or taller than it, then moved so its far edges fit.
static void fit_rect(int32_t* x, int32_t* y, uint32_t* width, uint32_t* height, uint32_t screen_w, uint32_t screen_h) {
    if (*width > screen_w) {
        *width = screen_w;
    }
    if (*height > screen_h) {
        *height = screen_h;
    }
    if (*x < 0) {
        *x = 0;
    }
    if (*y < 0) {
        *y = 0;
    }
    if ((uint32_t) *x + *width > screen_w) {
        *x = (int32_t) (screen_w - *width);
    }
    if ((uint32_t) *y + *height > screen_h) {
        *y = (int32_t) (screen_h - *height);
    }
}

void window_display_changed(void) {
    uint64_t saved_flags = disable_interrupts();
    int id = 0;
    while (id < WINDOW_SLOTS) {
        window* w = &g_windows[id];
        if (w->used) {
            if (w->fullscreen) {
                w->width = g_fb_width;
                w->height = g_fb_height;
            } else if (w->maximized) {
                w->width = g_fb_width;
                w->height = g_fb_height - MAXIMIZE_TASKBAR_RESERVE;
            } else {
                fit_rect(&w->x, &w->y, &w->width, &w->height, g_fb_width, g_fb_height);
            }
            if (w->fullscreen || w->maximized) {
                fit_rect(&w->restore_x, &w->restore_y, &w->restore_width, &w->restore_height, g_fb_width,
                         g_fb_height);
            }
            uint32_t body = (w->borderless || w->fullscreen) ? w->height : w->height - TITLEBAR_HEIGHT;
            if (!ensure_content(w, w->width, body)) {
                // Out of memory for the bigger body: show it at the size
                // its buffer still covers.
                w->width = w->content_w < w->width ? w->content_w : w->width;
            }
        }
        id = id + 1;
    }
    restore_interrupts(saved_flags);
    mouse_clamp();
    compositor_redraw();
}

bool window_set_title(int id, const char* title) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used) {
        return false;
    }
    int i = 0;
    while (i < WINDOW_TITLE_MAX - 1 && title[i] != '\0') {
        g_windows[id].title[i] = title[i];
        i = i + 1;
    }
    g_windows[id].title[i] = '\0';
    return true;
}
