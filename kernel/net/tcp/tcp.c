// Real client-side retransmission (Faza I point 10, networking-completion
// arc item 1) via tcp_send_reliable() below - the listening/server side
// (tcp_listen/tcp_accept/tcp_server_send/tcp_server_receive) is explicitly
// NOT covered by this item, a stated scope boundary, not an oversight.
// Still no congestion control. A real connection table (below) gives each
// concurrent fetch its own local port, so two connections no longer collide.
//
// Off-subnet hosts are reached by sending the frame to the gateway's MAC
// (ARP-resolved) while the IP header's destination is the real remote host -
// routing, not ARP, decides the link-layer next hop.

#include "tcp.h"
#include "../../lib/rand.h"
#include "../ip/ip.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../dns/dns.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"
#include "../../drivers/io/io.h"
#include "../../lib/strings.h"

static const uint8_t IP_PROTOCOL_TCP = 6;

static const uint8_t TCP_FLAG_FIN = 0x01;
static const uint8_t TCP_FLAG_SYN = 0x02;
static const uint8_t TCP_FLAG_RST = 0x04;
static const uint8_t TCP_FLAG_PSH = 0x08;
static const uint8_t TCP_FLAG_ACK = 0x10;

// 12-byte pseudo-header (src/dst IP, protocol 6, segment length) + TCP segment.
static uint16_t tcp_checksum(uint8_t* src_ip, uint8_t* dst_ip, uint8_t* segment, uint16_t segment_len) {
    uint8_t buf[1500];
    int i = 0;
    while (i < 4) {
        buf[i] = src_ip[i];
        buf[4 + i] = dst_ip[i];
        i = i + 1;
    }
    buf[8] = 0;
    buf[9] = IP_PROTOCOL_TCP;
    buf[10] = (uint8_t) (segment_len >> 8);
    buf[11] = (uint8_t) (segment_len & 0xFF);
    i = 0;
    while (i < (int) segment_len) {
        buf[12 + i] = segment[i];
        i = i + 1;
    }
    uint32_t total_len = 12 + (uint32_t) segment_len;
    if ((segment_len & 1) != 0) {
        buf[12 + segment_len] = 0;
        total_len = total_len + 1;
    }
    return ip_checksum(&buf[0], total_len);
}

// Payload (already placed by the caller at out[20..]) must exist before this runs,
// since the checksum covers it.
static void tcp_build_header(uint8_t* out, uint16_t src_port, uint16_t dst_port, uint32_t seq, uint32_t ack,
                              uint8_t flags, uint16_t window, uint8_t* src_ip, uint8_t* dst_ip, uint16_t payload_len) {
    out[0] = (uint8_t) (src_port >> 8);
    out[1] = (uint8_t) (src_port & 0xFF);
    out[2] = (uint8_t) (dst_port >> 8);
    out[3] = (uint8_t) (dst_port & 0xFF);
    out[4] = (uint8_t) (seq >> 24);
    out[5] = (uint8_t) (seq >> 16);
    out[6] = (uint8_t) (seq >> 8);
    out[7] = (uint8_t) (seq & 0xFF);
    out[8] = (uint8_t) (ack >> 24);
    out[9] = (uint8_t) (ack >> 16);
    out[10] = (uint8_t) (ack >> 8);
    out[11] = (uint8_t) (ack & 0xFF);
    out[12] = 0x50;   // data offset = 5 (20 bytes, no options) in the top nibble
    out[13] = flags;
    out[14] = (uint8_t) (window >> 8);
    out[15] = (uint8_t) (window & 0xFF);
    out[16] = 0;      // checksum placeholder
    out[17] = 0;
    out[18] = 0;      // urgent pointer - unused, no URG flag ever set
    out[19] = 0;

    uint16_t segment_len = 20 + payload_len;
    uint16_t csum = tcp_checksum(src_ip, dst_ip, out, segment_len);
    out[16] = (uint8_t) (csum >> 8);
    out[17] = (uint8_t) (csum & 0xFF);
}

static const uint16_t TCP_WINDOW = 8192;

// Outgoing connections take a random port from the IANA dynamic range
// (RFC 6056). A fixed port per slot made every reconnect to the same
// server reuse the previous connection's 4-tuple, which the peer (or
// QEMU's NAT) may still hold in TIME_WAIT - the new SYN then goes nowhere.
#define TCP_EPHEMERAL_FIRST 49152
#define TCP_EPHEMERAL_COUNT 16384

tcp_connection g_tcp_connections[TCP_CONNECTION_SLOTS];

