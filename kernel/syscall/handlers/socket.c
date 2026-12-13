#include "socket.h"
#include "../user_ptr.h"
#include "../../sched/task.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/socket/socket.h"
#include "../../net/ip/ip.h"
#include "../../net/netdev/netdev.h"
#include "../../net/netdev/netdev.h"
#include "../../net/rtw89/wifi_manager.h"
#include "../../../proc/process.h"
#include "../../net/core/net_core.h"
#include "../../isr/isr.h"

// Fixed blocking bounds (3 syscall args leave no room for a timeout) -
// the same 3000 ticks accept/receive have always used.
#define SOCKET_SYSCALL_TIMEOUT 3000

// sendto/recvfrom (123/124) need more than 3 arguments - the caller
// passes one of these instead. Mirrored by proc/gui_toolkit/socket.h's
// gt_socket_msg. ip is packed the same way syscalls 20/24/122 already
// take it (first octet in the top byte).
typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t len;
    uint32_t ip;    // sendto: destination. recvfrom: filled with the sender.
    uint16_t port;  // same
} socket_msg;

// poll(entries, count, timeout_ticks)'s array element - mirrored by
// proc/gui_toolkit/socket.h's gt_poll_entry.
typedef struct __attribute__((packed)) {
    int32_t handle;
    uint16_t events;   // SOCKET_POLL_IN / SOCKET_POLL_OUT wanted
    uint16_t revents;  // filled in: what is ready (ERR/HUP/NVAL always reported)
} poll_entry;

#define POLL_MAX_ENTRIES 64
#define POLL_MAX_TIMEOUT 360000  // an hour

// Waits until one of the sockets is ready or timeout_ticks pass. Handles
// are resolved again on every round: one closed meanwhile (and its slot
// reused) reads as NVAL, never as someone else's socket.
static int64_t socket_poll(int caller_process, uint64_t user_entries, uint64_t count, uint64_t timeout_ticks) {
    if (count == 0 || count > POLL_MAX_ENTRIES || !user_buf(user_entries, count * sizeof(poll_entry))) {
        return -1;
    }
    poll_entry entries[POLL_MAX_ENTRIES];
    const poll_entry* in = (const poll_entry*) user_entries;
    for (uint64_t i = 0; i < count; i++) {
        entries[i] = in[i];  // copied once: another thread can't change them mid-wait
    }
    if (timeout_ticks > POLL_MAX_TIMEOUT) {
        timeout_ticks = POLL_MAX_TIMEOUT;
    }
    uint64_t start = g_tick_count;
    int ready;
    for (;;) {
        net_poll();
        ready = 0;
        for (uint64_t i = 0; i < count; i++) {
            int slot = object_from_handle(caller_process, entries[i].handle, OBJ_SOCKET, 0);
            uint32_t events = slot < 0 ? SOCKET_POLL_NVAL : socket_events(slot);
            uint32_t wanted = entries[i].events | SOCKET_POLL_ERR | SOCKET_POLL_HUP | SOCKET_POLL_NVAL;
            entries[i].revents = (uint16_t) (events & wanted);
            if (entries[i].revents != 0) {
                ready++;
            }
        }
        if (ready > 0 || g_tick_count - start >= timeout_ticks) {
            break;
        }
        yield();
    }
    poll_entry* out = (poll_entry*) user_entries;
    for (uint64_t i = 0; i < count; i++) {
        out[i].revents = entries[i].revents;
    }
    return ready;
}

// sendto6/recvfrom6 (180/181)'s argument - mirrored by
// proc/gui_toolkit/socket.h's gt_socket_msg6.
typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t len;
    uint8_t addr[16];  // sendto6: destination; recvfrom6: the sender
    uint16_t port;
    uint8_t family;    // recvfrom6: 4 or 6 (an IPv4 sender's address in addr[0..3])
} socket_msg6;

static void unpack_ip(uint32_t packed, uint8_t* out) {
    out[0] = (uint8_t) (packed >> 24);
    out[1] = (uint8_t) (packed >> 16);
    out[2] = (uint8_t) (packed >> 8);
    out[3] = (uint8_t) packed;
}

