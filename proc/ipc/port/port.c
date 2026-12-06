// Named service ports - see port.h.

#include "port.h"
#include "../../../kernel/sched/task.h"
#include "../../../kernel/security/sandbox/sandbox.h"

port g_ports[PORT_SLOTS];
static port_call g_port_calls[PORT_CALL_SLOTS];
static uint32_t g_port_sequence;

static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static void copy_bytes(uint8_t* dst, const uint8_t* src, uint32_t len) {
    uint32_t i = 0;
    while (i < len) {
        dst[i] = src[i];
        i = i + 1;
    }
}

static int encode(int slot) {
    return slot + PORT_SLOTS * (int) g_ports[slot].generation;
}

int port_resolve(int encoded) {
    if (encoded < 0) {
        return -1;
    }
    int slot = encoded % PORT_SLOTS;
    if (!g_ports[slot].used || (int) g_ports[slot].generation != encoded / PORT_SLOTS) {
        return -1;
    }
    return slot;
}

static bool valid_name(const char* name) {
    int i = 0;
    while (name[i] != '\0') {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok || i >= PORT_NAME_MAX - 1) {
            return false;
        }
        i = i + 1;
    }
    return i > 0;
}

static bool name_equals(const char* a, const char* b) {
    int i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        i = i + 1;
    }
    return a[i] == b[i];
}

