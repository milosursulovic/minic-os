// Task Manager (Faza II point 30, core app 3/10): every running process
// with its CPU share, memory, threads and state, refreshed once a second,
// and "Zavrsi proces" to end one.
//
// Data comes from the kernel's own tables (syscall 146, process_info):
//   - CPU %: the timer ticks charged to a process's threads since the
//     last refresh, over the ticks all CPUs took in that time (cpu_info
//     field 3) - so 100 % is the whole machine, every CPU together. The
//     "Kernel i neaktivno" row is the rest: kernel tasks plus idle time.
//   - Memorija: resident 4KB pages in the process's own part of its
//     address space (pages shared copy-on-write count for each sharer).
// Ending a process goes through syscall 147, which refuses init and the
// desktop, service-managed processes (they belong to Service Manager),
// and another user's processes unless the caller is root.
//
// Click a column header to sort by it (again to reverse). Delete ends
// the selected process too.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define WINDOW_W 620
#define WINDOW_H 440
#define REFRESH_TICKS 100
#define MAX_ROWS 17  // MAX_PROCESSES + the kernel row
#define COLUMNS 7
#define CELL_MAX 24

#define COL_PID 0
#define COL_NAME 1
#define COL_STATE 2
#define COL_CPU 3
#define COL_MEMORY 4
#define COL_THREADS 5
#define COL_TYPE 6

typedef struct {
    bool kernel;            // the "Kernel i neaktivno" row
    gt_process_info info;
    uint32_t cpu_permille;  // share of all CPUs since the last refresh, in 0.1 %
    char cells[COLUMNS][CELL_MAX];
} row;

typedef struct {
    uint32_t pid;
    uint64_t ticks;
} sample;

static gt_app g_app;
static gt_widget* g_canvas;
static gt_widget* g_summary;
static gt_widget* g_status;
static gt_table g_table;
static bool g_table_ready;
static char g_titles[COLUMNS][CELL_MAX];

static row g_rows[MAX_ROWS];
static int g_row_count;
static sample g_prev[MAX_ROWS];
static int g_prev_count;
static uint64_t g_prev_total;
static int g_sort_column = COL_PID;
static bool g_sort_descending;
static uint32_t g_selected_pid;  // 0 = nothing selected
static int g_logged_count = -1;

// --- formatting ---

