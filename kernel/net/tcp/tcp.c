// TCP - see tcp.h. One control block per connection; net_core.c feeds
// every incoming segment to tcp_input() and calls tcp_after_poll() after
// each batch, which flushes delayed ACKs and runs the timers. Nothing here
// waits except tcp_wait() (and the blocking helpers in tcp_compat.c).
//
// Off-subnet hosts are reached through the gateway's MAC (ARP-resolved)
// while the IP header names the real remote host; accepted connections
// answer the MAC their SYN came from.

#include "tcp.h"
#include "../core/net_core.h"
#include "../../lib/rand.h"
#include "../ip/ip.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../ipv6/ipv6.h"
#include "../ndp/ndp.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

#define IP_PROTOCOL_TCP 6

#define FLAG_FIN 0x01
#define FLAG_SYN 0x02
#define FLAG_RST 0x04
#define FLAG_PSH 0x08
#define FLAG_ACK 0x10

#define OUR_MSS 1460              // IPv4: 1500 - 20 - 20; IPv6 is 20 less
#define DEFAULT_PEER_MSS 536
#define MIN_PEER_MSS 88            // smaller announced MSS values are raised to this (as Linux does)
#define MAX_WINDOW_FIELD 65535    // the 16-bit window field
#define OUR_WSCALE 2              // RFC 7323: our window counts in 4-byte units
#define MAX_WSCALE 14
#define SACK_RANGES 8             // the peer's SACKed ranges we remember
#define SACK_BLOCKS_SENT 4        // RFC 2018: what fits beside the header
#define INITIAL_CWND_SEGMENTS 10  // RFC 6928

// Timers, in ticks (100 per second).
#define RTO_INITIAL 100           // RFC 6298: 1 s
#define RTO_MIN 20
#define RTO_MAX 6000
#define SYN_RETRIES 4             // 1+2+4+8 s, then the connect fails
#define DATA_RETRIES 8
#define TIME_WAIT_TICKS 6000      // 60 s (2 x a 30 s MSL); a full table reuses the oldest
#define KEEPALIVE_INTERVAL 1000   // 10 s between unanswered probes
#define KEEPALIVE_PROBES 5        // then the peer is gone
#define PMTU_SLOTS 16
#define PMTU_TICKS 60000          // a learned path MTU is kept 10 minutes (RFC 1191 suggests 10)
#define PMTU_MIN_V4 576           // smaller reports are ignored: no forging a 68-byte MTU
#define PMTU_MIN_V6 1280          // the IPv6 minimum link MTU
#define FIN_WAIT_2_TICKS 6000     // an orphan whose peer never closes
#define ORPHAN_TICKS 6000         // any closed-by-us connection still unfinished after 60 s is reset

#define OOO_RANGES 8
#define LISTEN_BACKLOG 8

#define TCP_EPHEMERAL_FIRST 49152
#define TCP_EPHEMERAL_COUNT 16384

typedef struct {
    uint8_t state;
    bool owned;            // a socket or kernel caller holds this index
    int8_t listener;       // >= 0: came in on this listener, not accepted yet
    uint8_t error;
    uint32_t accept_order;

    uint8_t family;         // 4 or 6
    uint8_t remote_ip[16];  // 4 bytes used for IPv4
    uint8_t local_ip[16];   // the address of ours this connection uses
    uint16_t remote_port;
    uint16_t local_port;
    uint8_t next_hop_mac[6];

    // Send side. The ring holds [snd_una, snd_una + tx_len): sent but
    // unacknowledged bytes first, then not yet sent ones.
    uint32_t iss;
    uint32_t snd_una;
    uint32_t snd_nxt;       // next to send (moves back on a retransmission timeout)
    uint32_t snd_max;       // highest ever sent: what an ACK may cover
    uint32_t snd_wnd;
    uint32_t snd_wl1;
    uint32_t snd_wl2;
    uint32_t tx_start;
    uint32_t tx_len;
    uint16_t mss;
    bool fin_queued;
    bool fin_sent;          // our FIN is inside [snd_una, snd_nxt)
    bool fin_out;           // our FIN went out at least once, at fin_seq_out
    uint32_t fin_seq_out;
    uint32_t cwnd;
    uint32_t ssthresh;
    uint8_t dupacks;
    // RFC 7323 window scaling and RFC 2018 SACK, when both sides offered
    // them in the SYNs: shifts are 0 and sack_ok false otherwise.
    uint8_t snd_wscale;     // the peer's: its window field << this
    uint8_t rcv_wscale;     // ours: our window field >> this
    bool sack_ok;
    bool peer_offered_wscale;  // SYN_RCVD: echo only what the SYN offered
    bool peer_offered_sack;
    // The sender's SACK scoreboard: ranges of [snd_una, snd_max) the peer
    // holds. Recovery retransmits only the holes between them.
    uint32_t sacked_start[SACK_RANGES];
    uint32_t sacked_end[SACK_RANGES];
    uint8_t sacked_count;
    bool in_recovery;
    uint32_t recovery_point;  // snd_max when fast recovery began
    uint32_t rexmit_next;     // first byte not yet retransmitted in this recovery

    uint64_t rto_deadline;  // 0 = timer off
    uint32_t rto;
    uint32_t srtt8;         // smoothed RTT x 8 (0 = no sample yet)
    uint32_t rttvar8;
    uint8_t retries;
    bool rtt_active;
    uint32_t rtt_seq;
    uint64_t rtt_start;

    // Receive side. The ring holds [rcv_nxt - rx_len, rcv_nxt) for the
    // reader; bytes for seq s >= rcv_nxt go at rx_start + rx_len +
    // (s - rcv_nxt), and ooo[] records which of them arrived.
    uint32_t irs;
    uint32_t rcv_nxt;
    uint32_t rx_start;
    uint32_t rx_len;
    uint32_t ooo_start[OOO_RANGES];
    uint32_t ooo_end[OOO_RANGES];
    uint8_t ooo_count;
    uint32_t ooo_latest;    // start of the range the last out-of-order segment joined (SACK's first block)
    bool fin_pending;       // the peer's FIN seen, maybe ahead of a hole
    uint32_t fin_seq;
    bool fin_received;      // ... and consumed: EOF after the buffered bytes
    bool ack_pending;
    uint32_t last_adv_wnd;

    uint64_t state_deadline;  // TIME_WAIT / FIN_WAIT_2 end
    uint64_t orphan_deadline; // closed by its owner: reset if still not finished by then (0 = owned)
    uint32_t max_snd_wnd;     // the largest window the peer has offered (RFC 5961 5.2)

    // Keepalive (RFC 1122 4.2.3.6): off unless the owner turns it on.
    uint64_t keepalive_idle;  // ticks of silence before probing; 0 = off
    uint64_t last_rx_tick;    // the last segment from the peer
    uint8_t keepalive_sent;   // unanswered probes
} tcb;

typedef struct {
    bool used;
    uint16_t port;
} listener_t;

static tcb g_tcb[TCP_MAX_CONNECTIONS];
static listener_t g_listeners[TCP_MAX_LISTENERS];
static uint8_t g_rx_ring[TCP_MAX_CONNECTIONS][TCP_RX_BUFFER];
static uint8_t g_tx_ring[TCP_MAX_CONNECTIONS][TCP_TX_BUFFER];
static uint32_t g_accept_counter;
static uint32_t g_data_segments_seen;

tcp_stats_t g_tcp_stats;
uint32_t g_tcp_debug_drop_every;

static int32_t seq_diff(uint32_t a, uint32_t b) {
    return (int32_t) (a - b);
}

static uint16_t be16(const uint8_t* p) {
    return (uint16_t) ((p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

typedef struct {
    uint16_t mss;           // 0 = not given
    int wscale;             // -1 = not given
    bool sack_permitted;
    uint32_t sack_start[4];
    uint32_t sack_end[4];
    int sack_blocks;
} tcp_options;

static void parse_options(const uint8_t* options, uint32_t len, tcp_options* o) {
    o->mss = 0;
    o->wscale = -1;
    o->sack_permitted = false;
    o->sack_blocks = 0;
    uint32_t i = 0;
    while (i < len) {
        uint8_t kind = options[i];
        if (kind == 0) {
            break;
        }
        if (kind == 1) {
            i++;
            continue;
        }
        if (i + 1 >= len || options[i + 1] < 2 || i + options[i + 1] > len) {
            break;  // malformed: ignore the rest
        }
        uint8_t olen = options[i + 1];
        if (kind == 2 && olen == 4) {
            o->mss = be16(options + i + 2);
        } else if (kind == 3 && olen == 3) {
            o->wscale = options[i + 2] > MAX_WSCALE ? MAX_WSCALE : options[i + 2];  // RFC 7323 2.3
        } else if (kind == 4 && olen == 2) {
            o->sack_permitted = true;
        } else if (kind == 5 && olen >= 10 && (olen - 2) % 8 == 0) {
            for (uint32_t k = 0; k < (uint32_t) (olen - 2) / 8 && o->sack_blocks < 4; k++) {
                o->sack_start[o->sack_blocks] = be32(options + i + 2 + 8 * k);
                o->sack_end[o->sack_blocks] = be32(options + i + 6 + 8 * k);
                o->sack_blocks++;
            }
        }
        i += olen;
    }
}

static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) v;
}

static void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) (v >> 16);
    p[2] = (uint8_t) (v >> 8);
    p[3] = (uint8_t) v;
}

