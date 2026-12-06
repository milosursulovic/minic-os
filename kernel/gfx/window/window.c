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

int g_terminal_window_id = -1;
int g_focused_window_id = -1;

window g_windows[WINDOW_SLOTS];
int g_window_zorder[WINDOW_SLOTS];
int g_window_zorder_count;
uint32_t g_window_content[WINDOW_SLOTS][WINDOW_CONTENT_MAX_WIDTH * WINDOW_CONTENT_MAX_HEIGHT];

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
        if (evt.type == INPUT_EVENT_KEY_DOWN) {
            return (int) evt.ascii;
        }
    }
    return -1;
}

// Off-screen composite buffer, sized to the one mode this kernel ever
// uses (vbe_init(800,600) - see drivers/vbe.c). compositor_redraw() draws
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
#define COMPOSITOR_BACKBUFFER_WIDTH 800
#define COMPOSITOR_BACKBUFFER_HEIGHT 600
static uint32_t g_backbuffer[COMPOSITOR_BACKBUFFER_WIDTH * COMPOSITOR_BACKBUFFER_HEIGHT];

void bb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (x >= COMPOSITOR_BACKBUFFER_WIDTH || y >= COMPOSITOR_BACKBUFFER_HEIGHT) {
        return;
    }
    g_backbuffer[y * COMPOSITOR_BACKBUFFER_WIDTH + x] = color;
}

