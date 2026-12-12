// Network (Faza II point 30): the network manager. Shows the connection
// the stack is using (Ethernet or Wi-Fi, link state, MAC), its IPv4
// addressing and where it came from (DHCP lease or the static fallback),
// and the traffic since boot; renews the DHCP lease; pings a host or
// looks a name up; opens Wi-Fi for choosing a wireless network. Built
// on the application framework (gui_toolkit/app.h).
//
// The slow jobs - a DHCP exchange, DNS lookups, pings - run on a worker
// thread (syscall 71), so the window keeps redrawing meanwhile; the
// worker appends result lines the UI's timer picks up.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 640
#define WINDOW_H 520
#define INFO_H 270
#define ROW_H 24
#define KEY_X 20
#define VALUE_X 170
#define REFRESH_TICKS 50
#define PING_COUNT 4
#define PING_GAP_TICKS 50
#define HOST_MAX 64
#define LOG_LINES 64
#define LOG_TEXT_MAX 80
#define WIFI_APP_ID 5

#define BG_COLOR 0xFFFFFFu
#define PANEL_COLOR 0xF3F6FAu
#define TEXT_COLOR 0x1F2933u
#define DIM_COLOR 0x6B7785u
#define OK_COLOR 0x2E7D32u
#define BAD_COLOR 0xC0392Bu
#define LINE_COLOR 0xD5DBE3u

#define JOB_NONE 0
#define JOB_PING 1
#define JOB_LOOKUP 2
#define JOB_RENEW 3

static gt_app g_app;
static gt_widget* g_info;
static gt_widget* g_log_canvas;
static gt_widget* g_host_box;

static gt_net_config g_config;
static gt_net_info g_net;
static uint64_t g_rx_bytes;
static uint64_t g_tx_bytes;
static uint64_t g_rx_frames;
static uint64_t g_tx_frames;
static char g_wifi_ssid[40];
static bool g_wifi_connected;

// Worker state: the UI sets g_job and starts the thread; the worker
// clears g_busy when it's done. Log lines are written before the count
// is bumped, so the UI never reads a half-written line.
static volatile int g_job;
static volatile bool g_busy;
static int g_worker = -1;  // the last worker thread's handle
static char g_job_host[HOST_MAX];
static char g_log[LOG_LINES][LOG_TEXT_MAX];
static volatile int g_log_count;
static int g_log_shown;

// ---- strings ----

static uint32_t length_of(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static void append_text(char* out, uint32_t max, const char* text) {
    uint32_t len = length_of(out);
    while (*text != '\0' && len + 1 < max) {
        out[len++] = *text++;
    }
    out[len] = '\0';
}

static void append_uint(char* out, uint32_t max, uint64_t value) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    uint32_t len = length_of(out);
    while (n > 0 && len + 1 < max) {
        out[len++] = digits[--n];
    }
    out[len] = '\0';
}

static void append_ip(char* out, uint32_t max, uint32_t ip) {
    for (int i = 3; i >= 0; i--) {
        append_uint(out, max, (ip >> (i * 8)) & 0xFF);
        if (i > 0) {
            append_text(out, max, ".");
        }
    }
}

static void append_hex2(char* out, uint32_t max, uint8_t value) {
    char s[3];
    const char* digits = "0123456789ABCDEF";
    s[0] = digits[value >> 4];
    s[1] = digits[value & 0xF];
    s[2] = '\0';
    append_text(out, max, s);
}

// "1.5 MB (2048 packets)" - one decimal, '.' separator.
static void append_traffic(char* out, uint32_t max, uint64_t bytes, uint64_t frames) {
    if (bytes < 1024) {
        append_uint(out, max, bytes);
        append_text(out, max, " B");
    } else {
        uint64_t unit = bytes < 1024 * 1024 ? 1024 : 1024 * 1024;
        uint64_t tenths = (bytes * 10 + unit / 2) / unit;
        append_uint(out, max, tenths / 10);
        append_text(out, max, ".");
        append_uint(out, max, tenths % 10);
        append_text(out, max, unit == 1024 ? " KB" : " MB");
    }
    append_text(out, max, "  (");
    append_uint(out, max, frames);
    append_text(out, max, frames == 1 ? " packet)" : " packets)");
}

// "10.0.2.2" -> packed IP; false if it isn't a dotted IPv4 address.
static bool parse_ip(const char* s, uint32_t* out) {
    uint32_t ip = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        uint32_t v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (uint32_t) (*s - '0');
            s++;
            if (++digits > 3 || v > 255) {
                return false;
            }
        }
        ip = (ip << 8) | v;
        if (part < 3) {
            if (*s != '.') {
                return false;
            }
            s++;
        }
    }
    if (*s != '\0') {
        return false;
    }
    *out = ip;
    return true;
}

// ---- the worker thread ----

static void log_line(const char* text) {
    int n = g_log_count;
    if (n == LOG_LINES) {
        for (int i = 1; i < LOG_LINES; i++) {
            copy_text(g_log[i - 1], g_log[i], LOG_TEXT_MAX);
        }
        n = LOG_LINES - 1;
    }
    copy_text(g_log[n], text, LOG_TEXT_MAX);
    g_log_count = n + 1;
    g_log_shown = -1;  // the UI redraws
}

