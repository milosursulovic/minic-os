#include "directory.h"
#include "../user_ptr.h"
#include "../syscall.h"
#include "../../sched/task.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/directory/directory.h"

typedef struct __attribute__((packed)) {
    char* name_out;
    uint32_t* size_out;
    bool* is_dir_out;
} directory_read_args;

bool syscall_directory(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a3;
    if (num == 87) {
        // directory_open - Faza I point 2 item 5. Same open->alloc_object->
        // alloc_handle shape as syscall 44 (file_object_open).
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        const char* dir_path = syscall_path();  // copied and checked at syscall entry
        int slot = directory_object_open(dir_path);
        if (slot < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = alloc_object(OBJ_DIRECTORY, slot);
        if (obj_index < 0) {
            directory_object_close(slot);
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = alloc_handle(caller_process, obj_index, RIGHT_READ);
        if (handle_idx < 0) {
            free_object(obj_index);
            directory_object_close(slot);
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 88) {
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
        if ((g_handle_tables[caller_process][handle_idx].rights & RIGHT_READ) == 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_DIRECTORY) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        if (!user_ptr(a2)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        directory_read_args args_copy = *(directory_read_args*) a2;
        directory_read_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->name_out) || !user_ptr((uint64_t) args->size_out)
            || !user_ptr((uint64_t) args->is_dir_out)) {
            *result = (uint64_t) -1;
            return true;
        }
        bool ok = directory_object_read_next(slot, args->name_out, args->size_out, args->is_dir_out);
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 89) {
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
        if (g_objects[obj_index].type != OBJ_DIRECTORY) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        bool ok = true;
        if (handle_close(caller_process, handle_idx)) {  // the last handle: the open file goes
            ok = directory_object_close(slot);
            free_object(obj_index);
        }
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    return false;
}
