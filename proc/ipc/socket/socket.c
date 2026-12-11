#include "socket.h"
#include "../../../kernel/net/tcp/tcp.h"
#include "../../../kernel/net/udp/udp.h"
#include "../../../kernel/net/core/net_core.h"
#include "../../../kernel/lib/rand.h"
#include "../../../kernel/isr/isr.h"
#include "../../../kernel/sched/task.h"

socket_entry g_sockets[SOCKET_SLOTS];

// Unbound datagram sockets get a random port from the IANA dynamic range
// (RFC 6056): a sequential one let anyone predict the next query's source
// port - half of what stops a spoofed DNS reply (RFC 5452).
#define SOCKET_PRIVILEGED_PORTS 1024  // a program may not bind below this (the kernel may)
#define SOCKET_EPHEMERAL_BASE 49152
#define SOCKET_EPHEMERAL_COUNT 16384

#define CONNECT_TIMEOUT 1600   // the SYN's own retries end it first
#define UDP_QUEUE_LEN 4        // datagrams waiting per socket; more are dropped
// Received datagrams up to 4096 bytes (EDNS's usual size): bigger than one
// frame, since net_core reassembles IPv4 fragments. Sending stays within
// one frame (UDP_MAX_PAYLOAD).
#define UDP_RECEIVE_MAX 4096

typedef struct {
    uint16_t len;
    uint8_t family;      // 4 or 6
    uint8_t src_ip[16];  // 4 bytes used for IPv4
    uint16_t src_port;
    uint8_t data[UDP_RECEIVE_MAX];
} queued_datagram;

static queued_datagram g_udp_queue[SOCKET_SLOTS][UDP_QUEUE_LEN];
static uint8_t g_udp_head[SOCKET_SLOTS];
static uint8_t g_udp_count[SOCKET_SLOTS];

static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static bool valid_slot(int slot) {
    return slot >= 0 && slot < SOCKET_SLOTS && g_sockets[slot].used;
}

static bool port_in_use(uint8_t type, uint16_t port) {
    for (int i = 0; i < SOCKET_SLOTS; i++) {
        if (g_sockets[i].used && g_sockets[i].type == type && g_sockets[i].local_port == port) {
            return true;
        }
    }
    return false;
}

// Interrupts off: two tasks allocating at once must not get the same slot.
// A process holds at most SOCKET_PER_PROCESS of them, so one program can't
// take every socket (and TCP connection) from the rest of the system.
static int alloc_slot(uint8_t type, uint8_t state, int owner) {
    uint64_t flags = disable_interrupts();
    if (owner >= 0) {
        int held = 0;
        for (int i = 0; i < SOCKET_SLOTS; i++) {
            if (g_sockets[i].used && g_sockets[i].owner == owner) {
                held++;
            }
        }
        if (held >= SOCKET_PER_PROCESS) {
            restore_interrupts(flags);
            return -1;
        }
    }
    for (int i = 0; i < SOCKET_SLOTS; i++) {
        if (!g_sockets[i].used) {
            socket_entry* s = &g_sockets[i];
            s->used = true;
            s->generation++;
            s->type = type;
            s->state = state;
            s->nonblocking = false;
            s->owner = owner;
            s->conn = -1;
            s->listener = -1;
            s->local_port = 0;
            s->has_peer = false;
            s->peer_family = 4;
            s->peer_port = 0;
            g_udp_head[i] = 0;
            g_udp_count[i] = 0;
            restore_interrupts(flags);
            return i;
        }
    }
    restore_interrupts(flags);
    return -1;
}

static void copy_ip(uint8_t* dst, const uint8_t* src) {
    for (int i = 0; i < 4; i++) {
        dst[i] = src[i];
    }
}

// Waits (polling the network) until the socket has one of `events`, or
// timeout. The events present, 0 on timeout, SOCKET_POLL_NVAL if another
// thread closed the socket meanwhile - the slot may already be someone
// else's, so the caller must not touch it again.
static uint32_t wait_events(int socket_slot, uint32_t events, uint64_t timeout_ticks) {
    uint64_t start = g_tick_count;
    uint32_t generation = g_sockets[socket_slot].generation;
    for (;;) {
        if (!g_sockets[socket_slot].used || g_sockets[socket_slot].generation != generation) {
            return SOCKET_POLL_NVAL;
        }
        net_poll();
        uint32_t present = socket_events(socket_slot) & (events | SOCKET_POLL_ERR | SOCKET_POLL_HUP);
        if (present != 0) {
            return present;
        }
        if (g_tick_count - start >= timeout_ticks) {
            return 0;
        }
        yield();
    }
}

