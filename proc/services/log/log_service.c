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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define LOG_KEEP 32
#define LOG_STORED_MAX (LOG_LINE_MAX + 16)  // room for the "[pNN] " stamp

static char g_lines[LOG_KEEP][LOG_STORED_MAX];
static uint32_t g_written;  // total lines ever written = next sequence number

static uint32_t append_decimal(char* out, uint32_t at, uint32_t value) {
    char digits[10];
    uint32_t n = 0;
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

static uint32_t store_line(int client, const uint8_t* text, uint32_t len) {
    char* line = &g_lines[g_written % LOG_KEEP][0];
    uint32_t at = 0;
    line[at++] = '[';
    line[at++] = 'p';
    at = append_decimal(line, at, (uint32_t) client);
    line[at++] = ']';
    line[at++] = ' ';
    uint32_t i = 0;
    while (i < len && at < LOG_STORED_MAX - 1) {
        uint8_t c = text[i];
        line[at++] = (c >= 32 && c < 127) ? (char) c : '?';  // one line, printable only
        i = i + 1;
    }
    line[at] = '\0';
    gt_debug_print(line, 0);
    uint32_t seq = g_written;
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
        uint8_t request[GT_PORT_MSG_MAX];
        uint32_t call_id;
        int client;
        int n = gt_port_receive(port, request, sizeof(request), &call_id, &client);
        if (n < 1) {
            continue;
        }
        if (request[0] == LOG_OP_WRITE) {
            uint32_t seq = store_line(client, &request[1], (uint32_t) (n - 1));
            gt_port_reply(port, call_id, &seq, sizeof(seq));
        } else if (request[0] == LOG_OP_READ && n >= 5) {
            uint32_t seq = (uint32_t) request[1] | ((uint32_t) request[2] << 8) | ((uint32_t) request[3] << 16)
                | ((uint32_t) request[4] << 24);
            bool kept = seq < g_written && g_written - seq <= LOG_KEEP;
            const char* line = kept ? &g_lines[seq % LOG_KEEP][0] : "";
            uint32_t len = 0;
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
