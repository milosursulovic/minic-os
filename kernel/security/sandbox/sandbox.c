// See sandbox.h's own comment for the design (a direct generalization of
// kernel/drivers/io_port_range/'s existing capability-predicate shape).

#include "sandbox.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/process.h"
#include "../../syscall/user_ptr.h"

static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

sandbox_policy g_sandbox_policies[SANDBOX_POLICY_SLOTS];

static int alloc_policy(void) {
    uint64_t saved_flags = disable_interrupts();
    int i = 0;
    while (i < SANDBOX_POLICY_SLOTS) {
        if (!g_sandbox_policies[i].used) {
            g_sandbox_policies[i].used = true;
            int w = 0;
            while (w < SANDBOX_SYSCALL_WORDS) {
                g_sandbox_policies[i].denied[w] = 0;
                w = w + 1;
            }
            g_sandbox_policies[i].restrict_paths = false;
            g_sandbox_policies[i].prefix_count = 0;
            restore_interrupts(saved_flags);
            return i;
        }
        i = i + 1;
    }
    restore_interrupts(saved_flags);
    return -1;
}

int sandbox_policy_create(uint64_t denied_low, uint64_t denied_high) {
    int slot = alloc_policy();
    if (slot >= 0) {
        g_sandbox_policies[slot].denied[0] = denied_low;
        g_sandbox_policies[slot].denied[1] = denied_high;
        // process_kill: never for a program loaded from disk without a
        // manifest granting the services permission.
        g_sandbox_policies[slot].denied[147 / 64] |= (uint64_t) 1 << (147 % 64);
        // display_set_mode: a system setting, same trust.
        g_sandbox_policies[slot].denied[150 / 64] |= (uint64_t) 1 << (150 % 64);
        g_sandbox_policies[slot].denied[161 / 64] |= (uint64_t) 1 << (161 % 64);  // mouse speed: same
        g_sandbox_policies[slot].denied[163 / 64] |= (uint64_t) 1 << (163 % 64);  // DHCP renew: same
        g_sandbox_policies[slot].denied[168 / 64] |= (uint64_t) 1 << (168 % 64);  // master volume: same
        g_sandbox_policies[slot].denied[169 / 64] |= (uint64_t) 1 << (169 % 64);  // microphone: private
        for (uint64_t n = 171; n <= 174; n++) {  // package refresh/install/remove/launch
            g_sandbox_policies[slot].denied[n / 64] |= (uint64_t) 1 << (n % 64);
        }
        g_sandbox_policies[slot].denied[156 / 64] |= (uint64_t) 1 << (156 % 64);  // power
        // register_terminal_window: its keystrokes would reach the console shell.
        g_sandbox_policies[slot].denied[58 / 64] |= (uint64_t) 1 << (58 % 64);
        g_sandbox_policies[slot].denied[160 / 64] |= (uint64_t) 1 << (160 % 64);  // term_input: same
    }
    return slot;
}

static void deny(sandbox_policy* p, uint64_t syscall_num) {
    if (syscall_num < SANDBOX_SYSCALL_LIMIT) {
        p->denied[syscall_num / 64] = p->denied[syscall_num / 64] | ((uint64_t) 1 << (syscall_num % 64));
    }
}

static void deny_range(sandbox_policy* p, uint64_t first, uint64_t last) {
    uint64_t n = first;
    while (n <= last) {
        deny(p, n);
        n = n + 1;
    }
}