static void bb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    uint32_t row = 0;
    while (row < h) {
        uint32_t col = 0;
        while (col < w) {
            bb_put_pixel(x + col, y + row, color);
            col = col + 1;
        }
        row = row + 1;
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

// A freshly created window can land on a REUSED slot (window_close() only
// marks the slot free, it never touches g_window_content) - without this,
// a new window whose owner hasn't yet drawn over every single cell of its
// own content area would show the PREVIOUS occupant's leftover pixels
// wherever it hasn't (has_content=true makes draw_window_content() paint
// every cell in the buffer unconditionally, stale ones included). Real
// bug, found via desktop_shell.c's MENU dropdown: close the popup, spawn
// Terminal into the same freed slot, see the popup's old button labels
// baked into the new window.
static void clear_window_content(int id) {
    uint32_t i = 0;
    while (i < WINDOW_CONTENT_MAX_WIDTH * WINDOW_CONTENT_MAX_HEIGHT) {
        g_window_content[id][i] = 0;
        i = i + 1;
    }
}

int window_create(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t body_color, uint32_t title_color) {
    if (height <= TITLEBAR_HEIGHT) {
        return -1;  // no room for a body at all
    }
    if (width > WINDOW_CONTENT_MAX_WIDTH || height - TITLEBAR_HEIGHT > WINDOW_CONTENT_MAX_HEIGHT) {
        return -1;
    }
    if (!fits_on_screen(x, y, width, height)) {
        return -1;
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
    clear_window_content(id);

    g_window_zorder[g_window_zorder_count] = id;
    g_window_zorder_count = g_window_zorder_count + 1;
    restore_interrupts(saved_flags);
    return id;
}

int window_create_borderless(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t body_color) {
    if (width > WINDOW_CONTENT_MAX_WIDTH || height > WINDOW_CONTENT_MAX_HEIGHT) {
        return -1;
    }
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
    clear_window_content(id);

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
    if (g_windows[id].borderless) {
        if (width > WINDOW_CONTENT_MAX_WIDTH || height > WINDOW_CONTENT_MAX_HEIGHT) {
            return false;
        }
    } else {
        if (height <= TITLEBAR_HEIGHT) {
            return false;
        }
        if (width > WINDOW_CONTENT_MAX_WIDTH || height - TITLEBAR_HEIGHT > WINDOW_CONTENT_MAX_HEIGHT) {
            return false;
        }
    }
    if (!fits_on_screen(g_windows[id].x, g_windows[id].y, width, height)) {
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
            g_window_content[id][(y + row) * WINDOW_CONTENT_MAX_WIDTH + (x + col)] = color;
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
    uint32_t body_height = window_body_height(&g_windows[id]);
    uint32_t row = 0;
    while (row < g_wallpaper_image.height && row < body_height) {
        uint32_t col = 0;
        while (col < g_wallpaper_image.width && col < g_windows[id].width) {
            uint32_t pixel = g_wallpaper_image.pixels[row * g_wallpaper_image.width + col];
            if (pixel != IMAGE_TRANSPARENT) {
                g_window_content[id][row * WINDOW_CONTENT_MAX_WIDTH + col] = pixel;
            }
            col = col + 1;
        }
        row = row + 1;
    }
    g_windows[id].has_content = true;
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
                    g_window_content[id][(y + row) * WINDOW_CONTENT_MAX_WIDTH + (cursor + col)] =
                        on ? fg : bg;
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
bool window_draw_text_ttf(int id, int32_t x, int32_t y, uint32_t pixel_size, uint32_t color, const char* text) {
    if (id < 0 || id >= WINDOW_SLOTS || !g_windows[id].used || pixel_size < 6 || pixel_size > 200) {
        return false;
    }
    const ttf_font* font = ttf_system_font();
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
            baseline = baseline + (int32_t) ttf_line_height(pixel_size);
            continue;
        }
        uint32_t glyph = ttf_glyph_index(font, codepoint);
        const ttf_bitmap* bm = ttf_cached_glyph(glyph, pixel_size);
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
                        uint32_t* dst = &g_window_content[id][py * WINDOW_CONTENT_MAX_WIDTH + px];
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

static void draw_window_content(window* w, int id) {
    uint32_t body_height = window_body_height(w);
    uint32_t body_y = window_body_screen_y(w);
    uint32_t row = 0;
    while (row < body_height) {
        uint32_t col = 0;
        while (col < w->width) {
            uint32_t color = g_window_content[id][row * WINDOW_CONTENT_MAX_WIDTH + col];
            bb_put_pixel((uint32_t) w->x + col, body_y + row, color);
            col = col + 1;
        }
        row = row + 1;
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

// Titlebar chrome: three small hand-drawn (not font, not PNG - these are
// fixed 12x12 UI glyphs, simplest to draw directly) icons, right-aligned
// in the titlebar. index_from_right: 0=close (rightmost), 1=maximize,
// 2=minimize (leftmost of the three). Shared by drawing and hit-testing
// (compositor_handle_mouse() below) so they can never drift apart.
#define TITLEBAR_ICON_SIZE 12
#define TITLEBAR_ICON_MARGIN 4
#define TITLEBAR_ICON_GAP 4
#define TITLEBAR_ICON_COLOR 0x00E0E0E0u
// Real, conventional "this window has keyboard focus" signal - a fixed
// blue, distinct from every existing app's own title_color (all grays,
// confirmed by reading each app's own TITLE_COLOR constant).
#define FOCUSED_TITLEBAR_COLOR 0x00305090u
#define RESIZE_HANDLE_SIZE 10

static void icon_rect(window* w, int index_from_right, int32_t* out_x, int32_t* out_y) {
    *out_x = w->x + (int32_t) w->width - TITLEBAR_ICON_MARGIN
             - (index_from_right + 1) * TITLEBAR_ICON_SIZE
             - index_from_right * TITLEBAR_ICON_GAP;
    *out_y = w->y + (TITLEBAR_HEIGHT - TITLEBAR_ICON_SIZE) / 2;
}

static bool point_in_box(int32_t px, int32_t py, int32_t bx, int32_t by, uint32_t bw, uint32_t bh) {
    return px >= bx && px < bx + (int32_t) bw && py >= by && py < by + (int32_t) bh;
}

static void draw_close_icon(int32_t x, int32_t y) {
    int i = 0;
    while (i < TITLEBAR_ICON_SIZE) {
        bb_put_pixel((uint32_t) (x + i), (uint32_t) (y + i), TITLEBAR_ICON_COLOR);
        bb_put_pixel((uint32_t) (x + i), (uint32_t) (y + TITLEBAR_ICON_SIZE - 1 - i), TITLEBAR_ICON_COLOR);
        i = i + 1;
    }
}

static void draw_maximize_icon(int32_t x, int32_t y) {
    bb_fill_rect((uint32_t) x, (uint32_t) y, TITLEBAR_ICON_SIZE, 1, TITLEBAR_ICON_COLOR);
    bb_fill_rect((uint32_t) x, (uint32_t) (y + TITLEBAR_ICON_SIZE - 1), TITLEBAR_ICON_SIZE, 1, TITLEBAR_ICON_COLOR);
    bb_fill_rect((uint32_t) x, (uint32_t) y, 1, TITLEBAR_ICON_SIZE, TITLEBAR_ICON_COLOR);
    bb_fill_rect((uint32_t) (x + TITLEBAR_ICON_SIZE - 1), (uint32_t) y, 1, TITLEBAR_ICON_SIZE, TITLEBAR_ICON_COLOR);
}

static void draw_minimize_icon(int32_t x, int32_t y) {
    bb_fill_rect((uint32_t) x, (uint32_t) (y + TITLEBAR_ICON_SIZE - 2), TITLEBAR_ICON_SIZE, 2, TITLEBAR_ICON_COLOR);
}

static void draw_titlebar_icons(window* w) {
    int32_t ix, iy;
    icon_rect(w, 0, &ix, &iy);
    draw_close_icon(ix, iy);
    icon_rect(w, 1, &ix, &iy);
    draw_maximize_icon(ix, iy);
    icon_rect(w, 2, &ix, &iy);
    draw_minimize_icon(ix, iy);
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
    const uint32_t size = 13;
    int32_t ascent = (int32_t) (((int64_t) font->ascender * size + font->units_per_em - 1) / font->units_per_em);
    int32_t baseline = w->y + ((int32_t) TITLEBAR_HEIGHT - (int32_t) ttf_line_height(size)) / 2 + ascent;
    int32_t limit = w->x + (int32_t) w->width - 3 * (TITLEBAR_ICON_SIZE + 4) - 8;
    int64_t pen = (int64_t) (w->x + 8) << 16;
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
                        && px < (int32_t) COMPOSITOR_BACKBUFFER_WIDTH && py < (int32_t) COMPOSITOR_BACKBUFFER_HEIGHT) {
                        uint32_t bg = g_backbuffer[py * COMPOSITOR_BACKBUFFER_WIDTH + px];
                        g_backbuffer[py * COMPOSITOR_BACKBUFFER_WIDTH + px] =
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

void compositor_redraw(void) {
    bb_fill_rect(0, 0, g_fb_width, g_fb_height, WINDOW_BACKGROUND_COLOR);
    int i = 0;
    while (i < g_window_zorder_count) {
        int id = g_window_zorder[i];
        window* w = &g_windows[id];
        if (!w->borderless && !w->fullscreen) {
            uint32_t titlebar_color = (id == g_focused_window_id) ? FOCUSED_TITLEBAR_COLOR : w->title_color;
            bb_fill_rect((uint32_t) w->x, (uint32_t) w->y, w->width, TITLEBAR_HEIGHT, titlebar_color);
            draw_title_text(w);
            draw_titlebar_icons(w);
        }
        if (w->minimized) {
            // Shaded - only the titlebar (drawn above) shows.
        } else if (w->has_content) {
            draw_window_content(w, id);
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
    uint32_t y = 0;
    while (y < g_fb_height) {
        uint32_t x = 0;
        while (x < g_fb_width) {
            fb_put_pixel(x, y, g_backbuffer[y * COMPOSITOR_BACKBUFFER_WIDTH + x]);
            x = x + 1;
        }
        y = y + 1;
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
            if (!w->borderless && !w->fullscreen) {
                int32_t icon_x, icon_y;
                icon_rect(w, 0, &icon_x, &icon_y);
                if (point_in_box(g_mouse_x, g_mouse_y, icon_x, icon_y, TITLEBAR_ICON_SIZE, TITLEBAR_ICON_SIZE)) {
                    window_close(id);
                    changed = true;
                    break;
                }
                icon_rect(w, 1, &icon_x, &icon_y);
                if (point_in_box(g_mouse_x, g_mouse_y, icon_x, icon_y, TITLEBAR_ICON_SIZE, TITLEBAR_ICON_SIZE)) {
                    maximize_toggle(w);
                    window_raise(id);
                    window_focus(id);
                    changed = true;
                    break;
                }
                icon_rect(w, 2, &icon_x, &icon_y);
                if (point_in_box(g_mouse_x, g_mouse_y, icon_x, icon_y, TITLEBAR_ICON_SIZE, TITLEBAR_ICON_SIZE)) {
                    w->minimized = !w->minimized;
                    window_raise(id);
                    window_focus(id);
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
        uint32_t visible_height = w->minimized ? (uint32_t) TITLEBAR_HEIGHT : w->height;
        if (w->used && x >= w->x && x < w->x + (int32_t) w->width && y >= w->y
            && y < w->y + (int32_t) visible_height) {
            return id;
        }
        zi = zi - 1;
    }
    return -1;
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
