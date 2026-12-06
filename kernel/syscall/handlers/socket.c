#include "socket.h"
#include "../../sched/task.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/socket/socket.h"
#include "../../net/ip/ip.h"

// Fixed blocking bounds (3 syscall args leave no room for a timeout) -
// the same 3000 ticks accept/receive have always used.
#define SOCKET_SYSCALL_TIMEOUT 3000

// sendto/recvfrom (123/124) need more than 3 arguments - the caller
// passes one of these instead. Mirrored by proc/gui_toolkit/socket.h's
// gt_socket_msg. ip is packed the same way syscalls 20/24/122 already
// take it (first octet in the top byte).
typedef struct __attribute__((packed)) {
    u64 buf;
    u32 len;
    u32 ip;    // sendto: destination. recvfrom: filled with the sender.
    u16 port;  // same
} socket_msg;

static void unpack_ip(u32 packed, u8* out) {
    out[0] = (u8) (packed >> 24);
    out[1] = (u8) (packed >> 16);
    out[2] = (u8) (packed >> 8);
    out[3] = (u8) packed;
}

static u32 pack_ip(const u8* ip) {
    return ((u32) ip[0] << 24) | ((u32) ip[1] << 16) | ((u32) ip[2] << 8) | (u32) ip[3];
}

// New Socket object + handle for slot, or -1 (slot released on failure).
static int grant_socket(int caller_process, int slot) {
    int obj_index = alloc_object(OBJ_SOCKET, slot);
    if (obj_index < 0) {
        socket_close(slot);
        return -1;
    }
    int handle_idx = alloc_handle(caller_process, obj_index, RIGHT_SEND | RIGHT_RECEIVE);
    if (handle_idx < 0) {
        free_object(obj_index);
        socket_close(slot);
        return -1;
    }
    return handle_idx;
}

// Syscall 130's output - mirrored by proc/gui_toolkit/socket.h.
typedef struct __attribute__((packed)) {
    u32 ip;
    u32 mask;
    u32 gateway;
    u32 dns;
} net_config_out;

bool syscall_socket(u64 num, u64 a1, u64 a2, u64 a3, u64* result) {
    if (num == 130) {  // net_config(out): the stack's live addressing (DHCP or fallback)
        net_config_out* out = (net_config_out*) a1;
        if (out == NULL) {
            *result = (u64) -1;
            return true;
        }
        ensure_ip_configured();
        out->ip = pack_ip(&g_my_ip[0]);
        out->mask = pack_ip(&g_subnet_mask[0]);
        out->gateway = pack_ip(&g_gateway_ip[0]);
        out->dns = pack_ip(&g_dns_server_ip[0]);
        *result = 0;
        return true;
    }
    bool ours = (num >= 59 && num <= 63) || (num >= 119 && num <= 124);
    if (!ours) {
        return false;
    }
    *result = (u64) -1;
    int caller_process = g_tasks[g_current_task].process_index;
    if (caller_process < 0) {
        return true;
    }

    // Constructors - no handle argument yet.
    if (num == 59) {  // listen(port): create + bind + listen in one call
        int slot = socket_create_listener((u16) a1);
        if (slot >= 0) {
            *result = (u64) (i64) grant_socket(caller_process, slot);
        }
        return true;
    }
    if (num == 119) {  // socket(type)
        int slot = socket_create((u8) a1);
        if (slot >= 0) {
            *result = (u64) (i64) grant_socket(caller_process, slot);
        }
        return true;
    }

    int handle_idx = (int) a1;
    int required = 0;
    if (num == 60 || num == 62 || num == 124) {
        required = RIGHT_RECEIVE;
    } else if (num == 61 || num == 122 || num == 123) {
        required = RIGHT_SEND;
    }
    int slot = object_from_handle(caller_process, handle_idx, OBJ_SOCKET, required);
    if (slot < 0) {
        return true;
    }

    if (num == 60) {  // accept
        u8 remote_ip[4];
        u16 remote_port;
        int accepted = socket_accept(slot, SOCKET_SYSCALL_TIMEOUT, &remote_ip[0], &remote_port);
        if (accepted >= 0) {
            *result = (u64) (i64) grant_socket(caller_process, accepted);
        }
        return true;
    }
    if (num == 61) {  // send(handle, buf, len)
        *result = (u64) (i64) socket_send(slot, (const u8*) a2, (u32) a3);
        return true;
    }
    if (num == 62) {  // receive(handle, buf, max_len)
        *result = (u64) (i64) socket_receive(slot, (u8*) a2, (u32) a3, SOCKET_SYSCALL_TIMEOUT, NULL, NULL);
        return true;
    }
    if (num == 63) {  // close
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        socket_close(slot);
        free_object(obj_index);
        free_handle(caller_process, handle_idx);
        *result = 0;
        return true;
    }
    if (num == 120) {  // bind(handle, port)
        *result = socket_bind(slot, (u16) a2) ? 0 : (u64) -1;
        return true;
    }
    if (num == 121) {  // listen(handle)
        *result = socket_listen(slot) ? 0 : (u64) -1;
        return true;
    }
    if (num == 122) {  // connect(handle, ip << 16 | port)
        u8 ip[4];
        unpack_ip((u32) (a2 >> 16), &ip[0]);
        *result = socket_connect(slot, &ip[0], (u16) (a2 & 0xFFFF)) ? 0 : (u64) -1;
        return true;
    }
    socket_msg* msg = (socket_msg*) a2;
    if (msg == NULL) {
        return true;
    }
    if (num == 123) {  // sendto(handle, msg)
        u8 ip[4];
        unpack_ip(msg->ip, &ip[0]);
        *result = (u64) (i64) socket_sendto(slot, (const u8*) msg->buf, msg->len, &ip[0], msg->port);
        return true;
    }
    // 124: recvfrom(handle, msg)
    u8 src_ip[4] = {0, 0, 0, 0};
    u16 src_port = 0;
    int n = socket_receive(slot, (u8*) msg->buf, msg->len, SOCKET_SYSCALL_TIMEOUT, &src_ip[0], &src_port);
    msg->ip = pack_ip(&src_ip[0]);
    msg->port = src_port;
    *result = (u64) (i64) n;
    return true;
}