static bool tcp_local_port_used(uint16_t port) {
    for (int i = 0; i < TCP_CONNECTION_SLOTS; i++) {
        if (g_tcp_connections[i].used && g_tcp_connections[i].local_port == port) {
            return true;
        }
    }
    for (int i = 0; i < TCP_LISTENER_SLOTS; i++) {
        if (g_tcp_listeners[i].used && g_tcp_listeners[i].port == port) {
            return true;
        }
    }
    return false;
}

static uint16_t tcp_ephemeral_port(void) {
    uint16_t port;
    do {
        port = (uint16_t) (TCP_EPHEMERAL_FIRST + rand_next() % TCP_EPHEMERAL_COUNT);
    } while (tcp_local_port_used(port));  // at most a handful of ports are ever taken
    return port;
}

static int tcp_conn_open(uint8_t* remote_ip, uint16_t remote_port) {
    int i = 0;
    while (i < TCP_CONNECTION_SLOTS) {
        if (!g_tcp_connections[i].used) {
            g_tcp_connections[i].local_port = tcp_ephemeral_port();
            g_tcp_connections[i].used = true;
            int j = 0;
            while (j < 4) {
                g_tcp_connections[i].remote_ip[j] = remote_ip[j];
                j = j + 1;
            }
            g_tcp_connections[i].remote_port = remote_port;
            return i;
        }
        i = i + 1;
    }
    return -1;
}

static void tcp_conn_close(int slot) {
    g_tcp_connections[slot].used = false;
}

// Every send goes through this helper, so the gateway-vs-destination
// distinction is handled in exactly one place.
static bool tcp_send_segment(uint8_t* gateway_mac, uint8_t* target_ip, uint16_t target_port, uint16_t local_port,
                              uint32_t seq, uint32_t ack, uint8_t flags, uint8_t* payload, uint16_t payload_len) {
    uint8_t frame[1500];
    int i = 0;
    while (i < 6) {
        frame[i] = gateway_mac[i];
        i = i + 1;
    }
    uint8_t src_mac[6];
    netdev_get_mac(&src_mac[0]);
    i = 0;
    while (i < 6) {
        frame[6 + i] = src_mac[i];
        i = i + 1;
    }
    frame[12] = 0x08;
    frame[13] = 0x00;

    ip_build_header(&frame[14], &g_my_ip[0], target_ip, IP_PROTOCOL_TCP, (uint16_t) (20 + payload_len));

    i = 0;
    while (i < (int) payload_len) {
        frame[34 + 20 + i] = payload[i];
        i = i + 1;
    }
    tcp_build_header(&frame[34], local_port, target_port, seq, ack, flags, TCP_WINDOW,
                      &g_my_ip[0], target_ip, payload_len);

    uint16_t frame_len = (uint16_t) (54 + payload_len);
    return netdev_send(&frame[0], frame_len);
}

typedef struct {
    uint32_t seq;
    uint32_t ack;
    uint8_t flags;
    uint16_t payload_len;
    uint16_t payload_offset;   // into the caller's own receive buffer
} tcp_segment_info;

// TEMPORARY test hook (Faza I point 10, networking-completion arc item 1:
// retransmission) - when nonzero, the next otherwise-valid match in
// tcp_wait_segment() below is silently discarded (as if it never arrived)
// and this counter is decremented, simulating one real lost packet
// without needing actual network-level packet loss. Lets tcp_send_reliable()'s
// retry path be verified for real (a genuine second attempt firing),
// not just that the zero-loss happy path still works. Remove before this
// item is considered fully done, unless kept as a permanent debug knob.
uint32_t g_tcp_debug_drop_count;

