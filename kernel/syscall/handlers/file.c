#include "file.h"
#include "../user_ptr.h"
#include "../syscall.h"
#include "../../sched/task.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/file/file.h"
#include "../../../proc/process.h"

bool syscall_file(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 44) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        const char* path = syscall_path();  // copied and checked at syscall entry
        int access = (int) a2;
        int slot = file_object_open(path, access, g_processes[caller_process].uid);
        if (slot < 0) {
            // Preserve the real, distinct failure code (-1 not-found/
            // other, -2 permission-denied) through the uint64_t result -
            // proc/posix/posix.h reads it back as (int64_t) to set a real
            // errno instead of guessing.
            *result = (uint64_t) (int64_t) slot;
            return true;
        }
        int obj_index = alloc_object(OBJ_FILE, slot);
        if (obj_index < 0) {
            file_object_close(slot);
            *result = (uint64_t) -1;
            return true;
        }
        int rights = 0;
        if (access != FILE_ACCESS_WRONLY) {
            rights = rights | RIGHT_READ;
        }
        if (access != FILE_ACCESS_RDONLY) {
            rights = rights | RIGHT_WRITE;
        }
        int handle_idx = alloc_handle(caller_process, obj_index, rights);
        if (handle_idx < 0) {
            free_object(obj_index);
            file_object_close(slot);
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 45) {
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
        if (g_objects[obj_index].type != OBJ_FILE) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        if (!user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        uint8_t* buf = (uint8_t*) a2;
        int n = file_object_read(slot, buf, (uint32_t) a3);
        *result = (uint64_t) n;
        return true;
    }
    if (num == 46) {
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
        if ((g_handle_tables[caller_process][handle_idx].rights & RIGHT_WRITE) == 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_FILE) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        if (!user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        uint8_t* data = (uint8_t*) a2;
        int n = file_object_write(slot, data, (uint32_t) a3);
        *result = (uint64_t) n;
        return true;
    }
    if (num == 47) {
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
        if (g_objects[obj_index].type != OBJ_FILE) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        int64_t new_pos = file_object_seek(slot, (int64_t) a2, (int) a3);
        *result = (uint64_t) new_pos;
        return true;
    }
    if (num == 48) {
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
        if (g_objects[obj_index].type != OBJ_FILE) {
            *result = (uint64_t) -1;
            return true;
        }
        int slot = g_objects[obj_index].data_index;
        bool ok = true;
        if (handle_close(caller_process, handle_idx)) {  // the last handle: the open file goes
            ok = file_object_close(slot);
            free_object(obj_index);
        }
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    return false;
}
