#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Desktop IPC (Faza II point 27): the system clipboard, drag & drop
// between windows, and desktop notifications. Kept in the kernel next to
// the window server, since all three are about which window/process the
// user is interacting with.

#define CLIPBOARD_MAX 65536
#define CLIP_TYPE_TEXT 1   // UTF-8 text
#define CLIP_TYPE_FILES 2  // newline-separated absolute paths

#define DND_MAX 4096

#define NOTIFY_SLOTS 8
#define NOTIFY_TITLE_MAX 48
#define NOTIFY_BODY_MAX 96

// --- clipboard ---
bool clipboard_set(uint32_t type, const uint8_t* data, uint32_t len, int owner_process);
// Copies up to max bytes; returns the full length, -1 if empty.
int clipboard_get(uint32_t* type_out, uint8_t* out, uint32_t max);
// Bumped on every set - lets an app notice the clipboard changed.
uint32_t clipboard_sequence(void);

// --- drag & drop ---
// Starts a drag from `source_window` (only while the left button is
// held). The drop happens when the button is released over a window.
bool dnd_begin(int source_window, uint32_t type, const uint8_t* data, uint32_t len);
// Called by the window manager on the left button's release.
void dnd_release(int32_t screen_x, int32_t screen_y);
bool dnd_active(void);
// The dropped payload for `window_id` (if a drop landed there and hasn't
// been read yet). Returns its length or -1; x/y are body-local.
int dnd_take(int window_id, uint32_t* type_out, uint8_t* out, uint32_t max, int32_t* x_out, int32_t* y_out);

// --- notifications ---
typedef struct {
    bool used;
    uint32_t id;  // 1, 2, 3, ... in posting order
    int sender_process;
    char title[NOTIFY_TITLE_MAX];
    char body[NOTIFY_BODY_MAX];
} notification;

// Returns the new notification's id (never 0).
uint32_t notify_post(const char* title, const char* body, int sender_process);
// The oldest notification with id > after_id, if any is still kept.
bool notify_next(uint32_t after_id, notification* out);

#pragma GCC visibility pop