// Tick-bounded poll for a segment genuinely from target_ip:target_port to local_port.
static bool tcp_wait_segment(uint8_t* target_ip, uint16_t target_port, uint16_t local_port, uint64_t timeout_ticks,
                              uint8_t* buf, uint16_t buf_len, tcp_segment_info* info_out) {
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        yield();  // this runs on a background worker task now
        uint16_t len = netdev_receive(buf, buf_len);
        if (len == 0) {
            continue;
        }
        bool is_ip = buf[12] == 0x08 && buf[13] == 0x00;
        if (!is_ip) {
            continue;
        }
        uint8_t proto = buf[14 + 9];
        if (proto != IP_PROTOCOL_TCP) {
            continue;
        }
        bool src_matches = buf[14 + 12] == target_ip[0] && buf[14 + 13] == target_ip[1]
            && buf[14 + 14] == target_ip[2] && buf[14 + 15] == target_ip[3];
        if (!src_matches) {
            continue;
        }
        uint16_t ip_total_len = (((uint16_t) buf[16]) << 8) | ((uint16_t) buf[17]);
        uint16_t src_port = (((uint16_t) buf[34]) << 8) | ((uint16_t) buf[35]);
        uint16_t dst_port = (((uint16_t) buf[36]) << 8) | ((uint16_t) buf[37]);
        if (src_port != target_port || dst_port != local_port) {
            continue;
        }
        if (g_tcp_debug_drop_count > 0) {
            g_tcp_debug_drop_count = g_tcp_debug_drop_count - 1;
            continue;
        }
        uint32_t seq = (((uint32_t) buf[38]) << 24) | (((uint32_t) buf[39]) << 16) | (((uint32_t) buf[40]) << 8) | ((uint32_t) buf[41]);
        uint32_t ack = (((uint32_t) buf[42]) << 24) | (((uint32_t) buf[43]) << 16) | (((uint32_t) buf[44]) << 8) | ((uint32_t) buf[45]);
        uint8_t flags = buf[47];
        uint16_t tcp_header_len = (uint16_t) ((buf[46] >> 4) * 4);
        uint16_t payload_len = (uint16_t) (ip_total_len - 20 - tcp_header_len);

        info_out->seq = seq;
        info_out->ack = ack;
        info_out->flags = flags;
        info_out->payload_len = payload_len;
        info_out->payload_offset = (uint16_t) (34 + tcp_header_len);
        return true;
    }
    return false;
}

#define TCP_RTO_TICKS 200
#define TCP_MAX_ATTEMPTS 5

// Real retransmission (Faza I point 10, networking-completion arc item 1):
// resends the IDENTICAL segment via tcp_send_segment() every TCP_RTO_TICKS
// while waiting for the peer's reply, instead of a single fire-and-forget
// send + one bounded wait. Tick-bounded, not count-bounded - same timing
// discipline proc/demo/ring3prog.c's own shmsync-check retry already
// established for this codebase's cooperative scheduler (a count-bounded
// loop can burn through many iterations inside one timer tick with zero
// real elapsed time). Returns exactly what tcp_wait_segment() would have -
// true the moment ANY matching segment arrives (the caller still does its
// own flag/ack-number validation on it, exactly as before this item);
// false only once every attempt is exhausted. This targets real packet
// loss (no reply at all within one RTO) - an unexpected/wrong reply
// arriving is a separate, much rarer case and stays the caller's own
// problem to validate, unchanged from before this item.
static bool tcp_send_reliable(uint8_t* gateway_mac, uint8_t* target_ip, uint16_t target_port, uint16_t local_port,
                               uint32_t seq, uint32_t ack, uint8_t flags, uint8_t* payload, uint16_t payload_len,
                               uint8_t* recv_buf, tcp_segment_info* info_out) {
    int attempt = 0;
    while (attempt < TCP_MAX_ATTEMPTS) {
        if (!tcp_send_segment(gateway_mac, target_ip, target_port, local_port, seq, ack, flags, payload, payload_len)) {
            return false;  // real send failure (e1000 TX ring stuck) - not worth retrying
        }
        if (tcp_wait_segment(target_ip, target_port, local_port, TCP_RTO_TICKS, recv_buf, 1500, info_out)) {
            if (attempt > 0) {
                serial_print("tcp_send_reliable: succeeded on attempt 0x");
                serial_print_hex((uint64_t) (attempt + 1));
                serial_print("\n");
            }
            return true;
        }
        attempt = attempt + 1;
    }
    return false;
}

