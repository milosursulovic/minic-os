// Wi-Fi (Faza II point 5's GUI leg, rebuilt on the application framework
// for Faza II point 30): a table of real scan results (kernel/net/rtw89/
// dot11.c's dot11_scan via syscalls 101/102), a password field and
// Connect - list + password + connect, not a wizard.
//
// Real, honest limitation: no signal-strength column (kernel/net/rtw89/
// dot11.h's own wifi_network has no RSSI field - no such field exists in
// the RX descriptor dwords confirmed so far, an honest omission rather
// than a fabricated number).
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 480
#define WINDOW_H 420
#define STATUS_TICKS 100
#define CELL_MAX 8

static gt_app g_app;
static gt_widget* g_canvas;
static gt_widget* g_connection;
static gt_widget* g_password;
static gt_widget* g_status;
static gt_table g_table;
static bool g_table_ready;

static wifi_network_info g_networks[WIFI_SCAN_MAX_NETWORKS];
static int g_count;
static char g_ssids[WIFI_SCAN_MAX_NETWORKS][34];
static char g_channels[WIFI_SCAN_MAX_NETWORKS][CELL_MAX];

static void append_text(char* out, uint32_t* len, uint32_t max, const char* text) {
    while (*text != '\0' && *len + 1 < max) {
        out[(*len)++] = *text++;
    }
    out[*len] = '\0';
}

static void append_uint(char* out, uint32_t* len, uint32_t max, uint32_t value) {
    char digits[12];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n > 0 && *len + 1 < max) {
        out[(*len)++] = digits[--n];
    }
    out[*len] = '\0';
}

static const char* cell_text(void* ctx, int r, int column) {
    (void) ctx;
    if (r < 0 || r >= g_count) {
        return NULL;
    }
    if (column == 0) {
        return g_ssids[r][0] != '\0' ? g_ssids[r] : "(hidden network)";
    }
    if (column == 1) {
        return g_networks[r].has_rsn ? "WPA2" : "Open";
    }
    return g_channels[r];
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    gt_rect r = w->r;
    if (!g_table_ready || g_table.r.x != r.x || g_table.r.y != r.y || g_table.r.width != r.width
        || g_table.r.height != r.height) {
        gt_table_init(&g_table, w->window->id, r, cell_text, NULL);
        uint32_t security_w = 100;
        uint32_t channel_w = 90;
        uint32_t ssid_w = r.width > security_w + channel_w + 12 ? r.width - security_w - channel_w - 12 : 120;
        gt_table_add_column(&g_table, "Network", ssid_w);
        gt_table_add_column(&g_table, "Security", security_w);
        gt_table_add_column(&g_table, "Channel", channel_w);
        g_table_ready = true;
    }
    gt_table_set_rows(&g_table, g_count);
}

// "Connected to X" / "Not connected", from the driver's own state.
static void show_connection(void) {
    char ssid[34];
    int state = gt_wifi_status(ssid, sizeof(ssid));
    char s[64];
    uint32_t len = 0;
    s[0] = '\0';
    if (state == WIFI_STATE_CONNECTED) {
        append_text(s, &len, sizeof(s), "Connected to ");
        append_text(s, &len, sizeof(s), ssid);
    } else if (state == WIFI_STATE_CONNECTING) {
        append_text(s, &len, sizeof(s), "Connecting...");
    } else {
        append_text(s, &len, sizeof(s), "Not connected");
    }
    gt_widget_set_text(g_connection, s);
}

static void scan(void) {
    gt_widget_set_text(g_status, "Scanning...");
    int handle = gt_wifi_scan_start();
    if (handle < 0) {
        gt_widget_set_text(g_status, "No Wi-Fi adapter found.");
        return;
    }
    int n = gt_wifi_scan_wait(handle, g_networks, WIFI_SCAN_MAX_NETWORKS);
    g_count = n < 0 ? 0 : n;
    for (int i = 0; i < g_count; i++) {
        int len = g_networks[i].ssid_len < 33 ? g_networks[i].ssid_len : 32;
        for (int j = 0; j < len; j++) {
            g_ssids[i][j] = g_networks[i].ssid[j];
        }
        g_ssids[i][len] = '\0';
        uint32_t clen = 0;
        g_channels[i][0] = '\0';
        append_uint(g_channels[i], &clen, CELL_MAX, g_networks[i].channel);
    }
    if (g_table_ready) {
        g_table.sv.selected = -1;
        gt_table_set_rows(&g_table, g_count);
    }
    char s[48];
    uint32_t len = 0;
    s[0] = '\0';
    if (g_count == 0) {
        append_text(s, &len, sizeof(s), "No networks found.");
    } else {
        append_uint(s, &len, sizeof(s), (uint32_t) g_count);
        append_text(s, &len, sizeof(s), g_count == 1 ? " network found." : " networks found.");
    }
    gt_widget_set_text(g_status, s);
}

static void connect(void) {
    int sel = g_table_ready ? g_table.sv.selected : -1;
    if (sel < 0 || sel >= g_count) {
        gt_widget_set_text(g_status, "Select a network first.");
        return;
    }
    const char* password = gt_widget_text(g_password);
    uint32_t password_len = 0;
    while (password[password_len] != '\0') {
        password_len++;
    }
    if (g_networks[sel].has_rsn && password_len < 8) {
        gt_widget_set_text(g_status, "A WPA2 password has at least 8 characters.");
        return;
    }
    gt_widget_set_text(g_status, "Connecting...");
    int handle = gt_wifi_connect_start(g_networks[sel].ssid, password, password_len);
    int state = handle < 0 ? -1 : gt_wifi_connect_wait(handle);
    if (state == WIFI_STATE_CONNECTED) {
        gt_widget_set_text(g_status, "Connected.");
    } else if (state == WIFI_STATE_FAILED_WRONG_PASSWORD) {
        gt_widget_set_text(g_status, "Wrong password.");
    } else if (state == WIFI_STATE_FAILED_AUTH) {
        gt_widget_set_text(g_status, "Authentication failed.");
    } else if (state == WIFI_STATE_FAILED_ASSOC) {
        gt_widget_set_text(g_status, "The access point refused the connection.");
    } else if (state == WIFI_STATE_FAILED_TIMEOUT) {
        gt_widget_set_text(g_status, "The connection timed out.");
    } else {
        gt_widget_set_text(g_status, "Connection failed.");
    }
    show_connection();
}

static void on_scan(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    scan();
}

static void on_connect(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    connect();
}

static void poll_table(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_table_ready) {
        gt_table_poll(&g_table);
    }
}

static void on_status_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    show_connection();
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        gt_scroll_view_on_event(&g_table.sv, evt);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "wifi");
    gt_app_window* w = gt_app_window_create(&g_app, "Wi-Fi", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(w, GT_ICON_WIFI);
    gt_widget* root = gt_app_window_root(w);
    gt_widget* top = gt_row(root);
    g_connection = gt_label(top, "");
    gt_widget_stretch(g_connection);
    gt_button(top, "Scan", on_scan, NULL);
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, NULL, NULL, NULL);
    gt_widget* pass_row = gt_row(root);
    gt_label(pass_row, "Password");
    g_password = gt_textbox(pass_row, "");
    gt_textbox_set_password(g_password);
    gt_button(pass_row, "Connect", on_connect, NULL);
    g_status = gt_label(root, "Click Scan to look for networks.");
    show_connection();
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, 1, poll_table, NULL);
    gt_app_add_timer(&g_app, STATUS_TICKS, on_status_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
