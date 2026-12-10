// The blocking shapes kernel callers use (kernel TLS, HTTP client and
// server, the net_tcp_request worker, the shell's server commands) on top
// of tcp.c's non-blocking calls: each one waits with tcp_wait(), which
// keeps net_poll() running so every other connection is served meanwhile.

#include "tcp.h"
#include "../core/net_core.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

#define CONNECT_TIMEOUT 1600  // the SYN's own retries (1+2+4+8 s) end it first
#define SEND_TIMEOUT 3000

// Queues all of data, waiting for room. False if the connection failed
// or stayed full for SEND_TIMEOUT.
static bool send_all(int conn, const uint8_t* data, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        int n = tcp_send(conn, data + done, len - done);
        if (n < 0) {
            return false;
        }
        done += (uint32_t) n;
        if (done < len && (tcp_wait(conn, TCP_EV_WRITE, SEND_TIMEOUT) & TCP_EV_WRITE) == 0) {
            return false;
        }
    }
    return true;
}

static bool wait_established(int conn) {
    uint64_t start = g_tick_count;
    while (!tcp_established(conn)) {
        if (tcp_error(conn) != TCP_ERR_NONE || g_tick_count - start >= CONNECT_TIMEOUT) {
            return false;
        }
        net_poll();
        yield();
    }
    return true;
}

bool tcp_stream_open(uint8_t* ip, uint16_t port, tcp_conn_t* conn) {
    conn->conn = tcp_connect(ip, port);
    conn->peer_finished = false;
    if (conn->conn < 0) {
        return false;
    }
    if (!wait_established(conn->conn)) {
        tcp_abort(conn->conn);
        conn->conn = -1;
        return false;
    }
    conn->local_port = tcp_local_port(conn->conn);
    return true;
}

bool tcp_stream_send(tcp_conn_t* conn, const uint8_t* data, uint16_t len) {
    return send_all(conn->conn, data, len);
}

bool tcp_stream_receive(tcp_conn_t* conn, uint8_t* buf, uint16_t max_len, uint64_t timeout_ticks, uint16_t* len_out) {
    *len_out = 0;
    if ((tcp_wait(conn->conn, TCP_EV_READ, timeout_ticks) & TCP_EV_READ) == 0) {
        return false;
    }
    int n = tcp_recv(conn->conn, buf, max_len);
    if (n > 0) {
        *len_out = (uint16_t) n;
        return true;
    }
    if (n == 0 || n == -1) {
        conn->peer_finished = true;
    }
    return false;
}

void tcp_stream_close(tcp_conn_t* conn) {
    if (conn->conn >= 0) {
        tcp_close(conn->conn);
        conn->conn = -1;
    }
}

bool tcp_fetch(uint8_t* target_ip, uint16_t target_port, const char* request, uint16_t request_len,
               uint8_t* response_out, uint32_t max_response_len, uint32_t* response_len_out) {
    *response_len_out = 0;
    tcp_conn_t c;
    if (!tcp_stream_open(target_ip, target_port, &c)) {
        return false;
    }
    if (!tcp_stream_send(&c, (const uint8_t*) request, request_len)) {
        tcp_abort(c.conn);
        return false;
    }
    uint64_t deadline = g_tick_count + 3000;
    uint32_t total = 0;
    while (total < max_response_len && g_tick_count < deadline) {
        uint32_t room = max_response_len - total;
        uint16_t n = 0;
        if (!tcp_stream_receive(&c, response_out + total, (uint16_t) (room > 0xFFFF ? 0xFFFF : room),
                                deadline - g_tick_count, &n)) {
            break;  // EOF or timeout
        }
        total += n;
    }
    *response_len_out = total;
    tcp_stream_close(&c);
    return total > 0;
}

int tcp_accept(int listener, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out) {
    uint64_t start = g_tick_count;
    for (;;) {
        net_poll();
        int conn = tcp_accept_ready(listener);
        if (conn >= 0) {
            tcp_remote(conn, remote_ip_out, remote_port_out);
            return conn;
        }
        if (g_tick_count - start >= timeout_ticks) {
            return -1;
        }
        yield();
    }
}

uint32_t tcp_server_send(int conn, const uint8_t* data, uint16_t len) {
    return send_all(conn, data, len) ? len : 0;
}

uint32_t tcp_server_receive(int conn, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks) {
    if ((tcp_wait(conn, TCP_EV_READ, timeout_ticks) & TCP_EV_READ) == 0) {
        return 0;
    }
    int n = tcp_recv(conn, buf, max_len);
    return n > 0 ? (uint32_t) n : 0;
}

void tcp_server_close(int conn) {
    tcp_close(conn);
}
