// Clipboard, drag & drop and notifications (Faza II point 27) - see
// desktop_ipc.h. All state here is touched under the big kernel lock
// (syscalls, and the timer-driven window manager on CPU 0).

#include "desktop_ipc.h"
#include "../window/window.h"
#include "../../drivers/mouse/mouse.h"

static uint8_t g_clip_data[CLIPBOARD_MAX];
static uint32_t g_clip_len;
static uint32_t g_clip_type;
static uint32_t g_clip_seq;

static void copy_bytes(uint8_t* dst, const uint8_t* src, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = src[i];
        i = i + 1;
    }
}

bool clipboard_set(uint32_t type, const uint8_t* data, uint32_t len, int owner_process) {
    (void) owner_process;
    if ((type != CLIP_TYPE_TEXT && type != CLIP_TYPE_FILES) || len > CLIPBOARD_MAX) {
        return false;
    }
    copy_bytes(g_clip_data, data, len);
    g_clip_len = len;
    g_clip_type = type;
    g_clip_seq = g_clip_seq + 1;
    return true;
}

int clipboard_get(uint32_t* type_out, uint8_t* out, uint32_t max) {
    if (g_clip_type == 0) {
        return -1;
    }
    copy_bytes(out, g_clip_data, g_clip_len < max ? g_clip_len : max);
    *type_out = g_clip_type;
    return (int) g_clip_len;
}

uint32_t clipboard_sequence(void) {
    return g_clip_seq;
}

// --- drag & drop ---

static bool g_dnd_active;
static bool g_dnd_dropped;
static int g_dnd_target;
static uint32_t g_dnd_type;
static uint32_t g_dnd_len;
static int32_t g_dnd_x;
static int32_t g_dnd_y;
static uint8_t g_dnd_data[DND_MAX];

bool dnd_begin(int source_window, uint32_t type, const uint8_t* data, uint32_t len) {
    if ((g_mouse_buttons & 1) == 0 || len > DND_MAX || source_window < 0) {
        return false;  // a drag only exists while the button is held
    }
    copy_bytes(g_dnd_data, data, len);
    g_dnd_type = type;
    g_dnd_len = len;
    g_dnd_active = true;
    g_dnd_dropped = false;
    return true;
}

bool dnd_active(void) {
    return g_dnd_active;
}

void dnd_release(int32_t screen_x, int32_t screen_y) {
    if (!g_dnd_active) {
        return;
    }
    g_dnd_active = false;
    int target = window_at(screen_x, screen_y);
    int32_t body_x;
    int32_t body_y;
    uint32_t body_w;
    uint32_t body_h;
    if (target < 0 || !window_query(target, &body_x, &body_y, &body_w, &body_h)) {
        return;  // dropped on the desktop: nothing takes it
    }
    g_dnd_target = target;
    g_dnd_x = screen_x - body_x;
    g_dnd_y = screen_y - body_y;
    g_dnd_dropped = true;
    // Dropping onto a window focuses it (its event queue is the focused
    // one), then tells it.
    window_raise(target);
    window_focus(target);
    input_event_t evt;
    evt.type = INPUT_EVENT_DROP;
    evt.ascii = 0;
    evt.scancode = 0;
    evt.modifiers = 0;
    evt.button = 0;
    evt.pressed = false;
    evt.wheel_delta = 0;
    window_push_event(evt);
}

int dnd_take(int window_id, uint32_t* type_out, uint8_t* out, uint32_t max, int32_t* x_out, int32_t* y_out) {
    if (!g_dnd_dropped || window_id != g_dnd_target) {
        return -1;
    }
    g_dnd_dropped = false;
    copy_bytes(out, g_dnd_data, g_dnd_len < max ? g_dnd_len : max);
    *type_out = g_dnd_type;
    *x_out = g_dnd_x;
    *y_out = g_dnd_y;
    return (int) g_dnd_len;
}

// --- notifications ---

static notification g_notes[NOTIFY_SLOTS];
static uint32_t g_next_note_id = 1;

static void copy_text(char* dst, const char* src, uint32_t max) {
    uint32_t i = 0;
    while (i < max - 1 && src[i] != '\0') {
        dst[i] = src[i];
        i = i + 1;
    }
    dst[i] = '\0';
}

uint32_t notify_post(const char* title, const char* body, int sender_process) {
    // Overwrite the oldest slot once all are in use.
    notification* slot = &g_notes[0];
    int i = 0;
    while (i < NOTIFY_SLOTS) {
        if (!g_notes[i].used) {
            slot = &g_notes[i];
            break;
        }
        if (g_notes[i].id < slot->id) {
            slot = &g_notes[i];
        }
        i = i + 1;
    }
    slot->used = true;
    slot->id = g_next_note_id;
    g_next_note_id = g_next_note_id + 1;
    slot->sender_process = sender_process;
    copy_text(slot->title, title, NOTIFY_TITLE_MAX);
    copy_text(slot->body, body, NOTIFY_BODY_MAX);
    return slot->id;
}

bool notify_next(uint32_t after_id, notification* out) {
    notification* best = NULL;
    int i = 0;
    while (i < NOTIFY_SLOTS) {
        if (g_notes[i].used && g_notes[i].id > after_id && (best == NULL || g_notes[i].id < best->id)) {
            best = &g_notes[i];
        }
        i = i + 1;
    }
    if (best == NULL) {
        return false;
    }
    copy_bytes((uint8_t*) out, (const uint8_t*) best, sizeof(notification));  // no memcpy in a freestanding kernel
    return true;
}
