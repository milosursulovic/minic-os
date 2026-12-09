#include "service_port.h"
#include "../user_ptr.h"
#include "../../sched/task.h"
#include "../../services/service_manager.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/port/port.h"

// Mirrored by proc/gui_toolkit/port.h.
typedef struct __attribute__((packed)) {
    uint64_t request;
    uint32_t request_len;
    uint64_t reply;
    uint32_t reply_max;
} port_call_args;

typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t max_len;
    uint32_t call_id;         // out
    int32_t client_process;  // out - kernel-supplied, so a service can trust who is asking
} port_receive_args;

typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t len;
} port_reply_args;

// Copies a ring3 name into a bounded kernel buffer; false if too long.
static bool copy_name(const char* user_name, char* out) {
    if (!user_ptr((uint64_t) user_name)) {
        return false;
    }
    int i = 0;
    while (i < PORT_NAME_MAX) {
        out[i] = user_name[i];
        if (out[i] == '\0') {
            return true;
        }
        i = i + 1;
    }
    return false;
}

static int grant_port(int caller_process, int encoded, int rights) {
    int obj_index = alloc_object(OBJ_PORT, encoded);
    if (obj_index < 0) {
        return -1;
    }
    int handle_idx = alloc_handle(caller_process, obj_index, rights);
    if (handle_idx < 0) {
        free_object(obj_index);
        return -1;
    }
    return handle_idx;
}

bool syscall_service_port(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num < 125 || num > 129) {
        return false;
    }
    *result = (uint64_t) -1;
    int caller_process = g_tasks[g_current_task].process_index;
    if (caller_process < 0) {
        return true;
    }
    if (num == 125) {  // port_create(name, gate_syscall)
        char name[PORT_NAME_MAX];
        if (!copy_name((const char*) a1, name)) {
            return true;
        }
        // Service-manager-run processes may claim any name; any other
        // process only names under "app." (Faza II point 28) - so no app
        // can impersonate a system service like "log" or "net".
        bool app_name = name[0] == 'a' && name[1] == 'p' && name[2] == 'p' && name[3] == '.' && name[4] != '\0';
        if (!service_owns_process(caller_process) && !app_name) {
            return true;
        }
        int encoded = port_create(caller_process, name, (uint32_t) a2);
        if (encoded < 0) {
            return true;
        }
        int handle_idx = grant_port(caller_process, encoded, RIGHT_RECEIVE);
        if (handle_idx < 0) {
            port_destroy(encoded);
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 126) {  // port_connect(name)
        char name[PORT_NAME_MAX];
        if (!copy_name((const char*) a1, name)) {
            return true;
        }
        int encoded = port_lookup(caller_process, name);
        if (encoded >= 0) {
            *result = (uint64_t) (int64_t) grant_port(caller_process, encoded, RIGHT_SEND);
        }
        return true;
    }
    int handle_idx = (int) a1;
    int required = num == 127 ? RIGHT_SEND : RIGHT_RECEIVE;
    int encoded = object_from_handle(caller_process, handle_idx, OBJ_PORT, required);
    if (encoded < 0) {
        return true;
    }
    if (num == 127) {  // port_call(handle, args)
        if (!user_ptr(a2)) {
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        port_call_args args_copy = *(port_call_args*) a2;
        port_call_args* args = &args_copy;
        if (!user_buf(args->request, args->request_len) || !user_buf(args->reply, args->reply_max)) {
            return true;
        }
        *result = (uint64_t) (int64_t) port_call_sync(caller_process, encoded, (const uint8_t*) args->request,
                                              args->request_len, (uint8_t*) args->reply, args->reply_max);
        return true;
    }
    if (num == 128) {  // port_receive(handle, args)
        if (!user_ptr(a2)) {
            return true;
        }
        port_receive_args* args = (port_receive_args*) a2;  // call_id/client_process go back here
        uint64_t buf = args->buf;  // read once: another thread can't swap it after its check
        uint32_t max_len = args->max_len;
        if (!user_buf(buf, max_len)) {
            return true;
        }
        uint32_t call_id = 0;
        int client = -1;
        int n = port_receive(caller_process, encoded, (uint8_t*) buf, max_len, &call_id, &client,
                             a3 != 0);  // a3: nonblocking
        args->call_id = call_id;
        args->client_process = client;
        *result = (uint64_t) (int64_t) n;
        return true;
    }
    // 129: port_reply(handle, call_id, args)
    if (!user_ptr(a3)) {
        return true;
    }
    // Copied once: another thread can't swap a pointer after its check.
    port_reply_args args_copy = *(port_reply_args*) a3;
    port_reply_args* args = &args_copy;
    if (!user_buf(args->buf, args->len)) {
        return true;
    }
    *result = port_reply(caller_process, encoded, (uint32_t) a2, (const uint8_t*) args->buf, args->len) ? 0 : (uint64_t) -1;
    return true;
}
