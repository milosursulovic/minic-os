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

static bool same_bytes(const uint8_t* a, const uint8_t* b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

// One's-complement sum of big-endian 16-bit words, folded.
static uint32_t sum_words(uint32_t sum, const uint8_t* data, uint32_t len) {
    uint32_t i = 0;
    for (; i + 1 < len; i += 2) {
        sum += ((uint32_t) data[i] << 8) | data[i + 1];
    }
    if (i < len) {
        sum += (uint32_t) data[i] << 8;
    }
    return (sum & 0xFFFF) + (sum >> 16);
}

// Our address, the limited broadcast or our subnet's broadcast.
static bool ipv4_for_us(const uint8_t* dst) {
    bool all_ones = dst[0] == 255 && dst[1] == 255 && dst[2] == 255 && dst[3] == 255;
    bool subnet_broadcast = true;
    for (int i = 0; i < 4; i++) {
        subnet_broadcast = subnet_broadcast && (dst[i] | g_subnet_mask[i]) == 255 &&
                           (dst[i] & g_subnet_mask[i]) == (g_my_ip[i] & g_subnet_mask[i]);
    }
    return same_bytes(dst, g_my_ip, 4) || all_ones || subnet_broadcast;
}

// UDP for a port a socket owns goes to that socket, addressed to us and
// with its checksum right (optional over IPv4: 0 = none sent). False =
// not a socket's: the backlog's pollers (DHCP) may still want it.
static bool deliver_udp(const uint8_t* frame, uint16_t len) {
    uint32_t ihl = (uint32_t) (frame[14] & 0x0F) * 4;
    uint32_t ip_total = ((uint32_t) frame[16] << 8) | frame[17];
    if (ihl < 20 || ip_total < ihl + 8 || 14 + ip_total > len || !ipv4_for_us(frame + 14 + 16)) {
        return false;
    }
    const uint8_t* udp = frame + 14 + ihl;
    uint16_t src_port = (uint16_t) ((udp[0] << 8) | udp[1]);
    uint16_t dst_port = (uint16_t) ((udp[2] << 8) | udp[3]);
    uint32_t udp_len = ((uint32_t) udp[4] << 8) | udp[5];
    if (udp_len < 8 || udp_len > ip_total - ihl) {
        return false;
    }
    if (udp[6] != 0 || udp[7] != 0) {
        uint8_t pseudo[4] = {0, 17, (uint8_t) (udp_len >> 8), (uint8_t) udp_len};
        uint32_t sum = sum_words(0, frame + 14 + 12, 8);  // source and destination address
        sum = sum_words(sum, pseudo, 4);
        sum = sum_words(sum, udp, udp_len);
        while ((sum >> 16) != 0) {
            sum = (sum & 0xFFFF) + (sum >> 16);
        }
        if (sum != 0xFFFF) {
            return true;  // corrupt: dropped
        }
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
            const uint8_t* icmp = frame + 14 + ihl;
            uint8_t code = icmp[1];
            if (code == 4) {
                // Fragmentation needed and DF set (RFC 1191): next-hop MTU at 6..7.
                uint32_t mtu = ((uint32_t) icmp[6] << 8) | icmp[7];
                tcp_icmp_too_big(4, icmp + 8, total - ihl - 8, mtu);
            } else {
                tcp_icmp_unreachable(4, icmp + 8, total - ihl - 8, code == 2 || code == 3);
            }
        }
    } else if (ipv6 && frame[14 + 6] == 58 && len >= 14 + 40 + 8) {
        uint32_t payload = ((uint32_t) frame[18] << 8) | frame[19];
        const uint8_t* icmp = frame + 14 + 40;
        if (payload >= 8 && 14 + 40 + payload <= len) {
            if (icmp[0] == 1) {
                tcp_icmp_unreachable(6, icmp + 8, payload - 8, icmp[1] == 4);
            } else if (icmp[0] == 2) {
                // Packet Too Big (RFC 8201): MTU at 4..7.
                uint32_t mtu = ((uint32_t) icmp[4] << 24) | ((uint32_t) icmp[5] << 16) | ((uint32_t) icmp[6] << 8) | icmp[7];
                tcp_icmp_too_big(6, icmp + 8, payload - 8, mtu);
            }
        }
    }
}

