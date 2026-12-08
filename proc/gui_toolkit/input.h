#pragma once
#include "core.h"
#include "vfs.h"

// Pointer speed (Faza II point 30, Settings > Mouse) - syscall 161.
// Levels GT_MOUSE_SPEED_MIN..MAX: 1 = x0.5, 2 = x0.75, 3 = x1 (the
// default), 4 = x1.5, 5 = x2. /system/mouse.cfg holds one uint32 level;
// the desktop shell applies it at boot.

#define GT_MOUSE_PATH "/system/mouse.cfg"
#define GT_MOUSE_NAME "mouse.cfg"  // gt_fs_delete takes the MiniFS-relative name
#define GT_MOUSE_SPEED_MIN 1
#define GT_MOUSE_SPEED_MAX 5
#define GT_MOUSE_SPEED_DEFAULT 3

// Sets the level; false if refused (bad level, or a sandboxed caller).
static __attribute__((unused)) bool gt_mouse_set_speed(uint32_t level) {
    return gt_syscall(161, level, 0, 0) == level;
}

static __attribute__((unused)) uint32_t gt_mouse_speed(void) {
    return (uint32_t) gt_syscall(161, 0, 0, 0);
}

// The saved level, or the default.
static __attribute__((unused)) uint32_t gt_mouse_saved_speed(void) {
    uint32_t level = 0;
    if (gt_vfs_read(GT_MOUSE_PATH, (uint8_t*) &level, sizeof(level)) != (int) sizeof(level)
        || level < GT_MOUSE_SPEED_MIN || level > GT_MOUSE_SPEED_MAX) {
        return GT_MOUSE_SPEED_DEFAULT;
    }
    return level;
}

static __attribute__((unused)) void gt_mouse_apply_saved_speed(void) {
    gt_mouse_set_speed(gt_mouse_saved_speed());
}
