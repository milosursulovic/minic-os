#include "pkg.h"
#include "../user_ptr.h"
#include "../../sched/task.h"
#include "../../pkg/pkg.h"
#include "../../../proc/process.h"

#define PKG_WHY_MAX 64

typedef struct __attribute__((packed)) {
    char name[20];
    char title[32];
    char version[16];
    char installed_version[16];
    uint8_t installed;
    uint8_t update;
    uint32_t permissions;
} pkg_info_out;

static void copy_field(char* out, const char* in, int max) {
    int i = 0;
    while (i < max - 1 && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static void export_info(const pkg_info* in, pkg_info_out* out) {
    copy_field(out->name, in->name, sizeof(out->name));
    copy_field(out->title, in->title, sizeof(out->title));
    copy_field(out->version, in->version, sizeof(out->version));
    copy_field(out->installed_version, in->installed_version, sizeof(out->installed_version));
    out->installed = in->installed;
    out->update = in->update;
    out->permissions = in->permissions;
}

// A NUL-terminated name or path from the caller, bounded.
static bool copy_arg(const char* in, char* out, int max) {
    if (!user_ptr((uint64_t) in)) {
        return false;
    }
    int i = 0;
    while (in[i] != '\0') {
        if (i == max - 1) {
            return false;
        }
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
    return i > 0;
}

bool syscall_pkg(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num < 170 || num > 175) {
        return false;
    }
    *result = (uint64_t) -1;
    int caller = g_tasks[g_current_task].process_index;
    if (caller < 0) {
        return true;
    }
    if (num == 170) {
        // pkg_list(which: 0 installed / 1 available, index, out) -> 0, or -1 past the end
        pkg_info info;
        bool ok = a1 == 0 ? pkg_installed_at((int) a2, &info) : pkg_available_at((int) a2, &info);
        if (ok && user_ptr(a3)) {
            export_info(&info, (pkg_info_out*) a3);
            *result = 0;
        }
    } else if (num == 171) {
        // pkg_refresh() -> packages the repositories offer, or -1
        int n = pkg_refresh_available();
        *result = n < 0 ? (uint64_t) -1 : (uint64_t) n;
    } else if (num == 172 || num == 173) {
        // pkg_install(name_or_path, why_out) / pkg_remove(name, why_out):
        // root only, and the sandbox denies both.
        char arg[128];
        const char* why = "not allowed";
        bool ok = false;
        if (g_processes[caller].uid == 0 && copy_arg((const char*) a1, arg, sizeof(arg))) {
            ok = num == 172 ? pkg_install(arg, NULL, &why) : pkg_remove(arg, &why);
        }
        if (user_ptr(a2)) {
            copy_field((char*) a2, ok ? "" : why, PKG_WHY_MAX);
        }
        *result = ok ? 0 : (uint64_t) -1;
    } else if (num == 174) {
        // pkg_launch(name) -> the new process's pid
        char name[32];
        if (copy_arg((const char*) a1, name, sizeof(name))) {
            int index = pkg_launch(name);
            if (index >= 0) {
                *result = g_processes[index].pid;
            }
        }
    } else if (num == 175) {
        // pkg_icon(name, size, out)
        char name[32];
        if (copy_arg((const char*) a1, name, sizeof(name)) && user_ptr(a3)
            && pkg_icon(name, (uint32_t) a2, (uint32_t*) a3)) {
            *result = 0;
        }
    }
    return true;
}