// Least privilege from a manifest: every permission group starts denied
// and only what the manifest declares is opened back up.
int sandbox_policy_from_manifest(const app_manifest* manifest) {
    int slot = alloc_policy();
    if (slot < 0) {
        return -1;
    }
    sandbox_policy* p = &g_sandbox_policies[slot];
    deny(p, 49);  // setuid - never grantable through a manifest
    if ((manifest->permissions & MANIFEST_PERM_NETWORK) == 0) {
        deny_range(p, 20, 25);  // ping/DNS/TCP requests
        deny_range(p, 59, 63);    // sockets
        deny_range(p, 119, 124);  // socket create/bind/listen/connect/sendto/recvfrom
        deny(p, 130);             // network configuration
    }
    if ((manifest->permissions & MANIFEST_PERM_SPAWN) == 0) {
        deny(p, 6);   // spawn from path
        deny(p, 11);  // spawn builtin/registered
        deny(p, 14);  // register service
        deny(p, 15);  // registered-service lookup/spawn
        deny(p, 95);  // fork
    }
    if ((manifest->permissions & MANIFEST_PERM_DEVICES) == 0) {
        deny(p, 64);
        deny_range(p, 90, 92);    // device objects
        deny(p, 99);              // raw port I/O
        deny_range(p, 101, 105);  // WiFi control
    }
    if ((manifest->permissions & MANIFEST_PERM_SERVICES) == 0) {
        deny_range(p, 65, 68);  // service manager
        deny(p, 147);           // process_kill: same trust as controlling services
        deny(p, 150);           // display_set_mode: a system setting
        deny(p, 161);           // mouse speed: a system setting
        deny(p, 163);           // DHCP renew: reconfigures the network for everyone
        deny(p, 168);           // master volume: a system setting
        deny(p, 169);           // microphone: private to the user
        deny_range(p, 171, 174);  // packages: refresh, install, remove, launch
        deny(p, 156);           // power off / reboot
        deny(p, 58);            // register_terminal_window: keys reach the console shell
        deny(p, 160);           // term_input: types into the console shell
    }
    if ((manifest->permissions & MANIFEST_PERM_CLIPBOARD) == 0) {
        deny_range(p, 137, 139);  // clipboard: what other apps copied is private to the user
    }
    p->restrict_paths = true;
    int i = 0;
    while (i < manifest->prefix_count) {
        int j = 0;
        while (manifest->prefixes[i][j] != '\0') {
            p->prefixes[i][j] = manifest->prefixes[i][j];
            j = j + 1;
        }
        p->prefixes[i][j] = '\0';
        i = i + 1;
    }
    p->prefix_count = manifest->prefix_count;
    return slot;
}

void sandbox_policy_free(int slot) {
    if (slot >= 0 && slot < SANDBOX_POLICY_SLOTS) {
        g_sandbox_policies[slot].used = false;
    }
}

bool sandbox_grant(int process_index, int policy_slot) {
    int obj = alloc_object(OBJ_SANDBOX, policy_slot);
    if (obj < 0) {
        return false;
    }
    if (alloc_handle(process_index, obj, 0) < 0) {
        free_object(obj);
        return false;
    }
    return true;
}

bool sandbox_inherit(int child_process, int parent_process) {
    if (parent_process < 0 || parent_process >= MAX_PROCESSES) {
        return true;  // a kernel-side spawn: nothing to inherit
    }
    int h = 0;
    while (h < HANDLES_PER_PROCESS) {
        handle* hd = &g_handle_tables[parent_process][h];
        if (hd->used && g_objects[hd->object_index].type == OBJ_SANDBOX) {
            int copy = alloc_policy();
            if (copy < 0) {
                return false;
            }
            g_sandbox_policies[copy] = g_sandbox_policies[g_objects[hd->object_index].data_index];
            if (!sandbox_grant(child_process, copy)) {
                sandbox_policy_free(copy);
                return false;
            }
        }
        h = h + 1;
    }
    return true;
}

bool sandbox_denies(int process_index, uint64_t syscall_num) {
    if (process_index < 0 || process_index >= MAX_PROCESSES) {
        return false;
    }
    int h = 0;
    while (h < HANDLES_PER_PROCESS) {
        if (g_handle_tables[process_index][h].used) {
            int obj_index = g_handle_tables[process_index][h].object_index;
            if (g_objects[obj_index].type == OBJ_SANDBOX) {
                int slot = g_objects[obj_index].data_index;
                if (syscall_num >= SANDBOX_SYSCALL_LIMIT) {
                    return true;
                }
                if ((g_sandbox_policies[slot].denied[syscall_num / 64] & ((uint64_t) 1 << (syscall_num % 64))) != 0) {
                    return true;
                }
            }
        }
        h = h + 1;
    }
    return false;
}

// Which argument of a path-taking syscall holds its path, and in which
// form. PATH_RAW_MINIFS paths are relative to MiniFS's own root, which the
// VFS mounts at /system - checked as "/system/<path>".
#define PATH_NONE 0
#define PATH_A1 1            // a1 is the path
#define PATH_A1_STRUCT 2     // a1 points at a struct whose first field is the path
#define PATH_RAW_MINIFS 3    // a1 is a MiniFS-relative path

