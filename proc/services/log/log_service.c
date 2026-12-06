// The "log" service (Faza I point 11) - the system log, over the named
// port "log" (proc/gui_toolkit/services.h has the protocol and the
// gt_log()/gt_log_read()/gt_log_count() clients).
//
// Keeps the last LOG_KEEP lines in memory, each stamped with the
// writer's process index as the kernel reported it on receive - a client
// can't log under someone else's name. Every line is also echoed to the
// serial console. Sequence numbers count every line ever written since
// this instance started; a line that has rotated out reads back empty.
// A restart (crash or `service restart log`) starts a fresh log - there
// is no persistent backing store yet.
//
// _start must be at offset 0 - same .text.start + ring3.ld requirement
// as every flat-loaded program.

#include "../../../types.h"
#include "../../gui_toolkit.h"

#define LOG_KEEP 32
#define LOG_STORED_MAX (LOG_LINE_MAX + 16)  // room for the "[pNN] " stamp

static char g_lines[LOG_KEEP][LOG_STORED_MAX];
static u32 g_written;  // total lines ever written = next sequence number

static u32 append_decimal(char* out, u32 at, u32 value) {
    char digits[10];
    u32 n = 0;
    do {
        digits[n] = (char) ('0' + value % 10);
        value = value / 10;
        n = n + 1;
    } while (value != 0);
    while (n > 0) {
        n = n - 1;
        out[at] = digits[n];
        at = at + 1;
    }
    return at;
}

static u32 store_line(int client, const u8* text, u32 len) {
    char* line = &g_lines[g_written % LOG_KEEP][0];
    u32 at = 0;
    line[at++] = '[';
    line[at++] = 'p';
    at = append_decimal(line, at, (u32) client);
    line[at++] = ']';
    line[at++] = ' ';
    u32 i = 0;
    while (i < len && at < LOG_STORED_MAX - 1) {
        u8 c = text[i];
        line[at++] = (c >= 32 && c < 127) ? (char) c : '?';  // one line, printable only
        i = i + 1;
    }
    line[at] = '\0';
    gt_debug_print(line, 0);
    u32 seq = g_written;
    g_written = g_written + 1;
    return seq;
}

__attribute__((section(".text.start")))
void _start(void) {
    int port = gt_port_create("log", 0);
    if (port < 0) {
        gt_syscall(12, 0, 0, 0);  // couldn't claim the name - exit, the service manager decides
    }
    for (;;) {
        u8 request[GT_PORT_MSG_MAX];
        u32 call_id;
        int client;
        int n = gt_port_receive(port, request, sizeof(request), &call_id, &client);
        if (n < 1) {
            continue;
        }
        if (request[0] == LOG_OP_WRITE) {
            u32 seq = store_line(client, &request[1], (u32) (n - 1));
            gt_port_reply(port, call_id, &seq, sizeof(seq));
        } else if (request[0] == LOG_OP_READ && n >= 5) {
            u32 seq = (u32) request[1] | ((u32) request[2] << 8) | ((u32) request[3] << 16)
                | ((u32) request[4] << 24);
            bool kept = seq < g_written && g_written - seq <= LOG_KEEP;
            const char* line = kept ? &g_lines[seq % LOG_KEEP][0] : "";
            u32 len = 0;
            while (line[len] != '\0') {
                len = len + 1;
            }
            gt_port_reply(port, call_id, line, len);
        } else if (request[0] == LOG_OP_COUNT) {
            gt_port_reply(port, call_id, &g_written, sizeof(g_written));
        } else {
            gt_port_reply(port, call_id, NULL, 0);
        }
    }
}
