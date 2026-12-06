#include "socket.h"
#include "../../../kernel/net/tcp/tcp.h"
#include "../../../kernel/net/udp/udp.h"

socket_entry g_sockets[SOCKET_SLOTS];

// TCP client stream state per socket slot - only meaningful while that
// slot is SOCKET_STATE_CONNECTED. Kept out of socket_entry itself
// because tcp_conn_t carries a 1500-byte pending buffer.
static tcp_conn_t g_socket_streams[SOCKET_SLOTS];

// tcp_send_segment() builds each segment in a 1500-byte frame (54 bytes
// of headers), so larger sends are split here.
#define SOCKET_TCP_CHUNK 1024

#define SOCKET_EPHEMERAL_BASE 49152

static uint16_t g_next_ephemeral_port = SOCKET_EPHEMERAL_BASE;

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
    int i = 0;
    while (i < SOCKET_SLOTS) {
        if (g_sockets[i].used && g_sockets[i].type == type && g_sockets[i].local_port == port) {
            return true;
        }
        i = i + 1;
    }
    return false;
}

// Interrupts off: two tasks allocating at once must not get the same slot.
static int alloc_slot(uint8_t type, uint8_t state) {
    uint64_t flags = disable_interrupts();
    int i = 0;
    while (i < SOCKET_SLOTS) {
        if (!g_sockets[i].used) {
            g_sockets[i].used = true;
            g_sockets[i].type = type;
            g_sockets[i].state = state;
            g_sockets[i].tcp_slot = -1;
            g_sockets[i].local_port = 0;
            g_sockets[i].has_peer = false;
            g_sockets[i].peer_port = 0;
            restore_interrupts(flags);
            return i;
        }
        i = i + 1;
    }
    restore_interrupts(flags);
    return -1;
}

static void copy_ip(uint8_t* dst, const uint8_t* src) {
    int i = 0;
    while (i < 4) {
        dst[i] = src[i];
        i = i + 1;
    }
}

int socket_create(uint8_t type) {
    if (type != SOCKET_TYPE_STREAM && type != SOCKET_TYPE_DGRAM) {
        return -1;
    }
    return alloc_slot(type, SOCKET_STATE_NEW);
}

bool socket_bind(int socket_slot, uint16_t port) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].state != SOCKET_STATE_NEW) {
        return false;
    }
    socket_entry* s = &g_sockets[socket_slot];
    uint64_t flags = disable_interrupts();
    if (port == 0) {
        if (s->type != SOCKET_TYPE_DGRAM) {
            restore_interrupts(flags);
            return false;  // a listening TCP socket needs a real, known port
        }
        int tries = 0;
        while (tries < 1024 && port_in_use(s->type, g_next_ephemeral_port)) {
            g_next_ephemeral_port = g_next_ephemeral_port == 0xFFFF ? SOCKET_EPHEMERAL_BASE
                                                                   : (uint16_t) (g_next_ephemeral_port + 1);
            tries = tries + 1;
        }
        port = g_next_ephemeral_port;
        g_next_ephemeral_port = g_next_ephemeral_port == 0xFFFF ? SOCKET_EPHEMERAL_BASE
                                                               : (uint16_t) (g_next_ephemeral_port + 1);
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
    s->tcp_slot = listener;
    s->state = SOCKET_STATE_LISTENING;
    return true;
}

int socket_create_listener(uint16_t port) {
    int slot = socket_create(SOCKET_TYPE_STREAM);
    if (slot < 0) {
        return -1;
    }
    if (!socket_bind(slot, port) || !socket_listen(slot)) {
        g_sockets[slot].used = false;
        return -1;
    }
    return slot;
}

// DGRAM sockets get an ephemeral local port on first use, like a real
// stack's implicit bind on sendto()/connect().
static bool ensure_dgram_bound(int socket_slot) {
    if (g_sockets[socket_slot].state == SOCKET_STATE_BOUND) {
        return true;
    }
    return socket_bind(socket_slot, 0);
}

bool socket_connect(int socket_slot, uint8_t* ip, uint16_t port) {
    if (!valid_slot(socket_slot) || port == 0) {
        return false;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->type == SOCKET_TYPE_DGRAM) {
        if (!ensure_dgram_bound(socket_slot)) {
            return false;
        }
        copy_ip(&s->peer_ip[0], ip);
        s->peer_port = port;
        s->has_peer = true;
        return true;
    }
    // A bound-but-not-listening STREAM socket may still connect; its
    // bound port isn't used - tcp.c picks the client's local port.
    if (s->state != SOCKET_STATE_NEW && s->state != SOCKET_STATE_BOUND) {
        return false;
    }
    tcp_conn_t* conn = &g_socket_streams[socket_slot];
    if (!tcp_stream_open(ip, port, conn)) {
        return false;
    }
    copy_ip(&s->peer_ip[0], ip);
    s->peer_port = port;
    s->local_port = conn->local_port;
    s->state = SOCKET_STATE_CONNECTED;
    return true;
}

