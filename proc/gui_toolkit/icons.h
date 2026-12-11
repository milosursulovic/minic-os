#pragma once

// The system icon set - real PNG assets (assets/icons/: Papirus app and
// file icons, plus this project's logo) embedded in the kernel and served
// at any size up to 48 by syscall 155 (kernel/gfx/icons/icons.h, whose
// ids these mirror). gt_icon_draw() blits one into a window,
// gt_window_set_icon() makes one a window's titlebar/taskbar icon.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "core.h"
#include "window.h"

#pragma GCC visibility push(hidden)

#define GT_ICON_TERMINAL 0
#define GT_ICON_FILES 1
#define GT_ICON_SETTINGS 2
#define GT_ICON_DEVICES 3
#define GT_ICON_SERVICES 4
#define GT_ICON_WIFI 5
#define GT_ICON_EDITOR 6
#define GT_ICON_CALCULATOR 7
#define GT_ICON_TASKMGR 8
#define GT_ICON_SYSMON 9
#define GT_ICON_FOLDER 10
#define GT_ICON_FILE 11
#define GT_ICON_IMAGE 12
#define GT_ICON_APP 13
#define GT_ICON_POWER 14
#define GT_ICON_LOGO 15
#define GT_ICON_USER 16
#define GT_ICON_NETWORK 17
#define GT_ICON_ARCHIVE 18
#define GT_ICON_SOFTWARE 19
#define GT_ICON_PLAYER 20
#define GT_ICON_AUDIO 21
#define GT_ICON_BROWSER 22

#define GT_ICON_MAX 48

// App id (syscall 41's, the start menu's order) -> its icon.
static __attribute__((unused)) int gt_app_icon(int app_id) {
    if (app_id == 10) {
        return GT_ICON_IMAGE;  // Image Viewer
    }
    if (app_id == 11) {
        return GT_ICON_NETWORK;
    }
    if (app_id == 12) {
        return GT_ICON_ARCHIVE;
    }
    if (app_id == 13) {
        return GT_ICON_SOFTWARE;
    }
    if (app_id == 14) {
        return GT_ICON_PLAYER;
    }
    if (app_id == 15) {
        return GT_ICON_BROWSER;
    }
    return app_id >= 0 && app_id <= 9 ? app_id : GT_ICON_APP;
}

// size x size (1..GT_ICON_MAX) ARGB pixels of `icon` into out.
static __attribute__((unused)) bool gt_icon_render(int icon, uint32_t size, uint32_t* out) {
    return gt_syscall(155, (uint64_t) icon, size, (uint64_t) out) == 0;
}

// Draws `icon` at size x size into window_id's content at (x, y).
static __attribute__((unused)) void gt_icon_draw(int window_id, int32_t x, int32_t y, int icon, uint32_t size) {
    static uint32_t buf[GT_ICON_MAX * GT_ICON_MAX];
    if (size > GT_ICON_MAX) {
        size = GT_ICON_MAX;
    }
    if (gt_icon_render(icon, size, buf)) {
        gt_window_blit(window_id, x, y, size, size, buf);
    }
}

// Makes `icon` the titlebar (and taskbar) icon of the caller's window.
static __attribute__((unused)) void gt_window_set_icon(int window_id, int icon) {
    static uint32_t buf[GT_WINDOW_ICON_SIZE * GT_WINDOW_ICON_SIZE];
    if (gt_icon_render(icon, GT_WINDOW_ICON_SIZE, buf)) {
        gt_window_set_icon_pixels(window_id, buf);
    }
}

#pragma GCC visibility pop
