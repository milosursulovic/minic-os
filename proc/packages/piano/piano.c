// Piano - a package (Faza II point 29), not compiled into the kernel:
// built into proc/packages/piano -> piano.mapp and installed with mpkg.
// Two octaves (C4-B5) to click, or play from the keyboard - the home row
// is the white keys (A S D F G H J K L ;), the row above the black ones
// (W E T Y U O P). Each note is a plucked sine from the MiniC audio API
// (gui_toolkit/audio.h); four streams take turns so notes can overlap.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 600
#define WINDOW_H 270
#define WHITE_KEYS 14
#define KEY_W 40
#define KEY_H 170
#define BLACK_W 24
#define BLACK_H 105
#define VOICES 4
#define RATE 22050
#define NOTE_SAMPLES 17640  // 0.8 s
#define LIT_TICKS 25

#define BG_COLOR 0x2B2F36u
#define WHITE_COLOR 0xFAFAFAu
#define BLACK_COLOR 0x1C1E22u
#define LIT_COLOR 0x7FB2F0u
#define LABEL_COLOR 0x8A93A0u

static gt_app g_app;
static gt_widget* g_canvas;
static gt_widget* g_status;
static int g_voices[VOICES];
static int g_next_voice;
static int g_lit = -1;  // semitone lit up, 0..23
static uint64_t g_lit_until;

// Semitones from C4: frequency in Hz (equal temperament, rounded).
static uint32_t note_freq(int semitone) {
    switch (semitone) {
    case 0: return 262;
    case 1: return 277;
    case 2: return 294;
    case 3: return 311;
    case 4: return 330;
    case 5: return 349;
    case 6: return 370;
    case 7: return 392;
    case 8: return 415;
    case 9: return 440;
    case 10: return 466;
    case 11: return 494;
    case 12: return 523;
    case 13: return 554;
    case 14: return 587;
    case 15: return 622;
    case 16: return 659;
    case 17: return 698;
    case 18: return 740;
    case 19: return 784;
    case 20: return 831;
    case 21: return 880;
    case 22: return 932;
    default: return 988;
    }
}

// White key k (0..13) -> semitone; black keys sit after C D F G A.
static int white_semitone(int k) {
    int octave = k / 7;
    int in = k % 7;
    int offsets[7] = {0, 2, 4, 5, 7, 9, 11};
    return octave * 12 + offsets[in];
}

static bool has_black_after(int k) {
    int in = k % 7;
    return in != 2 && in != 6;  // no black key after E and B
}

static int key_for_char(char c) {
    switch (c) {
    case 'a': return 0;
    case 'w': return 1;
    case 's': return 2;
    case 'e': return 3;
    case 'd': return 4;
    case 'f': return 5;
    case 't': return 6;
    case 'g': return 7;
    case 'y': return 8;
    case 'h': return 9;
    case 'u': return 10;
    case 'j': return 11;
    case 'k': return 12;
    case 'o': return 13;
    case 'l': return 14;
    case 'p': return 15;
    case ';': return 16;
    default: return -1;
    }
}

static void play(int semitone) {
    static int16_t samples[NOTE_SAMPLES];
    gt_audio_tone(samples, NOTE_SAMPLES, RATE, note_freq(semitone), 9000);
    int v = g_voices[g_next_voice];
    g_next_voice = (g_next_voice + 1) % VOICES;
    if (v >= 0) {
        gt_audio_flush(v);
        gt_audio_write_some(v, samples, sizeof(samples));
    }
    g_lit = semitone;
    g_lit_until = gt_get_ticks() + LIT_TICKS;
    gt_widget_redraw(g_canvas);
    gt_debug_print("piano: note hz ", note_freq(semitone));
}

static int32_t keys_x(gt_rect r) {
    return r.x + ((int32_t) r.width - WHITE_KEYS * KEY_W) / 2;
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    int32_t x0 = keys_x(r);
    int32_t y0 = r.y + 20;
    gt_batch_begin(id);
    gt_fill(id, r, BG_COLOR);
    for (int k = 0; k < WHITE_KEYS; k++) {
        int s = white_semitone(k);
        gt_rect key = gt_make_rect(x0 + k * KEY_W, y0, KEY_W - 2, KEY_H);
        gt_fill(id, key, s == g_lit ? LIT_COLOR : WHITE_COLOR);
        if (k % 7 == 0) {
            char label[4];
            label[0] = 'C';
            label[1] = (char) ('4' + k / 7);
            label[2] = '\0';
            gt_text_in_box(id, key.x + 12, key.y + KEY_H - 26, 20, LABEL_COLOR, label);
        }
    }
    for (int k = 0; k < WHITE_KEYS; k++) {
        if (!has_black_after(k) || k == WHITE_KEYS - 1) {
            continue;
        }
        int s = white_semitone(k) + 1;
        gt_rect key = gt_make_rect(x0 + (k + 1) * KEY_W - BLACK_W / 2 - 1, y0, BLACK_W, BLACK_H);
        gt_fill(id, key, s == g_lit ? LIT_COLOR : BLACK_COLOR);
    }
    gt_batch_end(id);
}

// The semitone under a point: black keys first (they're on top).
static int semitone_at(gt_rect r, int32_t x, int32_t y) {
    int32_t x0 = keys_x(gt_make_rect(0, 0, r.width, r.height));
    int32_t y0 = 20;
    if (y < y0 || y >= y0 + KEY_H || x < x0 || x >= x0 + WHITE_KEYS * KEY_W) {
        return -1;
    }
    if (y < y0 + BLACK_H) {
        for (int k = 0; k < WHITE_KEYS - 1; k++) {
            int32_t bx = x0 + (k + 1) * KEY_W - BLACK_W / 2 - 1;
            if (has_black_after(k) && x >= bx && x < bx + BLACK_W) {
                return white_semitone(k) + 1;
            }
        }
    }
    return white_semitone((x - x0) / KEY_W);
}

static void canvas_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) ctx;
    if ((buttons & 1) == 0) {
        return;
    }
    int s = semitone_at(w->r, x, y);
    if (s >= 0) {
        play(s);
    }
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    char c = evt->ascii;
    if (c >= 'A' && c <= 'Z') {
        c = (char) (c - 'A' + 'a');
    }
    int s = key_for_char(c);
    if (s >= 0) {
        play(s);
    }
}

static void on_tick(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_lit >= 0 && gt_get_ticks() >= g_lit_until) {
        g_lit = -1;
        gt_widget_redraw(g_canvas);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "piano");
    gt_app_window* w = gt_app_window_create(&g_app, "Piano", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_pkg_set_window_icon(w->id, "piano");
    gt_widget* root = gt_app_window_root(w);
    gt_widget_set_padding(root, 0);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, canvas_press, NULL, NULL);
    g_status = gt_label(root, "Keys: A S D F G H J K L ;    Black keys: W E T Y U O P");
    bool any = false;
    for (int i = 0; i < VOICES; i++) {
        g_voices[i] = gt_audio_open(RATE, 1, 16);
        any = any || g_voices[i] >= 0;
    }
    if (!any) {
        gt_widget_set_text(g_status, "No sound card - the keys stay silent.");
    }
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, 5, on_tick, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
