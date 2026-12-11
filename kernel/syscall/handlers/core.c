#include "core.h"
#include "../user_ptr.h"
#include "../../drivers/io/io.h"
#include "../../lib/strings.h"
#include "../../sched/task.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/aio/aio.h"
#include "../../../proc/ipc/socket/socket.h"
#include "../../../proc/ipc/port/port.h"

// 1 print (message + one hex value, tagged with task/process index),
// 13 handle_close (generic across every object type via
// free_object/free_handle), 83/84 handle_grant/handle_grant3 (Faza I
// point 8 - real cross-process handle sharing, generic over any object
// type since it just copies (object_index, rights) into the target's
// own handle table).
bool syscall_core(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 1) {
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        char* s = (char*) a1;
        serial_print(s);
        vga_print(s);
        print_hex(a2);
        // TEMPORARY diagnostic tag for the button_poll self-corruption
        // investigation (see [[project_button_poll_crash_bug]]) - every
        // syscall-1 debug print now also names which task/process made
        // it, so a bad-pointer report can be tied to a specific ring3
        // program instead of just "something, somewhere". Remove once
        // that bug is root-caused.
        // Serial only: the console (and so the Terminal window) shows just
        // the message.
        serial_print(" [task=0x");
        serial_print_hex((uint64_t) g_current_task);
        serial_print(" proc=0x");
        serial_print_hex((uint64_t) g_tasks[g_current_task].process_index);
        serial_print("]");
        new_line();  // ends the line on serial, the console and its scrollback
        *result = 0;
        return true;
    }
    if (num == 13) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        kernel_object* obj = &g_objects[obj_index];
        int rights = g_handle_tables[caller_process][handle_idx].rights;
        // A sandbox handle restricts its holder: closing it would lift the
        // restriction. It lives exactly as long as the process does.
        if (obj->type == OBJ_SANDBOX) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!handle_close(caller_process, handle_idx)) {
            *result = 0;  // another handle still names the object: it stays
            return true;
        }
        if (obj->type == OBJ_COMPLETION_QUEUE) {
            cq_destroy(obj->data_index);  // the queue itself, not just its object entry
        }
        if (obj->type == OBJ_PORT && (rights & RIGHT_RECEIVE) != 0) {
            int slot = port_resolve(obj->data_index);
            if (slot >= 0 && g_ports[slot].owner_process == caller_process) {
                port_destroy(obj->data_index);  // the service closed its port: unregister the name
            }
        }
        if (obj->type == OBJ_SOCKET) {
            socket_close(obj->data_index);  // used to leak the socket slot (and its TCP connection)
        }
        free_object(obj_index);
        *result = 0;
        return true;
    }
    // Real cross-process handle sharing (Faza I point 8) - a fresh
    // process's handle table starts and stays empty (only handle 0 =
    // self, granted automatically by spawn_process()), completely
    // disconnected from its parent's own handles. Generic (works for any
    // object type, not just SharedMemory - syscall 57's own "map into a
    // target's address space" only covers memory specifically): resolve
    // the caller's own handle to (object_index, rights), grant the SAME
    // object into the target task's own process with the SAME rights.
    if (num == 83) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        handle* h = &g_handle_tables[caller_process][handle_idx];
        if (!h->used) {
            *result = (uint64_t) -1;
            return true;
        }
        int target_task_index = (int) a2;
        if (target_task_index < 0 || target_task_index >= MAX_TASKS) {
            *result = (uint64_t) -1;
            return true;
        }
        int target_process = g_tasks[target_task_index].process_index;
        if (target_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int new_handle = alloc_handle(target_process, h->object_index, h->rights);
        *result = new_handle < 0 ? (uint64_t) -1 : (uint64_t) new_handle;
        return true;
    }
    // Atomic 3-handle grant (Faza I point 8's cross-process SharedMemory
    // demo) - three separate syscall 83 calls in a row would leave a
    // real, ring3-observable window (a fresh child scheduled BETWEEN two
    // of the parent's own grant calls sees only a partial grant) since
    // ring3 code is genuinely interruptible between any two `int 0x80`
    // calls even with no explicit yield - this single syscall runs the
    // whole 3-grant sequence under the same interrupt-gate atomicity
    // every syscall already gets, so a waiting child either sees all
    // three handles or none, never a partial set. handle_a -> a1,
    // handle_b/handle_c packed into a2 (high/low 32 bits) since a
    // syscall only carries 3 real argument slots.
    if (num == 84) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int target_task_index = (int) a3;
        if (target_task_index < 0 || target_task_index >= MAX_TASKS) {
            *result = (uint64_t) -1;
            return true;
        }
        int target_process = g_tasks[target_task_index].process_index;
        if (target_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handles[3];
        handles[0] = (int) a1;
        handles[1] = (int) (a2 >> 32);
        handles[2] = (int) (a2 & 0xFFFFFFFF);
        int i = 0;
        while (i < 3) {
            int hi = handles[i];
            if (hi < 0 || hi >= HANDLES_PER_PROCESS || !g_handle_tables[caller_process][hi].used) {
                *result = (uint64_t) -1;
                return true;
            }
            i = i + 1;
        }
        i = 0;
        while (i < 3) {
            handle* h = &g_handle_tables[caller_process][handles[i]];
            if (alloc_handle(target_process, h->object_index, h->rights) < 0) {
                *result = (uint64_t) -1;
                return true;
            }
            i = i + 1;
        }
        *result = 0;
        return true;
    }
    return false;
}
