#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

uint64_t syscall_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3);

// Which argument of a path-taking syscall holds its path, and in which
// form. MINIFS paths are relative to MiniFS's own root, which the VFS
// mounts at /system.
#define SYSCALL_PATH_NONE 0
#define SYSCALL_PATH_A1 1         // a1 is the path
#define SYSCALL_PATH_A1_STRUCT 2  // a1 points at a struct whose first field is the path
#define SYSCALL_PATH_MINIFS 3     // a1 is a MiniFS-relative path
int syscall_path_kind(uint64_t num);

// The current path-taking syscall's path, copied out of the process once
// at syscall entry (task.syscall_path) - what the sandbox checked is
// exactly what the handler uses: another thread rewriting the string in
// user memory afterwards changes nothing. Handlers of every syscall
// syscall_path_kind() names read their path only from here.
const char* syscall_path(void);

#pragma GCC visibility pop
