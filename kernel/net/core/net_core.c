// Central receive dispatch - see net_core.h.

#include "net_core.h"
#include "../netdev/netdev.h"
#include "../ip/ip.h"
#include "../tcp/tcp.h"
#include "../ndp/ndp.h"
#include "../arp/arp.h"
#include "../ipv6/ipv6.h"
#include "../../isr/isr.h"
#include "../../../proc/ipc/socket/socket.h"
#include "../../sched/task.h"
#include "../../isr/isr.h"

#define NET_BACKLOG_FRAMES 32
#define NET_BACKLOG_MAX_AGE 1000  // ticks: nobody wanted it in 10 s - drop it
#define NET_POLL_BATCH 512   // frames per net_poll() before timers get a turn
#define NET_UNCLAIMED_SPINS 20000

typedef struct {
    bool used;
    uint16_t len;
    uint64_t tick;
    uint8_t data[NET_FRAME_MAX];
} backlog_frame;

static backlog_frame g_backlog[NET_BACKLOG_FRAMES];
static uint8_t g_rx_frame[NET_FRAME_MAX];
static bool g_polling;            // net_poll() is not reentrant
static uint64_t g_last_poll_tick;

static void backlog_push(const uint8_t* frame, uint16_t len) {
    if (len > NET_FRAME_MAX) {
        return;  // a reassembled datagram: no protocol poller takes those
    }
    // A free slot, else the oldest frame goes - nobody was waiting for it.
    backlog_frame* slot = &g_backlog[0];
    for (int i = 0; i < NET_BACKLOG_FRAMES; i++) {
        if (!g_backlog[i].used) {
            slot = &g_backlog[i];
            break;
        }
        if (g_backlog[i].tick < slot->tick) {
            slot = &g_backlog[i];
        }
    }
    for (uint16_t i = 0; i < len; i++) {
        slot->data[i] = frame[i];
    }
    slot->len = len;
    slot->tick = g_tick_count;
    slot->used = true;
}

// UDP for a port a socket owns goes to that socket. False = not ours.
static bool deliver_udp(const uint8_t* frame, uint16_t len) {
    uint32_t ihl = (uint32_t) (frame[14] & 0x0F) * 4;
    uint32_t ip_total = ((uint32_t) frame[16] << 8) | frame[17];
    if (ihl < 20 || ip_total < ihl + 8 || 14 + ip_total > len) {
        return false;
    }
    const uint8_t* udp = frame + 14 + ihl;
    uint16_t src_port = (uint16_t) ((udp[0] << 8) | udp[1]);
    uint16_t dst_port = (uint16_t) ((udp[2] << 8) | udp[3]);
    uint32_t udp_len = ((uint32_t) udp[4] << 8) | udp[5];
    if (udp_len < 8 || udp_len > ip_total - ihl) {
        return false;
    }
    return socket_udp_deliver(dst_port, frame + 14 + 12, src_port, udp + 8, (uint16_t) (udp_len - 8));
}

// ICMP Destination Unreachable (v4 type 3, v6 type 1) -> tcp.c. The
// frame still goes to the backlog afterwards; nothing there wants it.
static void check_unreachable(const uint8_t* frame, uint16_t len, bool ipv4, bool ipv6) {
    if (ipv4 && frame[14 + 9] == 1) {
        uint32_t ihl = (uint32_t) (frame[14] & 0x0F) * 4;
        uint32_t total = ((uint32_t) frame[16] << 8) | frame[17];
        if (ihl >= 20 && total >= ihl + 8 && 14 + total <= len && frame[14 + ihl] == 3) {
            uint8_t code = frame[14 + ihl + 1];
            tcp_icmp_unreachable(4, frame + 14 + ihl + 8, total - ihl - 8, code == 2 || code == 3);
        }
    } else if (ipv6 && frame[14 + 6] == 58 && len >= 14 + 40 + 8 && frame[14 + 40] == 1) {
        uint32_t payload = ((uint32_t) frame[18] << 8) | frame[19];
        if (payload >= 8 && 14 + 40 + payload <= len) {
            tcp_icmp_unreachable(6, frame + 14 + 40 + 8, payload - 8, frame[14 + 41] == 4);
        }
    }
}