static int path_kind(uint64_t syscall_num) {
    switch (syscall_num) {
        case 4: case 5:         // vfs_read / vfs_write
        case 6: case 14:        // spawn / register_service from a path
        case 16: case 18:       // async io_request read / write
        case 44:                // file_open
        case 87:                // directory_open
        case 98:                // unlink
        case 158: case 159:     // vfs_mkdir / vfs_writable
            return PATH_A1;
        case 37:                // directory listing (fs_list_args)
        case 97:                // stat (vfs_stat_args)
            return PATH_A1_STRUCT;
        case 38: case 39:       // MiniFS delete / mkdir
        case 50: case 51:       // MiniFS set owner / mode
            return PATH_RAW_MINIFS;
        default:
            return PATH_NONE;
    }
}

#define SANDBOX_PATH_MAX 160

// Builds the absolute path to check into out; false = malformed (too
// long, relative, or containing "..") - which a restricted process is
// simply refused, never "interpreted".
static bool normalized_path(int kind, const char* raw, char* out) {
    int n = 0;
    if (kind == PATH_RAW_MINIFS) {
        const char* base = "/system/";
        while (base[n] != '\0') {
            out[n] = base[n];
            n = n + 1;
        }
        while (*raw == '/') {
            raw = raw + 1;
        }
    }
    int i = 0;
    while (raw[i] != '\0') {
        if (n >= SANDBOX_PATH_MAX - 1) {
            return false;
        }
        if (raw[i] == '.' && raw[i + 1] == '.') {
            return false;
        }
        out[n] = raw[i];
        n = n + 1;
        i = i + 1;
    }
    out[n] = '\0';
    if (n == 0) {
        out[0] = '/';  // "" is the VFS root (directory listing)
        out[1] = '\0';
        return true;
    }
    return out[0] == '/';
}

// path is under prefix: equal to it, or prefix followed by '/'.
static bool under_prefix(const char* path, const char* prefix) {
    if (prefix[0] == '/' && prefix[1] == '\0') {
        return true;
    }
    int i = 0;
    while (prefix[i] != '\0') {
        if (path[i] != prefix[i]) {
            return false;
        }
        i = i + 1;
    }
    return path[i] == '\0' || path[i] == '/';
}

bool sandbox_path_denied(int process_index, uint64_t syscall_num, uint64_t a1) {
    if (process_index < 0 || process_index >= MAX_PROCESSES) {
        return false;
    }
    int kind = path_kind(syscall_num);
    if (kind == PATH_NONE) {
        return false;
    }
    int h = 0;
    while (h < HANDLES_PER_PROCESS) {
        handle* hd = &g_handle_tables[process_index][h];
        if (hd->used && g_objects[hd->object_index].type == OBJ_SANDBOX) {
            sandbox_policy* p = &g_sandbox_policies[g_objects[hd->object_index].data_index];
            if (p->restrict_paths) {
                // a1 and the path it leads to come from the process: never
                // read either outside user space (kernel/syscall/user_ptr.h).
                if (!user_ptr(a1)) {
                    return true;
                }
                const char* raw = kind == PATH_A1_STRUCT ? *(const char**) a1 : (const char*) a1;
                char path[SANDBOX_PATH_MAX];
                if (!user_ptr((uint64_t) raw) || !normalized_path(kind, raw, path)) {
                    return true;
                }
                bool allowed = false;
                int i = 0;
                while (i < p->prefix_count && !allowed) {
                    allowed = under_prefix(path, p->prefixes[i]);
                    i = i + 1;
                }
                if (!allowed) {
                    return true;
                }
            }
        }
        h = h + 1;
    }
    return false;
}

// Syscalls 6 (spawn_process_from_path), 11 (spawn_builtin), 14
// (register_service), 49 (setuid).
uint64_t sandbox_default_denied_low(void) {
    return ((uint64_t) 1 << 6) | ((uint64_t) 1 << 11) | ((uint64_t) 1 << 14) | ((uint64_t) 1 << 49);
}

// Syscalls 95 (fork) and 99 (port_io).
uint64_t sandbox_default_denied_high(void) {
    return ((uint64_t) 1 << (95 - 64)) | ((uint64_t) 1 << (99 - 64));
}