int socket_create(uint8_t type, int owner) {
    if (type != SOCKET_TYPE_STREAM && type != SOCKET_TYPE_DGRAM) {
        return -1;
    }
    return alloc_slot(type, SOCKET_STATE_NEW, owner);
}

bool socket_bind(int socket_slot, uint16_t port) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].state != SOCKET_STATE_NEW) {
        return false;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (port != 0 && port < SOCKET_PRIVILEGED_PORTS && s->owner >= 0) {
        // Below 1024 is the system's: a program on UDP 68 would take the
        // DHCP client's replies (a socket's port wins over the backlog)
        // and the lease would lapse.
        return false;
    }
    uint64_t flags = disable_interrupts();
    if (port == 0) {
        if (s->type != SOCKET_TYPE_DGRAM) {
            restore_interrupts(flags);
            return false;  // a listening TCP socket needs a real, known port
        }
        // At most SOCKET_SLOTS ports are taken, so this ends quickly.
        do {
            port = (uint16_t) (SOCKET_EPHEMERAL_BASE + rand_next() % SOCKET_EPHEMERAL_COUNT);
        } while (port_in_use(s->type, port));
    }
    if (port_in_use(s->type, port)) {
        restore_interrupts(flags);
        return false;
    }
    s->local_port = port;
    s->state = SOCKET_STATE_BOUND;
    restore_interrupts(flags);
    return true;
}

bool socket_listen(int socket_slot) {
    if (!valid_slot(socket_slot)) {
        return false;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type != SOCKET_TYPE_STREAM || s->state != SOCKET_STATE_BOUND) {
        return false;
    }
    int listener = tcp_listen(s->local_port);
    if (listener < 0) {
        return false;
    }
    s->listener = listener;
    s->state = SOCKET_STATE_LISTENING;
    return true;
}

int socket_create_listener(uint16_t port, int owner) {
    int slot = socket_create(SOCKET_TYPE_STREAM, owner);
    if (slot < 0) {
        return -1;
    }
    if (!socket_bind(slot, port) || !socket_listen(slot)) {
        g_sockets[slot].used = false;
        return -1;
    }
    return slot;
}

void socket_set_nonblocking(int socket_slot, bool on) {
    if (valid_slot(socket_slot)) {
        g_sockets[socket_slot].nonblocking = on;
    }
}

// TCP keepalive (RFC 1122 4.2.3.6): after `seconds` of silence from the
// peer, probe it; no answer to 5 probes 10 s apart ends the connection
// with a timeout. 0 turns it off. A STREAM socket with a connection only.
bool socket_set_keepalive(int socket_slot, uint32_t seconds) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].type != SOCKET_TYPE_STREAM ||
        g_sockets[socket_slot].conn < 0 || seconds > 7200 * 12) {
        return false;
    }
    tcp_set_keepalive(g_sockets[socket_slot].conn, (uint64_t) seconds * 100);
    return true;
}

// DGRAM sockets get a random local port on first use, like a real
// stack's implicit bind on sendto()/connect().
static bool ensure_dgram_bound(int socket_slot) {
    if (g_sockets[socket_slot].state == SOCKET_STATE_BOUND) {
        return true;
    }
    return socket_bind(socket_slot, 0);
}

// CONNECTING -> CONNECTED once tcp.c finished the handshake.
static void settle_connect(socket_entry* s) {
    if (s->state == SOCKET_STATE_CONNECTING && tcp_established(s->conn)) {
        s->state = SOCKET_STATE_CONNECTED;
        s->local_port = tcp_local_port(s->conn);
    }
}