// ---- IPv4 reassembly (RFC 791, RFC 815 hole tracking by 8-byte block) ----
//
// A datagram whose fragments overlap is dropped whole (the attacks that
// rely on overlap - teardrop and friends - get nothing), and one that
// isn't complete within REASSEMBLY_TICKS is forgotten.

#define REASSEMBLY_SLOTS 4
#define REASSEMBLY_MAX (65535 - 14 - 60)  // payload: the whole frame must fit a uint16_t
#define REASSEMBLY_TICKS 3000         // RFC 791 suggests 15 s; we allow 30
#define REASSEMBLY_BLOCKS (REASSEMBLY_MAX / 8 + 1)

typedef struct {
    bool used;
    bool broken;                      // overlapped: drop when it times out
    uint8_t src[4];
    uint8_t dst[4];
    uint16_t id;
    uint8_t proto;
    uint64_t tick;
    uint32_t total;                   // payload length, known once the last fragment came
    uint32_t received;                // payload bytes received
    uint32_t max_end;                 // furthest payload byte received
    uint8_t header[14 + 60];          // ethernet + the first fragment's IP header
    uint32_t header_len;              // of the IP header
    bool have_first;
    uint8_t blocks[REASSEMBLY_BLOCKS / 8 + 1];
    uint8_t payload[REASSEMBLY_MAX];
} reassembly;

static reassembly g_reassembly[REASSEMBLY_SLOTS];
static uint8_t g_reassembled[14 + 60 + REASSEMBLY_MAX];
net_stats_t g_net_stats;

static void dispatch(const uint8_t* frame, uint16_t len);

static reassembly* reassembly_slot(const uint8_t* ip) {
    reassembly* free_slot = NULL;
    for (int i = 0; i < REASSEMBLY_SLOTS; i++) {
        reassembly* r = &g_reassembly[i];
        if (r->used && g_tick_count - r->tick > REASSEMBLY_TICKS) {
            r->used = false;
            g_net_stats.fragments_timed_out++;
        }
        if (!r->used) {
            if (free_slot == NULL) {
                free_slot = r;
            }
            continue;
        }
        if (r->id == ((ip[4] << 8) | ip[5]) && r->proto == ip[9] && r->src[0] == ip[12] && r->src[1] == ip[13] &&
            r->src[2] == ip[14] && r->src[3] == ip[15] && r->dst[0] == ip[16] && r->dst[1] == ip[17] &&
            r->dst[2] == ip[18] && r->dst[3] == ip[19]) {
            return r;
        }
    }
    if (free_slot == NULL) {
        return NULL;  // all busy: this fragment is lost, its sender retries
    }
    reassembly* r = free_slot;
    r->used = true;
    r->broken = false;
    r->id = (uint16_t) ((ip[4] << 8) | ip[5]);
    r->proto = ip[9];
    for (int k = 0; k < 4; k++) {
        r->src[k] = ip[12 + k];
        r->dst[k] = ip[16 + k];
    }
    r->tick = g_tick_count;
    r->total = 0;
    r->received = 0;
    r->max_end = 0;
    r->have_first = false;
    for (uint32_t k = 0; k < sizeof(r->blocks); k++) {
        r->blocks[k] = 0;
    }
    return r;
}

