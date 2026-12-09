#include "service_manager.h"
#include "../user_ptr.h"
#include "../../services/service_manager.h"

typedef struct __attribute__((packed)) {
    int index;
    char* name_out;
    uint32_t* flags_out;
    uint32_t* restart_count_out;
} service_list_args;

bool syscall_service_manager(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a2;
    (void) a3;
    if (num == 65) {
        if (!user_ptr(a1)) {
            *result = 0;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        service_list_args args_copy = *(service_list_args*) a1;
        service_list_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->name_out) || !user_ptr((uint64_t) args->flags_out)
            || !user_ptr((uint64_t) args->restart_count_out)) {
            *result = 0;
            return true;
        }
        bool ok = service_list_entry(args->index, args->name_out, args->flags_out, args->restart_count_out);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 66) {
        if (!user_ptr(a1)) {
            *result = 0;
            return true;
        }
        char* name = (char*) a1;
        bool ok = service_start(name);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 67) {
        if (!user_ptr(a1)) {
            *result = 0;
            return true;
        }
        char* name = (char*) a1;
        bool ok = service_stop(name);
        *result = (uint64_t) ok;
        return true;
    }
    if (num == 68) {
        if (!user_ptr(a1)) {
            *result = 0;
            return true;
        }
        char* name = (char*) a1;
        bool ok = service_restart(name);
        *result = (uint64_t) ok;
        return true;
    }
    return false;
}