static uint32_t pack_ip(const uint8_t* ip) {
    return ((uint32_t) ip[0] << 24) | ((uint32_t) ip[1] << 16) | ((uint32_t) ip[2] << 8) | (uint32_t) ip[3];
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
    uint32_t ip;
    uint32_t mask;
    uint32_t gateway;
    uint32_t dns;
} net_config_out;

#define NET_LINK_NONE 0
#define NET_LINK_ETHERNET 1
#define NET_LINK_WIFI 2

typedef struct __attribute__((packed)) {
    uint8_t mac[6];
    uint8_t link;       // NET_LINK_*: the interface traffic goes through
    uint8_t link_up;    // cable plugged in / Wi-Fi associated
    uint8_t from_dhcp;  // addresses from a DHCP lease, not the static fallback
} net_info_out;

bool syscall_socket(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 130) {  // net_config(out): the stack's live addressing (DHCP or fallback)
        net_config_out* out = (net_config_out*) a1;
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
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
    if (num == 162) {  // net_info(out): the active interface, its MAC and link state
        net_info_out* out = (net_info_out*) a1;
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        bool wifi = g_wifi_state == WIFI_STATE_CONNECTED;
        out->link = wifi ? NET_LINK_WIFI : (netdev_eth_present() ? NET_LINK_ETHERNET : NET_LINK_NONE);
        out->link_up = wifi || netdev_eth_link_up();
        for (int i = 0; i < 6; i++) {
            out->mac[i] = 0;
        }
        if (out->link != NET_LINK_NONE) {
            netdev_get_mac(out->mac);
        }
        ensure_ip_configured();
        out->from_dhcp = g_ip_from_dhcp;
        *result = 0;
        return true;
    }
    if (num == 163) {  // net_renew(): a fresh DHCP lease. Root only; the sandbox denies it too.
        int proc = g_tasks[g_current_task].process_index;
        if (proc < 0 || g_processes[proc].uid != 0) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = ip_renew() ? 0 : (uint64_t) -1;
        return true;
    }
    bool ours = (num >= 59 && num <= 63) || (num >= 119 && num <= 124) || (num >= 177 && num <= 182);
    if (!ours) {
        return false;
    }
    *result = (uint64_t) -1;
    int caller_process = g_tasks[g_current_task].process_index;
    if (caller_process < 0) {
        return true;
    }

    // Constructors - no handle argument yet.
    if (num == 59) {  // listen(port): create + bind + listen in one call
        int slot = socket_create_listener((uint16_t) a1, caller_process);
        if (slot >= 0) {
            *result = (uint64_t) (int64_t) grant_socket(caller_process, slot);
        }
        return true;
    }
    if (num == 119) {  // socket(type)
        int slot = socket_create((uint8_t) a1, caller_process);
        if (slot >= 0) {
            *result = (uint64_t) (int64_t) grant_socket(caller_process, slot);
        }
        return true;
    }

    if (num == 177) {  // poll(entries, count, timeout_ticks): sockets ready, 0 on timeout
        *result = (uint64_t) socket_poll(caller_process, a1, a2, a3);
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
        uint8_t remote_ip[4];
        uint16_t remote_port;
        int accepted = socket_accept(slot, SOCKET_SYSCALL_TIMEOUT, &remote_ip[0], &remote_port);
        if (accepted >= 0) {
            *result = (uint64_t) (int64_t) grant_socket(caller_process, accepted);
        } else if (accepted == SOCKET_WOULD_BLOCK) {
            *result = (uint64_t) (int64_t) SOCKET_WOULD_BLOCK;
        }
        return true;
    }
    if (num == 61) {  // send(handle, buf, len)
        if (!user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) (int64_t) socket_send(slot, (const uint8_t*) a2, (uint32_t) a3);
        return true;
    }
    if (num == 62) {  // receive(handle, buf, max_len)
        if (!user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) (int64_t) socket_receive(slot, (uint8_t*) a2, (uint32_t) a3, SOCKET_SYSCALL_TIMEOUT, NULL, NULL);
        return true;
    }
    if (num == 63) {  // close
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (handle_close(caller_process, handle_idx)) {  // the last handle: the socket goes
            socket_close(slot);
            free_object(obj_index);
        }
        *result = 0;
        return true;
    }
    if (num == 120) {  // bind(handle, port)
        *result = socket_bind(slot, (uint16_t) a2) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 121) {  // listen(handle)
        *result = socket_listen(slot) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 122) {  // connect(handle, ip << 16 | port)
        uint8_t ip[4];
        unpack_ip((uint32_t) (a2 >> 16), &ip[0]);
        *result = (uint64_t) (int64_t) socket_connect(slot, &ip[0], (uint16_t) (a2 & 0xFFFF));
        return true;
    }
    if (num == 179) {  // connect6(handle, &{addr[16], port}): TCP over IPv6
        if (!user_buf(a2, 18)) {
            return true;
        }
        uint8_t target[18];
        for (int i = 0; i < 18; i++) {
            target[i] = ((const uint8_t*) a2)[i];  // copied once, then used
        }
        uint16_t port = (uint16_t) (target[16] | (target[17] << 8));
        *result = (uint64_t) (int64_t) socket_connect6(slot, target, port);
        return true;
    }
    if (num == 180 || num == 181) {  // sendto6 / recvfrom6 (handle, msg6)
        if (!user_buf(a2, sizeof(socket_msg6))) {
            return true;
        }
        socket_msg6 m;
        const uint8_t* in = (const uint8_t*) a2;
        for (uint32_t i = 0; i < sizeof(m); i++) {
            ((uint8_t*) &m)[i] = in[i];  // copied once: buf/len checked and used as read
        }
        if (!user_buf(m.buf, m.len)) {
            return true;
        }
        if (num == 180) {
            *result = (uint64_t) (int64_t) socket_sendto6(slot, (const uint8_t*) m.buf, m.len, m.addr, m.port);
            return true;
        }
        uint8_t family = 4;
        uint8_t src[16] = {0};
        uint16_t src_port = 0;
        int n = socket_receive_from(slot, (uint8_t*) m.buf, m.len, SOCKET_SYSCALL_TIMEOUT, &family, src, &src_port);
        socket_msg6* out = (socket_msg6*) a2;
        for (int i = 0; i < 16; i++) {
            out->addr[i] = src[i];
        }
        out->port = src_port;
        out->family = family;
        *result = (uint64_t) (int64_t) n;
        return true;
    }
    if (num == 178) {  // set_nonblocking(handle, on)
        socket_set_nonblocking(slot, a2 != 0);
        *result = 0;
        return true;
    }
    if (num == 182) {  // set_keepalive(handle, seconds)
        *result = socket_set_keepalive(slot, (uint32_t) a2) ? 0 : (uint64_t) -1;
        return true;
    }
    if (!user_ptr(a2)) {
        return true;
    }
    socket_msg* msg = (socket_msg*) a2;  // recvfrom writes the sender back here
    uint64_t msg_buf = msg->buf;  // read once: another thread can't swap it after its check
    uint32_t msg_len = msg->len;
    if (!user_buf(msg_buf, msg_len)) {
        return true;
    }
    if (num == 123) {  // sendto(handle, msg)
        uint8_t ip[4];
        unpack_ip(msg->ip, &ip[0]);
        *result = (uint64_t) (int64_t) socket_sendto(slot, (const uint8_t*) msg_buf, msg_len, &ip[0], msg->port);
        return true;
    }
    // 124: recvfrom(handle, msg)
    uint8_t src_ip[4] = {0, 0, 0, 0};
    uint16_t src_port = 0;
    int n = socket_receive(slot, (uint8_t*) msg_buf, msg_len, SOCKET_SYSCALL_TIMEOUT, &src_ip[0], &src_port);
    msg->ip = pack_ip(&src_ip[0]);
    msg->port = src_port;
    *result = (uint64_t) (int64_t) n;
    return true;
}