static bool tcp_fetch_conn(uint16_t local_port, uint8_t* target_ip, uint16_t target_port, const char* request, uint16_t request_len,
                            uint8_t* response_out, uint32_t max_response_len, uint32_t* response_len_out) {
    ensure_ip_configured();  // real DHCP now - must run before reading g_gateway_ip below, not after
    uint8_t gateway_mac[6];
    if (!arp_resolve(&g_gateway_ip[0], &gateway_mac[0])) {
        return false;
    }

    // Unpredictable (RFC 6528's point): a guessable ISN lets an off-path
    // host inject segments into the connection.
    uint32_t my_seq = rand_next();
    uint32_t peer_seq = 0;

    uint8_t recv_buf[1500];
    tcp_segment_info seg;

    // --- Three-way handshake ---
    if (!tcp_send_reliable(&gateway_mac[0], target_ip, target_port, local_port, my_seq, 0, TCP_FLAG_SYN, NULL, 0,
                            &recv_buf[0], &seg)) {
        return false;
    }
    if ((seg.flags & TCP_FLAG_RST) != 0) {
        return false;   // connection refused
    }
    if ((seg.flags & TCP_FLAG_SYN) == 0 || (seg.flags & TCP_FLAG_ACK) == 0 || seg.ack != my_seq + 1) {
        return false;   // not a matching SYN-ACK
    }
    my_seq = my_seq + 1;
    peer_seq = seg.seq + 1;
    if (!tcp_send_segment(&gateway_mac[0], target_ip, target_port, local_port, my_seq, peer_seq, TCP_FLAG_ACK, NULL, 0)) {
        return false;
    }
    // Handshake complete - ESTABLISHED.

    // --- Send the real request as one data segment ---
    bool peer_finished = false;
    uint32_t total_received = 0;
    if (!tcp_send_reliable(&gateway_mac[0], target_ip, target_port, local_port, my_seq, peer_seq,
                            TCP_FLAG_PSH | TCP_FLAG_ACK, (uint8_t*) request, request_len,
                            &recv_buf[0], &seg)) {
        return false;
    }
    my_seq = my_seq + request_len;
    // tcp_send_reliable() just consumed the peer's first reply into `seg`
    // (needed internally to know the data segment was actually acked,
    // not lost) - a real server commonly fuses its response payload onto
    // that same reply rather than sending a bare ACK first, so apply it
    // here with the exact same accounting the receive loop below uses,
    // instead of silently dropping whatever tcp_send_reliable() already
    // consumed.
    if (seg.payload_len > 0) {
        uint32_t copy_len = seg.payload_len;
        if (copy_len > max_response_len) {
            copy_len = max_response_len;
        }
        uint32_t i = 0;
        while (i < copy_len) {
            response_out[i] = recv_buf[seg.payload_offset + i];
            i = i + 1;
        }
        total_received = copy_len;
        peer_seq = peer_seq + seg.payload_len;
    }
    bool acked_something_new = seg.payload_len > 0;
    if ((seg.flags & TCP_FLAG_FIN) != 0) {
        peer_seq = peer_seq + 1;
        peer_finished = true;
        acked_something_new = true;
    }
    if (acked_something_new) {
        // A bare ACK (no payload, no FIN) needs no reply here - the peer
        // was just acking OUR data segment, nothing of its own to ack back.
        tcp_send_segment(&gateway_mac[0], target_ip, target_port, local_port, my_seq, peer_seq, TCP_FLAG_ACK, NULL, 0);
    }

    // Receive across as many segments as arrive within the budget, ACKing each,
    // until the peer sends FIN or the buffer fills.
    uint64_t recv_deadline = g_tick_count + 3000;
    while (!peer_finished && g_tick_count < recv_deadline && total_received < max_response_len) {
        if (!tcp_wait_segment(target_ip, target_port, local_port, recv_deadline - g_tick_count,
                               &recv_buf[0], 1500, &seg)) {
            break;   // timed out - stop with whatever arrived
        }
        if (seg.payload_len > 0) {
            uint32_t copy_len = seg.payload_len;
            if (total_received + copy_len > max_response_len) {
                copy_len = max_response_len - total_received;
            }
            uint32_t i = 0;
            while (i < copy_len) {
                response_out[total_received + i] = recv_buf[seg.payload_offset + i];
                i = i + 1;
            }
            total_received = total_received + copy_len;
            peer_seq = peer_seq + seg.payload_len;
        }
        if ((seg.flags & TCP_FLAG_FIN) != 0) {
            peer_seq = peer_seq + 1;
            peer_finished = true;
        }
        // ACK whatever was just processed - keeps peer_seq/my_seq honest for the close below.
        tcp_send_segment(&gateway_mac[0], target_ip, target_port, local_port, my_seq, peer_seq, TCP_FLAG_ACK, NULL, 0);
        if (peer_finished) {
            break;
        }
    }
    *response_len_out = total_received;

    // Best-effort close; a timeout here doesn't flip the overall return
    // value. Uses tcp_send_reliable() too now - a lost FIN no longer just
    // silently relies on the peer's own retransmit (real TCP stacks do
    // retransmit their own unacked FIN, but there's no reason to depend on
    // that when this side can just resend it directly).
    if (!peer_finished) {
        if (tcp_send_reliable(&gateway_mac[0], target_ip, target_port, local_port, my_seq, peer_seq,
                               TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0, &recv_buf[0], &seg)) {
            if ((seg.flags & TCP_FLAG_FIN) != 0) {
                peer_seq = seg.seq + 1;
                tcp_send_segment(&gateway_mac[0], target_ip, target_port, local_port, my_seq + 1, peer_seq, TCP_FLAG_ACK, NULL, 0);
            }
        }
    } else {
        tcp_send_reliable(&gateway_mac[0], target_ip, target_port, local_port, my_seq, peer_seq,
                           TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0, &recv_buf[0], &seg);   // best-effort final ACK, result unused
    }

    return total_received > 0;
}