// ---- Reassembly: IPv4 (RFC 791) and IPv6 (RFC 8200 4.5), hole tracking
// by 8-byte block (RFC 815) ----
//
// A datagram whose fragments overlap is dropped whole (the attacks that
// rely on overlap - teardrop and friends - get nothing; RFC 5722 makes it
// mandatory for IPv6), and one that isn't complete within
// REASSEMBLY_TICKS is forgotten.

#define REASSEMBLY_SLOTS 4
#define REASSEMBLY_MAX (65535 - 14 - 60)  // payload: the whole frame must fit a uint16_t
#define REASSEMBLY_TICKS 3000         // RFC 791 suggests 15 s, RFC 8200 60 s; we allow 30
#define REASSEMBLY_BLOCKS (REASSEMBLY_MAX / 8 + 1)

typedef struct {
    bool used;
    bool broken;                      // overlapped: drop when it times out
    uint8_t family;                   // 4 or 6
    uint8_t src[16];                  // IPv4 uses the first 4 bytes
    uint8_t dst[16];
    uint32_t id;                      // 16 bits for IPv4, 32 for IPv6
    uint8_t proto;
    uint64_t tick;
    uint32_t total;                   // payload length, known once the last fragment came
    uint32_t received;                // payload bytes received
    uint32_t max_end;                 // furthest payload byte received
    uint8_t header[14 + 60];          // ethernet + the first fragment's IP header
    uint32_t header_len;              // of the IP header (IPv6: the fixed 40 bytes)
    bool have_first;
    uint8_t blocks[REASSEMBLY_BLOCKS / 8 + 1];
    uint8_t payload[REASSEMBLY_MAX];
} reassembly;

static reassembly g_reassembly[REASSEMBLY_SLOTS];
static uint8_t g_reassembled[14 + 60 + REASSEMBLY_MAX];
static uint8_t g_normalized[14 + 40 + REASSEMBLY_MAX];  // an IPv6 packet without its extension headers
static bool g_dispatching_reassembled;
net_stats_t g_net_stats;

static void dispatch(const uint8_t* frame, uint16_t len);

