// Clock - a package (Faza II point 29), not compiled into the kernel:
// built into proc/packages/clock -> clock.mapp and installed with mpkg.
// An analog clock face with hour, minute and second hands, and the
// digital time and date under it - local time as Settings > Date & Time
// sets it (gui_toolkit/clock.h).
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 320
#define WINDOW_H 400
#define TICK_CHECK 10

#define BG_COLOR 0xF5F6F8u
#define FACE_COLOR 0xFFFFFFu
#define RIM_COLOR 0x2D5A9Eu
#define MARK_COLOR 0x4A5361u
#define HAND_COLOR 0x1F2933u
#define SECOND_COLOR 0xD9534Fu
#define TEXT_COLOR 0x1F2933u

// sin(i * 6 degrees) * 1000, i = 0..59: the 60 positions a hand points to.
static const int16_t SIN_MILLI[60] = {
    0, 105, 208, 309, 407, 500, 588, 669, 743, 809, 866, 914, 951, 978, 995,
    1000, 995, 978, 951, 914, 866, 809, 743, 669, 588, 500, 407, 309, 208, 105,
    0, -105, -208, -309, -407, -500, -588, -669, -743, -809, -866, -914, -951, -978, -995,
    -1000, -995, -978, -951, -914, -866, -809, -743, -669, -588, -500, -407, -309, -208, -105,
};

static gt_app g_app;
static gt_widget* g_canvas;
static gt_clock_cfg g_cfg;
static gt_datetime g_now;
static uint32_t g_second;
static bool g_have_time;

static int32_t sin_at(int pos) {
    return SIN_MILLI[((pos % 60) + 60) % 60];
}

static int32_t cos_at(int pos) {
    return sin_at(pos + 15);
}

// A filled disc of radius r at (cx, cy).
static void disc(int id, int32_t cx, int32_t cy, int32_t r, uint32_t color) {
    for (int32_t dy = -r; dy <= r; dy++) {
        int32_t dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r * r) {
            dx++;
        }
        gt_fill(id, gt_make_rect(cx - dx, cy + dy, (uint32_t) (dx * 2 + 1), 1), color);
    }
}

// A hand from the center toward position `pos` (0..59, sub-steps via
// `frac` thousandths toward the next), `length` long, `width` thick.
static void hand(int id, int32_t cx, int32_t cy, int pos, int32_t frac, int32_t length, int32_t width,
                 uint32_t color) {
    int32_t sx = sin_at(pos) + (sin_at(pos + 1) - sin_at(pos)) * frac / 1000;
    int32_t sy = cos_at(pos) + (cos_at(pos + 1) - cos_at(pos)) * frac / 1000;
    int32_t steps = length;
    for (int32_t i = 0; i <= steps; i++) {
        int32_t x = cx + sx * i / 1000;
        int32_t y = cy - sy * i / 1000;
        gt_fill(id, gt_make_rect(x - width / 2, y - width / 2, (uint32_t) width, (uint32_t) width), color);
    }
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, BG_COLOR);
    int32_t radius = 120;
    int32_t cx = r.x + (int32_t) r.width / 2;
    int32_t cy = r.y + radius + 16;
    disc(id, cx, cy, radius + 4, RIM_COLOR);
    disc(id, cx, cy, radius, FACE_COLOR);
    for (int m = 0; m < 60; m++) {
        int32_t len = m % 5 == 0 ? 14 : 5;
        int32_t thick = m % 5 == 0 ? 4 : 2;
        for (int32_t i = radius - len - 6; i <= radius - 6; i++) {
            int32_t x = cx + sin_at(m) * i / 1000;
            int32_t y = cy - cos_at(m) * i / 1000;
            gt_fill(id, gt_make_rect(x - thick / 2, y - thick / 2, (uint32_t) thick, (uint32_t) thick), MARK_COLOR);
        }
    }
    if (g_have_time) {
        int32_t hour_pos = (int32_t) (g_now.hour % 12) * 5 + (int32_t) g_now.minute / 12;
        hand(id, cx, cy, hour_pos, 0, radius * 5 / 10, 7, HAND_COLOR);
        hand(id, cx, cy, (int) g_now.minute, (int32_t) g_second * 1000 / 60, radius * 8 / 10, 5, HAND_COLOR);
        hand(id, cx, cy, (int) g_second, 0, radius * 9 / 10, 2, SECOND_COLOR);
        disc(id, cx, cy, 6, SECOND_COLOR);
        char t[12];
        char d[12];
        gt_clock_format_time(&g_cfg, &g_now, t);
        gt_clock_format_date(&g_now, d);
        int32_t ty = cy + radius + 16;
        uint32_t tw = 0;
        uint32_t th = 0;
        gt_text_measure(24, t, &tw, &th);
        gt_window_draw_text_ttf(id, cx - (int32_t) tw / 2, ty, 24, TEXT_COLOR, t);
        gt_text_measure(14, d, &tw, &th);
        gt_window_draw_text_ttf(id, cx - (int32_t) tw / 2, ty + 34, 14, TEXT_COLOR, d);
    }
    gt_batch_end(id);
}

// Redraws when the second changes.
static void on_tick(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    if (!gt_get_time(&hour, &minute, &second)) {
        return;
    }
    if (g_have_time && second == g_second) {
        return;
    }
    gt_clock_load(&g_cfg);  // Settings may have changed the zone
    g_have_time = gt_clock_now(&g_cfg, &g_now);
    g_second = second;
    gt_widget_redraw(g_canvas);
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "clock");
    gt_app_window* w = gt_app_window_create(&g_app, "Clock", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_pkg_set_window_icon(w->id, "clock");
    gt_widget* root = gt_app_window_root(w);
    gt_widget_set_padding(root, 0);
    g_canvas = gt_canvas(root, canvas_draw, NULL, NULL, NULL, NULL);
    gt_clock_load(&g_cfg);
    on_tick(&g_app, NULL);
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, TICK_CHECK, on_tick, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