static uint32_t csum_add(uint32_t sum, const uint8_t* data, uint32_t len) {
    uint32_t i = 0;
    while (i + 1 < len) {
        sum += ((uint32_t) data[i] << 8) | data[i + 1];
        i += 2;
    }
    if (i < len) {
        sum += (uint32_t) data[i] << 8;
    }
    return sum;
}

static uint16_t csum_fold(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t) sum;
}

static uint32_t addr_len(uint8_t family) {
    return family == 6 ? 16 : 4;
}

static uint16_t our_mss(uint8_t family) {
    return family == 6 ? OUR_MSS - 20 : OUR_MSS;
}

// The pseudo-header sum: RFC 793 for IPv4, RFC 8200 8.1 for IPv6.
static uint32_t pseudo_sum(uint8_t family, const uint8_t* src, const uint8_t* dst, uint32_t tcp_len) {
    uint32_t sum = csum_add(0, src, addr_len(family));
    sum = csum_add(sum, dst, addr_len(family));
    return sum + IP_PROTOCOL_TCP + (tcp_len >> 16) + (tcp_len & 0xFFFF);
}

static uint32_t window_now(const tcb* t) {
    uint32_t free_space = TCP_RX_BUFFER - t->rx_len;
    uint32_t max = (uint32_t) MAX_WINDOW_FIELD << t->rcv_wscale;
    return free_space > max ? max : free_space;
}

static bool valid(int conn) {
    return conn >= 0 && conn < TCP_MAX_CONNECTIONS && g_tcb[conn].state != TCP_STATE_FREE;
}

// ---------------------------------------------------------------------
// Output.

// One segment. The payload comes from `ring` (with wrap) or is absent.
static void send_raw(const uint8_t* mac, uint8_t family, const uint8_t* src_ip, const uint8_t* dst_ip,
                     uint16_t src_port, uint16_t dst_port, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                     const uint8_t* options, uint32_t options_len, const uint8_t* ring, uint32_t ring_size,
                     uint32_t ring_pos, uint32_t len) {
    uint8_t frame[14 + 40 + 60 + OUR_MSS];
    for (int i = 0; i < 6; i++) {
        frame[i] = mac[i];
    }
    netdev_get_mac(&frame[6]);
    uint32_t header_len = 20 + options_len;  // options_len: a multiple of 4
    uint32_t ip_len = family == 6 ? 40 : 20;
    if (family == 6) {
        frame[12] = 0x86;
        frame[13] = 0xDD;
        ipv6_build_header(&frame[14], (uint8_t*) src_ip, (uint8_t*) dst_ip, IP_PROTOCOL_TCP,
                          (uint16_t) (header_len + len));
    } else {
        frame[12] = 0x08;
        frame[13] = 0x00;
        ip_build_header(&frame[14], (uint8_t*) src_ip, (uint8_t*) dst_ip, IP_PROTOCOL_TCP,
                        (uint16_t) (header_len + len));
    }
    uint8_t* seg = &frame[14 + ip_len];
    put16(seg, src_port);
    put16(seg + 2, dst_port);
    put32(seg + 4, seq);
    put32(seg + 8, ack);
    seg[12] = (uint8_t) ((header_len / 4) << 4);
    seg[13] = flags;
    put16(seg + 14, window);
    seg[16] = 0;
    seg[17] = 0;
    seg[18] = 0;
    seg[19] = 0;
    for (uint32_t i = 0; i < options_len; i++) {
        seg[20 + i] = options[i];
    }
    uint8_t* payload = seg + header_len;
    for (uint32_t i = 0; i < len; i++) {
        payload[i] = ring[(ring_pos + i) % ring_size];
    }
    uint32_t sum = pseudo_sum(family, src_ip, dst_ip, header_len + len);
    put16(seg + 16, (uint16_t) ~csum_fold(csum_add(sum, seg, header_len + len)));
    netdev_send(frame, 14 + ip_len + header_len + len);
    g_tcp_stats.segments_out++;
}

// Options for one segment into out (a multiple of 4 bytes); returns
// their length. A SYN offers MSS, window scaling and SACK (a SYN-ACK only
// what the SYN offered); a later segment carries SACK blocks while data
// is waiting beyond a hole.
// Bytes of SACK option our non-SYN segments carry right now.
static uint32_t sack_option_len(const tcb* t) {
    if (!t->sack_ok || t->ooo_count == 0) {
        return 0;
    }
    uint32_t blocks = t->ooo_count < SACK_BLOCKS_SENT ? t->ooo_count : SACK_BLOCKS_SENT;
    return 4 + 8 * blocks;
}

// Data bytes one segment may carry: the MSS counts data only, so options
// come out of it (RFC 6691) - else a full segment with SACK blocks would
// not fit the path MTU.
// t->mss is never below MIN_PEER_MSS (set_peer_mss), so this can't wrap:
// the SACK option is at most 36 bytes.
static uint32_t segment_data_max(const tcb* t) {
    return t->mss - sack_option_len(t);
}

static uint32_t build_options(const tcb* t, uint8_t flags, uint8_t* out) {
    uint32_t n = 0;
    if (flags & FLAG_SYN) {
        out[n++] = 2;  // MSS
        out[n++] = 4;
        put16(out + n, our_mss(t->family));
        n += 2;
        bool offer_ws = t->state == TCP_STATE_SYN_SENT || t->peer_offered_wscale;
        bool offer_sack = t->state == TCP_STATE_SYN_SENT || t->peer_offered_sack;
        if (offer_ws) {
            out[n++] = 1;  // NOP
            out[n++] = 3;  // window scale
            out[n++] = 3;
            out[n++] = OUR_WSCALE;
        }
        if (offer_sack) {
            out[n++] = 1;
            out[n++] = 1;
            out[n++] = 4;  // SACK permitted
            out[n++] = 2;
        }
        return n;
    }
    if (sack_option_len(t) == 0) {
        return 0;
    }
    // The range holding the newest out-of-order data first (RFC 2018 4).
    uint32_t blocks = t->ooo_count < SACK_BLOCKS_SENT ? t->ooo_count : SACK_BLOCKS_SENT;
    out[n++] = 1;
    out[n++] = 1;
    out[n++] = 5;
    out[n++] = (uint8_t) (2 + 8 * blocks);
    int first = 0;
    for (int i = 0; i < t->ooo_count; i++) {
        if (seq_diff(t->ooo_start[i], t->ooo_latest) <= 0 && seq_diff(t->ooo_latest, t->ooo_end[i]) < 0) {
            first = i;
        }
    }
    put32(out + n, t->ooo_start[first]);
    put32(out + n + 4, t->ooo_end[first]);
    n += 8;
    uint32_t written = 1;
    for (int i = 0; i < t->ooo_count && written < blocks; i++) {
        if (i == first) {
            continue;
        }
        put32(out + n, t->ooo_start[i]);
        put32(out + n + 4, t->ooo_end[i]);
        n += 8;
        written++;
    }
    return n;
}

static void send_segment(tcb* t, uint32_t seq, uint8_t flags, uint32_t ring_offset, uint32_t len) {
    int index = (int) (t - g_tcb);
    uint32_t window = window_now(t);
    if (t->ooo_count > 0 && t->last_adv_wnd <= window) {
        // While a hole is open, every ACK repeats the same window: a
        // sender only counts an ACK as a duplicate (its fast-retransmit
        // signal) if the window didn't change. The right edge stays put -
        // rcv_nxt isn't moving.
        window = t->last_adv_wnd;
    }
    bool syn = (flags & FLAG_SYN) != 0;
    // A SYN's window is never scaled (RFC 7323 2.2); later ones count in
    // 2^rcv_wscale units, so what the peer sees is rounded down.
    uint32_t field = syn ? (window > MAX_WINDOW_FIELD ? MAX_WINDOW_FIELD : window) : window >> t->rcv_wscale;
    uint32_t advertised = syn ? field : field << t->rcv_wscale;
    uint8_t options[40];
    uint32_t options_len = build_options(t, flags, options);
    send_raw(t->next_hop_mac, t->family, t->local_ip, t->remote_ip, t->local_port, t->remote_port, seq,
             (flags & FLAG_ACK) ? t->rcv_nxt : 0, flags, (uint16_t) field, options, options_len, g_tx_ring[index],
             TCP_TX_BUFFER, (t->tx_start + ring_offset) % TCP_TX_BUFFER, len);
    if (flags & FLAG_ACK) {
        t->ack_pending = false;
        t->last_adv_wnd = advertised;
    }
}

static void send_ack(tcb* t) {
    send_segment(t, t->snd_nxt, FLAG_ACK, 0, 0);
}

static void arm_rto(tcb* t) {
    t->rto_deadline = g_tick_count + t->rto;
}

static bool can_send_data(const tcb* t) {
    return t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_CLOSE_WAIT || t->state == TCP_STATE_FIN_WAIT_1 ||
           t->state == TCP_STATE_CLOSING || t->state == TCP_STATE_LAST_ACK;
}

