#include "file.h"
#include "../../../kernel/fs/vfs/vfs.h"
#include "../../../kernel/fs/minifs/minifs.h"
#include "../../../kernel/lib/strings.h"

open_file g_open_files[FILE_OBJECT_SLOTS];

// Save/restore IF - same established pattern kernel/mm/frames/frames.c's
// alloc_frame()/kernel/mm/heap/heap.c's kalloc() use, for the identical
// bug class ([[project_mouse_keyboard_race_bug]]): find_free_slot()-then-
// mutate with no atomicity - two processes' posix_open()/file_write()
// syscalls, one preempted mid-claim, could both land on the same slot.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

// fs_delete_file (raw MiniFS, no VFS wrapper) is only meaningful inside
// the one writable mount - same in_system_mount()/strip_system_prefix()
// logic shell/shell/shell.c and proc/apps/file_manager/file_manager.c
// each already independently carry (can't share source across the
// ring0/ring3 boundary, and this is yet another separate translation
// unit), applied here for a write-mode file object's real overwrite.
static bool in_system_mount(const char* path) {
    return starts_with(path, "/system");
}

static void strip_system_prefix(char* out, const char* path) {
    const char* rest = &path[7];  // strlen("/system")
    if (rest[0] == '/') {
        rest = &rest[1];
    }
    int i = 0;
    while (rest[i] != '\0') {
        out[i] = rest[i];
        i = i + 1;
    }
    out[i] = '\0';
}

static int find_free_slot(void) {
    int i = 0;
    while (i < FILE_OBJECT_SLOTS) {
        if (!g_open_files[i].used) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

int file_object_open(const char* path, int access, uint8_t caller_uid) {
    bool wants_read = access != FILE_ACCESS_WRONLY;
    bool wants_write = access != FILE_ACCESS_RDONLY;
    if (in_system_mount(path)) {
        char stripped[128];
        strip_system_prefix(stripped, path);
        uint8_t owner_uid;
        uint8_t mode;
        if (fs_get_owner_mode(stripped, &owner_uid, &mode)) {
            bool read_blocked = wants_read && (mode & MODE_OWNER_ONLY_READ) != 0;
            bool write_blocked = wants_write && (mode & MODE_OWNER_ONLY_WRITE) != 0;
            if ((read_blocked || write_blocked) && caller_uid != owner_uid && caller_uid != 0) {
                return -2;
            }
        }
        // fs_get_owner_mode() returning false means the path doesn't
        // exist yet - nothing to check permissions against (a write-mode
        // or read-write open is about to create it; a read-only open
        // will fail below exactly as it always has).
    }

    // Claim the slot atomically (fast - no I/O under cli), then fill it
    // in below with interrupts enabled - vfs_read() can be a real,
    // possibly slow disk operation, and holding cli across that would
    // block every other interrupt (timer/keyboard) for its duration.
    uint64_t saved_flags = disable_interrupts();
    int slot = find_free_slot();
    if (slot >= 0) {
        g_open_files[slot].used = true;
    }
    restore_interrupts(saved_flags);
    if (slot < 0) {
        return -1;
    }
    open_file* f = &g_open_files[slot];

    int i = 0;
    while (i < 127 && path[i] != '\0') {
        f->path[i] = path[i];
        i = i + 1;
    }
    f->path[i] = '\0';

    f->access = access;
    f->cursor = 0;
    f->owner_uid = caller_uid;
    if (access == FILE_ACCESS_WRONLY) {
        f->length = 0;
    } else {
        int n = vfs_read(path, f->buffer, FILE_MAX_SIZE, caller_uid);
        if (n < 0) {
            if (access == FILE_ACCESS_RDWR) {
                f->length = 0;  // doesn't exist yet - real RDWR create-on-close, same as WRONLY
            } else {
                return -1;
            }
        } else {
            f->length = (uint32_t) n;
        }
    }
    f->used = true;
    return slot;
}

int file_object_read(int slot, uint8_t* out, uint32_t max_len) {
    open_file* f = &g_open_files[slot];
    uint32_t remaining = f->length - f->cursor;
    uint32_t n = max_len < remaining ? max_len : remaining;
    uint32_t i = 0;
    while (i < n) {
        out[i] = f->buffer[f->cursor + i];
        i = i + 1;
    }
    f->cursor = f->cursor + n;
    return (int) n;
}

int file_object_write(int slot, const uint8_t* data, uint32_t len) {
    open_file* f = &g_open_files[slot];
    uint32_t space = FILE_MAX_SIZE - f->cursor;
    uint32_t n = len < space ? len : space;
    uint32_t i = 0;
    while (i < n) {
        f->buffer[f->cursor + i] = data[i];
        i = i + 1;
    }
    f->cursor = f->cursor + n;
    if (f->cursor > f->length) {
        f->length = f->cursor;
    }
    return (int) n;
}

int64_t file_object_seek(int slot, int64_t offset, int whence) {
    open_file* f = &g_open_files[slot];
    if (f->access == FILE_ACCESS_WRONLY) {
        return -1;
    }
    int64_t base;
    if (whence == 0) {
        base = 0;
    } else if (whence == 1) {
        base = (int64_t) f->cursor;
    } else if (whence == 2) {
        base = (int64_t) f->length;
    } else {
        return -1;
    }
    int64_t new_pos = base + offset;
    if (new_pos < 0 || new_pos > (int64_t) f->length) {
        return -1;
    }
    f->cursor = (uint32_t) new_pos;
    return new_pos;
}

bool file_object_close(int slot) {
    open_file* f = &g_open_files[slot];
    bool ok = true;
    if (f->access != FILE_ACCESS_RDONLY) {
        bool is_system = in_system_mount(f->path);
        char stripped[128];
        if (is_system) {
            strip_system_prefix(stripped, f->path);
            fs_delete_file(stripped);  // overwrite semantics - ok if it didn't exist yet
        }
        ok = vfs_write(f->path, f->buffer, f->length, f->owner_uid);
        if (ok && is_system) {
            // Real Unix "creator becomes owner" - applied for real once
            // the file genuinely exists on disk, not at open() time.
            // caller_uid=0 (root) here deliberately - this is the
            // kernel's own privileged bookkeeping step assigning the
            // FIRST real owner over a just-created file's default
            // owner_uid=0 (Faza I point 5 item 7's own new fs_set_owner
            // gate), not a request from f->owner_uid's own perspective.
            fs_set_owner(stripped, f->owner_uid, 0);
        }
    }
    f->used = false;
    return ok;
}
