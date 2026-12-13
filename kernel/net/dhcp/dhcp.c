// Hand-written DHCP client (RFC 2131) - DISCOVER/OFFER/REQUEST/ACK only,
// one lease per boot, no renewal (T1/T2 lease timers) - real, honestly
// scoped, same "client only, no gold-plating" boundary networking-
// completion arc item 1 (kernel/net/tcp/tcp.c's own retransmission)
// already established.
//
// DHCP's own bootstrap needs capabilities the general-purpose
// kernel/net/udp/udp.c API doesn't have: a broadcast destination with NO
// ARP (we don't have an IP yet to put in an ARP request's sender field),
// a source IP of 0.0.0.0, and "accept a reply from ANY source" (the
// server's own IP isn't known until the OFFER itself arrives). Rather
// than bolt broadcast/wildcard modes onto udp.c (used elsewhere with
// different assumptions), this follows kernel/net/tcp/tcp.c's own
// established precedent - a protocol-specific, self-contained frame
// builder/poller straight on top of netdev_send/netdev_receive, not a
// reuse of the generic UDP layer.

#include "dhcp.h"
#include "../ip/ip.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../e1000/e1000.h"
#include "../core/net_core.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"
#include "../../drivers/io/io.h"
#include "../../lib/strings.h"
#include "../../lib/rand.h"

static const uint8_t IP_PROTOCOL_UDP = 17;

static const uint16_t DHCP_CLIENT_PORT = 68;
static const uint16_t DHCP_SERVER_PORT = 67;
static const uint32_t DHCP_MAGIC_COOKIE = 0x63825363;

static const uint8_t DHCP_OP_BOOTREQUEST = 1;
static const uint8_t DHCP_OP_BOOTREPLY = 2;
static const uint8_t DHCP_HTYPE_ETHERNET = 1;
static const uint8_t DHCP_HLEN_ETHERNET = 6;

static const uint8_t DHCP_MSG_DISCOVER = 1;
static const uint8_t DHCP_MSG_OFFER = 2;
static const uint8_t DHCP_MSG_REQUEST = 3;
static const uint8_t DHCP_MSG_ACK = 5;

static const uint8_t DHCP_OPT_PAD = 0;
static const uint8_t DHCP_OPT_SUBNET_MASK = 1;
static const uint8_t DHCP_OPT_ROUTER = 3;
static const uint8_t DHCP_OPT_DNS = 6;
static const uint8_t DHCP_OPT_REQUESTED_IP = 50;
static const uint8_t DHCP_OPT_LEASE_TIME = 51;
static const uint8_t DHCP_OPT_MSG_TYPE = 53;
static const uint8_t DHCP_OPT_SERVER_ID = 54;
static const uint8_t DHCP_OPT_PARAM_REQUEST_LIST = 55;
static const uint8_t DHCP_OPT_END = 255;

#define DHCP_RTO_TICKS 200
#define DHCP_MAX_ATTEMPTS 5
#define DHCP_LINK_WAIT_TICKS 1000

typedef struct {
    uint8_t yiaddr[4];
    uint8_t subnet_mask[4];
    uint8_t router[4];
    uint8_t dns_server[4];
    uint8_t server_id[4];
    bool has_subnet_mask;
    bool has_router;
    bool has_dns;
    bool has_server_id;
    uint32_t lease_seconds;  // 0xFFFFFFFF = infinite; 0 = not given
} dhcp_reply_info;

uint32_t g_dhcp_lease_seconds;
uint64_t g_dhcp_lease_tick;