static void reassemble(const uint8_t* frame, uint16_t len) {
    const uint8_t* ip = frame + 14;
    uint32_t ihl = (uint32_t) (ip[0] & 0x0F) * 4;
    uint32_t ip_total = ((uint32_t) ip[2] << 8) | ip[3];
    if (ihl < 20 || ip_total < ihl || 14 + ip_total > len) {
        return;
    }
    uint32_t flags_offset = ((uint32_t) ip[6] << 8) | ip[7];
    bool more = (flags_offset & 0x2000) != 0;
    uint32_t offset = (flags_offset & 0x1FFF) * 8;
    uint32_t data_len = ip_total - ihl;
    if ((more && (data_len == 0 || data_len % 8 != 0)) || offset + data_len > REASSEMBLY_MAX) {
        return;  // malformed or past the 64KB limit
    }
    reassembly* r = reassembly_slot(ip);
    if (r == NULL) {
        return;
    }
    g_net_stats.fragments++;
    if (r->broken) {
        return;
    }
    // Overlap with anything already here: drop the whole datagram.
    uint32_t first_block = offset / 8;
    uint32_t last_block = (offset + data_len + 7) / 8;
    for (uint32_t b = first_block; b < last_block; b++) {
        if (r->blocks[b / 8] & (1 << (b % 8))) {
            r->broken = true;
            g_net_stats.fragments_overlapping++;
            return;
        }
    }
    if (!more) {
        if (r->total != 0 || offset + data_len < r->max_end) {
            r->broken = true;  // a second "last" fragment, or data past the end
            return;
        }
        r->total = offset + data_len;
    } else if (r->total != 0 && offset + data_len > r->total) {
        r->broken = true;
        return;
    }
    for (uint32_t b = first_block; b < last_block; b++) {
        r->blocks[b / 8] |= (uint8_t) (1 << (b % 8));
    }
    for (uint32_t k = 0; k < data_len; k++) {
        r->payload[offset + k] = ip[ihl + k];
    }
    r->received += data_len;
    if (offset + data_len > r->max_end) {
        r->max_end = offset + data_len;
    }
    if (offset == 0) {
        for (uint32_t k = 0; k < 14 + ihl; k++) {
            r->header[k] = frame[k];
        }
        r->header_len = ihl;
        r->have_first = true;
    }
    if (r->total == 0 || !r->have_first || r->received != r->total) {
        return;
    }
    // Complete: one unfragmented frame, dispatched like any other.
    uint32_t hl = r->header_len;
    for (uint32_t k = 0; k < 14 + hl; k++) {
        g_reassembled[k] = r->header[k];
    }
    uint8_t* out_ip = g_reassembled + 14;
    uint32_t total = hl + r->total;
    out_ip[2] = (uint8_t) (total >> 8);
    out_ip[3] = (uint8_t) total;
    out_ip[6] = 0;
    out_ip[7] = 0;
    out_ip[10] = 0;
    out_ip[11] = 0;
    uint16_t csum = ip_checksum(out_ip, hl);
    out_ip[10] = (uint8_t) (csum >> 8);
    out_ip[11] = (uint8_t) csum;
    for (uint32_t k = 0; k < r->total; k++) {
        out_ip[hl + k] = r->payload[k];
    }
    r->used = false;
    g_net_stats.reassembled++;
    dispatch(g_reassembled, (uint16_t) (14 + total));
}

// UDP over IPv6 for a socket's port: the checksum is mandatory there
// (RFC 8200 8.1) and checked here. False = not a socket's.
static bool deliver_udp6(const uint8_t* frame, uint16_t len) {
    const uint8_t* ip = frame + 14;
    uint32_t payload = ((uint32_t) ip[4] << 8) | ip[5];
    if (payload < 8 || 14 + 40 + payload > len) {
        return false;
    }
    const uint8_t* udp = ip + 40;
    uint32_t udp_len = ((uint32_t) udp[4] << 8) | udp[5];
    if (udp_len < 8 || udp_len > payload || (udp[6] == 0 && udp[7] == 0)) {
        return false;
    }
    if (ipv6_upper_layer_checksum((uint8_t*) ip + 8, (uint8_t*) ip + 24, 17, (uint8_t*) udp, (uint16_t) udp_len) != 0) {
        return true;  // corrupt: dropped
    }
    uint16_t src_port = (uint16_t) ((udp[0] << 8) | udp[1]);
    uint16_t dst_port = (uint16_t) ((udp[2] << 8) | udp[3]);
    return socket_udp_deliver6(dst_port, ip + 8, src_port, udp + 8, (uint16_t) (udp_len - 8));
}

