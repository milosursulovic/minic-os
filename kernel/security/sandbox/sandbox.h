#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../manifest/manifest.h"

// Generalized capability-based sandbox (Faza I point 14, item 17) -
// directly generalizes item 14's own earlier RTC-driver isolation
// precedent (kernel/drivers/io_port_range/ + OBJ_IO_PORT_RANGE): a
// per-object predicate table gates a class of operations, checked by the
// syscall dispatcher before any handler runs.
//
// One real design inversion from every other OBJ_* type in this
// codebase, worth stating plainly: everywhere else, a handle's RIGHT_*
// bits GRANT permission - possessing the handle lets you do more. Here,
// possessing an OBJ_SANDBOX handle instead RESTRICTS - a process with NO
// such handle is unrestricted (today's existing, unchanged behavior); one
// that HOLDS the handle is denied whatever syscalls the referenced
// policy's bitmap marks. No RIGHT_* bits are used on this handle type -
// possession alone is the restriction.
//
// Automatically granted (see proc/process.c's spawn_process_from_path()
// and kernel/syscall/handlers/process.c's spawn_builtin, syscall 11) to
// every executable that passes exec_sign.h's signature check - real
// least-privilege-by-default for anything loaded from writable storage.
// Builtins (kmain.c's own trusted, unsigned spawn_process() calls) never
// get one - unrestricted, same as before this item existed.

#pragma GCC visibility push(hidden)

#define SANDBOX_POLICY_SLOTS 8

#define SANDBOX_SYSCALL_WORDS 4
#define SANDBOX_SYSCALL_LIMIT (SANDBOX_SYSCALL_WORDS * 64)

typedef struct {
    bool used;
    // Bit (N % 64) of word N / 64 = syscall N denied. Covers every
    // syscall number below SANDBOX_SYSCALL_LIMIT; a sandboxed process
    // asking for anything at or above it is always refused (fail closed -
    // real bug fixed 2026-12-06: this used to be two words, 0-127, so
    // every syscall from 128 up was silently undeniable).
    uint64_t denied[SANDBOX_SYSCALL_WORDS];
    // Manifest policies (Faza I point 14): when restrict_paths is set,
    // every path-taking syscall is refused unless its path lies under one
    // of prefixes[] (none declared = no file access at all).
    bool restrict_paths;
    int prefix_count;
    char prefixes[MANIFEST_MAX_PREFIXES][MANIFEST_PREFIX_MAX];
} sandbox_policy;

extern sandbox_policy g_sandbox_policies[SANDBOX_POLICY_SLOTS];

int sandbox_policy_create(uint64_t denied_low, uint64_t denied_high);
// The least-privilege policy for a program carrying this manifest. -1 if
// no policy slot is free (callers must then refuse to run the program).
int sandbox_policy_from_manifest(const app_manifest* manifest);
// Releases a policy slot - when its OBJ_SANDBOX holder exits.
void sandbox_policy_free(int slot);
// Gives process_index an OBJ_SANDBOX handle on policy_slot. False if no
// object/handle slot is free (the policy is then still the caller's).
bool sandbox_grant(int process_index, int policy_slot);
// Copies every sandbox policy parent_process holds onto child_process, so
// a child is always at least as restricted as whoever created it (spawn
// and fork alike) - restrictions stack, they can't be shed by spawning.
// False if any copy couldn't be made: the caller must not run the child.
bool sandbox_inherit(int child_process, int parent_process);
// True if process_index's sandbox restricts paths and path - the syscall's
// path, already copied into the kernel (syscall_path()), of the given
// SYSCALL_PATH_* kind - lies outside every allowed prefix. Checked
// once, in syscall_dispatch(), right after sandbox_denies().
bool sandbox_path_denied(int process_index, int kind, const char* path);

// True if `process_index` holds an OBJ_SANDBOX handle whose policy denies
// `syscall_num`. False (unrestricted) for a process holding no such
// handle, or for an invalid process_index (kernel-only tasks - process
// pool.
bool sandbox_denies(int process_index, uint64_t syscall_num);

// The default policy granted to every signature-verified executable:
// denies the syscalls that let a sandboxed program escalate/spread -
// spawn another process from a path (6), spawn a builtin (11), register
// a new service (14), change its own uid (49), fork (95), and raw port
// I/O (99). Everything else (files, windows, channels, its own memory,
// normal execution) stays fully available - this is a deliberately
// narrow, concrete first policy, not a general policy-authoring system.
uint64_t sandbox_default_denied_low(void);
uint64_t sandbox_default_denied_high(void);

#pragma GCC visibility pop