// Builds the fixed 236-byte BOOTP header + 4-byte magic cookie at out[0..239].
static void dhcp_build_fixed_header(uint8_t* out, uint32_t xid, uint8_t* client_mac) {
    int i = 0;
    while (i < 236) {
        out[i] = 0;
        i = i + 1;
    }
    out[0] = DHCP_OP_BOOTREQUEST;
    out[1] = DHCP_HTYPE_ETHERNET;
    out[2] = DHCP_HLEN_ETHERNET;
    out[3] = 0;  // hops
    out[4] = (uint8_t) (xid >> 24);
    out[5] = (uint8_t) (xid >> 16);
    out[6] = (uint8_t) (xid >> 8);
    out[7] = (uint8_t) xid;
    out[8] = 0;   // secs
    out[9] = 0;
    // flags: broadcast bit set - we have no real IP configured yet, so
    // any server reply must come back as a broadcast, not unicast.
    out[10] = 0x80;
    out[11] = 0x00;
    // ciaddr/yiaddr/siaddr/giaddr (offsets 12-27) already zeroed above.
    i = 0;
    while (i < 6) {
        out[28 + i] = client_mac[i];
        i = i + 1;
    }
    // sname/file (offsets 44-235) already zeroed above.
    out[236] = (uint8_t) (DHCP_MAGIC_COOKIE >> 24);
    out[237] = (uint8_t) (DHCP_MAGIC_COOKIE >> 16);
    out[238] = (uint8_t) (DHCP_MAGIC_COOKIE >> 8);
    out[239] = (uint8_t) DHCP_MAGIC_COOKIE;
}

// Builds a full Ethernet+IP+UDP+DHCP broadcast frame and sends it - no ARP
// anywhere in this path (DHCP bootstrap needs none: broadcast Ethernet
// destination, limited-broadcast IP destination, source IP forced to
// 0.0.0.0 since we don't have a real one yet).
static bool dhcp_send(uint32_t xid, uint8_t* client_mac, uint8_t msg_type, uint8_t* requested_ip, uint8_t* server_id) {
    uint8_t frame[300];
    int i = 0;
    while (i < 6) {
        frame[i] = 0xFF;               // Ethernet dst: broadcast
        frame[6 + i] = client_mac[i];  // Ethernet src: our real MAC
        i = i + 1;
    }
    frame[12] = 0x08;
    frame[13] = 0x00;

    uint8_t zero_ip[4];
    zero_ip[0] = 0; zero_ip[1] = 0; zero_ip[2] = 0; zero_ip[3] = 0;
    uint8_t broadcast_ip[4];
    broadcast_ip[0] = 255; broadcast_ip[1] = 255; broadcast_ip[2] = 255; broadcast_ip[3] = 255;

    uint8_t dhcp_payload[260];
    dhcp_build_fixed_header(&dhcp_payload[0], xid, client_mac);
    uint32_t opt = 240;
    dhcp_payload[opt] = DHCP_OPT_MSG_TYPE;
    dhcp_payload[opt + 1] = 1;
    dhcp_payload[opt + 2] = msg_type;
    opt = opt + 3;
    if (msg_type == DHCP_MSG_REQUEST) {
        dhcp_payload[opt] = DHCP_OPT_REQUESTED_IP;
        dhcp_payload[opt + 1] = 4;
        dhcp_payload[opt + 2] = requested_ip[0];
        dhcp_payload[opt + 3] = requested_ip[1];
        dhcp_payload[opt + 4] = requested_ip[2];
        dhcp_payload[opt + 5] = requested_ip[3];
        opt = opt + 6;
        dhcp_payload[opt] = DHCP_OPT_SERVER_ID;
        dhcp_payload[opt + 1] = 4;
        dhcp_payload[opt + 2] = server_id[0];
        dhcp_payload[opt + 3] = server_id[1];
        dhcp_payload[opt + 4] = server_id[2];
        dhcp_payload[opt + 5] = server_id[3];
        opt = opt + 6;
    }
    dhcp_payload[opt] = DHCP_OPT_PARAM_REQUEST_LIST;
    dhcp_payload[opt + 1] = 3;
    dhcp_payload[opt + 2] = DHCP_OPT_SUBNET_MASK;
    dhcp_payload[opt + 3] = DHCP_OPT_ROUTER;
    dhcp_payload[opt + 4] = DHCP_OPT_DNS;
    opt = opt + 5;
    dhcp_payload[opt] = DHCP_OPT_END;
    opt = opt + 1;
    uint16_t dhcp_len = (uint16_t) opt;

    ip_build_header(&frame[14], &zero_ip[0], &broadcast_ip[0], IP_PROTOCOL_UDP, (uint16_t) (8 + dhcp_len));

    uint16_t udp_len = (uint16_t) (8 + dhcp_len);
    frame[34] = (uint8_t) (DHCP_CLIENT_PORT >> 8);
    frame[35] = (uint8_t) (DHCP_CLIENT_PORT & 0xFF);
    frame[36] = (uint8_t) (DHCP_SERVER_PORT >> 8);
    frame[37] = (uint8_t) (DHCP_SERVER_PORT & 0xFF);
    frame[38] = (uint8_t) (udp_len >> 8);
    frame[39] = (uint8_t) (udp_len & 0xFF);
    // UDP checksum left at 0 - valid per RFC 768 for IPv4 (0 = "not
    // computed"), simplest honest choice given the source IP is 0.0.0.0
    // at this bootstrap stage.
    frame[40] = 0;
    frame[41] = 0;

    i = 0;
    while (i < dhcp_len) {
        frame[42 + i] = dhcp_payload[i];
        i = i + 1;
    }

    uint16_t frame_len = (uint16_t) (42 + dhcp_len);
    return netdev_send(&frame[0], frame_len);
}