// The host typed in, as an address: a dotted IPv4 one as is, a name
// through DNS. Logs what it did.
static bool resolve_host(const char* host, uint32_t* ip) {
    char line[LOG_TEXT_MAX];
    if (parse_ip(host, ip)) {
        return true;
    }
    if (!gt_dns_resolve(host, ip)) {
        copy_text(line, "Couldn't resolve ", sizeof(line));
        append_text(line, sizeof(line), host);
        append_text(line, sizeof(line), ".");
        log_line(line);
        return false;
    }
    copy_text(line, host, sizeof(line));
    append_text(line, sizeof(line), " is ");
    append_ip(line, sizeof(line), *ip);
    log_line(line);
    return true;
}

static void do_ping(void) {
    uint32_t ip;
    if (!resolve_host(g_job_host, &ip)) {
        return;
    }
    char line[LOG_TEXT_MAX];
    copy_text(line, "Pinging ", sizeof(line));
    append_ip(line, sizeof(line), ip);
    append_text(line, sizeof(line), ":");
    log_line(line);
    int received = 0;
    for (int seq = 1; seq <= PING_COUNT; seq++) {
        int handle = gt_ping_start(ip);
        bool ok = handle >= 0 && gt_ping_wait(handle);
        received += ok ? 1 : 0;
        copy_text(line, ok ? "  Reply from " : "  No reply from ", sizeof(line));
        append_ip(line, sizeof(line), ip);
        append_text(line, sizeof(line), " (#");
        append_uint(line, sizeof(line), (uint64_t) seq);
        append_text(line, sizeof(line), ")");
        log_line(line);
        if (seq < PING_COUNT) {
            gt_sleep_ticks(PING_GAP_TICKS);
        }
    }
    line[0] = '\0';
    append_uint(line, sizeof(line), PING_COUNT);
    append_text(line, sizeof(line), " sent, ");
    append_uint(line, sizeof(line), (uint64_t) received);
    append_text(line, sizeof(line), " received.");
    log_line(line);
}

static void do_renew(void) {
    log_line("Renewing the DHCP lease...");
    if (gt_net_renew()) {
        char line[LOG_TEXT_MAX];
        gt_net_config config;
        copy_text(line, "New lease: ", sizeof(line));
        if (gt_get_net_config(&config)) {
            append_ip(line, sizeof(line), config.ip);
        }
        log_line(line);
    } else {
        log_line("No DHCP server answered; the addresses stay as they were.");
    }
}

static void worker_entry(void) {
    if (g_job == JOB_PING) {
        do_ping();
    } else if (g_job == JOB_LOOKUP) {
        uint32_t ip;
        resolve_host(g_job_host, &ip);
    } else if (g_job == JOB_RENEW) {
        do_renew();
    }
    g_job = JOB_NONE;
    g_busy = false;
    gt_thread_exit();
}

static void start_job(int job) {
    if (g_busy) {
        log_line("Still busy with the last request.");
        return;
    }
    if (job != JOB_RENEW) {
        const char* host = gt_widget_text(g_host_box);
        if (host[0] == '\0') {
            log_line("Type a host name or an IPv4 address first.");
            return;
        }
        copy_text(g_job_host, host, HOST_MAX);
    }
    g_job = job;
    g_busy = true;
    // The last worker has cleared g_busy and is exiting: wait for it and
    // close its handle (a process has 64; each thread holds one).
    if (g_worker >= 0) {
        gt_thread_join(g_worker);
        gt_handle_close(g_worker);
    }
    g_worker = gt_thread_create((uint64_t) &worker_entry);
    if (g_worker < 0) {
        g_busy = false;
        g_job = JOB_NONE;
        log_line("Couldn't start the request.");
    }
}

// ---- drawing ----

static void refresh_state(void) {
    if (!gt_get_net_info(&g_net)) {
        g_net.link = GT_NET_LINK_NONE;
    }
    gt_get_net_config(&g_config);
    g_rx_bytes = gt_net_stat(0);
    g_tx_bytes = gt_net_stat(1);
    g_rx_frames = gt_net_stat(2);
    g_tx_frames = gt_net_stat(3);
    g_wifi_connected = gt_wifi_status(g_wifi_ssid, sizeof(g_wifi_ssid)) > 0;
}

static void info_row(int id, gt_rect r, int row, const char* key, const char* value) {
    int32_t y = r.y + 64 + row * ROW_H;
    gt_text_in_box(id, r.x + KEY_X, y, ROW_H, DIM_COLOR, key);
    gt_text_in_box(id, r.x + VALUE_X, y, ROW_H, TEXT_COLOR, value);
}

