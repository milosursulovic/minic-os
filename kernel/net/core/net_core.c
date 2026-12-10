// Central receive dispatch - see net_core.h.

#include "net_core.h"
#include "../netdev/netdev.h"
#include "../ip/ip.h"
#include "../tcp/tcp.h"
#include "../ndp/ndp.h"
#include "../../../proc/ipc/socket/socket.h"
#include "../../sched/task.h"
#include "../../isr/isr.h"

#define NET_BACKLOG_FRAMES 32
#define NET_POLL_BATCH 512   // frames per net_poll() before timers get a turn
#define NET_UNCLAIMED_SPINS 20000

typedef struct {
    uint16_t len;
    uint8_t data[NET_FRAME_MAX];
} backlog_frame;

static backlog_frame g_backlog[NET_BACKLOG_FRAMES];
static uint32_t g_backlog_head;   // oldest
static uint32_t g_backlog_count;
static uint8_t g_rx_frame[NET_FRAME_MAX];
static bool g_polling;            // net_poll() is not reentrant
static uint64_t g_last_poll_tick;

static void backlog_push(const uint8_t* frame, uint16_t len) {
    if (g_backlog_count == NET_BACKLOG_FRAMES) {
        // Full: the oldest frame goes - nobody was waiting for it.
        g_backlog_head = (g_backlog_head + 1) % NET_BACKLOG_FRAMES;
        g_backlog_count--;
    }
    backlog_frame* slot = &g_backlog[(g_backlog_head + g_backlog_count) % NET_BACKLOG_FRAMES];
    for (uint16_t i = 0; i < len; i++) {
        slot->data[i] = frame[i];
    }
    slot->len = len;
    g_backlog_count++;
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

static void dispatch(const uint8_t* frame, uint16_t len) {
    bool ipv4 = len >= 34 && frame[12] == 0x08 && frame[13] == 0x00 && (frame[14] >> 4) == 4;
    if (ipv4 && frame[14 + 9] == 6) {
        tcp_input(frame, len);
        return;
    }
    if (ipv4 && frame[14 + 9] == 17 && deliver_udp(frame, len)) {
        return;
    }
    bool ipv6 = len >= 54 && frame[12] == 0x86 && frame[13] == 0xDD && (frame[14] >> 4) == 6;
    if (ipv6 && frame[14 + 6] == 6) {
        tcp_input6(frame, len);
        return;
    }
    if (ipv6 && ndp_answer_solicitation(frame, len)) {
        return;
    }
    backlog_push(frame, len);
}

uint64_t net_lock(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

void net_unlock(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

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
        sleep_ticks(1);
    }
}

uint16_t net_receive_unclaimed(uint8_t* buf, uint16_t max_len) {
    for (uint32_t spins = 0; spins < NET_UNCLAIMED_SPINS; spins++) {
        if (g_backlog_count == 0) {
            net_poll();
        }
        uint64_t flags = net_lock();
        if (g_backlog_count > 0) {
            backlog_frame* f = &g_backlog[g_backlog_head];
            g_backlog_head = (g_backlog_head + 1) % NET_BACKLOG_FRAMES;
            g_backlog_count--;
            uint16_t len = f->len;
            uint16_t n = len < max_len ? len : max_len;
            for (uint16_t i = 0; i < n; i++) {
                buf[i] = f->data[i];
            }
            net_unlock(flags);
            return len;
        }
        net_unlock(flags);
    }
    return 0;
}