int socket_connect(int socket_slot, uint8_t* ip, uint16_t port) {
    if (!valid_slot(socket_slot) || port == 0) {
        return -1;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type == SOCKET_TYPE_DGRAM) {
        if (!ensure_dgram_bound(socket_slot)) {
            return -1;
        }
        copy_ip(&s->peer_ip[0], ip);
        s->peer_family = 4;
        s->peer_port = port;
        s->has_peer = true;
        return 0;
    }
    if (s->state == SOCKET_STATE_CONNECTING) {
        // connect() again on a non-blocking socket: report progress.
        settle_connect(s);
        if (s->state == SOCKET_STATE_CONNECTED) {
            return 0;
        }
        return tcp_error(s->conn) != TCP_ERR_NONE ? -1 : SOCKET_WOULD_BLOCK;
    }
    // A bound-but-not-listening STREAM socket may still connect; its
    // bound port isn't used - tcp.c picks a random one.
    if (s->state != SOCKET_STATE_NEW && s->state != SOCKET_STATE_BOUND) {
        return -1;
    }
    int conn = tcp_connect(ip, port);
    if (conn < 0) {
        return -1;
    }
    s->conn = conn;
    copy_ip(&s->peer_ip[0], ip);
    s->peer_port = port;
    s->state = SOCKET_STATE_CONNECTING;
    if (s->nonblocking) {
        return SOCKET_WOULD_BLOCK;
    }
    if (wait_events(socket_slot, SOCKET_POLL_OUT, CONNECT_TIMEOUT) & SOCKET_POLL_NVAL) {
        return -1;  // closed by another thread, which released the connection
    }
    settle_connect(s);
    if (s->state != SOCKET_STATE_CONNECTED) {
        tcp_abort(conn);
        s->conn = -1;
        s->state = SOCKET_STATE_NEW;
        return -1;
    }
    return 0;
}

int socket_connect6(int socket_slot, const uint8_t* ip6, uint16_t port) {
    if (!valid_slot(socket_slot) || port == 0) {
        return -1;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type == SOCKET_TYPE_DGRAM) {
        if (!ensure_dgram_bound(socket_slot)) {
            return -1;
        }
        for (int i = 0; i < 16; i++) {
            s->peer_ip6[i] = ip6[i];
        }
        s->peer_family = 6;
        s->peer_port = port;
        s->has_peer = true;
        return 0;
    }
    if (s->state == SOCKET_STATE_CONNECTING) {
        return socket_connect(socket_slot, NULL, port);  // progress report, same as IPv4
    }
    if (s->state != SOCKET_STATE_NEW && s->state != SOCKET_STATE_BOUND) {
        return -1;
    }
    int conn = tcp_connect6(ip6, port);
    if (conn < 0) {
        return -1;
    }
    s->conn = conn;
    for (int i = 0; i < 4; i++) {
        s->peer_ip[i] = 0;
    }
    s->peer_port = port;
    s->state = SOCKET_STATE_CONNECTING;
    if (s->nonblocking) {
        return SOCKET_WOULD_BLOCK;
    }
    if (wait_events(socket_slot, SOCKET_POLL_OUT, CONNECT_TIMEOUT) & SOCKET_POLL_NVAL) {
        return -1;  // closed by another thread, which released the connection
    }
    settle_connect(s);
    if (s->state != SOCKET_STATE_CONNECTED) {
        tcp_abort(conn);
        s->conn = -1;
        s->state = SOCKET_STATE_NEW;
        return -1;
    }
    return 0;
}

int socket_accept(int socket_slot, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].state != SOCKET_STATE_LISTENING) {
        return -1;
    }
    socket_entry* s = &g_sockets[socket_slot];
    net_poll();
    if (!tcp_listener_ready(s->listener)) {
        if (s->nonblocking) {
            return SOCKET_WOULD_BLOCK;
        }
        if ((wait_events(socket_slot, SOCKET_POLL_IN, timeout_ticks) & SOCKET_POLL_IN) == 0) {
            return -1;
        }
    }
    int slot = alloc_slot(SOCKET_TYPE_STREAM, SOCKET_STATE_CONNECTED, s->owner);
    if (slot < 0) {
        return -1;  // the connection stays queued for a later accept
    }
    int conn = tcp_accept_ready(s->listener);
    if (conn < 0) {
        g_sockets[slot].used = false;
        return s->nonblocking ? SOCKET_WOULD_BLOCK : -1;
    }
    g_sockets[slot].conn = conn;
    g_sockets[slot].local_port = s->local_port;
    tcp_remote(conn, remote_ip_out, remote_port_out);
    copy_ip(&g_sockets[slot].peer_ip[0], remote_ip_out);
    g_sockets[slot].peer_port = *remote_port_out;
    return slot;
}