static void info_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, PANEL_COLOR);
    gt_fill(id, gt_make_rect(r.x, r.y + (int32_t) r.height - 1, r.width, 1), LINE_COLOR);

    const char* title;
    const char* state;
    uint32_t state_color;
    if (g_net.link == GT_NET_LINK_WIFI) {
        title = "Wi-Fi";
        state = "Connected";
        state_color = OK_COLOR;
    } else if (g_net.link == GT_NET_LINK_ETHERNET) {
        title = "Ethernet (Intel PRO/1000)";
        state = g_net.link_up ? "Connected" : "Cable unplugged";
        state_color = g_net.link_up ? OK_COLOR : BAD_COLOR;
    } else {
        title = "No network adapter";
        state = "Not connected";
        state_color = BAD_COLOR;
    }
    gt_icon_draw(id, r.x + KEY_X, r.y + 12, GT_ICON_NETWORK, 36);
    gt_window_draw_text_ttf(id, r.x + 66, r.y + 12, 17, TEXT_COLOR, title);
    gt_window_draw_text_ttf(id, r.x + 66, r.y + 34, 13, state_color, state);

    char value[64];
    value[0] = '\0';
    if (g_net.link == GT_NET_LINK_WIFI && g_wifi_connected) {
        copy_text(value, g_wifi_ssid, sizeof(value));
        info_row(id, r, 0, "Network", value);
    } else {
        for (int i = 0; i < 6; i++) {
            append_hex2(value, sizeof(value), g_net.mac[i]);
            if (i < 5) {
                append_text(value, sizeof(value), ":");
            }
        }
        info_row(id, r, 0, "MAC address", value);
    }
    value[0] = '\0';
    append_ip(value, sizeof(value), g_config.ip);
    info_row(id, r, 1, "IPv4 address", value);
    value[0] = '\0';
    append_ip(value, sizeof(value), g_config.mask);
    info_row(id, r, 2, "Subnet mask", value);
    value[0] = '\0';
    append_ip(value, sizeof(value), g_config.gateway);
    info_row(id, r, 3, "Gateway", value);
    value[0] = '\0';
    append_ip(value, sizeof(value), g_config.dns);
    info_row(id, r, 4, "DNS server", value);
    info_row(id, r, 5, "Configured by", g_net.from_dhcp ? "DHCP" : "Static fallback (no DHCP answer)");
    value[0] = '\0';
    append_traffic(value, sizeof(value), g_rx_bytes, g_rx_frames);
    info_row(id, r, 6, "Received", value);
    value[0] = '\0';
    append_traffic(value, sizeof(value), g_tx_bytes, g_tx_frames);
    info_row(id, r, 7, "Sent", value);
    gt_batch_end(id);
}

static void log_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, BG_COLOR);
    int rows = (int) (r.height - 8) / 20;
    int count = g_log_count;
    int first = count > rows ? count - rows : 0;
    if (count == 0) {
        gt_text_in_box(id, r.x + 10, r.y + 4, 20, DIM_COLOR, "Ping a host or look a name up - results show here.");
    }
    for (int i = first; i < count; i++) {
        gt_text_in_box(id, r.x + 10, r.y + 4 + (i - first) * 20, 20, TEXT_COLOR, g_log[i]);
    }
    gt_batch_end(id);
}

// ---- events ----

static void on_refresh(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    refresh_state();
    gt_widget_redraw(g_info);
}

static void on_log_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_log_shown != g_log_count) {
        g_log_shown = g_log_count;
        gt_widget_redraw(g_log_canvas);
        refresh_state();  // a renew or a ping changes what the panel shows
        gt_widget_redraw(g_info);
    }
}

static void on_ping(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    start_job(JOB_PING);
}

static void on_lookup(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    start_job(JOB_LOOKUP);
}

static void on_renew(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    start_job(JOB_RENEW);
}

static void on_wifi(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    if (gt_spawn_app(WIFI_APP_ID) < 0) {
        log_line("Wi-Fi couldn't start.");
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "network");
    gt_app_window* w = gt_app_window_create(&g_app, "Network", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_NETWORK);
    gt_widget* root = gt_app_window_root(w);
    gt_widget_set_padding(root, 0);
    g_info = gt_canvas(root, info_draw, NULL, NULL, NULL, NULL);
    g_info->stretch = false;
    gt_widget_set_height(g_info, INFO_H);
    gt_widget* body = gt_app_new_widget(w, root, GT_W_COLUMN);
    gt_widget_stretch(body);
    gt_widget* tools = gt_row(body);
    gt_label(tools, "Host:");
    g_host_box = gt_textbox(tools, "10.0.2.2");
    gt_widget_stretch(g_host_box);
    gt_button(tools, "Ping", on_ping, NULL);
    gt_button(tools, "Look up", on_lookup, NULL);
    g_log_canvas = gt_canvas(body, log_draw, NULL, NULL, NULL, NULL);
    gt_widget* actions = gt_row(body);
    gt_button(actions, "Renew DHCP lease", on_renew, NULL);
    gt_button(actions, "Wi-Fi networks...", on_wifi, NULL);
    refresh_state();
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, REFRESH_TICKS, on_refresh, NULL);
    gt_app_add_timer(&g_app, 5, on_log_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