// Sends whatever the windows allow: the SYN, new data, our FIN.
static void output(tcb* t) {
    if (t->state == TCP_STATE_SYN_SENT || t->state == TCP_STATE_SYN_RCVD) {
        if (t->snd_nxt == t->iss) {
            send_segment(t, t->iss, t->state == TCP_STATE_SYN_SENT ? FLAG_SYN : FLAG_SYN | FLAG_ACK, 0, 0);
            t->snd_nxt = t->iss + 1;
            t->snd_max = t->snd_nxt;
            arm_rto(t);
        }
        return;
    }
    if (!can_send_data(t)) {
        return;
    }
    uint32_t window = t->snd_wnd < t->cwnd ? t->snd_wnd : t->cwnd;
    for (;;) {
        uint32_t offset = t->snd_nxt - t->snd_una;
        if (offset >= t->tx_len || offset >= window) {
            break;
        }
        uint32_t n = t->tx_len - offset;
        if (n > segment_data_max(t)) {
            n = segment_data_max(t);
        }
        if (n > window - offset) {
            n = window - offset;
        }
        uint8_t flags = FLAG_ACK | (offset + n == t->tx_len ? FLAG_PSH : 0);
        send_segment(t, t->snd_nxt, flags, offset, n);
        if (!t->rtt_active) {
            t->rtt_active = true;
            t->rtt_seq = t->snd_nxt;
            t->rtt_start = g_tick_count;
        }
        t->snd_nxt += n;
        if (seq_diff(t->snd_nxt, t->snd_max) > 0) {
            t->snd_max = t->snd_nxt;
        }
        if (t->rto_deadline == 0) {
            arm_rto(t);
        }
    }
    if (t->fin_queued && !t->fin_sent && t->snd_nxt - t->snd_una == t->tx_len) {
        send_segment(t, t->snd_nxt, FLAG_FIN | FLAG_ACK, 0, 0);
        t->fin_seq_out = t->snd_nxt;
        t->fin_out = true;
        t->snd_nxt++;
        t->fin_sent = true;
        if (seq_diff(t->snd_nxt, t->snd_max) > 0) {
            t->snd_max = t->snd_nxt;
        }
        if (t->rto_deadline == 0) {
            arm_rto(t);
        }
    }
    // Data waiting on a zero window: the timer sends probes.
    if (t->rto_deadline == 0 && t->tx_len > t->snd_nxt - t->snd_una) {
        arm_rto(t);
    }
}

// ---------------------------------------------------------------------
// Slots.

static void free_tcb(tcb* t) {
    t->state = TCP_STATE_FREE;
    t->owned = false;
    t->listener = -1;
}

// The connection is dead; its slot goes once nobody holds it.
static void fail(tcb* t, uint8_t error) {
    if (t->error == TCP_ERR_NONE) {
        t->error = error;
    }
    t->state = TCP_STATE_CLOSED;
    t->rto_deadline = 0;
    if (!t->owned && t->listener < 0) {
        free_tcb(t);
    } else if (t->listener >= 0) {
        free_tcb(t);  // never accepted: nobody will ever ask about it
    }
}

static void send_reset(tcb* t) {
    send_raw(t->next_hop_mac, t->family, t->local_ip, t->remote_ip, t->local_port, t->remote_port, t->snd_nxt, 0, FLAG_RST, 0, NULL, 0, NULL, 1, 0,
             0);
    g_tcp_stats.resets_sent++;
}

static bool port_used(uint16_t port) {
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        if (g_tcb[i].state != TCP_STATE_FREE && g_tcb[i].local_port == port) {
            return true;
        }
    }
    for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
        if (g_listeners[i].used && g_listeners[i].port == port) {
            return true;
        }
    }
    return false;
}

// Outgoing connections take a random port from the IANA dynamic range
// (RFC 6056): predictable ports help off-path injection, and a fixed
// port per slot reused the previous connection's 4-tuple, which the peer
// (or QEMU's NAT) may still hold in TIME_WAIT.
static uint16_t ephemeral_port(void) {
    uint16_t port;
    do {
        port = (uint16_t) (TCP_EPHEMERAL_FIRST + rand_next() % TCP_EPHEMERAL_COUNT);
    } while (port_used(port));
    return port;
}

static tcb* alloc_tcb(void) {
    // A full table gives up its oldest TIME_WAIT connection (what Linux
    // does too): 60 s of TIME_WAIT per closed connection would otherwise
    // starve a browser of slots.
    bool any_free = false;
    tcb* oldest = NULL;
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        tcb* t = &g_tcb[i];
        any_free = any_free || t->state == TCP_STATE_FREE;
        if (t->state == TCP_STATE_TIME_WAIT && !t->owned &&
            (oldest == NULL || t->state_deadline < oldest->state_deadline)) {
            oldest = t;
        }
    }
    if (!any_free && oldest != NULL) {
        oldest->state = TCP_STATE_FREE;
        g_tcp_stats.time_wait_reused++;
    }
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        tcb* t = &g_tcb[i];
        if (t->state == TCP_STATE_FREE) {
            uint8_t* raw = (uint8_t*) t;
            for (size_t j = 0; j < sizeof(tcb); j++) {
                raw[j] = 0;
            }
            t->listener = -1;
            t->iss = rand_next();  // RFC 6528: unpredictable
            t->snd_una = t->iss;
            t->snd_nxt = t->iss;
            t->snd_max = t->iss;
            t->mss = DEFAULT_PEER_MSS;
            t->rto = RTO_INITIAL;
            t->ssthresh = 0xFFFFFFFF;
            t->last_rx_tick = g_tick_count;
            return t;
        }
    }
    return NULL;
}

// Path MTUs learned from ICMP "fragmentation needed" / ICMPv6 "packet
// too big" (RFC 1191 / RFC 8201), per destination: a new connection to
// that host starts with segments that fit.
typedef struct {
    bool used;
    uint8_t family;
    uint8_t addr[16];
    uint16_t mtu;
    uint64_t expires;
} pmtu_entry;

static pmtu_entry g_pmtu[PMTU_SLOTS];

static pmtu_entry* pmtu_find(uint8_t family, const uint8_t* addr) {
    for (int i = 0; i < PMTU_SLOTS; i++) {
        pmtu_entry* e = &g_pmtu[i];
        if (e->used && e->family == family) {
            bool same = true;
            for (uint32_t k = 0; k < (family == 6 ? 16u : 4u); k++) {
                same = same && e->addr[k] == addr[k];
            }
            if (same) {
                return e;
            }
        }
    }
    return NULL;
}

static void pmtu_store(uint8_t family, const uint8_t* addr, uint16_t mtu) {
    pmtu_entry* e = pmtu_find(family, addr);
    if (e != NULL && g_tick_count < e->expires && mtu >= e->mtu) {
        return;  // only ever lowered until it expires
    }
    if (e == NULL) {
        e = &g_pmtu[0];
        for (int i = 0; i < PMTU_SLOTS; i++) {
            if (!g_pmtu[i].used || g_pmtu[i].expires < e->expires) {
                e = &g_pmtu[i];
                if (!e->used) {
                    break;
                }
            }
        }
    }
    e->used = true;
    e->family = family;
    for (int k = 0; k < 16; k++) {
        e->addr[k] = k < (family == 6 ? 16 : 4) ? addr[k] : 0;
    }
    e->mtu = mtu;
    e->expires = g_tick_count + PMTU_TICKS;
}

// The MSS a known path MTU allows, or 0.
static uint16_t pmtu_mss(uint8_t family, const uint8_t* addr) {
    pmtu_entry* e = pmtu_find(family, addr);
    if (e == NULL || g_tick_count >= e->expires) {
        return 0;
    }
    return (uint16_t) (e->mtu - (family == 6 ? 40 : 20) - 20);
}

static void set_peer_mss(tcb* t, uint16_t mss) {
    uint16_t ours = our_mss(t->family);
    uint16_t path = pmtu_mss(t->family, t->remote_ip);
    if (path != 0 && path < ours) {
        ours = path;
    }
    t->mss = mss == 0 ? DEFAULT_PEER_MSS : (mss > ours ? ours : mss);
    if (t->mss < MIN_PEER_MSS) {
        // A peer announcing MSS 4 would otherwise make segment_data_max()
        // wrap once a SACK option is added - a full-ring segment copied
        // into a frame-sized stack buffer.
        t->mss = MIN_PEER_MSS;
    }
    t->cwnd = (uint32_t) t->mss * INITIAL_CWND_SEGMENTS;
}

int tcp_connect(const uint8_t* ip, uint16_t port) {
    ensure_ip_configured();
    uint8_t mac[6];
    bool on_link = true;
    for (int i = 0; i < 4; i++) {
        if ((ip[i] & g_subnet_mask[i]) != (g_my_ip[i] & g_subnet_mask[i])) {
            on_link = false;
        }
    }
    if (!arp_resolve(on_link ? (uint8_t*) ip : g_gateway_ip, mac)) {
        return -1;
    }
    uint64_t flags = net_lock();
    tcb* t = alloc_tcb();
    if (t == NULL) {
        net_unlock(flags);
        return -1;
    }
    t->family = 4;
    for (int i = 0; i < 4; i++) {
        t->remote_ip[i] = ip[i];
        t->local_ip[i] = g_my_ip[i];
    }
    for (int i = 0; i < 6; i++) {
        t->next_hop_mac[i] = mac[i];
    }
    t->remote_port = port;
    t->local_port = ephemeral_port();
    t->owned = true;
    t->state = TCP_STATE_SYN_SENT;
    t->rcv_wscale = OUR_WSCALE;  // offered in the SYN; dropped if the peer doesn't agree
    set_peer_mss(t, DEFAULT_PEER_MSS);
    output(t);
    net_unlock(flags);
    return (int) (t - g_tcb);
}


