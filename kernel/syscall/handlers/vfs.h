#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Raw path-based VFS/MiniFS operations - 4/5 (vfs_read/write), 37
// (fs_list), 38/39 (fs_delete/mkdir), 50/51 (fs_set_owner/mode).
bool syscall_vfs(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
