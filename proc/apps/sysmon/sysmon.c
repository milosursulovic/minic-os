// System Monitor (Faza II point 30, core app 4/10): live graphs of the
// last minute - load per CPU, memory in use, network receive/send rate -
// plus uptime and process/thread counts. One sample a second.
//
// Where the numbers come from:
//   - CPU load: syscall 132 fields 4/5, the timer ticks one CPU took and
//     how many of them found it halted in cpu_idle_halt(). Load over an
//     interval = 1 - idle delta / ticks delta, per CPU.
//   - Memory: frames in use over all frames (sys_info, syscall 40).
//   - Network: bytes through netdev_send/netdev_receive (syscall 148),
//     either link, turned into bytes/s over CPU 0's 100Hz ticks.
//   - Processes/threads: the process table (syscall 146).
//
// _start must be at offset 0 - see ring3prog.c's own comment on this.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 640
#define WINDOW_H 408
#define REFRESH_TICKS 100
#define TICKS_PER_SECOND 100  // CPU 0's PIT rate
#define HISTORY 60
#define MAX_CPUS 16
#define LABEL_H 20
#define PAD 8

#define COLOR_BG 0xF5F6F8
#define COLOR_GRAPH_BG 0xFFFFFF
#define COLOR_BORDER 0xC8CDD5
#define COLOR_GRID 0xEEF0F3
#define COLOR_TEXT 0x202020
#define COLOR_MUTED 0x5A6270
#define COLOR_CPU_FILL 0xBFD7F2
#define COLOR_CPU_LINE 0x2D6CC0
#define COLOR_MEM_FILL 0xDCCDEF
#define COLOR_MEM_LINE 0x7A4DB0
#define COLOR_RX_FILL 0xC6E8CF
#define COLOR_RX_LINE 0x2E9E4F
#define COLOR_TX_LINE 0xE07B1F

static gt_app g_app;
static gt_widget* g_canvas;

// History, oldest first; g_count of HISTORY slots filled (the newest is
// at g_count - 1). Loads and memory in 0.1 % (0..1000), network in B/s.
static int g_count;
static int g_cpus;
static uint16_t g_cpu_hist[MAX_CPUS][HISTORY];
static uint16_t g_mem_hist[HISTORY];
static uint64_t g_rx_hist[HISTORY];
static uint64_t g_tx_hist[HISTORY];

// Previous raw counters, for the deltas.
static bool g_have_prev;
static uint64_t g_prev_ticks[MAX_CPUS];
static uint64_t g_prev_idle[MAX_CPUS];
static uint64_t g_prev_rx;
static uint64_t g_prev_tx;

// Latest values for the labels.
static uint32_t g_mem_used_mb;
static uint32_t g_mem_total_mb;
static uint64_t g_uptime_seconds;
static uint32_t g_processes;
static uint32_t g_threads;

// --- formatting ---

static uint32_t str_len(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void str_append(char* dst, uint32_t max, const char* src) {
    uint32_t n = str_len(dst);
    while (*src != '\0' && n + 1 < max) {
        dst[n++] = *src++;
    }
    dst[n] = '\0';
}

static void str_append_uint(char* dst, uint32_t max, uint64_t v) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v != 0);
    char out[24];
    int i = 0;
    while (n > 0) {
        out[i++] = digits[--n];
    }
    out[i] = '\0';
    str_append(dst, max, out);
}

// 123 (tenths) -> "12.3"
static void str_append_tenths(char* dst, uint32_t max, uint64_t tenths) {
    str_append_uint(dst, max, tenths / 10);
    str_append(dst, max, ".");
    str_append_uint(dst, max, tenths % 10);
}

static void str_append_2digits(char* dst, uint32_t max, uint64_t v) {
    if (v < 10) {
        str_append(dst, max, "0");
    }
    str_append_uint(dst, max, v);
}

// 512 -> "512 B/s", 1536 -> "1.5 KB/s", 3 << 20 -> "3.0 MB/s".
static void str_append_rate(char* dst, uint32_t max, uint64_t bytes_per_second) {
    if (bytes_per_second < 1024) {
        str_append_uint(dst, max, bytes_per_second);
        str_append(dst, max, " B/s");
    } else if (bytes_per_second < 1024 * 1024) {
        str_append_tenths(dst, max, bytes_per_second * 10 / 1024);
        str_append(dst, max, " KB/s");
    } else {
        str_append_tenths(dst, max, bytes_per_second * 10 / (1024 * 1024));
        str_append(dst, max, " MB/s");
    }
}