bool tcp_fetch(uint8_t* target_ip, uint16_t target_port, const char* request, uint16_t request_len,
               uint8_t* response_out, uint32_t max_response_len, uint32_t* response_len_out) {
    *response_len_out = 0;
    int slot = tcp_conn_open(target_ip, target_port);
    if (slot < 0) {
        return false;
    }
    bool ok = tcp_fetch_conn(g_tcp_connections[slot].local_port, target_ip, target_port,
                              request, request_len, response_out, max_response_len, response_len_out);
    tcp_conn_close(slot);
    return ok;
}

// --- Real interactive client stream (see tcp.h's own comment) ---

bool tcp_stream_open(uint8_t* ip, uint16_t port, tcp_conn_t* conn) {
    ensure_ip_configured();
    if (!arp_resolve(&g_gateway_ip[0], &conn->gateway_mac[0])) {
        return false;
    }
    int slot = tcp_conn_open(ip, port);
    if (slot < 0) {
        return false;
    }
    conn->pool_slot = slot;
    conn->local_port = g_tcp_connections[slot].local_port;
    int i = 0;
    while (i < 4) {
        conn->target_ip[i] = ip[i];
        i = i + 1;
    }
    conn->target_port = port;
    conn->pending_len = 0;
    conn->peer_finished = false;

    uint32_t my_seq = rand_next();  // unpredictable, as above
    uint8_t recv_buf[1500];
    tcp_segment_info seg;
    if (!tcp_send_reliable(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                            my_seq, 0, TCP_FLAG_SYN, NULL, 0, &recv_buf[0], &seg)) {
        tcp_conn_close(slot);
        return false;
    }
    if ((seg.flags & TCP_FLAG_RST) != 0
        || (seg.flags & TCP_FLAG_SYN) == 0 || (seg.flags & TCP_FLAG_ACK) == 0 || seg.ack != my_seq + 1) {
        tcp_conn_close(slot);
        return false;
    }
    conn->my_seq = my_seq + 1;
    conn->peer_seq = seg.seq + 1;
    tcp_send_segment(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                      conn->my_seq, conn->peer_seq, TCP_FLAG_ACK, NULL, 0);
    return true;
}

// Takes in one segment from the peer. Only the next in-order payload is
// kept (appended to pending_buf, if it fits); a duplicate, out-of-order
// or no-room segment is dropped and left for the peer to retransmit -
// it never gets spliced into the stream. Real bug fixed 2026-12-05 with
// the POSIX socket layer: the stream code used to take whatever segment
// arrived next as the next bytes (no sequence check at all) and a pure
// ACK as an empty read, so a 3000-byte echo came back as 2048 wrong
// bytes - invisible while the only user was TLS's strictly
// request/response exchange.
static void tcp_stream_absorb(tcp_conn_t* conn, uint8_t* recv_buf, tcp_segment_info* seg) {
    bool fin = (seg->flags & TCP_FLAG_FIN) != 0;
    if (seg->payload_len > 0 && seg->seq == conn->peer_seq
        && seg->payload_len <= TCP_STREAM_PENDING_BUF_LEN - conn->pending_len) {
        int i = 0;
        while (i < (int) seg->payload_len) {
            conn->pending_buf[conn->pending_len + i] = recv_buf[seg->payload_offset + i];
            i = i + 1;
        }
        conn->pending_len = (uint16_t) (conn->pending_len + seg->payload_len);
        conn->peer_seq = conn->peer_seq + seg->payload_len;
    }
    if (fin && !conn->peer_finished && seg->seq + seg->payload_len == conn->peer_seq) {
        conn->peer_seq = conn->peer_seq + 1;
        conn->peer_finished = true;
    }
    if (seg->payload_len > 0 || fin) {
        // ACK what we actually hold - a dropped segment re-ACKs the old
        // edge, which is exactly what tells the peer to resend it.
        tcp_send_segment(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                          conn->my_seq, conn->peer_seq, TCP_FLAG_ACK, NULL, 0);
    }
}