// Tick-bounded poll for a BOOTREPLY matching our own xid and the expected
// message type - deliberately NOT filtering by source IP (the one real
// capability neither kernel/net/udp/udp.c's udp_receive() nor
// kernel/net/tcp/tcp.c's tcp_wait_segment() have: the DHCP server's own IP
// isn't known until this exact reply tells us).
// A BOOTREPLY to our client port carrying our xid (ctx).
static bool dhcp_reply_match(const uint8_t* f, uint16_t len, const void* ctx) {
    uint32_t xid = *(const uint32_t*) ctx;
    if (len < 42 + 240 || f[12] != 0x08 || f[13] != 0x00 || f[14] != 0x45 || f[14 + 9] != IP_PROTOCOL_UDP) {
        return false;
    }
    uint16_t dst_port = (uint16_t) ((f[36] << 8) | f[37]);
    const uint8_t* d = f + 42;
    uint32_t reply_xid = ((uint32_t) d[4] << 24) | ((uint32_t) d[5] << 16) | ((uint32_t) d[6] << 8) | d[7];
    return dst_port == DHCP_CLIENT_PORT && d[0] == DHCP_OP_BOOTREPLY && reply_xid == xid;
}

static bool dhcp_wait_reply(uint32_t xid, uint8_t expected_msg_type, uint64_t timeout_ticks, dhcp_reply_info* info_out) {
    uint8_t buf[600];
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        yield();
        uint16_t len = net_receive_matching(&buf[0], 600, dhcp_reply_match, &xid);
        if (len == 0) {
            continue;
        }
        bool is_ip = buf[12] == 0x08 && buf[13] == 0x00;
        if (!is_ip) {
            continue;
        }
        uint8_t proto = buf[14 + 9];
        if (proto != IP_PROTOCOL_UDP) {
            continue;
        }
        uint16_t dst_port = (((uint16_t) buf[34 + 2]) << 8) | ((uint16_t) buf[34 + 3]);
        if (dst_port != DHCP_CLIENT_PORT) {
            continue;
        }
        uint32_t dhcp_offset = 34 + 8;
        if ((uint32_t) len < dhcp_offset + 240) {
            continue;  // too short to even hold the fixed header + magic cookie
        }
        uint8_t* dhcp = &buf[dhcp_offset];
        if (dhcp[0] != DHCP_OP_BOOTREPLY) {
            continue;
        }
        uint32_t magic = (((uint32_t) dhcp[236]) << 24) | (((uint32_t) dhcp[237]) << 16)
                  | (((uint32_t) dhcp[238]) << 8) | ((uint32_t) dhcp[239]);
        if (magic != DHCP_MAGIC_COOKIE) {
            continue;
        }
        uint32_t reply_xid = (((uint32_t) dhcp[4]) << 24) | (((uint32_t) dhcp[5]) << 16)
                       | (((uint32_t) dhcp[6]) << 8) | ((uint32_t) dhcp[7]);
        if (reply_xid != xid) {
            continue;
        }

        uint8_t msg_type = 0;
        info_out->has_subnet_mask = false;
        info_out->has_router = false;
        info_out->has_dns = false;
        info_out->has_server_id = false;
        info_out->lease_seconds = 0;
        uint32_t max_o = (uint32_t) len - dhcp_offset;
        uint32_t o = 240;
        while (o < max_o) {
            uint8_t opt_type = dhcp[o];
            if (opt_type == DHCP_OPT_END) {
                break;
            }
            if (opt_type == DHCP_OPT_PAD) {
                o = o + 1;
                continue;
            }
            if (o + 2 > max_o || o + 2 + dhcp[o + 1] > max_o) {
                break;  // truncated option
            }
            uint8_t opt_len = dhcp[o + 1];
            if (opt_type == DHCP_OPT_MSG_TYPE && opt_len >= 1) {
                msg_type = dhcp[o + 2];
            } else if (opt_type == DHCP_OPT_SUBNET_MASK && opt_len == 4) {
                info_out->subnet_mask[0] = dhcp[o + 2];
                info_out->subnet_mask[1] = dhcp[o + 3];
                info_out->subnet_mask[2] = dhcp[o + 4];
                info_out->subnet_mask[3] = dhcp[o + 5];
                info_out->has_subnet_mask = true;
            } else if (opt_type == DHCP_OPT_ROUTER && opt_len >= 4) {
                info_out->router[0] = dhcp[o + 2];
                info_out->router[1] = dhcp[o + 3];
                info_out->router[2] = dhcp[o + 4];
                info_out->router[3] = dhcp[o + 5];
                info_out->has_router = true;
            } else if (opt_type == DHCP_OPT_DNS && opt_len >= 4) {
                info_out->dns_server[0] = dhcp[o + 2];
                info_out->dns_server[1] = dhcp[o + 3];
                info_out->dns_server[2] = dhcp[o + 4];
                info_out->dns_server[3] = dhcp[o + 5];
                info_out->has_dns = true;
            } else if (opt_type == DHCP_OPT_LEASE_TIME && opt_len == 4) {
                info_out->lease_seconds = ((uint32_t) dhcp[o + 2] << 24) | ((uint32_t) dhcp[o + 3] << 16) |
                                          ((uint32_t) dhcp[o + 4] << 8) | dhcp[o + 5];
            } else if (opt_type == DHCP_OPT_SERVER_ID && opt_len == 4) {
                info_out->server_id[0] = dhcp[o + 2];
                info_out->server_id[1] = dhcp[o + 3];
                info_out->server_id[2] = dhcp[o + 4];
                info_out->server_id[3] = dhcp[o + 5];
                info_out->has_server_id = true;
            }
            o = o + 2 + opt_len;
        }
        if (msg_type != expected_msg_type) {
            continue;
        }

        info_out->yiaddr[0] = dhcp[16];
        info_out->yiaddr[1] = dhcp[17];
        info_out->yiaddr[2] = dhcp[18];
        info_out->yiaddr[3] = dhcp[19];
        return true;
    }
    return false;
}