int tcp_connect6(const uint8_t* ip6, uint16_t port) {
    uint8_t mac[6];
    uint8_t src[16];
    if (!ipv6_route(ip6, src, mac)) {
        return -1;
    }
    uint64_t flags = net_lock();
    tcb* t = alloc_tcb();
    if (t == NULL) {
        net_unlock(flags);
        return -1;
    }
    t->family = 6;
    for (int i = 0; i < 16; i++) {
        t->remote_ip[i] = ip6[i];
        t->local_ip[i] = src[i];
    }
    for (int i = 0; i < 6; i++) {
        t->next_hop_mac[i] = mac[i];
    }
    t->remote_port = port;
    t->local_port = ephemeral_port();
    t->owned = true;
    t->state = TCP_STATE_SYN_SENT;
    t->rcv_wscale = OUR_WSCALE;  // offered in the SYN; dropped if the peer doesn't agree
    set_peer_mss(t, DEFAULT_PEER_MSS);
    output(t);
    net_unlock(flags);
    return (int) (t - g_tcb);
}

// ---------------------------------------------------------------------
// Input.

static void store_ooo(tcb* t, uint32_t start, uint32_t end) {
    // Merge with every range it touches, then insert.
    for (int i = 0; i < t->ooo_count;) {
        if (seq_diff(start, t->ooo_end[i]) <= 0 && seq_diff(t->ooo_start[i], end) <= 0) {
            if (seq_diff(t->ooo_start[i], start) < 0) {
                start = t->ooo_start[i];
            }
            if (seq_diff(t->ooo_end[i], end) > 0) {
                end = t->ooo_end[i];
            }
            t->ooo_count--;
            t->ooo_start[i] = t->ooo_start[t->ooo_count];
            t->ooo_end[i] = t->ooo_end[t->ooo_count];
        } else {
            i++;
        }
    }
    if (t->ooo_count < OOO_RANGES) {
        t->ooo_start[t->ooo_count] = start;
        t->ooo_end[t->ooo_count] = end;
        t->ooo_count++;
        t->ooo_latest = start;
    }
    // Out of range slots: the bytes are in the ring but unrecorded - the
    // peer retransmits them.
}

// After rcv_nxt moved: pull in every stored range that now touches it.
static void absorb_ooo(tcb* t) {
    bool moved = true;
    while (moved) {
        moved = false;
        for (int i = 0; i < t->ooo_count; i++) {
            if (seq_diff(t->ooo_start[i], t->rcv_nxt) <= 0) {
                if (seq_diff(t->ooo_end[i], t->rcv_nxt) > 0) {
                    uint32_t delta = t->ooo_end[i] - t->rcv_nxt;
                    t->rcv_nxt += delta;
                    t->rx_len += delta;
                }
                t->ooo_count--;
                t->ooo_start[i] = t->ooo_start[t->ooo_count];
                t->ooo_end[i] = t->ooo_end[t->ooo_count];
                moved = true;
                break;
            }
        }
    }
}

static void receive_data(tcb* t, uint32_t seq, const uint8_t* data, uint32_t len) {
    int index = (int) (t - g_tcb);
    int32_t offset = seq_diff(seq, t->rcv_nxt);
    if (offset < 0) {
        if ((uint32_t) -offset >= len) {
            send_ack(t);  // all old: the peer missed our ACK
            return;
        }
        data += -offset;
        len -= (uint32_t) -offset;
        seq = t->rcv_nxt;
        offset = 0;
    }
    uint32_t free_space = TCP_RX_BUFFER - t->rx_len;
    if ((uint32_t) offset >= free_space) {
        send_ack(t);
        return;
    }
    if ((uint32_t) offset + len > free_space) {
        len = free_space - (uint32_t) offset;
    }
    uint32_t pos = t->rx_start + t->rx_len + (uint32_t) offset;
    uint8_t* ring = g_rx_ring[index];
    for (uint32_t i = 0; i < len; i++) {
        ring[(pos + i) % TCP_RX_BUFFER] = data[i];
    }
    if (offset == 0) {
        t->rcv_nxt += len;
        t->rx_len += len;
        uint8_t before = t->ooo_count;
        absorb_ooo(t);
        if (before != t->ooo_count) {
            send_ack(t);  // a hole just filled: tell the peer at once
        } else {
            t->ack_pending = true;  // flushed after this poll batch
        }
    } else {
        g_tcp_stats.out_of_order++;
        store_ooo(t, seq, seq + len);
        send_ack(t);  // duplicate ACK: the peer's fast-retransmit signal
    }
    if (!t->owned && t->listener < 0) {
        // Closed by its owner: nobody will read this - drop it.
        t->rx_start = (t->rx_start + t->rx_len) % TCP_RX_BUFFER;
        t->rx_len = 0;
    }
}

static void update_rtt(tcb* t, uint32_t sample) {
    if (t->srtt8 == 0) {
        t->srtt8 = sample * 8 + 1;
        t->rttvar8 = sample * 4;
    } else {
        int32_t delta = (int32_t) (sample * 8) - (int32_t) t->srtt8;
        t->srtt8 = (uint32_t) ((int32_t) t->srtt8 + delta / 8);
        uint32_t abs_delta = (uint32_t) (delta < 0 ? -delta : delta);
        t->rttvar8 = (uint32_t) ((int32_t) t->rttvar8 + ((int32_t) abs_delta - (int32_t) t->rttvar8) / 4);
    }
    uint32_t rto = (t->srtt8 + 4 * t->rttvar8) / 8;
    t->rto = rto < RTO_MIN ? RTO_MIN : (rto > RTO_MAX ? RTO_MAX : rto);
}

// Records the peer's SACK blocks that fall inside [snd_una, snd_max).
static void note_sacks(tcb* t, const tcp_options* o) {
    for (int b = 0; b < o->sack_blocks; b++) {
        uint32_t start = o->sack_start[b];
        uint32_t end = o->sack_end[b];
        if (seq_diff(end, start) <= 0 || seq_diff(start, t->snd_una) < 0 || seq_diff(end, t->snd_max) > 0) {
            continue;  // empty, already acked, or never sent: ignored (RFC 2018 needs no more)
        }
        for (int i = 0; i < t->sacked_count;) {
            if (seq_diff(start, t->sacked_end[i]) <= 0 && seq_diff(t->sacked_start[i], end) <= 0) {
                if (seq_diff(t->sacked_start[i], start) < 0) {
                    start = t->sacked_start[i];
                }
                if (seq_diff(t->sacked_end[i], end) > 0) {
                    end = t->sacked_end[i];
                }
                t->sacked_count--;
                t->sacked_start[i] = t->sacked_start[t->sacked_count];
                t->sacked_end[i] = t->sacked_end[t->sacked_count];
            } else {
                i++;
            }
        }
        if (t->sacked_count < SACK_RANGES) {
            t->sacked_start[t->sacked_count] = start;
            t->sacked_end[t->sacked_count] = end;
            t->sacked_count++;
        }
    }
}

// Drops scoreboard ranges the cumulative ACK has passed.
static void trim_sacks(tcb* t) {
    for (int i = 0; i < t->sacked_count;) {
        if (seq_diff(t->sacked_end[i], t->snd_una) <= 0) {
            t->sacked_count--;
            t->sacked_start[i] = t->sacked_start[t->sacked_count];
            t->sacked_end[i] = t->sacked_end[t->sacked_count];
        } else {
            if (seq_diff(t->sacked_start[i], t->snd_una) < 0) {
                t->sacked_start[i] = t->snd_una;
            }
            i++;
        }
    }
}

// The SACKed range holding seq, or -1.
static int sacked_at(const tcb* t, uint32_t seq) {
    for (int i = 0; i < t->sacked_count; i++) {
        if (seq_diff(seq, t->sacked_start[i]) >= 0 && seq_diff(seq, t->sacked_end[i]) < 0) {
            return i;
        }
    }
    return -1;
}

// Highest SACKed byte + 1 (snd_una if none): holes below it are lost.
static uint32_t highest_sacked(const tcb* t) {
    uint32_t top = t->snd_una;
    for (int i = 0; i < t->sacked_count; i++) {
        if (seq_diff(t->sacked_end[i], top) > 0) {
            top = t->sacked_end[i];
        }
    }
    return top;
}

// Retransmits the first hole at or after `from` that lies below the
// highest SACKed byte (RFC 6675's "lost" test, simplified): one segment,
// stopping at the next SACKed range. Returns the byte after it, or `from`
// if there was nothing to send.
static uint32_t resend_hole(tcb* t, uint32_t from) {
    uint32_t top = highest_sacked(t);
    uint32_t data_end = t->snd_una + t->tx_len;
    if (seq_diff(top, data_end) > 0) {
        top = data_end;
    }
    uint32_t seq = seq_diff(from, t->snd_una) < 0 ? t->snd_una : from;
    while (seq_diff(seq, top) < 0) {
        int r = sacked_at(t, seq);
        if (r < 0) {
            break;
        }
        seq = t->sacked_end[r];
    }
    if (seq_diff(seq, top) >= 0) {
        return from;
    }
    uint32_t n = top - seq;
    if (n > segment_data_max(t)) {
        n = segment_data_max(t);
    }
    for (int i = 0; i < t->sacked_count; i++) {  // stop at the next SACKed range
        if (seq_diff(t->sacked_start[i], seq) > 0 && seq_diff(t->sacked_start[i], seq + n) < 0) {
            n = t->sacked_start[i] - seq;
        }
    }
    send_segment(t, seq, FLAG_ACK, seq - t->snd_una, n);
    g_tcp_stats.sack_retransmits++;
    return seq + n;
}