int socket_send(int socket_slot, const uint8_t* data, uint32_t len) {
    if (!valid_slot(socket_slot)) {
        return -1;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type == SOCKET_TYPE_DGRAM) {
        if (!s->has_peer) {
            return -1;
        }
        return s->peer_family == 6 ? socket_sendto6(socket_slot, data, len, s->peer_ip6, s->peer_port)
                                   : socket_sendto(socket_slot, data, len, &s->peer_ip[0], s->peer_port);
    }
    settle_connect(s);
    if (s->state != SOCKET_STATE_CONNECTED) {
        return s->state == SOCKET_STATE_CONNECTING && s->nonblocking ? SOCKET_WOULD_BLOCK : -1;
    }
    uint32_t sent = 0;
    while (sent < len) {
        int n = tcp_send(s->conn, data + sent, len - sent);
        if (n < 0) {
            return sent > 0 ? (int) sent : -1;
        }
        sent += (uint32_t) n;
        if (sent == len) {
            break;
        }
        if (s->nonblocking) {
            return sent > 0 ? (int) sent : SOCKET_WOULD_BLOCK;
        }
        if ((wait_events(socket_slot, SOCKET_POLL_OUT, 3000) & SOCKET_POLL_OUT) == 0) {
            return sent > 0 ? (int) sent : SOCKET_TIMEOUT;
        }
    }
    return (int) sent;
}

int socket_sendto(int socket_slot, const uint8_t* data, uint32_t len, uint8_t* ip, uint16_t port) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].type != SOCKET_TYPE_DGRAM) {
        return -1;
    }
    if (len > UDP_MAX_PAYLOAD || port == 0 || !ensure_dgram_bound(socket_slot)) {
        return -1;
    }
    if (!udp_send(ip, port, g_sockets[socket_slot].local_port, (uint8_t*) data, (uint16_t) len)) {
        return -1;
    }
    return (int) len;
}

int socket_sendto6(int socket_slot, const uint8_t* data, uint32_t len, const uint8_t* ip6, uint16_t port) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].type != SOCKET_TYPE_DGRAM) {
        return -1;
    }
    if (len > UDP6_MAX_PAYLOAD || port == 0 || !ensure_dgram_bound(socket_slot)) {
        return -1;
    }
    if (!udp6_send(ip6, port, g_sockets[socket_slot].local_port, data, (uint16_t) len)) {
        return -1;
    }
    return (int) len;
}

bool socket_udp_port_bound(uint16_t port) {
    uint64_t flags = disable_interrupts();
    bool used = port_in_use(SOCKET_TYPE_DGRAM, port);
    restore_interrupts(flags);
    return used;
}

static bool peer_matches(const socket_entry* s, uint8_t family, const uint8_t* src_ip, uint16_t src_port) {
    if (s->peer_family != family || s->peer_port != src_port) {
        return false;
    }
    const uint8_t* peer = family == 6 ? s->peer_ip6 : s->peer_ip;
    for (int i = 0; i < (family == 6 ? 16 : 4); i++) {
        if (peer[i] != src_ip[i]) {
            return false;
        }
    }
    return true;
}

static bool deliver(uint16_t port, uint8_t family, const uint8_t* src_ip, uint16_t src_port, const uint8_t* data,
                    uint16_t len) {
    for (int i = 0; i < SOCKET_SLOTS; i++) {
        socket_entry* s = &g_sockets[i];
        if (!s->used || s->type != SOCKET_TYPE_DGRAM || s->state != SOCKET_STATE_BOUND || s->local_port != port) {
            continue;
        }
        if (s->has_peer && !peer_matches(s, family, src_ip, src_port)) {
            return true;  // a connect()ed socket only hears its peer: drop
        }
        if (g_udp_count[i] == UDP_QUEUE_LEN || len > UDP_RECEIVE_MAX) {
            return true;  // queue full or too big to keep: dropped, as UDP may
        }
        queued_datagram* d = &g_udp_queue[i][(g_udp_head[i] + g_udp_count[i]) % UDP_QUEUE_LEN];
        for (uint16_t j = 0; j < len; j++) {
            d->data[j] = data[j];
        }
        d->len = len;
        d->family = family;
        for (int k = 0; k < 16; k++) {
            d->src_ip[k] = k < (family == 6 ? 16 : 4) ? src_ip[k] : 0;
        }
        d->src_port = src_port;
        g_udp_count[i]++;
        return true;
    }
    return false;
}

bool socket_udp_deliver(uint16_t port, const uint8_t* src_ip, uint16_t src_port, const uint8_t* data, uint16_t len) {
    return deliver(port, 4, src_ip, src_port, data, len);
}

bool socket_udp_deliver6(uint16_t port, const uint8_t* src_ip6, uint16_t src_port, const uint8_t* data,
                         uint16_t len) {
    return deliver(port, 6, src_ip6, src_port, data, len);
}