bool tcp_stream_send(tcp_conn_t* conn, const uint8_t* data, uint16_t len) {
    uint8_t recv_buf[1500];
    tcp_segment_info seg;
    uint32_t end_seq = conn->my_seq + len;
    int attempt = 0;
    while (attempt < TCP_MAX_ATTEMPTS) {
        if (!tcp_send_segment(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                               conn->my_seq, conn->peer_seq, TCP_FLAG_PSH | TCP_FLAG_ACK, (uint8_t*) data, len)) {
            return false;
        }
        // Wait for the ACK that actually covers this data - anything else
        // that arrives meanwhile (the peer's own data, an older ACK) is
        // absorbed, not mistaken for it.
        uint64_t start = g_tick_count;
        while (g_tick_count - start < TCP_RTO_TICKS) {
            uint64_t left = TCP_RTO_TICKS - (g_tick_count - start);
            if (!tcp_wait_segment(&conn->target_ip[0], conn->target_port, conn->local_port, left,
                                   &recv_buf[0], 1500, &seg)) {
                break;
            }
            if ((seg.flags & TCP_FLAG_RST) != 0) {
                return false;
            }
            tcp_stream_absorb(conn, &recv_buf[0], &seg);
            if ((seg.flags & TCP_FLAG_ACK) != 0 && (int32_t) (seg.ack - end_seq) >= 0) {
                conn->my_seq = end_seq;
                return true;
            }
        }
        attempt = attempt + 1;
    }
    return false;
}

bool tcp_stream_receive(tcp_conn_t* conn, uint8_t* buf, uint16_t max_len, uint64_t timeout_ticks, uint16_t* len_out) {
    uint8_t recv_buf[1500];
    tcp_segment_info seg;
    uint64_t start = g_tick_count;
    // Pure ACKs and dropped segments don't end the wait - only real
    // in-order bytes, the peer's FIN, or the timeout do.
    while (conn->pending_len == 0 && !conn->peer_finished) {
        uint64_t elapsed = g_tick_count - start;
        if (elapsed >= timeout_ticks) {
            break;
        }
        if (!tcp_wait_segment(&conn->target_ip[0], conn->target_port, conn->local_port, timeout_ticks - elapsed,
                               &recv_buf[0], 1500, &seg)) {
            break;
        }
        if ((seg.flags & TCP_FLAG_RST) != 0) {
            conn->peer_finished = true;
            break;
        }
        tcp_stream_absorb(conn, &recv_buf[0], &seg);
    }
    if (conn->pending_len == 0) {
        *len_out = 0;
        return false;
    }
    uint16_t copy_len = conn->pending_len;
    if (copy_len > max_len) {
        copy_len = max_len;
    }
    int i = 0;
    while (i < (int) copy_len) {
        buf[i] = conn->pending_buf[i];
        i = i + 1;
    }
    uint16_t remaining = (uint16_t) (conn->pending_len - copy_len);
    i = 0;
    while (i < (int) remaining) {
        conn->pending_buf[i] = conn->pending_buf[copy_len + i];
        i = i + 1;
    }
    conn->pending_len = remaining;
    *len_out = copy_len;
    return true;
}

void tcp_stream_close(tcp_conn_t* conn) {
    uint8_t recv_buf[1500];
    tcp_segment_info seg;
    if (!conn->peer_finished) {
        if (tcp_send_reliable(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                               conn->my_seq, conn->peer_seq, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0,
                               &recv_buf[0], &seg)) {
            if ((seg.flags & TCP_FLAG_FIN) != 0) {
                conn->peer_seq = seg.seq + 1;
                tcp_send_segment(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                                  conn->my_seq + 1, conn->peer_seq, TCP_FLAG_ACK, NULL, 0);
            }
        }
    } else {
        tcp_send_reliable(&conn->gateway_mac[0], &conn->target_ip[0], conn->target_port, conn->local_port,
                           conn->my_seq, conn->peer_seq, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0,
                           &recv_buf[0], &seg);  // best-effort final ACK, result unused
    }
    tcp_conn_close(conn->pool_slot);
}

// --- Real server side: listen/accept ---

tcp_listener g_tcp_listeners[TCP_LISTENER_SLOTS];

int tcp_listen(uint16_t port) {
    // The client path gets this for free via arp_resolve()'s own internal
    // call to arp_init() - a server has no IP to resolve before it can
    // listen, so this calls the same lazy NIC-bring-up directly. Real bug
    // found during this milestone's own QEMU verification: without this,
    // netdev_receive() was being polled before the NIC/rings existed at
    // all, so tcp_accept() always timed out with zero data ever seen.
    if (!arp_init()) {
        return -1;
    }
    int i = 0;
    while (i < TCP_LISTENER_SLOTS) {
        if (!g_tcp_listeners[i].used) {
            g_tcp_listeners[i].used = true;
            g_tcp_listeners[i].port = port;
            return i;
        }
        i = i + 1;
    }
    return -1;
}