static int find_by_name(const char* name) {
    int i = 0;
    while (i < PORT_SLOTS) {
        if (g_ports[i].used && name_equals(g_ports[i].name, name)) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

static void free_call(port_call* c) {
    c->state = PORT_CALL_FREE;
    c->orphaned = false;
    c->id_generation = c->id_generation + 1;
}

// Wakes a caller with a failure, or just frees the slot if no caller is
// left to wake. Interrupts must be off.
static void fail_call(port_call* c) {
    if (c->orphaned) {
        free_call(c);
        return;
    }
    c->failed = true;
    c->state = PORT_CALL_DONE;
    c->done = true;
}

int port_create(int owner_process, const char* name, uint32_t gate_syscall) {
    if (!valid_name(name)) {
        return -1;
    }
    uint64_t flags = disable_interrupts();
    if (find_by_name(name) >= 0) {
        restore_interrupts(flags);
        return -1;  // first come, first served - and only services can come
    }
    int i = 0;
    while (i < PORT_SLOTS) {
        if (!g_ports[i].used) {
            port* p = &g_ports[i];
            int n = 0;
            while (name[n] != '\0') {
                p->name[n] = name[n];
                n = n + 1;
            }
            p->name[n] = '\0';
            p->owner_process = owner_process;
            p->gate_syscall = gate_syscall;
            p->pending = false;
            p->used = true;
            int encoded = encode(i);
            restore_interrupts(flags);
            return encoded;
        }
        i = i + 1;
    }
    restore_interrupts(flags);
    return -1;
}

int port_lookup(int caller_process, const char* name) {
    uint64_t flags = disable_interrupts();
    int slot = find_by_name(name);
    int result = -1;
    if (slot >= 0) {
        uint32_t gate = g_ports[slot].gate_syscall;
        if (gate == 0 || !sandbox_denies(caller_process, gate)) {
            result = encode(slot);
        }
    }
    restore_interrupts(flags);
    return result;
}

int port_call_sync(int caller_process, int encoded, const uint8_t* request, uint32_t request_len,
                   uint8_t* reply_out, uint32_t reply_max) {
    if (request_len > PORT_MSG_MAX) {
        return -1;
    }
    uint64_t flags = disable_interrupts();
    int slot = port_resolve(encoded);
    if (slot < 0) {
        restore_interrupts(flags);
        return -1;
    }
    port_call* c = NULL;
    int i = 0;
    while (i < PORT_CALL_SLOTS) {
        if (g_port_calls[i].state == PORT_CALL_FREE) {
            c = &g_port_calls[i];
            break;
        }
        i = i + 1;
    }
    if (c == NULL) {
        restore_interrupts(flags);
        return -1;
    }
    copy_bytes(&c->request[0], request, request_len);  // caller's address space is live here
    c->request_len = request_len;
    c->reply_len = 0;
    c->failed = false;
    c->orphaned = false;
    c->done = false;
    c->port_slot = slot;
    c->port_generation = g_ports[slot].generation;
    c->client_process = caller_process;
    g_port_sequence = g_port_sequence + 1;
    c->sequence = g_port_sequence;
    c->state = PORT_CALL_QUEUED;
    g_ports[slot].pending = true;
    restore_interrupts(flags);

    wait_until_true(&c->done);

    flags = disable_interrupts();
    int result = -1;
    if (!c->failed) {
        uint32_t n = c->reply_len < reply_max ? c->reply_len : reply_max;
        copy_bytes(reply_out, &c->reply[0], n);  // back in the caller's address space
        result = (int) n;
    }
    free_call(c);
    restore_interrupts(flags);
    return result;
}

int port_receive(int caller_process, int encoded, uint8_t* buf, uint32_t max_len, uint32_t* call_id_out,
                 int* client_process_out, bool nonblocking) {
    for (;;) {
        uint64_t flags = disable_interrupts();
        int slot = port_resolve(encoded);
        if (slot < 0 || g_ports[slot].owner_process != caller_process) {
            restore_interrupts(flags);
            return -1;
        }
        port_call* oldest = NULL;
        int oldest_index = -1;
        int i = 0;
        while (i < PORT_CALL_SLOTS) {
            port_call* c = &g_port_calls[i];
            if (c->state == PORT_CALL_QUEUED && c->port_slot == slot
                && c->port_generation == g_ports[slot].generation
                && (oldest == NULL || (int32_t) (c->sequence - oldest->sequence) < 0)) {
                oldest = c;
                oldest_index = i;
            }
            i = i + 1;
        }
        if (oldest != NULL) {
            oldest->state = PORT_CALL_TAKEN;
            uint32_t n = oldest->request_len < max_len ? oldest->request_len : max_len;
            copy_bytes(buf, &oldest->request[0], n);  // server's address space is live here
            *call_id_out = (uint32_t) oldest_index | (oldest->id_generation << 8);
            *client_process_out = oldest->client_process;
            restore_interrupts(flags);
            return (int) n;
        }
        // Nothing queued. Clearing the flag and checking happen with
        // interrupts off, so a call queued after this point sets it back
        // and wait_until_true() sees it - no lost wakeup.
        g_ports[slot].pending = false;
        restore_interrupts(flags);
        if (nonblocking) {
            return PORT_RECEIVE_EMPTY;
        }
        wait_until_true(&g_ports[slot].pending);
    }
}

bool port_reply(int caller_process, int encoded, uint32_t call_id, const uint8_t* reply, uint32_t reply_len) {
    if (reply_len > PORT_MSG_MAX) {
        return false;
    }
    uint32_t index = call_id & 0xFF;
    if (index >= PORT_CALL_SLOTS) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    int slot = port_resolve(encoded);
    port_call* c = &g_port_calls[index];
    bool ok = slot >= 0 && g_ports[slot].owner_process == caller_process
        && c->state == PORT_CALL_TAKEN && c->port_slot == slot
        && c->port_generation == g_ports[slot].generation
        && c->id_generation == (call_id >> 8);
    if (ok) {
        if (c->orphaned) {
            free_call(c);  // the caller is gone - nothing to deliver
        } else {
            copy_bytes(&c->reply[0], reply, reply_len);  // server's address space is live here
            c->reply_len = reply_len;
            c->state = PORT_CALL_DONE;
            c->done = true;
        }
    }
    restore_interrupts(flags);
    return ok;
}

// Interrupts must be off.
static void destroy_slot(int slot) {
    int i = 0;
    while (i < PORT_CALL_SLOTS) {
        port_call* c = &g_port_calls[i];
        if ((c->state == PORT_CALL_QUEUED || c->state == PORT_CALL_TAKEN) && c->port_slot == slot
            && c->port_generation == g_ports[slot].generation) {
            fail_call(c);
        }
        i = i + 1;
    }
    g_ports[slot].used = false;
    g_ports[slot].generation = (g_ports[slot].generation + 1) & 0x0FFFFFFF;
    g_ports[slot].pending = true;  // wake any receiver so it sees the port is gone
}

void port_destroy(int encoded) {
    uint64_t flags = disable_interrupts();
    int slot = port_resolve(encoded);
    if (slot >= 0) {
        destroy_slot(slot);
    }
    restore_interrupts(flags);
}

void port_process_exit(int process_index) {
    uint64_t flags = disable_interrupts();
    int i = 0;
    while (i < PORT_SLOTS) {
        if (g_ports[i].used && g_ports[i].owner_process == process_index) {
            destroy_slot(i);
        }
        i = i + 1;
    }
    // Calls this process was making: nobody will ever collect them.
    i = 0;
    while (i < PORT_CALL_SLOTS) {
        port_call* c = &g_port_calls[i];
        if (c->state != PORT_CALL_FREE && c->client_process == process_index) {
            if (c->state == PORT_CALL_TAKEN) {
                c->orphaned = true;  // the server's eventual reply frees it
            } else {
                free_call(c);
            }
        }
        i = i + 1;
    }
    restore_interrupts(flags);
}