int socket_accept(int socket_slot, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out) {
    if (!valid_slot(socket_slot) || g_sockets[socket_slot].state != SOCKET_STATE_LISTENING) {
        return -1;
    }
    int conn = tcp_accept(g_sockets[socket_slot].tcp_slot, timeout_ticks, remote_ip_out, remote_port_out);
    if (conn < 0) {
        return -1;
    }
    int slot = alloc_slot(SOCKET_TYPE_STREAM, SOCKET_STATE_ACCEPTED);
    if (slot < 0) {
        tcp_server_close(conn);
        return -1;
    }
    g_sockets[slot].tcp_slot = conn;
    g_sockets[slot].local_port = g_sockets[socket_slot].local_port;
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
        return socket_sendto(socket_slot, data, len, &s->peer_ip[0], s->peer_port);
    }
    if (s->state != SOCKET_STATE_CONNECTED && s->state != SOCKET_STATE_ACCEPTED) {
        return -1;
    }
    uint32_t sent = 0;
    while (sent < len) {
        uint16_t chunk = (uint16_t) (len - sent > SOCKET_TCP_CHUNK ? SOCKET_TCP_CHUNK : len - sent);
        bool ok;
        if (s->state == SOCKET_STATE_CONNECTED) {
            ok = tcp_stream_send(&g_socket_streams[socket_slot], data + sent, chunk);
        } else {
            ok = tcp_server_send(s->tcp_slot, data + sent, chunk) == chunk;
        }
        if (!ok) {
            return sent > 0 ? (int) sent : -1;
        }
        sent = sent + chunk;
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

int socket_receive(int socket_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks,
                   uint8_t* src_ip_out, uint16_t* src_port_out) {
    if (!valid_slot(socket_slot)) {
        return -1;
    }
    socket_entry* s = &g_sockets[socket_slot];
    uint16_t max16 = (uint16_t) (max_len > 0xFFFF ? 0xFFFF : max_len);
    if (s->type == SOCKET_TYPE_DGRAM) {
        if (!ensure_dgram_bound(socket_slot)) {
            return -1;
        }
        // A connect()ed datagram socket only accepts its peer, like POSIX.
        uint16_t n = udp_receive_from(s->local_port, s->has_peer ? &s->peer_ip[0] : NULL,
                                 s->has_peer ? s->peer_port : 0, buf, max16, timeout_ticks,
                                 src_ip_out, src_port_out);
        return n > 0 ? (int) n : SOCKET_TIMEOUT;
    }
    if (s->state == SOCKET_STATE_CONNECTED) {
        tcp_conn_t* conn = &g_socket_streams[socket_slot];
        uint16_t n = 0;
        if (tcp_stream_receive(conn, buf, max16, timeout_ticks, &n)) {
            return (int) n;
        }
        return conn->peer_finished ? 0 : SOCKET_TIMEOUT;
    }
    if (s->state == SOCKET_STATE_ACCEPTED) {
        // tcp_server_receive() reports a peer's FIN and a quiet timeout
        // the same way (0) - surfaced as a timeout, never as data.
        uint32_t n = tcp_server_receive(s->tcp_slot, buf, max_len, timeout_ticks);
        return n > 0 ? (int) n : SOCKET_TIMEOUT;
    }
    return -1;
}

void socket_close(int socket_slot) {
    if (!valid_slot(socket_slot)) {
        return;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->state == SOCKET_STATE_CONNECTED) {
        tcp_stream_close(&g_socket_streams[socket_slot]);
    } else if (s->state == SOCKET_STATE_ACCEPTED) {
        tcp_server_close(s->tcp_slot);
    } else if (s->state == SOCKET_STATE_LISTENING) {
        tcp_unlisten(s->tcp_slot);
    }
    s->used = false;
}

void socket_abort(int socket_slot) {
    if (!valid_slot(socket_slot)) {
        return;
    }
    socket_entry* s = &g_sockets[socket_slot];
    if (s->state == SOCKET_STATE_CONNECTED) {
        tcp_abort(g_socket_streams[socket_slot].pool_slot);
    } else if (s->state == SOCKET_STATE_ACCEPTED) {
        tcp_abort(s->tcp_slot);
    } else if (s->state == SOCKET_STATE_LISTENING) {
        tcp_unlisten(s->tcp_slot);
    }
    s->used = false;
}
