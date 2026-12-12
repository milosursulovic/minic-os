#include "vfs.h"
#include "../user_ptr.h"
#include "../syscall.h"
#include "../../fs/vfs/vfs.h"
#include "../../fs/minifs/minifs.h"
#include "../../sched/task.h"
#include "../../../proc/process.h"

typedef struct __attribute__((packed)) {
    char* dir_path;
    int index;
    char* name_out;
    uint32_t* size_out;
    bool* is_dir_out;
} fs_list_args;

typedef struct __attribute__((packed)) {
    char* path;
    uint32_t* size_out;
    bool* is_dir_out;
    uint8_t* owner_uid_out;
    uint8_t* mode_out;
} vfs_stat_args;

// A backend read runs with interrupts off, and a disk read is slow under a
// hypervisor (every port access a VM exit - one vfs_read of a 760KB font
// held the CPU ~850ms): on a backend with vfs_read_at, 4 reads in pieces
// this big and yields between them, so no stretch holds the CPU for much
// more than one piece.
#define READ_AT_PIECE (16u * 1024u)

// [offset, offset + len) of path into buf: the count (short at the end of
// the file) or -1.
static int read_in_pieces(const char* path, uint64_t offset, uint8_t* buf, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        uint32_t piece = len - done < READ_AT_PIECE ? len - done : READ_AT_PIECE;
        int n = vfs_read_at(path, offset + done, buf + done, piece);
        if (n < 0) {
            return -1;
        }
        done += (uint32_t) n;
        if ((uint32_t) n < piece) {
            break;  // end of file
        }
        if (done < len) {
            yield();
        }
    }
    return (int) done;
}

bool syscall_vfs(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    bool known = num == 4 || num == 5 || num == 37 || num == 38 || num == 39 || num == 50 || num == 51 || num == 97
                 || num == 98 || num == 158 || num == 159;
    if (!known) {
        return false;
    }
    // a1 is a pointer for every one of them - a path or an args struct.
    bool bool_result = num == 37 || num == 38 || num == 39 || num == 159;
    if (!user_ptr(a1) || ((num == 4 || num == 5) && !user_buf(a2, a3))) {
        *result = bool_result ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 4) {
        int caller_process = g_tasks[g_current_task].process_index;
        uint8_t caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        const char* path = syscall_path();  // copied and checked at syscall entry
        uint8_t* buf = (uint8_t*) a2;
        uint32_t max_len = a3 > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t) a3;
        int n = vfs_has_read_at(path) ? read_in_pieces(path, 0, buf, max_len) : vfs_read(path, buf, max_len, caller_uid);
        if (n < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) n;
        return true;
    }
    if (num == 5) {
        int caller_process = g_tasks[g_current_task].process_index;
        uint8_t caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        const char* path = syscall_path();  // copied and checked at syscall entry
        uint8_t* buf = (uint8_t*) a2;
        bool ok = vfs_write(path, buf, (uint32_t) a3, caller_uid);
        if (!ok) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = a3;
        return true;
    }
    if (num == 37) {
        // Routed through the VFS now (was a direct fs_list_entry call) so
        // a caller navigating from dir_path == "" sees the real mount
        // table (system/devices/processes) as the true namespace root,
        // not just a raw MiniFS listing - see kernel/fs/vfs/vfs.c's
        // vfs_list_entry().
        // Copied once: another thread can't swap a pointer after its check.
        fs_list_args args_copy = *(fs_list_args*) a1;
        fs_list_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->name_out)
            || !user_ptr((uint64_t) args->size_out) || !user_ptr((uint64_t) args->is_dir_out)) {
            *result = 0;
            return true;
        }
        bool ok = vfs_list_entry(syscall_path(), args->index, args->name_out,
                                  args->size_out, args->is_dir_out);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 38) {
        const char* path = syscall_path();  // copied and checked at syscall entry
        bool ok = fs_delete_file(path);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 39) {
        const char* path = syscall_path();  // copied and checked at syscall entry
        bool ok = fs_create_dir(path);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 50) {
        int caller_process = g_tasks[g_current_task].process_index;
        uint8_t caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        const char* path = syscall_path();  // copied and checked at syscall entry
        bool ok = fs_set_owner(path, (uint8_t) a2, caller_uid);
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 51) {
        int caller_process = g_tasks[g_current_task].process_index;
        uint8_t caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        const char* path = syscall_path();  // copied and checked at syscall entry
        bool ok = fs_set_mode(path, (uint8_t) a2, caller_uid);
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 97) {
        // Copied once: another thread can't swap a pointer after its check.
        vfs_stat_args args_copy = *(vfs_stat_args*) a1;
        vfs_stat_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->size_out)
            || !user_ptr((uint64_t) args->is_dir_out) || !user_ptr((uint64_t) args->owner_uid_out)
            || !user_ptr((uint64_t) args->mode_out)) {
            *result = (uint64_t) -1;
            return true;
        }
        bool ok = vfs_stat(syscall_path(), args->size_out, args->is_dir_out,
                            args->owner_uid_out, args->mode_out);
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 158) {
        // vfs_mkdir(path) - a folder on any mount that has them (MiniFS,
        // FAT32, ext2), unlike syscall 39's raw MiniFS-relative one.
        *result = vfs_mkdir(syscall_path()) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 159) {
        // vfs_writable(path) - 1 if path's mount takes writes, else 0.
        *result = vfs_is_writable(syscall_path()) ? 1 : 0;
        return true;
    }
    if (num == 98) {
        int caller_process = g_tasks[g_current_task].process_index;
        uint8_t caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        const char* path = syscall_path();  // copied and checked at syscall entry
        bool ok = vfs_delete(path, caller_uid);
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    return false;
}