// The segment at snd_una again (fast retransmit).
static void resend_first(tcb* t) {
    if (t->tx_len > 0) {
        uint32_t n = t->tx_len < segment_data_max(t) ? t->tx_len : segment_data_max(t);
        send_segment(t, t->snd_una, FLAG_ACK, 0, n);
    } else if (t->fin_out) {
        send_segment(t, t->fin_seq_out, FLAG_FIN | FLAG_ACK, 0, 0);
    }
}

static void process_ack(tcb* t, uint32_t ack, uint32_t window, uint32_t seq, uint32_t payload_len, bool fin,
                        const tcp_options* opts) {
    int32_t acked = seq_diff(ack, t->snd_una);
    if (seq_diff(ack, t->snd_max) > 0) {
        send_ack(t);  // acks something we never sent
        return;
    }
    if (t->sack_ok) {
        note_sacks(t, opts);
    }
    if (acked > 0) {
        uint32_t data_acked = (uint32_t) acked > t->tx_len ? t->tx_len : (uint32_t) acked;
        t->tx_start = (t->tx_start + data_acked) % TCP_TX_BUFFER;
        t->tx_len -= data_acked;
        t->snd_una = ack;
        if (seq_diff(t->snd_nxt, ack) < 0) {
            // Covers what a go-back-N resend hadn't reached again yet.
            t->snd_nxt = ack;
            t->fin_sent = t->fin_out && seq_diff(ack, t->fin_seq_out) > 0;
        }
        t->dupacks = 0;
        t->retries = 0;
        if (t->rtt_active && seq_diff(ack, t->rtt_seq) > 0) {
            update_rtt(t, (uint32_t) (g_tick_count - t->rtt_start));
            t->rtt_active = false;
        }
        if (t->cwnd < t->ssthresh) {
            t->cwnd += (uint32_t) acked < t->mss ? (uint32_t) acked : t->mss;
        } else {
            t->cwnd += (uint32_t) t->mss * t->mss / t->cwnd + 1;
        }
        t->rto_deadline = t->snd_una == t->snd_max ? 0 : g_tick_count + t->rto;
        trim_sacks(t);
        if (t->in_recovery) {
            if (seq_diff(ack, t->recovery_point) >= 0) {
                t->in_recovery = false;  // everything outstanding at the loss is in
                t->cwnd = t->ssthresh;
            } else if (t->sack_ok) {
                // Partial ACK: the next hole goes at once.
                t->rexmit_next = resend_hole(t, seq_diff(t->rexmit_next, t->snd_una) > 0 ? t->rexmit_next : t->snd_una);
            } else {
                resend_first(t);  // NewReno (RFC 6582): the next lost segment is at snd_una
            }
        }
    } else if (acked == 0 && payload_len == 0 && !fin && window == t->snd_wnd && t->snd_max != t->snd_una) {
        t->dupacks++;
        if (t->dupacks == 3 && !t->in_recovery) {
            uint32_t flight = t->snd_max - t->snd_una;
            t->ssthresh = flight / 2 > 2u * t->mss ? flight / 2 : 2u * t->mss;
            t->cwnd = t->ssthresh + 3u * t->mss;
            t->in_recovery = true;
            t->recovery_point = t->snd_max;
            g_tcp_stats.fast_retransmits++;
            resend_first(t);
            t->rexmit_next = t->snd_una + (t->tx_len < segment_data_max(t) ? t->tx_len : segment_data_max(t));
        } else if (t->dupacks > 3) {
            t->cwnd += t->mss;  // each further dup ACK: a segment left the network
            if (t->in_recovery && t->sack_ok) {
                // SACK says which segments arrived: fill the next hole
                // instead of waiting for a partial ACK per lost segment.
                t->rexmit_next = resend_hole(t, t->rexmit_next);
            }
        }
    }
    // Window update, newest segment wins (RFC 793 SND.WL1/WL2).
    if (seq_diff(seq, t->snd_wl1) > 0 || (seq == t->snd_wl1 && seq_diff(ack, t->snd_wl2) >= 0)) {
        t->snd_wnd = window;
        t->snd_wl1 = seq;
        t->snd_wl2 = ack;
    }
}

static bool our_fin_acked(const tcb* t) {
    return t->fin_out && seq_diff(t->snd_una, t->fin_seq_out) > 0;
}

static void enter_time_wait(tcb* t) {
    t->state = TCP_STATE_TIME_WAIT;
    t->state_deadline = g_tick_count + TIME_WAIT_TICKS;
    t->rto_deadline = 0;
}

static int find_listener(uint16_t port) {
    for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
        if (g_listeners[i].used && g_listeners[i].port == port) {
            return i;
        }
    }
    return -1;
}

static int listener_queue_length(int l) {
    int n = 0;
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        if (g_tcb[i].state != TCP_STATE_FREE && g_tcb[i].listener == l) {
            n++;
        }
    }
    return n;
}

// A full listener queue: the oldest half-open connection (a SYN we
// answered, never completed) makes room for a new SYN. Refusing new SYNs
// instead let 8 spoofed ones per listener, retried for ~30 s, lock every
// real client out. False if the queue is all completed connections
// waiting for accept() - those stay.
static bool drop_oldest_half_open(int l) {
    tcb* oldest = NULL;
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        tcb* t = &g_tcb[i];
        if (t->state == TCP_STATE_SYN_RCVD && t->listener == l &&
            (oldest == NULL || t->last_rx_tick < oldest->last_rx_tick)) {
            oldest = t;
        }
    }
    if (oldest == NULL) {
        return false;
    }
    g_tcp_stats.half_open_dropped++;
    free_tcb(oldest);
    return true;
}