static reassembly* reassembly_slot(uint8_t family, const uint8_t* src, const uint8_t* dst, uint32_t id,
                                   uint8_t proto) {
    uint32_t alen = family == 4 ? 4 : 16;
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
        if (r->family == family && r->id == id && r->proto == proto && same_bytes(r->src, src, alen) &&
            same_bytes(r->dst, dst, alen)) {
            return r;
        }
    }
    if (free_slot == NULL) {
        // All busy: a new datagram pushes out a broken one, else the
        // oldest. Refusing it instead let four never-finished first
        // fragments, resent every 30 s, block all reassembly.
        for (int i = 0; i < REASSEMBLY_SLOTS; i++) {
            reassembly* r = &g_reassembly[i];
            if (free_slot == NULL || (r->broken && !free_slot->broken) ||
                (r->broken == free_slot->broken && r->tick < free_slot->tick)) {
                free_slot = r;
            }
        }
        g_net_stats.fragments_evicted++;
    }
    reassembly* r = free_slot;
    r->used = true;
    r->broken = false;
    r->family = family;
    r->id = id;
    r->proto = proto;
    for (uint32_t k = 0; k < alen; k++) {
        r->src[k] = src[k];
        r->dst[k] = dst[k];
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

// One fragment's data at byte `offset` of the datagram. `header` (ethernet +
// IP header, `header_len` bytes of IP) is kept from the offset-0 fragment.
// True once the datagram is complete.
static bool reassembly_add(reassembly* r, uint32_t offset, const uint8_t* data, uint32_t data_len, bool more,
                           const uint8_t* header, uint32_t header_len) {
    g_net_stats.fragments++;
    if (r->broken) {
        return false;
    }
    // Overlap with anything already here: drop the whole datagram.
    uint32_t first_block = offset / 8;
    uint32_t last_block = (offset + data_len + 7) / 8;
    for (uint32_t b = first_block; b < last_block; b++) {
        if (r->blocks[b / 8] & (1 << (b % 8))) {
            r->broken = true;
            g_net_stats.fragments_overlapping++;
            return false;
        }
    }
    if (!more) {
        if (r->total != 0 || offset + data_len < r->max_end) {
            r->broken = true;  // a second "last" fragment, or data past the end
            return false;
        }
        r->total = offset + data_len;
    } else if (r->total != 0 && offset + data_len > r->total) {
        r->broken = true;
        return false;
    }
    for (uint32_t b = first_block; b < last_block; b++) {
        r->blocks[b / 8] |= (uint8_t) (1 << (b % 8));
    }
    for (uint32_t k = 0; k < data_len; k++) {
        r->payload[offset + k] = data[k];
    }
    r->received += data_len;
    if (offset + data_len > r->max_end) {
        r->max_end = offset + data_len;
    }
    if (offset == 0) {
        for (uint32_t k = 0; k < 14 + header_len; k++) {
            r->header[k] = header[k];
        }
        r->header_len = header_len;
        r->have_first = true;
    }
    return r->total != 0 && r->have_first && r->received == r->total;
}

// A complete datagram: one unfragmented frame, dispatched like any other.
// Nothing inside it gets reassembled again (an IPv6 fragment header in a
// reassembled datagram is refused), so this never recurses more than once.
static void reassembly_finish(reassembly* r) {
    uint32_t hl = r->header_len;
    for (uint32_t k = 0; k < 14 + hl; k++) {
        g_reassembled[k] = r->header[k];
    }
    uint8_t* out_ip = g_reassembled + 14;
    uint32_t frame_len;
    if (r->family == 4) {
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
        frame_len = 14 + total;
    } else {
        out_ip[4] = (uint8_t) (r->total >> 8);
        out_ip[5] = (uint8_t) r->total;
        out_ip[6] = r->proto;
        frame_len = 14 + 40 + r->total;
    }
    for (uint32_t k = 0; k < r->total; k++) {
        out_ip[hl + k] = r->payload[k];
    }
    r->used = false;
    g_net_stats.reassembled++;
    g_dispatching_reassembled = true;
    dispatch(g_reassembled, (uint16_t) frame_len);
    g_dispatching_reassembled = false;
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
    bool broadcast = ip[16] == 255 && ip[17] == 255 && ip[18] == 255 && ip[19] == 255;
    if (!broadcast && !same_bytes(ip + 16, g_my_ip, 4)) {
        return;  // not for us: it gets no slot
    }
    reassembly* r = reassembly_slot(4, ip + 12, ip + 16, ((uint32_t) ip[4] << 8) | ip[5], ip[9]);
    if (r != NULL && reassembly_add(r, offset, ip + ihl, data_len, more, frame, ihl)) {
        reassembly_finish(r);
    }
}

// ---- IPv6 extension headers (RFC 8200 4) ----
//
// Hop-by-Hop, Routing (segments left 0) and Destination Options are
// skipped - none of their options is one we act on - and a Fragment header
// sends the packet to reassembly. What reaches the protocols is always a
// plain 40-byte header followed by the upper-layer data.

static bool ipv6_extension_header(uint8_t next) {
    return next == 0 || next == 43 || next == 44 || next == 60;
}

static void ipv6_extensions(const uint8_t* frame, uint16_t len) {
    const uint8_t* ip = frame + 14;
    uint32_t end = 40 + (((uint32_t) ip[4] << 8) | ip[5]);
    if (14 + end > len) {
        return;
    }
    uint8_t next = ip[6];
    uint32_t off = 40;
    bool first = true;
    while (ipv6_extension_header(next)) {
        if (off + 8 > end || (next == 0 && !first)) {
            return;  // truncated, or Hop-by-Hop anywhere but first
        }
        first = false;
        const uint8_t* h = ip + off;
        if (next == 44) {
            uint32_t offset = (((uint32_t) h[2] << 8) | h[3]) & 0xFFF8;
            bool more = (h[3] & 1) != 0;
            uint32_t data_len = end - off - 8;
            if (offset == 0 && !more) {
                next = h[0];  // atomic fragment (RFC 6946): an ordinary packet
                off += 8;
                continue;
            }
            if (g_dispatching_reassembled || (more && (data_len == 0 || data_len % 8 != 0)) ||
                offset + data_len > REASSEMBLY_MAX) {
                return;  // a fragment inside a reassembled datagram, malformed, or past 64KB
            }
            bool ours = same_bytes(ip + 24, g_my_ipv6_link_local, 16) ||
                        (g_ipv6_global_valid && same_bytes(ip + 24, g_my_ipv6_global, 16));
            if (!ours) {
                return;  // not for us: it gets no slot
            }
            uint32_t id = ((uint32_t) h[4] << 24) | ((uint32_t) h[5] << 16) | ((uint32_t) h[6] << 8) | h[7];
            reassembly* r = reassembly_slot(6, ip + 8, ip + 24, id, h[0]);
            // The unfragmentable headers before this one are dropped with
            // the rest: the reassembled packet keeps only the fixed header.
            if (r != NULL && reassembly_add(r, offset, h + 8, data_len, more, frame, 40)) {
                reassembly_finish(r);
            }
            return;
        }
        uint32_t header_len = ((uint32_t) h[1] + 1) * 8;
        if (off + header_len > end || (next == 43 && h[3] != 0)) {
            return;  // truncated, or a route through us - we don't forward
        }
        next = h[0];
        off += header_len;
    }
    for (uint32_t k = 0; k < 14 + 40; k++) {
        g_normalized[k] = frame[k];
    }
    uint32_t payload = end - off;
    g_normalized[14 + 4] = (uint8_t) (payload >> 8);
    g_normalized[14 + 5] = (uint8_t) payload;
    g_normalized[14 + 6] = next;
    for (uint32_t k = 0; k < payload; k++) {
        g_normalized[14 + 40 + k] = ip[off + k];
    }
    dispatch(g_normalized, (uint16_t) (14 + 40 + payload));
}

// UDP over IPv6 for a socket's port: the checksum is mandatory there
// (RFC 8200 8.1) and checked here. False = not a socket's.
static bool deliver_udp6(const uint8_t* frame, uint16_t len) {
    const uint8_t* ip = frame + 14;
    uint32_t payload = ((uint32_t) ip[4] << 8) | ip[5];
    if (payload < 8 || 14 + 40 + payload > len) {
        return false;
    }
    bool ours = same_bytes(ip + 24, g_my_ipv6_link_local, 16) ||
                (g_ipv6_global_valid && same_bytes(ip + 24, g_my_ipv6_global, 16));
    if (!ours) {
        return false;  // another host's (or a multicast group's): no socket gets it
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
    if (ipv4) {
        // The header checksum (RFC 1122 3.2.1.2): a corrupt header could
        // name any protocol, address or fragment offset.
        uint32_t ihl = (uint32_t) (frame[14] & 0x0F) * 4;
        if (ihl < 20 || 14 + ihl > len || sum_words(0, frame + 14, ihl) != 0xFFFF) {
            return;
        }
    }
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
    if (ipv6 && ipv6_extension_header(frame[14 + 6])) {
        ipv6_extensions(frame, len);
        return;
    }
    if (ipv6 && g_dispatching_reassembled && frame[14 + 6] == 58 && len >= 14 + 40 + 1 && frame[14 + 40] >= 133 &&
        frame[14 + 40] <= 137) {
        return;  // Neighbor Discovery in fragments: dropped (RFC 6980)
    }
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
        // What was copied, never the frame's own length: callers parse up
        // to what they got, and their buffers are smaller than a frame.
        len = best->len < max_len ? best->len : max_len;
        for (uint16_t i = 0; i < len; i++) {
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
