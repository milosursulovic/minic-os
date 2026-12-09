#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../kernel/mm/mmap/mmap.h"
#include "../kernel/security/manifest/manifest.h"

#pragma GCC visibility push(hidden)

// 6 processes are already spawned at boot (test_prog, init, desktop_shell,
// terminal, file_manager, settings - see kmain.c), so this needs at least
// 6 plus real headroom (not another exact-fit) for the shell's own
// "spawn"/"install" demo commands.
#define MAX_PROCESSES 16
#define PROCESS_NAME_MAX 16

// Per-process environment (Faza I point 3) - a small fixed table of
// KEY=VALUE strings, copied parent -> child at spawn_process()/fork().
#define ENV_MAX_VARS 16
#define ENV_KEY_MAX 32     // including the terminating NUL
#define ENV_VALUE_MAX 96   // including the terminating NUL

typedef struct {
    bool used;
    char key[ENV_KEY_MAX];
    char value[ENV_VALUE_MAX];
} env_var;

typedef struct {
    bool used;
    // Unique for the whole boot, never reused - unlike the slot index,
    // which a later process takes over once this one exits. "Is the
    // process I started still running?" must ask by pid.
    uint32_t pid;
    char name[PROCESS_NAME_MAX];  // what Task Manager shows; set by whoever spawned it
    // init and the desktop shell: process_kill (syscall 147) refuses
    // them - ending either takes the whole session down with it.
    bool critical;
    uint64_t cr3;
    int task_index;
    // Defaults to 0 (root) for every process - see kernel/syscall/syscall.c
    // syscall 49 (sys_setuid), a real but deliberately unhardened test/demo
    // primitive for now (any process can change its own uid arbitrarily).
    // Real per-file enforcement lives in proc/ipc/file/file.c.
    uint8_t uid;
    // The main thread's top stack page. ustack_main: it is the growable
    // reserve at USTACK_MAIN_TOP_PAGE; else a fixed stack the spawner
    // placed. Threads (syscall 71) share this process's cr3, each with its
    // own growable stack in a slot - bit n of ustack_thread_slots = slot n
    // taken. See kernel/mm/ustack/ustack.h.
    uint64_t main_stack_vaddr;
    bool ustack_main;
    uint64_t ustack_thread_slots;
    env_var env[ENV_MAX_VARS];
    mem_region regions[MEM_MAX_REGIONS];  // Memory.map regions - see kernel/mm/mmap/mmap.h
} process;

extern process g_processes[MAX_PROCESSES];
extern int g_process_count;

// A fresh pid for a process being registered (called with interrupts off).
uint32_t process_next_pid(void);
// True while a process with this pid exists.
bool process_pid_alive(uint32_t pid);
// The slot of the running process with this pid, or -1.
int process_index_of_pid(uint32_t pid);
// Sets a process's display name (truncated to PROCESS_NAME_MAX - 1).
void process_set_name(int process_index, const char* name);

void process_entry_trampoline(void);
// sandboxed: Faza I point 14, item 17 - true atomically grants the new
// process an OBJ_SANDBOX handle (kernel/security/sandbox/) with the
// default-deny policy, inside the same disable_interrupts()-protected
// registration section as the self-handle grant (closes the same class
// of "schedulable before fully wired up" race this file's own comment
// already documents for process_index). Every existing trusted builtin
// call site passes false, unchanged from before this item existed.
// manifest (Faza I point 14): with sandboxed, the policy is built from
// this manifest instead of the default one; NULL = default. Whatever the
// spawning process's own sandbox policies are, the child inherits copies
// of them too - and if any policy can't be granted, nothing runs (-1).
int spawn_process(uint8_t* image_start, uint8_t* image_end, uint64_t load_vaddr, uint64_t stack_vaddr, bool sandboxed,
                  const app_manifest* manifest);
// Same, with stack_pages pages of main-thread stack: stack_vaddr stays
// the top page, the rest are mapped below it (spawn_process() maps just
// the one - the unmapped page under it is the guard ring3prog's stack
// test relies on). stack_vaddr = SPAWN_STACK_GROWABLE instead puts the
// main stack in the 8MB growable reserve (kernel/mm/ustack/ustack.h;
// stack_pages is then ignored) - what every app gets, so the image can be
// as big as it needs.
#define SPAWN_STACK_GROWABLE 0
int spawn_process_with_stack(uint8_t* image_start, uint8_t* image_end, uint64_t load_vaddr, uint64_t stack_vaddr,
                             uint32_t stack_pages, bool sandboxed, const app_manifest* manifest);
// Frees every handle the process holds and the objects behind them
// (including sandbox policies) - process exit, and aborted spawns/forks.
void process_release_handles(int process_index);
// Ends a process from anywhere - its own exit, a fatal fault in its
// ring3 code, or the service manager stopping it: every one of its
// threads stops being schedulable and every resource it holds is
// released. If the caller is one of its threads it must yield() right
// after and never return to ring3.
void process_terminate(int process_index);
// If the current task's fault_kill is set (a syscall of it faulted on a
// user buffer - see kernel/isr/isr.c's stand_in_user_page()), its process
// is terminated here and this call never returns. Called wherever the
// kernel is about to go back to ring3 - syscall exit, interrupt return.
void process_kill_if_faulted(void);
// The biggest signed program file spawn_process_from_path() loads (the
// flat image includes its zero-filled .bss). Read into a kalloc buffer
// sized to the file, so this only bounds a transient kernel-heap use.
#define PROCESS_IMAGE_MAX (4 * 1024 * 1024)
// stack_pages: as spawn_process_with_stack() (1 = the classic single page).
int spawn_process_from_path(const char* path, uint64_t load_vaddr, uint64_t stack_vaddr, uint32_t stack_pages);

// Replaces child's whole environment with a copy of parent's (parent < 0
// = no parent process, e.g. spawned by the kernel itself: empty env).
void env_inherit(int child_process, int parent_process);
// Copies key's value into out (NUL-terminated); returns its length, or
// -1 if unset or it doesn't fit in out_len.
int env_get(int process_index, const char* key, char* out, uint32_t out_len);
// value == NULL unsets key. False on a malformed key (empty, contains '=',
// too long), an over-long value, or a full table.
bool env_set(int process_index, const char* key, const char* value);
// Writes the index-th set variable as "KEY=VALUE" into out; returns its
// length, or -1 past the last one / if it doesn't fit.
int env_entry(int process_index, int index, char* out, uint32_t out_len);

#pragma GCC visibility pop