// --- sampling ---

static void push_u16(uint16_t* hist, uint16_t v) {
    if (g_count == HISTORY) {
        for (int i = 1; i < HISTORY; i++) {
            hist[i - 1] = hist[i];
        }
        hist[HISTORY - 1] = v;
    } else {
        hist[g_count] = v;
    }
}

static void push_u64(uint64_t* hist, uint64_t v) {
    if (g_count == HISTORY) {
        for (int i = 1; i < HISTORY; i++) {
            hist[i - 1] = hist[i];
        }
        hist[HISTORY - 1] = v;
    } else {
        hist[g_count] = v;
    }
}

static void count_processes(void) {
    g_processes = 0;
    g_threads = 0;
    gt_process_info info;
    for (int slot = 0;; slot++) {
        int r = gt_process_info_at(slot, &info);
        if (r < 0) {
            break;
        }
        if (r == 1) {
            g_processes++;
            g_threads += info.threads;
        }
    }
}

// Reads every counter; from the second call on, also appends one sample
// to every history.
static void sample(void) {
    uint64_t ticks[MAX_CPUS];
    uint64_t idle[MAX_CPUS];
    for (int c = 0; c < g_cpus; c++) {
        ticks[c] = gt_cpu_ticks(c);
        idle[c] = gt_cpu_idle_ticks(c);
    }
    uint64_t rx = gt_net_stat(GT_NET_RX_BYTES);
    uint64_t tx = gt_net_stat(GT_NET_TX_BYTES);
    uint32_t total_frames = 0;
    uint32_t free_frames = 0;
    uint32_t files = 0;
    gt_sys_info(&total_frames, &free_frames, &files);
    g_mem_total_mb = total_frames / 256;
    g_mem_used_mb = (total_frames - free_frames) / 256;
    g_uptime_seconds = ticks[0] / TICKS_PER_SECOND;
    count_processes();

    if (g_have_prev) {
        for (int c = 0; c < g_cpus; c++) {
            uint64_t dt = ticks[c] - g_prev_ticks[c];
            uint64_t di = idle[c] - g_prev_idle[c];
            if (di > dt) {
                di = dt;
            }
            uint16_t load = dt == 0 ? 0 : (uint16_t) ((dt - di) * 1000 / dt);
            push_u16(g_cpu_hist[c], load);
        }
        push_u16(g_mem_hist, total_frames == 0 ? 0 : (uint16_t) ((uint64_t) (total_frames - free_frames) * 1000 / total_frames));
        uint64_t dt0 = ticks[0] - g_prev_ticks[0];
        push_u64(g_rx_hist, dt0 == 0 ? 0 : (rx - g_prev_rx) * TICKS_PER_SECOND / dt0);
        push_u64(g_tx_hist, dt0 == 0 ? 0 : (tx - g_prev_tx) * TICKS_PER_SECOND / dt0);
        if (g_count < HISTORY) {
            g_count++;
        }
        // One line per sample on the serial log, for checking the numbers.
        gt_debug_print("sysmon: cpu0 load (0.1%) ", g_cpu_hist[0][g_count - 1]);
        if (g_cpus > 1) {
            gt_debug_print("sysmon: cpu1 load (0.1%) ", g_cpu_hist[1][g_count - 1]);
        }
        gt_debug_print("sysmon: rx bytes ", rx);
        gt_debug_print("sysmon: tx bytes ", tx);
    }
    for (int c = 0; c < g_cpus; c++) {
        g_prev_ticks[c] = ticks[c];
        g_prev_idle[c] = idle[c];
    }
    g_prev_rx = rx;
    g_prev_tx = tx;
    g_have_prev = true;
}

// --- drawing ---

static gt_rect rect(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    gt_rect r;
    r.x = x;
    r.y = y;
    r.width = w;
    r.height = h;
    return r;
}

// Frame, grid lines at 25/50/75 %, and nothing else.
static void draw_graph_frame(int win, gt_rect g) {
    gt_fill(win, g, COLOR_BORDER);
    gt_rect in = rect(g.x + 1, g.y + 1, g.width - 2, g.height - 2);
    gt_fill(win, in, COLOR_GRAPH_BG);
    for (int q = 1; q < 4; q++) {
        int32_t y = in.y + (int32_t) (in.height * (uint32_t) q / 4);
        gt_fill(win, rect(in.x, y, in.width, 1), COLOR_GRID);
    }
}