// Same tick-bounded polling shape as tcp_wait_segment(), but the remote
// is unknown until a real SYN to local_port actually arrives - no
// src_ip/src_port filter, and the incoming frame's own source MAC
// (Ethernet header bytes 6-11) is captured so the reply can be addressed
// directly, no ARP round-trip needed.
static bool tcp_wait_syn(uint16_t local_port, uint64_t timeout_ticks, uint8_t* buf, uint16_t buf_len,
                          uint8_t* remote_mac_out, uint8_t* remote_ip_out, uint16_t* remote_port_out,
                          tcp_segment_info* info_out) {
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        yield();
        uint16_t len = netdev_receive(buf, buf_len);
        if (len == 0) {
            continue;
        }
        bool is_ip = buf[12] == 0x08 && buf[13] == 0x00;
        if (!is_ip) {
            continue;
        }
        uint8_t proto = buf[14 + 9];
        if (proto != IP_PROTOCOL_TCP) {
            continue;
        }
        uint16_t dst_port = (((uint16_t) buf[36]) << 8) | ((uint16_t) buf[37]);
        if (dst_port != local_port) {
            continue;
        }
        uint8_t flags = buf[47];
        if ((flags & TCP_FLAG_SYN) == 0) {
            continue;  // not a connection attempt
        }

        int i = 0;
        while (i < 6) {
            remote_mac_out[i] = buf[6 + i];
            i = i + 1;
        }
        i = 0;
        while (i < 4) {
            remote_ip_out[i] = buf[14 + 12 + i];
            i = i + 1;
        }
        *remote_port_out = (((uint16_t) buf[34]) << 8) | ((uint16_t) buf[35]);

        uint16_t ip_total_len = (((uint16_t) buf[16]) << 8) | ((uint16_t) buf[17]);
        uint32_t seq = (((uint32_t) buf[38]) << 24) | (((uint32_t) buf[39]) << 16) | (((uint32_t) buf[40]) << 8) | ((uint32_t) buf[41]);
        uint16_t tcp_header_len = (uint16_t) ((buf[46] >> 4) * 4);
        info_out->seq = seq;
        info_out->flags = flags;
        info_out->payload_len = (uint16_t) (ip_total_len - 20 - tcp_header_len);
        info_out->payload_offset = (uint16_t) (34 + tcp_header_len);
        return true;
    }
    return false;
}

static int tcp_conn_alloc_server(uint16_t local_port, uint8_t* remote_ip, uint16_t remote_port, uint8_t* remote_mac) {
    int i = 0;
    while (i < TCP_CONNECTION_SLOTS) {
        if (!g_tcp_connections[i].used) {
            g_tcp_connections[i].used = true;
            g_tcp_connections[i].local_port = local_port;
            int j = 0;
            while (j < 4) {
                g_tcp_connections[i].remote_ip[j] = remote_ip[j];
                j = j + 1;
            }
            g_tcp_connections[i].remote_port = remote_port;
            j = 0;
            while (j < 6) {
                g_tcp_connections[i].remote_mac[j] = remote_mac[j];
                j = j + 1;
            }
            return i;
        }
        i = i + 1;
    }
    return -1;
}

int tcp_accept(int listener_slot, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out) {
    uint16_t local_port = g_tcp_listeners[listener_slot].port;
    uint8_t recv_buf[1500];
    uint64_t start = g_tick_count;
    // Real bug fixed 2026-12-05: one failed handshake used to fail the
    // whole accept - and the first SYN read is often a stale one (a
    // client that tried before this port was listening has already
    // given up, so its SYN-ACK goes nowhere). Keep taking SYNs until one
    // completes or the overall timeout runs out.
    while (g_tick_count - start < timeout_ticks) {
        uint64_t left = timeout_ticks - (g_tick_count - start);
        uint8_t remote_mac[6];
        uint8_t remote_ip[4];
        uint16_t remote_port;
        tcp_segment_info syn_info;
        if (!tcp_wait_syn(local_port, left, &recv_buf[0], 1500, &remote_mac[0], &remote_ip[0],
                           &remote_port, &syn_info)) {
            return -1;
        }

        int slot = tcp_conn_alloc_server(local_port, &remote_ip[0], remote_port, &remote_mac[0]);
        if (slot < 0) {
            return -1;
        }

        uint32_t my_seq = rand_next();  // unpredictable, as above
        uint32_t peer_seq = syn_info.seq + 1;
        if (!tcp_send_segment(&remote_mac[0], &remote_ip[0], remote_port, local_port, my_seq, peer_seq,
                               TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0)) {
            tcp_conn_close(slot);
            return -1;
        }

        tcp_segment_info ack_info;
        bool established = tcp_wait_segment(&remote_ip[0], remote_port, local_port, TCP_RTO_TICKS * 2,
                                            &recv_buf[0], 1500, &ack_info)
            && (ack_info.flags & TCP_FLAG_ACK) != 0 && (ack_info.flags & TCP_FLAG_RST) == 0
            && ack_info.ack == my_seq + 1;
        if (!established) {
            tcp_conn_close(slot);
            continue;
        }
        my_seq = my_seq + 1;

        g_tcp_connections[slot].my_seq = my_seq;
        g_tcp_connections[slot].peer_seq = peer_seq;

        int i = 0;
        while (i < 4) {
            remote_ip_out[i] = remote_ip[i];
            i = i + 1;
        }
        *remote_port_out = remote_port;
        return slot;
    }
    return -1;
}