static bool same_addr(uint8_t family, const uint8_t* a, const uint8_t* b) {
    for (uint32_t i = 0; i < addr_len(family); i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static tcb* find_tcb(uint8_t family, const uint8_t* ip, uint16_t remote_port, uint16_t local_port) {
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        tcb* t = &g_tcb[i];
        if (t->state != TCP_STATE_FREE && t->state != TCP_STATE_CLOSED && t->family == family &&
            t->remote_port == remote_port && t->local_port == local_port && same_addr(family, t->remote_ip, ip)) {
            return t;
        }
    }
    return NULL;
}

// RST for a segment no connection wants (RFC 793 "Reset Generation").
static void reset_unknown(const uint8_t* mac, uint8_t family, const uint8_t* local_ip, const uint8_t* ip,
                          uint16_t remote_port, uint16_t local_port, uint32_t seq, uint32_t ack, uint8_t flags,
                          uint32_t seg_len) {
    if (flags & FLAG_RST) {
        return;
    }
    if (flags & FLAG_ACK) {
        send_raw(mac, family, local_ip, ip, local_port, remote_port, ack, 0, FLAG_RST, 0, NULL, 0, NULL, 1, 0, 0);
    } else {
        send_raw(mac, family, local_ip, ip, local_port, remote_port, 0, seq + seg_len, FLAG_RST | FLAG_ACK, 0, NULL, 0,
                 NULL, 1, 0, 0);
    }
    g_tcp_stats.resets_sent++;
}


static void segment_input(const uint8_t* frame, uint8_t family, const uint8_t* src_ip, const uint8_t* dst_ip,
                          const uint8_t* seg, uint32_t seg_len);

void tcp_input(const uint8_t* frame, uint16_t len) {
    const uint8_t* ip = frame + 14;
    uint32_t ihl = (uint32_t) (ip[0] & 0x0F) * 4;
    uint32_t ip_total = be16(ip + 2);
    if (ihl < 20 || ip_total < ihl + 20 || 14 + ip_total > len) {
        return;
    }
    if ((ip[6] & 0x20) != 0 || ((be16(ip + 6) & 0x1FFF) != 0)) {
        return;  // fragment: no reassembly
    }
    if (!same_addr(4, ip + 16, g_my_ip)) {
        return;
    }
    segment_input(frame, 4, ip + 12, ip + 16, ip + ihl, ip_total - ihl);
}

void tcp_input6(const uint8_t* frame, uint16_t len) {
    const uint8_t* ip = frame + 14;
    uint32_t payload = be16(ip + 4);
    if (len < 14 + 40 + 20 || ip[6] != IP_PROTOCOL_TCP || 14 + 40 + payload > len || payload < 20) {
        return;  // no extension headers
    }
    const uint8_t* dst = ip + 24;
    if (!same_addr(6, dst, g_my_ipv6_link_local) && !(g_ipv6_global_valid && same_addr(6, dst, g_my_ipv6_global))) {
        return;
    }
    segment_input(frame, 6, ip + 8, dst, ip + 40, payload);
}

static void segment_input(const uint8_t* frame, uint8_t family, const uint8_t* src_ip, const uint8_t* dst_ip,
                          const uint8_t* seg, uint32_t seg_len) {
    uint32_t data_offset = (uint32_t) (seg[12] >> 4) * 4;
    if (data_offset < 20 || data_offset > seg_len) {
        return;
    }
    if (csum_fold(csum_add(pseudo_sum(family, src_ip, dst_ip, seg_len), seg, seg_len)) != 0xFFFF) {
        g_tcp_stats.bad_checksum++;
        return;
    }
    g_tcp_stats.segments_in++;
    uint16_t remote_port = be16(seg);
    uint16_t local_port = be16(seg + 2);
    uint32_t seq = be32(seg + 4);
    uint32_t ack = be32(seg + 8);
    uint8_t flags = seg[13];
    uint32_t window = be16(seg + 14);
    const uint8_t* payload = seg + data_offset;
    uint32_t payload_len = seg_len - data_offset;
    bool syn = (flags & FLAG_SYN) != 0;
    bool fin = (flags & FLAG_FIN) != 0;
    tcp_options opts;
    parse_options(seg + 20, data_offset - 20, &opts);

    tcb* t = find_tcb(family, src_ip, remote_port, local_port);
    if (t == NULL) {
        int l = find_listener(local_port);
        if (syn && !(flags & (FLAG_ACK | FLAG_RST)) && l >= 0 &&
            (listener_queue_length(l) < LISTEN_BACKLOG || drop_oldest_half_open(l))) {
            t = alloc_tcb();
            if (t == NULL) {
                return;  // full: the client retries its SYN
            }
            t->family = family;
            for (uint32_t i = 0; i < addr_len(family); i++) {
                t->remote_ip[i] = src_ip[i];
                t->local_ip[i] = dst_ip[i];
            }
            for (int i = 0; i < 6; i++) {
                t->next_hop_mac[i] = frame[6 + i];
            }
            t->remote_port = remote_port;
            t->local_port = local_port;
            t->listener = (int8_t) l;
            t->irs = seq;
            t->rcv_nxt = seq + 1;
            t->snd_wnd = window;  // a SYN's window is never scaled
            t->snd_wl1 = seq;
            t->peer_offered_wscale = opts.wscale >= 0;
            t->peer_offered_sack = opts.sack_permitted;
            t->snd_wscale = opts.wscale >= 0 ? (uint8_t) opts.wscale : 0;
            t->rcv_wscale = opts.wscale >= 0 ? OUR_WSCALE : 0;
            t->sack_ok = opts.sack_permitted;
            set_peer_mss(t, opts.mss);
            t->state = TCP_STATE_SYN_RCVD;
            output(t);
            return;
        }
        reset_unknown(frame + 6, family, dst_ip, src_ip, remote_port, local_port, seq, ack, flags,
                      payload_len + (syn ? 1 : 0) + (fin ? 1 : 0));
        return;
    }

    if (!syn) {
        window <<= t->snd_wscale;
    }
    if (payload_len > 0 && g_tcp_debug_drop_every != 0 && ++g_data_segments_seen % g_tcp_debug_drop_every == 0) {
        g_tcp_stats.debug_dropped++;
        return;  // pretend the wire lost it
    }

    if (t->state == TCP_STATE_SYN_SENT) {
        bool ack_ok = (flags & FLAG_ACK) && ack == t->iss + 1;
        if ((flags & FLAG_ACK) && !ack_ok) {
            if (!(flags & FLAG_RST)) {
                send_raw(t->next_hop_mac, t->family, t->local_ip, t->remote_ip, t->local_port, t->remote_port, ack, 0, FLAG_RST, 0, NULL, 0,
                         NULL, 1, 0, 0);
            }
            return;
        }
        if (flags & FLAG_RST) {
            if (ack_ok) {
                fail(t, TCP_ERR_REFUSED);
            }
            return;
        }
        if (syn && ack_ok) {
            t->irs = seq;
            t->rcv_nxt = seq + 1;
            t->snd_una = ack;
            t->snd_nxt = ack;
            t->snd_wnd = window;  // a SYN's window is never scaled
            t->snd_wl1 = seq;
            t->snd_wl2 = ack;
            // Scaling only if both offered it; our SYN did (RFC 7323 1.3).
            t->snd_wscale = opts.wscale >= 0 ? (uint8_t) opts.wscale : 0;
            t->rcv_wscale = opts.wscale >= 0 ? OUR_WSCALE : 0;
            t->sack_ok = opts.sack_permitted;
            set_peer_mss(t, opts.mss);
            if (t->retries == 0) {
                update_rtt(t, (uint32_t) (g_tick_count - (t->rto_deadline - t->rto)));
            }
            t->retries = 0;
            t->rto_deadline = 0;
            t->last_rx_tick = g_tick_count;
            t->state = TCP_STATE_ESTABLISHED;
            send_ack(t);
            output(t);  // anything queued before the handshake finished
        }
        return;
    }

    // Acceptability (RFC 793 3.3 / RFC 9293 3.10.7.4).
    uint32_t rcv_wnd = window_now(t);
    uint32_t seq_len = payload_len + (syn ? 1 : 0) + (fin ? 1 : 0);
    int32_t offset = seq_diff(seq, t->rcv_nxt);
    bool acceptable;
    if (seq_len == 0) {
        acceptable = rcv_wnd == 0 ? offset == 0 : (offset >= 0 && (uint32_t) offset < rcv_wnd);
    } else {
        int32_t last = offset + (int32_t) seq_len - 1;
        acceptable = rcv_wnd > 0 && ((offset >= 0 && (uint32_t) offset < rcv_wnd) ||
                                     (last >= 0 && (uint32_t) last < rcv_wnd));
    }
    if (!acceptable) {
        if (!(flags & FLAG_RST)) {
            send_ack(t);
        }
        return;
    }
    if (flags & FLAG_RST) {
        // RFC 5961: only an exact match resets; anything else in the
        // window gets a challenge ACK.
        if (offset == 0) {
            fail(t, TCP_ERR_RESET);
        } else {
            send_ack(t);
        }
        return;
    }
    if (syn) {
        send_ack(t);  // RFC 5961 4.2: challenge ACK, never a reset
        return;
    }
    if (!(flags & FLAG_ACK)) {
        return;
    }
    // RFC 5961 5.2: the ACK must lie in [SND.UNA - MAX.SND.WND, SND.NXT].
    // One for data we never sent, or from far in the past, drops the
    // segment - its data, FIN and window included - with an ACK in reply.
    // Otherwise an off-path attacker who guessed a sequence number in our
    // receive window could inject data or a FIN with any ACK value.
    if (t->state != TCP_STATE_SYN_RCVD) {
        if (t->snd_wnd > t->max_snd_wnd) {
            t->max_snd_wnd = t->snd_wnd;
        }
        int32_t behind = seq_diff(t->snd_una, ack);
        if (seq_diff(ack, t->snd_max) > 0 || (behind > 0 && (uint32_t) behind > t->max_snd_wnd)) {
            send_ack(t);
            return;
        }
    }
    // A valid segment from the peer: it is alive (only now - spoofed
    // out-of-window segments must not keep a dead connection open).
    t->last_rx_tick = g_tick_count;
    t->keepalive_sent = 0;

    if (t->state == TCP_STATE_SYN_RCVD) {
        if (ack != t->iss + 1) {
            send_raw(t->next_hop_mac, t->family, t->local_ip, t->remote_ip, t->local_port, t->remote_port, ack, 0, FLAG_RST, 0, NULL, 0, NULL,
                     1, 0, 0);
            return;
        }
        t->snd_una = ack;
        t->snd_wnd = window;
        t->snd_wl1 = seq;
        t->snd_wl2 = ack;
        t->retries = 0;
        t->rto_deadline = 0;
        t->state = TCP_STATE_ESTABLISHED;
        t->accept_order = ++g_accept_counter;
    } else {
        process_ack(t, ack, window, seq, payload_len, fin, &opts);
    }

    if (t->state == TCP_STATE_FIN_WAIT_1 && our_fin_acked(t)) {
        t->state = TCP_STATE_FIN_WAIT_2;
        t->state_deadline = g_tick_count + FIN_WAIT_2_TICKS;
    } else if (t->state == TCP_STATE_CLOSING && our_fin_acked(t)) {
        enter_time_wait(t);
    } else if (t->state == TCP_STATE_LAST_ACK && our_fin_acked(t)) {
        t->state = TCP_STATE_CLOSED;
        t->rto_deadline = 0;
        if (!t->owned) {
            free_tcb(t);
        }
        return;
    }

    if (payload_len > 0 && (t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_FIN_WAIT_1 ||
                            t->state == TCP_STATE_FIN_WAIT_2)) {
        receive_data(t, seq, payload, payload_len);
    }
    if (fin && !t->fin_received) {
        t->fin_pending = true;
        t->fin_seq = seq + payload_len;
    }
    if (t->fin_pending && !t->fin_received && t->rcv_nxt == t->fin_seq) {
        t->fin_received = true;
        t->rcv_nxt++;
        send_ack(t);
        if (t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_SYN_RCVD) {
            t->state = TCP_STATE_CLOSE_WAIT;
        } else if (t->state == TCP_STATE_FIN_WAIT_1) {
            if (our_fin_acked(t)) {
                enter_time_wait(t);
            } else {
                t->state = TCP_STATE_CLOSING;
            }
        } else if (t->state == TCP_STATE_FIN_WAIT_2) {
            enter_time_wait(t);
        }
    }
    output(t);
}

// ---------------------------------------------------------------------
// Timers and delayed ACKs, after each receive batch.

static void on_rto(tcb* t) {
    t->rto = t->rto * 2 > RTO_MAX ? RTO_MAX : t->rto * 2;
    t->rtt_active = false;  // Karn: no samples from retransmitted data
    if (t->state == TCP_STATE_SYN_SENT || t->state == TCP_STATE_SYN_RCVD) {
        if (++t->retries > SYN_RETRIES) {
            fail(t, TCP_ERR_TIMEOUT);
            return;
        }
        g_tcp_stats.retransmits++;
        t->snd_nxt = t->iss;
        output(t);
        return;
    }
    if (t->snd_wnd == 0 && t->tx_len > 0) {
        // Zero-window probe: the first unacknowledged byte, until the
        // peer's window opens - never counted as a failure.
        send_segment(t, t->snd_una, FLAG_ACK, 0, 1);
        if (t->snd_nxt == t->snd_una) {
            t->snd_nxt++;
            if (seq_diff(t->snd_nxt, t->snd_max) > 0) {
                t->snd_max = t->snd_nxt;
            }
        }
        arm_rto(t);
        return;
    }
    uint32_t outstanding = t->snd_max - t->snd_una;
    if (outstanding == 0) {
        t->rto_deadline = 0;
        return;
    }
    if (++t->retries > DATA_RETRIES) {
        send_reset(t);
        fail(t, TCP_ERR_TIMEOUT);
        return;
    }
    g_tcp_stats.retransmits++;
    t->sacked_count = 0;  // RFC 2018 8: the receiver may have dropped SACKed data
    t->in_recovery = false;
    t->ssthresh = outstanding / 2 > 2u * t->mss ? outstanding / 2 : 2u * t->mss;
    t->cwnd = t->mss;
    t->dupacks = 0;
    // Go back to the oldest unacknowledged byte; our FIN goes again too.
    t->snd_nxt = t->snd_una;
    t->fin_sent = false;
    t->rto_deadline = 0;
    output(t);
    if (t->rto_deadline == 0) {
        arm_rto(t);
    }
}

void tcp_after_poll(void) {
    uint64_t now = g_tick_count;
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        tcb* t = &g_tcb[i];
        if (t->state == TCP_STATE_FREE) {
            continue;
        }
        if (t->ack_pending) {
            send_ack(t);
        }
        if ((t->state == TCP_STATE_TIME_WAIT || (t->state == TCP_STATE_FIN_WAIT_2 && !t->owned)) &&
            now >= t->state_deadline) {
            t->state = TCP_STATE_CLOSED;
            if (!t->owned) {
                free_tcb(t);
            }
            continue;
        }
        if (!t->owned && t->orphan_deadline != 0 && now >= t->orphan_deadline && t->state != TCP_STATE_TIME_WAIT) {
            g_tcp_stats.orphans_reset++;
            send_reset(t);
            free_tcb(t);
            continue;
        }
        if (t->rto_deadline != 0 && now >= t->rto_deadline) {
            on_rto(t);
            continue;
        }
        // Keepalive: only an idle connection with nothing in flight (data
        // in flight has its own retransmission timer).
        bool idle_state = t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_CLOSE_WAIT;
        if (t->keepalive_idle != 0 && idle_state && t->snd_max == t->snd_una &&
            now - t->last_rx_tick >= t->keepalive_idle + (uint64_t) t->keepalive_sent * KEEPALIVE_INTERVAL) {
            if (t->keepalive_sent >= KEEPALIVE_PROBES) {
                g_tcp_stats.keepalive_timeouts++;
                fail(t, TCP_ERR_TIMEOUT);  // the peer is gone
                continue;
            }
            // RFC 1122 4.2.3.6: an old sequence number; any live peer
            // answers it with an ACK.
            send_segment(t, t->snd_una - 1, FLAG_ACK, 0, 0);
            t->keepalive_sent++;
            g_tcp_stats.keepalive_probes++;
        }
    }
}

