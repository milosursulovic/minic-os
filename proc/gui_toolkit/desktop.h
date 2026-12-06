#pragma once
#include "core.h"

// Desktop IPC (Faza II point 27): the system clipboard, drag & drop, and
// desktop notifications - syscalls 137-143 (kernel/gfx/desktop_ipc).
// Sandboxed apps need `permission: clipboard` in their manifest for the
// clipboard calls.

#define GT_CLIP_TEXT 1   // UTF-8 text
#define GT_CLIP_FILES 2  // newline-separated absolute paths

typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t max;
    uint32_t type;
    int32_t x;
    int32_t y;
} gt_desktop_args;

// Returns the clipboard's new sequence number, or 0 on failure.
static __attribute__((unused)) uint32_t gt_clipboard_set(uint32_t type, const void* data, uint32_t len) {
    gt_desktop_args args;
    args.buf = (uint64_t) data;
    args.max = len;
    args.type = type;
    uint64_t r = gt_syscall(137, type, (uint64_t) &args, 0);
    return r == (uint64_t) -1 ? 0 : (uint32_t) r;
}

static __attribute__((unused)) uint32_t gt_clipboard_set_text(const char* text) {
    uint32_t len = 0;
    while (text[len] != '\0') {
        len = len + 1;
    }
    return gt_clipboard_set(GT_CLIP_TEXT, text, len);
}

// Copies up to max bytes into buf; returns the clipboard's full length,
// or -1 if it's empty (or access is denied).
static __attribute__((unused)) int gt_clipboard_get(void* buf, uint32_t max, uint32_t* type_out) {
    gt_desktop_args args;
    args.buf = (uint64_t) buf;
    args.max = max;
    args.type = 0;
    uint64_t r = gt_syscall(138, (uint64_t) &args, 0, 0);
    if (r == (uint64_t) -1) {
        return -1;
    }
    *type_out = args.type;
    return (int) r;
}

// Changes every time anything is copied - poll it to notice new content.
static __attribute__((unused)) uint32_t gt_clipboard_sequence(void) {
    return (uint32_t) gt_syscall(139, 0, 0, 0);
}

// Starts dragging data out of window_id - call it while the left button
// is held (typically right after the press on the item being dragged).
static __attribute__((unused)) bool gt_dnd_begin(int window_id, uint32_t type, const void* data, uint32_t len) {
    gt_desktop_args args;
    args.buf = (uint64_t) data;
    args.max = len;
    args.type = type;
    return gt_syscall(140, (uint64_t) window_id, (uint64_t) &args, 0) == 0;
}

// After a GT_INPUT_EVENT_DROP: the payload, its type, and where in the
// window body it landed. Returns its length, or -1.
static __attribute__((unused)) int gt_dnd_take(int window_id, void* buf, uint32_t max, uint32_t* type_out,
                                               int32_t* x_out, int32_t* y_out) {
    gt_desktop_args args;
    args.buf = (uint64_t) buf;
    args.max = max;
    args.type = 0;
    args.x = 0;
    args.y = 0;
    uint64_t r = gt_syscall(141, (uint64_t) window_id, (uint64_t) &args, 0);
    if (r == (uint64_t) -1) {
        return -1;
    }
    *type_out = args.type;
    *x_out = args.x;
    *y_out = args.y;
    return (int) r;
}

#define GT_NOTIFY_TITLE_MAX 48
#define GT_NOTIFY_BODY_MAX 96

typedef struct __attribute__((packed)) {
    uint32_t id;
    int32_t sender_process;
    char title[GT_NOTIFY_TITLE_MAX];
    char body[GT_NOTIFY_BODY_MAX];
} gt_notification;

// Shows a notification on the desktop. Returns its id (0 on failure).
static __attribute__((unused)) uint32_t gt_notify(const char* title, const char* body) {
    uint64_t r = gt_syscall(142, (uint64_t) title, (uint64_t) body, 0);
    return r == (uint64_t) -1 ? 0 : (uint32_t) r;
}

// The oldest notification newer than after_id (what the desktop shell
// shows next).
static __attribute__((unused)) bool gt_notify_next(uint32_t after_id, gt_notification* out) {
    return gt_syscall(143, after_id, (uint64_t) out, 0) == 1;
}