uint32_t tcp_server_send(int conn_slot, const uint8_t* data, uint16_t len) {
    tcp_connection* c = &g_tcp_connections[conn_slot];
    bool ok = tcp_send_segment(&c->remote_mac[0], &c->remote_ip[0], c->remote_port, c->local_port,
                                c->my_seq, c->peer_seq, TCP_FLAG_PSH | TCP_FLAG_ACK, (uint8_t*) data, len);
    if (!ok) {
        return 0;
    }
    c->my_seq = c->my_seq + len;
    return len;
}

uint32_t tcp_server_receive(int conn_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks) {
    tcp_connection* c = &g_tcp_connections[conn_slot];
    uint8_t recv_buf[1500];
    tcp_segment_info seg;
    uint64_t deadline = g_tick_count + timeout_ticks;

    // A real bare ACK (payload_len==0, e.g. the client's own automatic
    // ACK of our last echo) genuinely arrives on the wire and matches
    // tcp_wait_segment()'s filter - it must be skipped, not mistaken for
    // "the next message" the way a single unconditional wait would (a
    // real bug found via this milestone's own QEMU verification: round 2
    // of a 3-round echo test returned n=0 almost instantly instead of
    // genuinely waiting, because the client's ACK of round 1's echo was
    // consumed as if it were round 2's data). tcp_fetch_conn's own
    // client-side receive loop already has an equivalent skip (its
    // `if (seg.payload_len > 0)` guard, inside a loop that keeps waiting
    // otherwise) - this mirrors that for the single-call server API.
    while (g_tick_count < deadline) {
        if (!tcp_wait_segment(&c->remote_ip[0], c->remote_port, c->local_port, deadline - g_tick_count,
                               &recv_buf[0], 1500, &seg)) {
            return 0;
        }
        if (seg.payload_len == 0 && (seg.flags & TCP_FLAG_FIN) == 0) {
            continue;  // bare ACK - not real data, keep waiting
        }

        uint32_t copy_len = seg.payload_len;
        if (copy_len > max_len) {
            copy_len = max_len;
        }
        uint32_t i = 0;
        while (i < copy_len) {
            buf[i] = recv_buf[seg.payload_offset + i];
            i = i + 1;
        }
        c->peer_seq = c->peer_seq + seg.payload_len;
        // ACK what was just received, keeping seq state honest for later calls.
        tcp_send_segment(&c->remote_mac[0], &c->remote_ip[0], c->remote_port, c->local_port,
                          c->my_seq, c->peer_seq, TCP_FLAG_ACK, NULL, 0);
        if ((seg.flags & TCP_FLAG_FIN) != 0) {
            c->peer_seq = c->peer_seq + 1;
        }
        return copy_len;
    }
    return 0;
}

void tcp_server_close(int conn_slot) {
    tcp_connection* c = &g_tcp_connections[conn_slot];
    uint8_t recv_buf[1500];
    tcp_segment_info seg;
    tcp_send_segment(&c->remote_mac[0], &c->remote_ip[0], c->remote_port, c->local_port,
                      c->my_seq, c->peer_seq, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    // Best-effort final exchange, same tone as tcp_fetch_conn's own close.
    if (tcp_wait_segment(&c->remote_ip[0], c->remote_port, c->local_port, 500, &recv_buf[0], 1500, &seg)) {
        if ((seg.flags & TCP_FLAG_FIN) != 0) {
            c->peer_seq = seg.seq + 1;
            tcp_send_segment(&c->remote_mac[0], &c->remote_ip[0], c->remote_port, c->local_port,
                              c->my_seq + 1, c->peer_seq, TCP_FLAG_ACK, NULL, 0);
        }
    }
    tcp_conn_close(conn_slot);
}

void tcp_unlisten(int listener_slot) {
    g_tcp_listeners[listener_slot].used = false;
}

// Frees a connection slot (client stream pool or accepted server
// connection - both live in g_tcp_connections[]) without any wire
// traffic. For teardown paths that can't run the FIN exchange - process
// exit holds interrupts off, so the tick count a FIN/ACK wait polls
// would never advance. The peer sees the connection simply go silent.
void tcp_abort(int conn_slot) {
    tcp_conn_close(conn_slot);
}