void tcp_set_keepalive(int conn, uint64_t idle_ticks) {
    uint64_t flags = net_lock();
    if (valid(conn)) {
        g_tcb[conn].keepalive_idle = idle_ticks;
        g_tcb[conn].keepalive_sent = 0;
    }
    net_unlock(flags);
}

// ---------------------------------------------------------------------
// The caller-facing calls.

static int send_locked(int conn, const uint8_t* data, uint32_t len) {
    if (!valid(conn)) {
        return -1;
    }
    tcb* t = &g_tcb[conn];
    bool open = t->state == TCP_STATE_SYN_SENT || t->state == TCP_STATE_SYN_RCVD ||
                t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_CLOSE_WAIT;
    if (!open || t->fin_queued || t->error != TCP_ERR_NONE) {
        return -1;
    }
    uint32_t room = TCP_TX_BUFFER - t->tx_len;
    uint32_t n = len < room ? len : room;
    uint8_t* ring = g_tx_ring[conn];
    uint32_t pos = t->tx_start + t->tx_len;
    for (uint32_t i = 0; i < n; i++) {
        ring[(pos + i) % TCP_TX_BUFFER] = data[i];
    }
    t->tx_len += n;
    output(t);
    return (int) n;
}

static int recv_locked(int conn, uint8_t* buf, uint32_t len) {
    if (!valid(conn)) {
        return -1;
    }
    tcb* t = &g_tcb[conn];
    if (t->rx_len == 0) {
        if (t->fin_received) {
            return 0;
        }
        if (t->error != TCP_ERR_NONE || t->state == TCP_STATE_CLOSED) {
            return -1;
        }
        return TCP_WOULD_BLOCK;
    }
    uint32_t n = len < t->rx_len ? len : t->rx_len;
    const uint8_t* ring = g_rx_ring[conn];
    for (uint32_t i = 0; i < n; i++) {
        buf[i] = ring[(t->rx_start + i) % TCP_RX_BUFFER];
    }
    t->rx_start = (t->rx_start + n) % TCP_RX_BUFFER;
    t->rx_len -= n;
    // Window update once reading opened it noticeably (RFC 1122 SWS
    // avoidance): the peer may be stalled on what we last advertised.
    uint32_t window = window_now(t);
    if (window >= t->last_adv_wnd + TCP_RX_BUFFER / 4 || (t->last_adv_wnd < t->mss && window >= t->mss)) {
        if (t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_FIN_WAIT_1 ||
            t->state == TCP_STATE_FIN_WAIT_2) {
            send_ack(t);
        }
    }
    return (int) n;
}

static uint32_t events_locked(int conn) {
    if (!valid(conn)) {
        return TCP_EV_ERROR | TCP_EV_HUP;
    }
    tcb* t = &g_tcb[conn];
    uint32_t events = 0;
    bool dead = t->error != TCP_ERR_NONE || t->state == TCP_STATE_CLOSED;
    if (t->rx_len > 0 || t->fin_received || dead) {
        events |= TCP_EV_READ;
    }
    bool writable_state = t->state == TCP_STATE_ESTABLISHED || t->state == TCP_STATE_CLOSE_WAIT;
    if ((writable_state && !t->fin_queued && t->tx_len < TCP_TX_BUFFER) || dead) {
        events |= TCP_EV_WRITE;
    }
    if (t->error != TCP_ERR_NONE) {
        events |= TCP_EV_ERROR;
    }
    if (t->fin_received || dead) {
        events |= TCP_EV_HUP;
    }
    return events;
}

int tcp_error(int conn) {
    return valid(conn) ? g_tcb[conn].error : TCP_ERR_RESET;
}

bool tcp_established(int conn) {
    if (!valid(conn)) {
        return false;
    }
    uint8_t s = g_tcb[conn].state;
    return s != TCP_STATE_SYN_SENT && s != TCP_STATE_SYN_RCVD && s != TCP_STATE_CLOSED;
}

uint16_t tcp_local_port(int conn) {
    return valid(conn) ? g_tcb[conn].local_port : 0;
}

uint8_t tcp_family(int conn) {
    return valid(conn) ? g_tcb[conn].family : 0;
}

void tcp_remote6(int conn, uint8_t* ip_out) {
    for (int i = 0; i < 16; i++) {
        ip_out[i] = valid(conn) && g_tcb[conn].family == 6 ? g_tcb[conn].remote_ip[i] : 0;
    }
}

void tcp_remote(int conn, uint8_t* ip_out, uint16_t* port_out) {
    for (int i = 0; i < 4; i++) {
        ip_out[i] = valid(conn) && g_tcb[conn].family == 4 ? g_tcb[conn].remote_ip[i] : 0;
    }
    *port_out = valid(conn) ? g_tcb[conn].remote_port : 0;
}

static void abort_locked(int conn) {
    if (!valid(conn)) {
        return;
    }
    tcb* t = &g_tcb[conn];
    if (t->state != TCP_STATE_SYN_SENT && t->state != TCP_STATE_CLOSED && t->state != TCP_STATE_TIME_WAIT) {
        send_reset(t);
    }
    free_tcb(t);
}

static void close_locked(int conn) {
    if (!valid(conn)) {
        return;
    }
    tcb* t = &g_tcb[conn];
    t->owned = false;
    if (t->rx_len > 0 || t->state == TCP_STATE_SYN_SENT || t->state == TCP_STATE_SYN_RCVD ||
        t->state == TCP_STATE_CLOSED) {
        // Unread data (RFC 2525: reset, so the peer knows it was lost), or
        // nothing established to close gracefully.
        tcp_abort(conn);
        return;
    }
    if (t->state == TCP_STATE_ESTABLISHED) {
        t->state = TCP_STATE_FIN_WAIT_1;
        t->fin_queued = true;
    } else if (t->state == TCP_STATE_CLOSE_WAIT) {
        t->state = TCP_STATE_LAST_ACK;
        t->fin_queued = true;
    }
    // Nobody waits on it any more: a peer that never opens its window
    // (zero-window probes don't count as retries) or never ACKs our FIN
    // must not hold the slot forever - 48 such peers would block all TCP.
    t->orphan_deadline = g_tick_count + ORPHAN_TICKS;
    output(t);
}