static uint32_t ip_to_u32(uint8_t* ip) {
    return (((uint32_t) ip[0]) << 24) | (((uint32_t) ip[1]) << 16) | (((uint32_t) ip[2]) << 8) | ((uint32_t) ip[3]);
}

bool dhcp_client(void) {
    if (!arp_init()) {
        serial_print("DHCP: no NIC present, using static fallback\n");
        return false;
    }
    // A wired link comes up a few seconds after the NIC is set up (auto-
    // negotiation; VirtualBox delays it ~5 s): wait up to 10 s for it, or
    // every DISCOVER below goes nowhere.
    if (e1000_present()) {
        uint64_t start = g_tick_count;
        while (!e1000_link_up() && g_tick_count - start < DHCP_LINK_WAIT_TICKS) {
            yield();
        }
        if (!e1000_link_up()) {
            serial_print("DHCP: link down\n");
        }
    }
    uint8_t mac[6];
    netdev_get_mac(&mac[0]);
    // Random (RFC 2131 4.4.1): a tick-derived xid is guessable, and a
    // forged OFFER/ACK matching it would hand this machine an attacker's
    // gateway and DNS server.
    uint32_t xid = rand_next();

    dhcp_reply_info offer;
    bool got_offer = false;
    int attempt = 0;
    while (attempt < DHCP_MAX_ATTEMPTS) {
        if (!dhcp_send(xid, &mac[0], DHCP_MSG_DISCOVER, NULL, NULL)) {
            serial_print("DHCP: send failed, using static fallback\n");
            return false;
        }
        if (dhcp_wait_reply(xid, DHCP_MSG_OFFER, DHCP_RTO_TICKS, &offer)) {
            got_offer = true;
            break;
        }
        attempt = attempt + 1;
    }
    if (!got_offer) {
        serial_print("DHCP: no OFFER received, using static fallback\n");
        return false;
    }

    dhcp_reply_info ack;
    bool got_ack = false;
    attempt = 0;
    while (attempt < DHCP_MAX_ATTEMPTS) {
        if (!dhcp_send(xid, &mac[0], DHCP_MSG_REQUEST, &offer.yiaddr[0], &offer.server_id[0])) {
            serial_print("DHCP: send failed, using static fallback\n");
            return false;
        }
        if (dhcp_wait_reply(xid, DHCP_MSG_ACK, DHCP_RTO_TICKS, &ack)) {
            got_ack = true;
            break;
        }
        attempt = attempt + 1;
    }
    if (!got_ack) {
        serial_print("DHCP: no ACK received, using static fallback\n");
        return false;
    }

    g_my_ip[0] = ack.yiaddr[0];
    g_my_ip[1] = ack.yiaddr[1];
    g_my_ip[2] = ack.yiaddr[2];
    g_my_ip[3] = ack.yiaddr[3];
    g_dhcp_lease_seconds = ack.lease_seconds;
    g_dhcp_lease_tick = g_tick_count;
    net_link_changed();  // possibly another network: relearn every neighbor
    if (ack.has_router) {
        g_gateway_ip[0] = ack.router[0];
        g_gateway_ip[1] = ack.router[1];
        g_gateway_ip[2] = ack.router[2];
        g_gateway_ip[3] = ack.router[3];
    }
    if (ack.has_dns) {
        g_dns_server_ip[0] = ack.dns_server[0];
        g_dns_server_ip[1] = ack.dns_server[1];
        g_dns_server_ip[2] = ack.dns_server[2];
        g_dns_server_ip[3] = ack.dns_server[3];
    }
    if (ack.has_subnet_mask) {
        g_subnet_mask[0] = ack.subnet_mask[0];
        g_subnet_mask[1] = ack.subnet_mask[1];
        g_subnet_mask[2] = ack.subnet_mask[2];
        g_subnet_mask[3] = ack.subnet_mask[3];
    }

    serial_print("DHCP: got real lease, ip=0x");
    serial_print_hex((uint64_t) ip_to_u32(&g_my_ip[0]));
    serial_print(" gateway=0x");
    serial_print_hex((uint64_t) ip_to_u32(&g_gateway_ip[0]));
    serial_print(" mask=0x");
    serial_print_hex((uint64_t) ip_to_u32(&g_subnet_mask[0]));
    serial_print(" dns=0x");
    serial_print_hex((uint64_t) ip_to_u32(&g_dns_server_ip[0]));
    serial_print(" lease_seconds=0x");
    serial_print_hex((uint64_t) g_dhcp_lease_seconds);
    serial_print("\n");
    return true;
}
