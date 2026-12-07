#pragma once
#include "../core.h"
#include "../window.h"
#include "../desktop.h"
#include "../../../kernel/gfx/font/font.h"

// TextBox - single-line, append/backspace-at-the-end only (no arrow-key
// cursor repositioning - kernel/isr/isr.c's keyboard routing for a
// focused window already ignores extended/arrow scancodes entirely; no
// selection; no multi-line, matching window_draw_text's own "single
// line only" limitation). Real, minimal first pass built directly on
// gt_focus_window/gt_read_key (syscalls 69/70) - a window must have real
// focus (via a real mouse click or by calling gt_focus_window on
// itself) for keys typed to ever reach this widget's poll() at all.
// Real, stated limitation: the underlying keystroke queue is one shared
// queue per focused WINDOW, not per-widget - two text_box widgets in
// the same window would both drain the same stream, so only one is
// meaningfully interactive per window with this design. Split out of
// the former single gui_toolkit.h.

#define TEXT_BOX_MAX_LEN 32

typedef struct {
    int window_id;
    uint32_t x, y, width, height;
    char text[TEXT_BOX_MAX_LEN];
    int length;
    uint32_t bg_color, fg_color, border_color;
    // A password field: shown as '*', never copied to the clipboard.
    // Set it after init; text_box_init() leaves it as it is.
    bool masked;
} text_box;

static __attribute__((unused)) void text_box_draw(text_box* self) {
    gt_window_fill_rect_args border;
    border.id = self->window_id;
    border.x = self->x;
    border.y = self->y;
    border.width = self->width;
    border.height = self->height;
    border.color = self->border_color;
    gt_syscall(30, (uint64_t) &border, 0, 0);

    uint32_t inset = self->width > 4 && self->height > 4 ? 2 : 0;
    gt_window_fill_rect_args inner;
    inner.id = self->window_id;
    inner.x = self->x + inset;
    inner.y = self->y + inset;
    inner.width = self->width - (inset * 2);
    inner.height = self->height - (inset * 2);
    inner.color = self->bg_color;
    gt_syscall(30, (uint64_t) &inner, 0, 0);

    gt_window_draw_text_args text_args;
    text_args.id = self->window_id;
    text_args.x = self->x + inset + 2;
    text_args.y = self->y + inset + 1;
    text_args.fg_color = self->fg_color;
    text_args.bg_color = self->bg_color;
    char stars[TEXT_BOX_MAX_LEN];
    if (self->masked) {
        int i = 0;
        while (i < self->length) {
            stars[i] = '*';
            i = i + 1;
        }
        stars[i] = '\0';
        text_args.text = stars;
    } else {
        text_args.text = self->text;
    }
    gt_syscall(32, (uint64_t) &text_args, 0, 0);

    // A thin cursor bar right after the last character - no font glyph
    // needed, real position always tracks self->length since there is
    // no cursor repositioning within the string.
    gt_window_fill_rect_args cursor;
    cursor.id = self->window_id;
    cursor.x = text_args.x + (uint32_t) (self->length * (FONT_GLYPH_WIDTH + 1));
    cursor.y = self->y + inset + 1;
    cursor.width = 2;
    cursor.height = FONT_GLYPH_HEIGHT;
    cursor.color = self->fg_color;
    gt_syscall(30, (uint64_t) &cursor, 0, 0);
}

static __attribute__((unused)) void text_box_init(text_box* self, int window_id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                            uint32_t bg_color, uint32_t fg_color, uint32_t border_color, const char* initial_text) {
    self->window_id = window_id;
    self->x = x;
    self->y = y;
    self->width = width;
    self->height = height;
    self->bg_color = bg_color;
    self->fg_color = fg_color;
    self->border_color = border_color;
    self->length = 0;
    while (initial_text[self->length] != '\0' && self->length < TEXT_BOX_MAX_LEN - 1) {
        self->text[self->length] = initial_text[self->length];
        self->length = self->length + 1;
    }
    self->text[self->length] = '\0';
    text_box_draw(self);
}

// One input event: typing, Backspace, and the clipboard shortcuts
// (Faza II point 27) - Ctrl+C copies the text, Ctrl+X copies and clears
// it, Ctrl+V appends the clipboard's text (printable characters only, up
// to the box's capacity). True if the text changed or was copied.
static __attribute__((unused)) bool text_box_on_event(text_box* self, const gt_input_event_t* evt) {
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return false;
    }
    char key = evt->ascii;
    if ((evt->modifiers & GT_INPUT_MODIFIER_CTRL) != 0) {
        if (key == 'c' || key == 'C' || key == 'x' || key == 'X') {
            if (self->masked) {
                return false;
            }
            gt_clipboard_set_text(self->text);
            if (key == 'x' || key == 'X') {
                self->length = 0;
                self->text[0] = '\0';
                text_box_draw(self);
            }
            return true;
        }
        if (key == 'v' || key == 'V') {
            char pasted[TEXT_BOX_MAX_LEN];
            uint32_t type = 0;
            int n = gt_clipboard_get(pasted, sizeof(pasted), &type);
            if (n < 0 || type != GT_CLIP_TEXT) {
                return false;
            }
            int i = 0;
            while (i < n && i < (int) sizeof(pasted) && self->length < TEXT_BOX_MAX_LEN - 1) {
                if (pasted[i] >= 32 && pasted[i] < 127) {
                    self->text[self->length] = pasted[i];
                    self->length = self->length + 1;
                }
                i = i + 1;
            }
            self->text[self->length] = '\0';
            text_box_draw(self);
            return true;
        }
        return false;
    }
    if (key == 0x08) {  // Backspace
        if (self->length == 0) {
            return false;
        }
        self->length = self->length - 1;
        self->text[self->length] = '\0';
        text_box_draw(self);
        return true;
    }
    if (key == '\n' || key == 0 || self->length >= TEXT_BOX_MAX_LEN - 1) {
        return false;  // single-line, no submit semantics yet
    }
    self->text[self->length] = key;
    self->length = self->length + 1;
    self->text[self->length] = '\0';
    text_box_draw(self);
    return true;
}

// Handles the next queued input event, if any (an app that also wants
// other events reads them itself and calls text_box_on_event()).
static __attribute__((unused)) bool text_box_poll(text_box* self) {
    gt_input_event_t evt;
    if (!gt_read_event(self->window_id, &evt)) {
        return false;
    }
    return text_box_on_event(self, &evt);
}