int tcp_listen(uint16_t port) {
    if (!arp_init()) {
        return -1;  // brings the NIC up: a server has nothing to resolve first
    }
    ensure_ip_configured();
    uint64_t flags = net_lock();
    int result = -1;
    if (port != 0 && !port_used(port)) {
        for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
            if (!g_listeners[i].used) {
                g_listeners[i].used = true;
                g_listeners[i].port = port;
                result = i;
                break;
            }
        }
    }
    net_unlock(flags);
    return result;
}

static void unlisten_locked(int listener) {
    if (listener < 0 || listener >= TCP_MAX_LISTENERS) {
        return;
    }
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        if (g_tcb[i].state != TCP_STATE_FREE && g_tcb[i].listener == listener) {
            tcp_abort(i);  // never accepted
        }
    }
    g_listeners[listener].used = false;
}

static int ready_in_queue(int listener) {
    int best = -1;
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        tcb* t = &g_tcb[i];
        if (t->state != TCP_STATE_FREE && t->listener == listener && t->state != TCP_STATE_SYN_RCVD &&
            (best < 0 || seq_diff(t->accept_order, g_tcb[best].accept_order) < 0)) {
            best = i;
        }
    }
    return best;
}

static bool listener_ready_locked(int listener) {
    return listener >= 0 && listener < TCP_MAX_LISTENERS && g_listeners[listener].used &&
           ready_in_queue(listener) >= 0;
}

static int accept_ready_locked(int listener) {
    if (listener < 0 || listener >= TCP_MAX_LISTENERS || !g_listeners[listener].used) {
        return -1;
    }
    int conn = ready_in_queue(listener);
    if (conn >= 0) {
        g_tcb[conn].listener = -1;
        g_tcb[conn].owned = true;
    }
    return conn;
}

uint32_t tcp_wait(int conn, uint32_t events, uint64_t timeout_ticks) {
    uint64_t start = g_tick_count;
    for (;;) {
        net_poll();
        uint32_t present = tcp_events(conn) & (events | TCP_EV_ERROR);
        if (present != 0) {
            return present;
        }
        if (g_tick_count - start >= timeout_ticks) {
            return 0;
        }
        yield();
    }
}

static bool info_locked(int conn, tcp_info* out) {
    if (!valid(conn)) {
        return false;
    }
    tcb* t = &g_tcb[conn];
    out->state = t->state;
    out->family = t->family;
    out->local_port = t->local_port;
    for (int i = 0; i < 4; i++) {
        out->remote_ip[i] = t->remote_ip[i];
    }
    out->remote_port = t->remote_port;
    out->rx_queued = t->rx_len;
    out->tx_queued = t->tx_len;
    out->snd_wnd = t->snd_wnd;
    out->mss = t->mss;
    out->snd_wscale = t->snd_wscale;
    out->rcv_wscale = t->rcv_wscale;
    out->sack_ok = t->sack_ok;
    return true;
}

const char* tcp_state_name(uint8_t state) {
    switch (state) {
        case TCP_STATE_SYN_SENT: return "SYN_SENT";
        case TCP_STATE_SYN_RCVD: return "SYN_RCVD";
        case TCP_STATE_ESTABLISHED: return "ESTABLISHED";
        case TCP_STATE_FIN_WAIT_1: return "FIN_WAIT_1";
        case TCP_STATE_FIN_WAIT_2: return "FIN_WAIT_2";
        case TCP_STATE_CLOSE_WAIT: return "CLOSE_WAIT";
        case TCP_STATE_CLOSING: return "CLOSING";
        case TCP_STATE_LAST_ACK: return "LAST_ACK";
        case TCP_STATE_TIME_WAIT: return "TIME_WAIT";
        case TCP_STATE_CLOSED: return "CLOSED";
    }
    return "FREE";
}

int tcp_send(int conn, const uint8_t* data, uint32_t len) {
    uint64_t flags = net_lock();
    int result = send_locked(conn, data, len);
    net_unlock(flags);
    return result;
}

int tcp_recv(int conn, uint8_t* buf, uint32_t len) {
    uint64_t flags = net_lock();
    int result = recv_locked(conn, buf, len);
    net_unlock(flags);
    return result;
}

uint32_t tcp_events(int conn) {
    uint64_t flags = net_lock();
    uint32_t result = events_locked(conn);
    net_unlock(flags);
    return result;
}

void tcp_abort(int conn) {
    uint64_t flags = net_lock();
    abort_locked(conn);
    net_unlock(flags);
}

void tcp_close(int conn) {
    uint64_t flags = net_lock();
    close_locked(conn);
    net_unlock(flags);
}

void tcp_unlisten(int listener) {
    uint64_t flags = net_lock();
    unlisten_locked(listener);
    net_unlock(flags);
}

bool tcp_listener_ready(int listener) {
    uint64_t flags = net_lock();
    bool result = listener_ready_locked(listener);
    net_unlock(flags);
    return result;
}

int tcp_accept_ready(int listener) {
    uint64_t flags = net_lock();
    int result = accept_ready_locked(listener);
    net_unlock(flags);
    return result;
}

bool tcp_connection_info(int conn, tcp_info* out) {
    uint64_t flags = net_lock();
    bool result = info_locked(conn, out);
    net_unlock(flags);
    return result;
}

// Something for the background task to do: a connection or a listener.
bool tcp_needs_service(void) {
    for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
        if (g_listeners[i].used) {
            return true;
        }
    }
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        if (g_tcb[i].state != TCP_STATE_FREE) {
            return true;
        }
    }
    return false;
}

// ICMP / ICMPv6 Destination Unreachable about a segment we sent: a
// connect fails at once instead of waiting out its SYN retries; on an
// established connection only a hard error (protocol or port
// unreachable) ends it, as RFC 1122 4.2.3.9 and RFC 5461 say.
//
// The connection an ICMP error is about: `inner` is the original IP header
// plus at least 8 bytes of our TCP header. Only if the quoted sequence
// number is one we have in flight (RFC 5927) - an off-path attacker can't
// guess it, so can't reset connections or shrink their MSS. NULL if not.
static tcb* icmp_quoted_tcb(uint8_t family, const uint8_t* inner, uint32_t inner_len) {
    uint32_t ip_len;
    const uint8_t* dst;
    if (family == 4) {
        if (inner_len < 20 || (inner[0] >> 4) != 4 || inner[9] != IP_PROTOCOL_TCP) {
            return NULL;
        }
        ip_len = (uint32_t) (inner[0] & 0x0F) * 4;
        dst = inner + 16;
    } else {
        if (inner_len < 40 || (inner[0] >> 4) != 6 || inner[6] != IP_PROTOCOL_TCP) {
            return NULL;
        }
        ip_len = 40;
        dst = inner + 24;
    }
    if (inner_len < ip_len + 8) {
        return NULL;
    }
    const uint8_t* seg = inner + ip_len;
    tcb* t = find_tcb(family, dst, be16(seg + 2), be16(seg));
    uint32_t seq = be32(seg + 4);
    if (t == NULL || seq_diff(seq, t->snd_una) < 0 || seq_diff(seq, t->snd_max) >= 0) {
        return NULL;
    }
    return t;
}

void tcp_icmp_unreachable(uint8_t family, const uint8_t* inner, uint32_t inner_len, bool hard) {
    tcb* t = icmp_quoted_tcb(family, inner, inner_len);
    if (t == NULL) {
        return;
    }
    if (t->state == TCP_STATE_SYN_SENT) {
        fail(t, hard ? TCP_ERR_REFUSED : TCP_ERR_NO_ROUTE);
        g_tcp_stats.icmp_aborts++;
    } else if (hard) {
        fail(t, TCP_ERR_RESET);
        g_tcp_stats.icmp_aborts++;
    }
}

// ICMP "fragmentation needed" (v4 type 3 code 4, the next-hop MTU in the
// message) or ICMPv6 "packet too big" about a segment we sent: our DF'd
// segments don't fit some link on the path. The connection's MSS drops to
// fit, the path MTU is remembered for new connections, and everything in
// flight goes again at once (it was dropped). Same sequence check as for
// unreachable messages; MTUs below the minimum are ignored, and a report
// never raises a path MTU already learned (RFC 1191 6.3).
void tcp_icmp_too_big(uint8_t family, const uint8_t* inner, uint32_t inner_len, uint32_t mtu) {
    if ((family == 4 && mtu < PMTU_MIN_V4) || (family == 6 && mtu < PMTU_MIN_V6) || mtu > 65535) {
        return;
    }
    tcb* t = icmp_quoted_tcb(family, inner, inner_len);
    if (t == NULL) {
        return;
    }
    pmtu_store(family, t->remote_ip, (uint16_t) mtu);
    uint16_t mss = (uint16_t) (mtu - (family == 6 ? 40 : 20) - 20);
    if (mss >= t->mss) {
        return;  // already fits
    }
    t->mss = mss;
    g_tcp_stats.pmtu_updates++;
    // Resend everything in flight in the smaller size.
    t->snd_nxt = t->snd_una;
    t->fin_sent = false;
    t->rto_deadline = 0;
    t->rtt_active = false;
    output(t);
    if (t->rto_deadline == 0 && t->snd_max != t->snd_una) {
        arm_rto(t);
    }
}
