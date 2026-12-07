#pragma once
#include "core.h"

// Raw path-based VFS/MiniFS operations - syscalls 4, 5, 37, 38, 39, 40.
// One-shot open+op+close, unlike proc/gui_toolkit/file.h's real
// persistent file objects. Split out of the former single gui_toolkit.h.

typedef struct __attribute__((packed)) {
    char* dir_path;
    int index;
    char* name_out;
    uint32_t* size_out;
    bool* is_dir_out;
} gt_fs_list_args;

typedef struct __attribute__((packed)) {
    uint32_t* total_frames_out;
    uint32_t* free_frames_out;
    uint32_t* disk_file_count_out;
} gt_sys_info_args;

typedef struct __attribute__((packed)) {
    char* path;
    uint32_t* size_out;
    bool* is_dir_out;
    uint8_t* owner_uid_out;
    uint8_t* mode_out;
} gt_vfs_stat_args;

// Lists one entry (0..MINIFS_MAX_FILES-1) of dir_path ("" = /system
// root). Returns false past the last used slot or an unresolvable
// dir_path - same as fs_list_entry (kernel/fs/minifs.c), which this wraps
// via syscall 37.
static __attribute__((unused)) bool gt_fs_list(char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out) {
    gt_fs_list_args args;
    args.dir_path = dir_path;
    args.index = index;
    args.name_out = name_out;
    args.size_out = size_out;
    args.is_dir_out = is_dir_out;
    return gt_syscall(37, (uint64_t) &args, 0, 0) != 0;
}

// Flat removal (no child-cascade check on a directory) - wraps
// fs_delete_file via syscall 38.
static __attribute__((unused)) bool gt_fs_delete(char* path) {
    return gt_syscall(38, (uint64_t) path, 0, 0) != 0;
}

// Wraps fs_create_dir via syscall 39.
static __attribute__((unused)) bool gt_fs_mkdir(char* path) {
    return gt_syscall(39, (uint64_t) path, 0, 0) != 0;
}

// Wraps syscall 5 (vfs_write) - create-only-fails-if-exists, same as
// every other vfs_write caller (cmd_mkfile, install, ...).
static __attribute__((unused)) bool gt_vfs_write(char* path, uint8_t* data, uint32_t len) {
    return gt_syscall(5, (uint64_t) path, (uint64_t) data, (uint64_t) len) != (uint64_t) -1;
}

// Wraps syscall 4 (vfs_read) - same raw (path, buf, max_len) shape as
// ring3prog.c's own direct do_syscall(4, ...) call. Returns bytes read,
// -1 (not found) or -2 (too big for max_len).
static __attribute__((unused)) int gt_vfs_read(char* path, uint8_t* buf, uint32_t max_len) {
    return (int) gt_syscall(4, (uint64_t) path, (uint64_t) buf, (uint64_t) max_len);
}

// Wraps syscall 40 - live kernel stats (frame allocator + MiniFS
// superblock), read straight from kernel globals, no caching.
static __attribute__((unused)) bool gt_sys_info(uint32_t* total_frames_out, uint32_t* free_frames_out, uint32_t* disk_file_count_out) {
    gt_sys_info_args args;
    args.total_frames_out = total_frames_out;
    args.free_frames_out = free_frames_out;
    args.disk_file_count_out = disk_file_count_out;
    return gt_syscall(40, (uint64_t) &args, 0, 0) == 0;
}

// Real POSIX stat()/unlink() backing (Faza I point 13, item 11) - wraps
// syscalls 97/98. Unlike gt_fs_delete/gt_fs_mkdir above (bare MiniFS-
// relative paths, raw ops that bypass VFS prefix routing), these take a
// real VFS-absolute path (e.g. "/system/foo.mfs"), same convention
// gt_file_open/gt_vfs_read/gt_vfs_write already use.
static __attribute__((unused)) bool gt_vfs_stat(char* path, uint32_t* size_out, bool* is_dir_out, uint8_t* owner_uid_out, uint8_t* mode_out) {
    gt_vfs_stat_args args;
    args.path = path;
    args.size_out = size_out;
    args.is_dir_out = is_dir_out;
    args.owner_uid_out = owner_uid_out;
    args.mode_out = mode_out;
    return gt_syscall(97, (uint64_t) &args, 0, 0) == 0;
}

// Wraps syscall 158 - a folder at a VFS-absolute path on any mount that
// has folders (MiniFS, FAT32, ext2).
static __attribute__((unused)) bool gt_vfs_mkdir(const char* path) {
    return gt_syscall(158, (uint64_t) path, 0, 0) == 0;
}

// Wraps syscall 159 - whether path's mount accepts writes at all.
static __attribute__((unused)) bool gt_vfs_writable(const char* path) {
    return gt_syscall(159, (uint64_t) path, 0, 0) == 1;
}

static __attribute__((unused)) bool gt_vfs_unlink(char* path) {
    return gt_syscall(98, (uint64_t) path, 0, 0) == 0;
}