// One series of 0..1000 values, newest at the right edge, one column per
// sample. fill == 0 draws only the top line.
static void draw_series(int win, gt_rect g, const uint16_t* vals, uint32_t fill, uint32_t line) {
    gt_rect in = rect(g.x + 1, g.y + 1, g.width - 2, g.height - 2);
    int32_t bottom = in.y + (int32_t) in.height;
    for (int k = 0; k < g_count; k++) {
        int s = HISTORY - g_count + k;  // column slot
        int32_t x0 = in.x + (int32_t) (in.width * (uint32_t) s / HISTORY);
        int32_t x1 = in.x + (int32_t) (in.width * (uint32_t) (s + 1) / HISTORY);
        uint32_t v = vals[k] > 1000 ? 1000 : vals[k];
        uint32_t h = v * in.height / 1000;
        if (fill != 0 && h > 0) {
            gt_fill(win, rect(x0, bottom - (int32_t) h, (uint32_t) (x1 - x0), h), fill);
        }
        int32_t top = bottom - (int32_t) h - 1;
        if (top < in.y) {
            top = in.y;
        }
        gt_fill(win, rect(x0, top, (uint32_t) (x1 - x0), top + 2 <= bottom ? 2 : 1), line);
    }
}

// Smallest of 1, 2, 5 x 10^k KB that is >= the busiest second shown.
static uint64_t net_scale(void) {
    uint64_t peak = 0;
    for (int k = 0; k < g_count; k++) {
        if (g_rx_hist[k] > peak) {
            peak = g_rx_hist[k];
        }
        if (g_tx_hist[k] > peak) {
            peak = g_tx_hist[k];
        }
    }
    uint64_t scale = 1024;
    int step = 0;
    while (scale < peak) {
        scale = step == 1 ? scale * 5 / 2 : scale * 2;
        step = (step + 1) % 3;
    }
    return scale;
}