static void dispatch(const uint8_t* frame, uint16_t len) {
    bool ipv4 = len >= 34 && frame[12] == 0x08 && frame[13] == 0x00 && (frame[14] >> 4) == 4;
    if (ipv4 && ((frame[14 + 6] & 0x20) != 0 || (((frame[14 + 6] & 0x1F) << 8) | frame[14 + 7]) != 0)) {
        reassemble(frame, len);
        return;
    }
    if (ipv4 && frame[14 + 9] == 6) {
        tcp_input(frame, len);
        return;
    }
    if (ipv4 && frame[14 + 9] == 17 && deliver_udp(frame, len)) {
        return;
    }
    if (len >= 42 && frame[12] == 0x08 && frame[13] == 0x06 && arp_handle_frame(frame, len)) {
        return;  // a request for us, answered
    }
    bool ipv6 = len >= 54 && frame[12] == 0x86 && frame[13] == 0xDD && (frame[14] >> 4) == 6;
    if (ipv6 && frame[14 + 6] == 6) {
        tcp_input6(frame, len);
        return;
    }
    if (ipv6 && frame[14 + 6] == 17 && deliver_udp6(frame, len)) {
        return;
    }
    if (ipv6 && ndp_answer_solicitation(frame, len)) {
        return;
    }
    check_unreachable(frame, len, ipv4, ipv6);
    backlog_push(frame, len);
}

#ifdef NET_HOST_TEST
// tools/net_test/net_host_test.c runs this code as a normal process,
// single-threaded: cli would fault there.
uint64_t net_lock(void) {
    return 0;
}

void net_unlock(uint64_t saved_flags) {
    (void) saved_flags;
}
#else
uint64_t net_lock(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

void net_unlock(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}
#endif

void net_poll(void) {
    uint64_t flags = net_lock();
    if (g_polling) {
        net_unlock(flags);
        return;
    }
    g_polling = true;
    for (int i = 0; i < NET_POLL_BATCH; i++) {
        uint16_t len = netdev_try_receive(g_rx_frame, sizeof(g_rx_frame));
        if (len == 0) {
            break;
        }
        dispatch(g_rx_frame, len > NET_FRAME_MAX ? NET_FRAME_MAX : len);
    }
    tcp_after_poll();
    g_last_poll_tick = g_tick_count;
    g_polling = false;
    net_unlock(flags);
}

void net_task_entry(void) {
    for (;;) {
        // Only when nobody else is polling: a busy waiter already keeps
        // every connection serviced, and competing with it for the kernel
        // lock costs throughput.
        if (tcp_needs_service() && g_tick_count - g_last_poll_tick >= 2) {
            net_poll();
        }
        ip_lease_check();
        sleep_ticks(1);
    }
}

// The oldest backlog frame `match` accepts, removed and copied out; 0 if
// none. Frames past NET_BACKLOG_MAX_AGE are dropped on the way.
static uint16_t backlog_take(uint8_t* buf, uint16_t max_len, net_frame_match match, const void* ctx) {
    uint64_t flags = net_lock();
    backlog_frame* best = NULL;
    for (int i = 0; i < NET_BACKLOG_FRAMES; i++) {
        backlog_frame* f = &g_backlog[i];
        if (!f->used) {
            continue;
        }
        if (g_tick_count - f->tick > NET_BACKLOG_MAX_AGE) {
            f->used = false;
            continue;
        }
        if ((best == NULL || f->tick < best->tick) && match(f->data, f->len, ctx)) {
            best = f;
        }
    }
    uint16_t len = 0;
    if (best != NULL) {
        len = best->len;
        uint16_t n = len < max_len ? len : max_len;
        for (uint16_t i = 0; i < n; i++) {
            buf[i] = best->data[i];
        }
        best->used = false;
    }
    net_unlock(flags);
    return len;
}

uint16_t net_receive_matching(uint8_t* buf, uint16_t max_len, net_frame_match match, const void* ctx) {
    for (uint32_t spins = 0; spins < NET_UNCLAIMED_SPINS; spins++) {
        uint16_t len = backlog_take(buf, max_len, match, ctx);
        if (len > 0) {
            return len;
        }
        net_poll();
    }
    return 0;
}

void net_link_changed(void) {
    arp_cache_flush();
    ndp_cache_flush();
}