static uint32_t str_len(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void str_set(char* dst, uint32_t max, const char* src) {
    uint32_t i = 0;
    while (i + 1 < max && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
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

// 123 (tenths) -> "12,3"
static void str_append_tenths(char* dst, uint32_t max, uint64_t tenths) {
    str_append_uint(dst, max, tenths / 10);
    str_append(dst, max, ",");
    str_append_uint(dst, max, tenths % 10);
}

static int str_compare(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return (int) (uint8_t) *a - (int) (uint8_t) *b;
}

static void format_memory(char* out, uint32_t max, uint32_t pages) {
    uint64_t kb = (uint64_t) pages * 4;
    out[0] = '\0';
    if (kb < 1024) {
        str_append_uint(out, max, kb);
        str_append(out, max, " KB");
    } else {
        str_append_tenths(out, max, kb * 10 / 1024);
        str_append(out, max, " MB");
    }
}

static void fill_cells(row* r) {
    for (int c = 0; c < COLUMNS; c++) {
        r->cells[c][0] = '\0';
    }
    str_append_tenths(r->cells[COL_CPU], CELL_MAX, r->cpu_permille);
    str_append(r->cells[COL_CPU], CELL_MAX, " %");
    if (r->kernel) {
        str_set(r->cells[COL_PID], CELL_MAX, "-");
        str_set(r->cells[COL_NAME], CELL_MAX, "Kernel i neaktivno");
        str_set(r->cells[COL_STATE], CELL_MAX, "-");
        str_set(r->cells[COL_MEMORY], CELL_MAX, "-");
        str_set(r->cells[COL_THREADS], CELL_MAX, "-");
        str_set(r->cells[COL_TYPE], CELL_MAX, "kernel");
        return;
    }
    const gt_process_info* p = &r->info;
    str_append_uint(r->cells[COL_PID], CELL_MAX, p->pid);
    str_set(r->cells[COL_NAME], CELL_MAX, p->name[0] != '\0' ? p->name : "?");
    str_set(r->cells[COL_STATE], CELL_MAX,
            p->state == GT_PROCESS_RUNNING ? "Radi" : (p->state == GT_PROCESS_READY ? "Spreman" : "\xC4\x8C" "eka"));
    format_memory(r->cells[COL_MEMORY], CELL_MAX, p->pages);
    str_append_uint(r->cells[COL_THREADS], CELL_MAX, p->threads);
    const char* type = "aplikacija";
    if (p->critical) {
        type = "sistemski";
    } else if (p->service) {
        type = "servis";
    } else if (p->sandboxed) {
        type = "sandbox";
    }
    str_set(r->cells[COL_TYPE], CELL_MAX, type);
}

// --- sorting ---

// <0 if a sorts before b in the current column, ascending.
static int compare_rows(const row* a, const row* b) {
    int64_t d = 0;
    if (g_sort_column == COL_PID) {
        d = (int64_t) a->info.pid - (int64_t) b->info.pid;
    } else if (g_sort_column == COL_CPU) {
        d = (int64_t) a->cpu_permille - (int64_t) b->cpu_permille;
    } else if (g_sort_column == COL_MEMORY) {
        d = (int64_t) a->info.pages - (int64_t) b->info.pages;
    } else if (g_sort_column == COL_THREADS) {
        d = (int64_t) a->info.threads - (int64_t) b->info.threads;
    } else {
        d = str_compare(a->cells[g_sort_column], b->cells[g_sort_column]);
    }
    if (d == 0) {
        d = (int64_t) a->info.pid - (int64_t) b->info.pid;
    }
    return d < 0 ? -1 : (d > 0 ? 1 : 0);
}

// Insertion sort of the process rows; the kernel row stays last.
static void sort_rows(void) {
    int n = g_row_count > 0 && g_rows[g_row_count - 1].kernel ? g_row_count - 1 : g_row_count;
    for (int i = 1; i < n; i++) {
        row r = g_rows[i];
        int j = i - 1;
        while (j >= 0) {
            int c = compare_rows(&g_rows[j], &r);
            if (g_sort_descending ? c >= 0 : c <= 0) {
                break;
            }
            g_rows[j + 1] = g_rows[j];
            j--;
        }
        g_rows[j + 1] = r;
    }
}

static void update_titles(void) {
    // One '|'-separated string: a static table of string pointers would
    // need 64-bit absolute relocations the ELF32 container can't hold.
    const char* names = "PID|Ime|Stanje|CPU|Memorija|Niti|Tip";
    for (int c = 0; c < COLUMNS; c++) {
        int n = 0;
        while (*names != '|' && *names != '\0') {
            g_titles[c][n++] = *names++;
        }
        if (*names == '|') {
            names++;
        }
        g_titles[c][n] = '\0';
        if (c == g_sort_column) {
            str_append(g_titles[c], CELL_MAX, g_sort_descending ? " \xE2\x96\xBC" : " \xE2\x96\xB2");  // U+25BC / U+25B2
        }
    }
}

// --- the table ---

static const char* cell_text(void* ctx, int r, int column) {
    (void) ctx;
    return g_rows[r].cells[column];
}

static void select_pid_row(void) {
    g_table.sv.selected = -1;
    for (int i = 0; i < g_row_count; i++) {
        if (!g_rows[i].kernel && g_rows[i].info.pid == g_selected_pid) {
            g_table.sv.selected = i;
        }
    }
}

static void show_rows(void) {
    if (!g_table_ready) {
        return;
    }
    update_titles();
    select_pid_row();
    gt_table_set_rows(&g_table, g_row_count);
}

static void canvas_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    gt_rect r = w->r;
    if (!g_table_ready || g_table.r.x != r.x || g_table.r.y != r.y || g_table.r.width != r.width
        || g_table.r.height != r.height) {
        gt_table_init(&g_table, w->window->id, r, cell_text, NULL);
        // Widths add up to 588 of the 600 - the scrollbar takes 12.
        uint32_t widths[COLUMNS] = {48, 150, 72, 68, 88, 52, 110};
        update_titles();
        for (int c = 0; c < COLUMNS; c++) {
            gt_table_add_column(&g_table, g_titles[c], widths[c]);
        }
        g_table_ready = true;
    }
    show_rows();
}

// --- refreshing ---

static uint64_t previous_ticks(uint32_t pid, bool* found) {
    for (int i = 0; i < g_prev_count; i++) {
        if (g_prev[i].pid == pid) {
            *found = true;
            return g_prev[i].ticks;
        }
    }
    *found = false;
    return 0;
}

static void refresh(void) {
    uint64_t total = gt_cpu_total_ticks();
    uint64_t elapsed = g_prev_total == 0 ? 0 : total - g_prev_total;
    sample next[MAX_ROWS];
    int next_count = 0;
    g_row_count = 0;
    uint32_t used_permille = 0;
    gt_process_info info;
    for (int slot = 0; g_row_count < MAX_ROWS - 1; slot++) {
        int r = gt_process_info_at(slot, &info);
        if (r < 0) {
            break;
        }
        if (r == 0) {
            continue;
        }
        row* out = &g_rows[g_row_count++];
        out->kernel = false;
        out->info = info;
        bool found;
        uint64_t before = previous_ticks(info.pid, &found);
        // A pid not seen last time started after that refresh: all of
        // its ticks fall inside this interval.
        uint64_t ran = info.cpu_ticks - (found ? before : 0);
        out->cpu_permille = elapsed == 0 ? 0 : (uint32_t) (ran * 1000 / elapsed);
        if (out->cpu_permille > 1000) {
            out->cpu_permille = 1000;
        }
        used_permille += out->cpu_permille;
        next[next_count].pid = info.pid;
        next[next_count].ticks = info.cpu_ticks;
        next_count++;
    }
    int process_count = g_row_count;
    row* k = &g_rows[g_row_count++];
    k->kernel = true;
    k->info.pid = 0;
    k->info.pages = 0;
    k->info.threads = 0;
    k->cpu_permille = elapsed == 0 ? 0 : (used_permille >= 1000 ? 0 : 1000 - used_permille);
    for (int i = 0; i < g_row_count; i++) {
        fill_cells(&g_rows[i]);
    }
    for (int i = 0; i < next_count; i++) {
        g_prev[i] = next[i];
    }
    g_prev_count = next_count;
    g_prev_total = total;
    sort_rows();
    show_rows();

    uint32_t total_frames = 0;
    uint32_t free_frames = 0;
    uint32_t files = 0;
    gt_sys_info(&total_frames, &free_frames, &files);
    char s[64];
    s[0] = '\0';
    str_append(s, sizeof(s), "Procesa: ");
    str_append_uint(s, sizeof(s), (uint64_t) process_count);
    str_append(s, sizeof(s), "   Aplikacije: ");
    str_append_tenths(s, sizeof(s), used_permille > 1000 ? 1000 : used_permille);
    str_append(s, sizeof(s), " % CPU   RAM: ");
    str_append_uint(s, sizeof(s), (uint64_t) (total_frames - free_frames) * 4 / 1024);
    str_append(s, sizeof(s), " / ");
    str_append_uint(s, sizeof(s), (uint64_t) total_frames * 4 / 1024);
    str_append(s, sizeof(s), " MB");
    gt_widget_set_text(g_summary, s);
    if (process_count != g_logged_count) {
        g_logged_count = process_count;
        gt_debug_print("taskmgr: processes ", (uint64_t) process_count);
    }
}

static void on_refresh_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    refresh();
}

// --- ending a process ---

static void end_selected(void) {
    int sel = g_table.sv.selected;
    if (sel < 0 || sel >= g_row_count) {
        gt_widget_set_text(g_status, "Izaberite proces.");
        return;
    }
    row* r = &g_rows[sel];
    if (r->kernel) {
        gt_widget_set_text(g_status, "Kernel se ne mo\xC5\xBE" "e zavr\xC5\xA1iti.");
        return;
    }
    int result = gt_process_kill(r->info.pid);
    gt_debug_print("taskmgr: kill result ", (uint64_t) (int64_t) result);
    char s[64];
    s[0] = '\0';
    if (result == GT_KILL_OK) {
        str_append(s, sizeof(s), "Zavr\xC5\xA1" "en: ");
        str_append(s, sizeof(s), r->info.name);
        str_append(s, sizeof(s), " (PID ");
        str_append_uint(s, sizeof(s), r->info.pid);
        str_append(s, sizeof(s), ")");
        g_selected_pid = 0;
    } else if (result == GT_KILL_CRITICAL) {
        str_append(s, sizeof(s), "Sistemski proces se ne mo\xC5\xBE" "e zavr\xC5\xA1iti.");
    } else if (result == GT_KILL_SERVICE) {
        str_append(s, sizeof(s), "Servis - zaustavite ga u Menad\xC5\xBE" "eru servisa.");
    } else if (result == GT_KILL_NOT_PERMITTED) {
        str_append(s, sizeof(s), "Nemate dozvolu za taj proces.");
    } else if (result == GT_KILL_SELF) {
        str_append(s, sizeof(s), "Menad\xC5\xBE" "er zadataka se zatvara sa X.");
    } else {
        str_append(s, sizeof(s), "Proces vi\xC5\xA1" "e ne postoji.");
    }
    gt_widget_set_text(g_status, s);
    refresh();
}

static void on_end_click(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    end_selected();
}

// --- input ---

static void poll_table(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (!g_table_ready) {
        return;
    }
    int r = gt_table_poll(&g_table);
    if (r == GT_TABLE_HEADER_CLICKED) {
        if (g_table.clicked_column == g_sort_column) {
            g_sort_descending = !g_sort_descending;
        } else {
            g_sort_column = g_table.clicked_column;
            // Numbers read best biggest-first; names A to Z.
            g_sort_descending = g_sort_column == COL_CPU || g_sort_column == COL_MEMORY
                || g_sort_column == COL_THREADS;
        }
        sort_rows();
        show_rows();
    } else if (r == GT_TABLE_ROW_SELECTED) {
        int sel = g_table.sv.selected;
        g_selected_pid = sel >= 0 && !g_rows[sel].kernel ? g_rows[sel].info.pid : 0;
    }
}

static void canvas_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        gt_scroll_view_on_event(&g_table.sv, evt);
    } else if (evt->type == GT_INPUT_EVENT_KEY_DOWN && (evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0
               && evt->scancode == GT_KEY_DELETE) {
        end_selected();
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "taskmgr");
    gt_app_window* w = gt_app_window_create(&g_app, "Menad\xC5\xBE" "er zadataka", WINDOW_W, WINDOW_H);
    if (w == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_widget* root = gt_app_window_root(w);
    g_summary = gt_label(root, "");
    g_canvas = gt_canvas(root, canvas_draw, canvas_event, NULL, NULL, NULL);
    gt_widget* bottom = gt_row(root);
    g_status = gt_label(bottom, "");
    gt_widget_stretch(g_status);
    gt_button(bottom, "Zavr\xC5\xA1i proces", on_end_click, NULL);
    refresh();  // first sample: the CPU column fills in from the next one
    gt_app_window_show(w);
    gt_app_add_timer(&g_app, REFRESH_TICKS, on_refresh_timer, NULL);
    gt_app_add_timer(&g_app, 1, poll_table, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