static void draw_cpu_block(int win, int32_t x, int32_t y, uint32_t width, uint32_t height) {
    int cols = g_cpus < 4 ? g_cpus : 4;
    int rows = (g_cpus + cols - 1) / cols;
    uint32_t gap = PAD;
    uint32_t cell_w = (width - gap * (uint32_t) (cols - 1)) / (uint32_t) cols;
    uint32_t cell_h = (height - gap * (uint32_t) (rows - 1)) / (uint32_t) rows;
    for (int c = 0; c < g_cpus; c++) {
        int32_t cx = x + (int32_t) ((cell_w + gap) * (uint32_t) (c % cols));
        int32_t cy = y + (int32_t) ((cell_h + gap) * (uint32_t) (c / cols));
        char label[40];
        label[0] = '\0';
        str_append(label, sizeof(label), "CPU ");
        str_append_uint(label, sizeof(label), (uint64_t) c);
        gt_text_in_box(win, cx, cy, LABEL_H, COLOR_TEXT, label);
        char value[16];
        value[0] = '\0';
        str_append_tenths(value, sizeof(value), g_count == 0 ? 0 : g_cpu_hist[c][g_count - 1]);
        str_append(value, sizeof(value), " %");
        gt_text_in_box(win, cx + (int32_t) cell_w - (int32_t) gt_text_width(value), cy, LABEL_H, COLOR_MUTED, value);
        gt_rect g = rect(cx, cy + LABEL_H, cell_w, cell_h - LABEL_H);
        draw_graph_frame(win, g);
        draw_series(win, g, g_cpu_hist[c], COLOR_CPU_FILL, COLOR_CPU_LINE);
    }
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int win = w->window->id;
    gt_rect r = w->r;
    gt_fill(win, r, COLOR_BG);
    int32_t x = r.x + PAD;
    uint32_t width = r.width - 2 * PAD;
    int32_t y = r.y + 4;
    uint32_t footer = LABEL_H + 4;
    // CPU gets what the two fixed 90px sections and the footer leave.
    uint32_t section = 90;
    uint32_t cpu_h = r.height - 4 - footer - 2 * (section + PAD) - PAD;

    draw_cpu_block(win, x, y, width, cpu_h);
    y += (int32_t) (cpu_h + PAD);

    char s[96];
    s[0] = '\0';
    str_append(s, sizeof(s), "Memory");
    gt_text_in_box(win, x, y, LABEL_H, COLOR_TEXT, s);
    s[0] = '\0';
    str_append_uint(s, sizeof(s), g_mem_used_mb);
    str_append(s, sizeof(s), " / ");
    str_append_uint(s, sizeof(s), g_mem_total_mb);
    str_append(s, sizeof(s), " MB   ");
    str_append_tenths(s, sizeof(s), g_count == 0 ? 0 : g_mem_hist[g_count - 1]);
    str_append(s, sizeof(s), " %");
    gt_text_in_box(win, x + (int32_t) width - (int32_t) gt_text_width(s), y, LABEL_H, COLOR_MUTED, s);
    gt_rect g = rect(x, y + LABEL_H, width, section - LABEL_H);
    draw_graph_frame(win, g);
    draw_series(win, g, g_mem_hist, COLOR_MEM_FILL, COLOR_MEM_LINE);
    y += (int32_t) (section + PAD);

    uint64_t scale = net_scale();
    uint16_t rx[HISTORY];
    uint16_t tx[HISTORY];
    for (int k = 0; k < g_count; k++) {
        rx[k] = (uint16_t) (g_rx_hist[k] * 1000 / scale);
        tx[k] = (uint16_t) (g_tx_hist[k] * 1000 / scale);
    }
    s[0] = '\0';
    str_append(s, sizeof(s), "Network");
    gt_text_in_box(win, x, y, LABEL_H, COLOR_TEXT, s);
    int32_t legend = x + (int32_t) gt_text_width(s) + 16;
    s[0] = '\0';
    str_append(s, sizeof(s), "Receive ");
    str_append_rate(s, sizeof(s), g_count == 0 ? 0 : g_rx_hist[g_count - 1]);
    gt_fill(win, rect(legend, y + 7, 10, 6), COLOR_RX_LINE);
    gt_text_in_box(win, legend + 14, y, LABEL_H, COLOR_MUTED, s);
    legend += 14 + (int32_t) gt_text_width(s) + 16;
    s[0] = '\0';
    str_append(s, sizeof(s), "Send ");
    str_append_rate(s, sizeof(s), g_count == 0 ? 0 : g_tx_hist[g_count - 1]);
    gt_fill(win, rect(legend, y + 7, 10, 6), COLOR_TX_LINE);
    gt_text_in_box(win, legend + 14, y, LABEL_H, COLOR_MUTED, s);
    s[0] = '\0';
    str_append(s, sizeof(s), "scale ");
    str_append_rate(s, sizeof(s), scale);
    gt_text_in_box(win, x + (int32_t) width - (int32_t) gt_text_width(s), y, LABEL_H, COLOR_MUTED, s);
    g = rect(x, y + LABEL_H, width, section - LABEL_H);
    draw_graph_frame(win, g);
    draw_series(win, g, rx, COLOR_RX_FILL, COLOR_RX_LINE);
    draw_series(win, g, tx, 0, COLOR_TX_LINE);
    y += (int32_t) (section + PAD);

    s[0] = '\0';
    str_append(s, sizeof(s), "Uptime ");
    str_append_uint(s, sizeof(s), g_uptime_seconds / 3600);
    str_append(s, sizeof(s), ":");
    str_append_2digits(s, sizeof(s), g_uptime_seconds / 60 % 60);
    str_append(s, sizeof(s), ":");
    str_append_2digits(s, sizeof(s), g_uptime_seconds % 60);
    str_append(s, sizeof(s), "     Processes ");
    str_append_uint(s, sizeof(s), g_processes);
    str_append(s, sizeof(s), "     Threads ");
    str_append_uint(s, sizeof(s), g_threads);
    str_append(s, sizeof(s), "     CPUs ");
    str_append_uint(s, sizeof(s), (uint64_t) g_cpus);
    gt_text_in_box(win, x, y, LABEL_H, COLOR_TEXT, s);
}

static void on_refresh_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    sample();
    gt_widget_redraw(g_canvas);
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "sysmon");
    gt_app_window* w = gt_app_window_create(&g_app, "System Monitor", WINDOW_W, WINDOW_H);
    if (w != NULL) {
        gt_app_window_set_icon(w, GT_ICON_SYSMON);
    }
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    g_cpus = gt_cpu_count();
    if (g_cpus < 1) {
        g_cpus = 1;
    }
    if (g_cpus > MAX_CPUS) {
        g_cpus = MAX_CPUS;
    }
    gt_widget* root = gt_app_window_root(w);
    g_canvas = gt_canvas(root, canvas_draw, NULL, NULL, NULL, NULL);
    gt_widget_stretch(g_canvas);
    sample();  // baseline: the graphs start from the next sample
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, REFRESH_TICKS, on_refresh_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
