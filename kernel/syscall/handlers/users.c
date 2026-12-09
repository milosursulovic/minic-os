#include "users.h"
#include "../user_ptr.h"
#include "../../security/users/users.h"

typedef struct __attribute__((packed)) {
    char* name_out;
    uint8_t* gid_out;
} user_lookup_args;

bool syscall_users(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a3;
    if (num == 93) {
        uint8_t uid = (uint8_t) a1;
        if (!user_ptr(a2)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        user_lookup_args args_copy = *(user_lookup_args*) a2;
        user_lookup_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->name_out) || !user_ptr((uint64_t) args->gid_out)) {
            *result = (uint64_t) -1;
            return true;
        }
        user_account account;
        if (!user_lookup_by_uid(uid, &account)) {
            *result = (uint64_t) -1;
            return true;
        }
        int i = 0;
        while (account.username[i] != '\0') {
            args->name_out[i] = account.username[i];
            i = i + 1;
        }
        args->name_out[i] = '\0';
        *args->gid_out = account.primary_gid;
        *result = 0;
        return true;
    }
    return false;
}