int socket_receive(int socket_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks,
                   uint8_t* src_ip_out, uint16_t* src_port_out) {
    uint8_t family = 4;
    uint8_t src[16] = {0};
    int n = socket_receive_from(socket_slot, buf, max_len, timeout_ticks, &family, src, src_port_out);
    if (src_ip_out != NULL) {
        for (int i = 0; i < 4; i++) {
            src_ip_out[i] = n >= 0 && family == 4 ? src[i] : 0;  // an IPv6 sender has no IPv4 form
        }
    }
    return n;
}

int socket_receive_from(int socket_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks, uint8_t* family_out,
                        uint8_t* src_ip_out, uint16_t* src_port_out) {
    if (!valid_slot(socket_slot)) {
        return -1;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type == SOCKET_TYPE_DGRAM) {
        if (!ensure_dgram_bound(socket_slot)) {
            return -1;
        }
        net_poll();
        if (g_udp_count[socket_slot] == 0) {
            if (s->nonblocking) {
                return SOCKET_WOULD_BLOCK;
            }
            if ((wait_events(socket_slot, SOCKET_POLL_IN, timeout_ticks) & SOCKET_POLL_IN) == 0) {
                return SOCKET_TIMEOUT;
            }
        }
        queued_datagram* d = &g_udp_queue[socket_slot][g_udp_head[socket_slot]];
        uint32_t n = d->len < max_len ? d->len : max_len;  // the rest of a long datagram is lost, as in POSIX
        for (uint32_t j = 0; j < n; j++) {
            buf[j] = d->data[j];
        }
        *family_out = d->family;
        for (int k = 0; k < 16; k++) {
            src_ip_out[k] = d->src_ip[k];
        }
        if (src_port_out != NULL) {
            *src_port_out = d->src_port;
        }
        g_udp_head[socket_slot] = (uint8_t) ((g_udp_head[socket_slot] + 1) % UDP_QUEUE_LEN);
        g_udp_count[socket_slot]--;
        return (int) n;
    }
    settle_connect(s);
    if (s->state != SOCKET_STATE_CONNECTED) {
        return s->state == SOCKET_STATE_CONNECTING && s->nonblocking ? SOCKET_WOULD_BLOCK : -1;
    }
    net_poll();
    int n = tcp_recv(s->conn, buf, max_len);
    if (n == TCP_WOULD_BLOCK) {
        if (s->nonblocking) {
            return SOCKET_WOULD_BLOCK;
        }
        if ((wait_events(socket_slot, SOCKET_POLL_IN, timeout_ticks) & SOCKET_POLL_IN) == 0) {
            return SOCKET_TIMEOUT;
        }
        n = tcp_recv(s->conn, buf, max_len);
    }
    return n == TCP_WOULD_BLOCK ? SOCKET_TIMEOUT : n;
}

uint32_t socket_events(int socket_slot) {
    if (!valid_slot(socket_slot)) {
        return SOCKET_POLL_NVAL;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type == SOCKET_TYPE_DGRAM) {
        return (g_udp_count[socket_slot] > 0 ? SOCKET_POLL_IN : 0) | SOCKET_POLL_OUT;
    }
    switch (s->state) {
        case SOCKET_STATE_LISTENING:
            return tcp_listener_ready(s->listener) ? SOCKET_POLL_IN : 0;
        case SOCKET_STATE_CONNECTING:
            settle_connect(s);
            if (s->state == SOCKET_STATE_CONNECTING) {
                return tcp_error(s->conn) != TCP_ERR_NONE
                           ? SOCKET_POLL_ERR | SOCKET_POLL_OUT | SOCKET_POLL_IN | SOCKET_POLL_HUP
                           : 0;
            }
            return tcp_events(s->conn);  // the TCP_EV_* bits are the SOCKET_POLL_* ones
        case SOCKET_STATE_CONNECTED:
            return tcp_events(s->conn);
    }
    return SOCKET_POLL_HUP;  // an unconnected stream socket
}

void socket_close(int socket_slot) {
    if (!valid_slot(socket_slot)) {
        return;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->state == SOCKET_STATE_CONNECTING || s->state == SOCKET_STATE_CONNECTED) {
        tcp_close(s->conn);
    } else if (s->state == SOCKET_STATE_LISTENING) {
        tcp_unlisten(s->listener);
    }
    s->used = false;
}

void socket_abort(int socket_slot) {
    if (!valid_slot(socket_slot)) {
        return;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->state == SOCKET_STATE_CONNECTING || s->state == SOCKET_STATE_CONNECTED) {
        tcp_abort(s->conn);
    } else if (s->state == SOCKET_STATE_LISTENING) {
        tcp_unlisten(s->listener);
    }
    s->used = false;
}
