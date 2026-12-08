#pragma once
#include "core.h"

// The application & package manager (Faza II point 29) - wraps syscalls
// 170-175 (kernel/pkg/pkg.h). Installing and removing need root; the
// sandbox denies refresh/install/remove/launch to sandboxed programs.

typedef struct __attribute__((packed)) {
    char name[20];
    char title[32];
    char version[16];
    char installed_version[16];  // available packages: what's installed now
    uint8_t installed;
    uint8_t update;              // available: newer than the installed one
    uint32_t permissions;
} gt_pkg_info;

#define GT_PKG_INSTALLED 0
#define GT_PKG_AVAILABLE 1
#define GT_PKG_WHY_MAX 64

// Entry `index` of the installed list or the last-refreshed available one.
static __attribute__((unused)) bool gt_pkg_list(int which, int index, gt_pkg_info* out) {
    return gt_syscall(170, (uint64_t) which, (uint64_t) index, (uint64_t) out) == 0;
}

// Re-reads the repositories; the number of packages offered, or -1.
static __attribute__((unused)) int gt_pkg_refresh(void) {
    uint64_t r = gt_syscall(171, 0, 0, 0);
    return r == (uint64_t) -1 ? -1 : (int) r;
}

// By name (from a repository) or a .mapp path. why gets the reason on failure.
static __attribute__((unused)) bool gt_pkg_install(const char* name_or_path, char* why) {
    return gt_syscall(172, (uint64_t) name_or_path, (uint64_t) why, 0) == 0;
}

static __attribute__((unused)) bool gt_pkg_remove(const char* name, char* why) {
    return gt_syscall(173, (uint64_t) name, (uint64_t) why, 0) == 0;
}

// Starts an installed package: its pid, or -1.
static __attribute__((unused)) int gt_pkg_launch(const char* name) {
    uint64_t r = gt_syscall(174, (uint64_t) name, 0, 0);
    return r == (uint64_t) -1 ? -1 : (int) r;
}

// The package's icon, size x size ARGB (size up to 48).
static __attribute__((unused)) bool gt_pkg_icon(const char* name, uint32_t size, uint32_t* out) {
    return gt_syscall(175, (uint64_t) name, size, (uint64_t) out) == 0;
}

// Gives an app window its package's icon (packaged apps aren't in the
// system icon set).
static __attribute__((unused)) void gt_pkg_set_window_icon(int window_id, const char* name) {
    static uint32_t pixels[16 * 16];
    if (gt_pkg_icon(name, 16, pixels)) {
        gt_syscall(152, (uint64_t) window_id, (uint64_t) pixels, 0);
    }
}
