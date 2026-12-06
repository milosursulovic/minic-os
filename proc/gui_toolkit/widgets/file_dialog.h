#pragma once
#include "table.h"
#include "text_box.h"
#include "../vfs.h"

// Open/Save file dialog (Faza II point 27): a window listing a VFS
// directory (any mount - /system, /fat32, /ext2, ...). Click an entry to
// select it; click a selected folder again to go into it; "Gore" goes to
// the parent. In save mode the name box takes a new file name. Modal for
// its caller: gt_file_dialog() returns only when the user confirms or
// cancels (other apps keep running).

#define GT_FD_MAX_ENTRIES 64
#define GT_FD_NAME_MAX 20
#define GT_FD_PATH_MAX 128
#define GT_FD_WIDTH 460
#define GT_FD_HEIGHT 380
#define GT_FD_BUTTON_W 96

typedef struct {
    char dir[GT_FD_PATH_MAX];
    int count;
    char names[GT_FD_MAX_ENTRIES][GT_FD_NAME_MAX];
    uint32_t sizes[GT_FD_MAX_ENTRIES];
    bool is_dir[GT_FD_MAX_ENTRIES];
    char size_text[16];
} gt_file_dialog_state;

static __attribute__((unused)) const char* gt_fd_cell(void* ctx, int row, int column) {
    gt_file_dialog_state* s = (gt_file_dialog_state*) ctx;
    if (column == 0) {
        return s->names[row];
    }
    if (s->is_dir[row]) {
        return "folder";
    }
    uint32_t v = s->sizes[row];
    char digits[12];
    int n = 0;
    do {
        digits[n] = (char) ('0' + v % 10);
        v = v / 10;
        n = n + 1;
    } while (v != 0);
    int i = 0;
    while (n > 0) {
        n = n - 1;
        s->size_text[i] = digits[n];
        i = i + 1;
    }
    s->size_text[i] = ' ';
    s->size_text[i + 1] = 'B';
    s->size_text[i + 2] = '\0';
    return s->size_text;
}

static __attribute__((unused)) uint32_t gt_fd_strlen(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n = n + 1;
    }
    return n;
}

// Listing indices can have gaps (MiniFS slots of deleted files), so a
// miss doesn't end the directory - a run of GT_FD_MISS_LIMIT misses does.
// Stopping there matters: every probe past the end is real disk I/O on
// ext2/FAT32.
#define GT_FD_MISS_LIMIT 32

static __attribute__((unused)) void gt_fd_load(gt_file_dialog_state* s) {
    s->count = 0;
    int index = 0;
    int misses = 0;
    while (s->count < GT_FD_MAX_ENTRIES && misses < GT_FD_MISS_LIMIT) {
        uint32_t size = 0;
        bool is_dir = false;
        if (gt_fs_list(s->dir, index, s->names[s->count], &size, &is_dir)) {
            s->sizes[s->count] = size;
            s->is_dir[s->count] = is_dir;
            s->count = s->count + 1;
            misses = 0;
        } else {
            misses = misses + 1;
        }
        index = index + 1;
    }
}

// "/ext2/docs" -> "/ext2"; "/ext2" -> "" (the VFS root, listing mounts).
static __attribute__((unused)) void gt_fd_parent(char* dir) {
    int i = (int) gt_fd_strlen(dir) - 1;
    while (i > 0 && dir[i] != '/') {
        i = i - 1;
    }
    dir[i > 0 ? i : 0] = '\0';
}

// dir + "/" + name into out (bounded). False if it doesn't fit.
static __attribute__((unused)) bool gt_fd_join(char* out, uint32_t max, const char* dir, const char* name) {
    uint32_t d = gt_fd_strlen(dir);
    uint32_t n = gt_fd_strlen(name);
    if (d + 1 + n + 1 > max) {
        return false;
    }
    uint32_t i = 0;
    while (i < d) {
        out[i] = dir[i];
        i = i + 1;
    }
    out[d] = '/';
    i = 0;
    while (i <= n) {
        out[d + 1 + i] = name[i];
        i = i + 1;
    }
    return true;
}

static __attribute__((unused)) void gt_fd_button(int win, gt_rect r, const char* label, bool primary) {
    gt_fill(win, r, primary ? 0x3875D7 : 0xD9DEE5);
    uint32_t w = gt_text_width(label);
    gt_text_in_box(win, r.x + ((int32_t) r.width - (int32_t) w) / 2, r.y, r.height, primary ? 0xFFFFFF : 0x202020,
                   label);
}

static __attribute__((unused)) void gt_fd_header(int win, gt_rect r, const char* title, const char* dir) {
    gt_fill(win, r, 0xEEF1F5);
    gt_text_in_box(win, r.x + 6, r.y, r.height, 0x202020, title);
    gt_text_in_box(win, r.x + 140, r.y, r.height, 0x506070, dir[0] != '\0' ? dir : "/");
}

// Returns true with the chosen absolute path in out_path; false if
// cancelled. save: the name box sets the file name (it needn't exist).
static __attribute__((unused)) bool gt_file_dialog(bool save, const char* start_dir, char* out_path, uint32_t out_max) {
    static gt_file_dialog_state s;
    static gt_table table;
    static text_box name_box;
    uint32_t i = 0;
    while (start_dir[i] != '\0' && i < GT_FD_PATH_MAX - 1) {
        s.dir[i] = start_dir[i];
        i = i + 1;
    }
    s.dir[i] = '\0';
    int win = gt_window_create((800 - GT_FD_WIDTH) / 2, 90, GT_FD_WIDTH, GT_FD_HEIGHT, 0xFFFFFF, 0x2D5A9E);
    if (win < 0) {
        return false;
    }
    int32_t bx;
    int32_t by;
    uint32_t bw;
    uint32_t bh;
    gt_window_query(win, &bx, &by, &bw, &bh);
    gt_layout rows;
    gt_layout_init(&rows, gt_make_rect(0, 0, bw, bh), true, 8, 6);
    gt_layout_add_fixed(&rows, 24);       // title + current folder
    gt_layout_add_stretch(&rows, 1);      // entries
    gt_layout_add_fixed(&rows, 24);       // name box
    gt_layout_add_fixed(&rows, 28);       // buttons
    gt_layout_compute(&rows);
    gt_layout buttons;
    gt_layout_init(&buttons, rows.item[3], false, 0, 8);
    gt_layout_add_fixed(&buttons, GT_FD_BUTTON_W);   // up
    gt_layout_add_stretch(&buttons, 1);
    gt_layout_add_fixed(&buttons, GT_FD_BUTTON_W);   // cancel
    gt_layout_add_fixed(&buttons, GT_FD_BUTTON_W);   // confirm
    gt_layout_compute(&buttons);
    const char* title = save ? "Sacuvaj fajl" : "Otvori fajl";

    gt_batch_begin(win);
    gt_fill(win, gt_make_rect(0, 0, bw, bh), 0xF5F6F8);
    gt_fd_header(win, rows.item[0], title, s.dir);
    gt_table_init(&table, win, rows.item[1], &gt_fd_cell, &s);
    gt_table_add_column(&table, "Ime", rows.item[1].width - 140);
    gt_table_add_column(&table, "Velicina", 140);
    gt_fd_load(&s);
    gt_table_set_rows(&table, s.count);
    text_box_init(&name_box, win, (uint32_t) rows.item[2].x, (uint32_t) rows.item[2].y, rows.item[2].width,
                  rows.item[2].height, 0xFFFFFF, 0x101010, 0x9AA5B5, "");
    gt_fd_button(win, buttons.item[0], "Gore", false);
    gt_fd_button(win, buttons.item[2], "Otkazi", false);
    gt_fd_button(win, buttons.item[3], save ? "Sacuvaj" : "Otvori", true);
    gt_batch_end(win);
    gt_focus_window(win);

    bool was_down = true;  // ignore the press that opened the dialog, if still held
    bool done = false;
    bool confirmed = false;
    while (!done) {
        int32_t x;
        int32_t y;
        uint8_t mb;
        bool press = false;
        if (!gt_mouse_local(win, &x, &y, &mb)) {
            break;  // closed from its titlebar: same as Otkazi
        }
        bool down = (mb & 1) != 0;
        press = gt_widget_press(win, down, was_down);
        was_down = down;
        bool reload = false;
        if (press && gt_rect_contains(buttons.item[0], x, y)) {
            gt_fd_parent(s.dir);
            reload = true;
        } else if (press && gt_rect_contains(buttons.item[2], x, y)) {
            done = true;
        } else if (press && gt_rect_contains(buttons.item[3], x, y)) {
            if (name_box.length > 0 && gt_fd_join(out_path, out_max, s.dir, name_box.text)) {
                done = true;
                confirmed = true;
            }
        } else {
            int previous = table.sv.selected;
            // gt_widget_press() above already took this press's edge; set
            // the table's edge state so it sees exactly this press (or none).
            table.was_down = !press;
            table.sv.was_down = !press;
            if (gt_table_poll(&table) == GT_TABLE_ROW_SELECTED) {
                int row = table.sv.selected;
                if (s.is_dir[row] && row == previous) {  // a second click on a folder opens it
                    char next[GT_FD_PATH_MAX];
                    if (gt_fd_join(next, sizeof(next), s.dir, s.names[row])) {
                        i = 0;
                        while (next[i] != '\0') {
                            s.dir[i] = next[i];
                            i = i + 1;
                        }
                        s.dir[i] = '\0';
                        reload = true;
                    }
                } else if (!s.is_dir[row]) {
                    name_box.length = 0;
                    while (s.names[row][name_box.length] != '\0' && name_box.length < TEXT_BOX_MAX_LEN - 1) {
                        name_box.text[name_box.length] = s.names[row][name_box.length];
                        name_box.length = name_box.length + 1;
                    }
                    name_box.text[name_box.length] = '\0';
                    text_box_draw(&name_box);
                }
            }
        }
        if (reload) {
            gt_batch_begin(win);
            gt_fd_header(win, rows.item[0], title, s.dir);
            gt_fd_load(&s);
            table.sv.selected = -1;
            table.sv.first_row = 0;
            gt_table_set_rows(&table, s.count);
            gt_batch_end(win);
        }
        gt_input_event_t evt;
        while (gt_read_event(win, &evt)) {
            if (!gt_scroll_view_on_event(&table.sv, &evt) && save) {
                text_box_on_event(&name_box, &evt);
            }
        }
        gt_sleep_ticks(1);
    }
    if (done) {
        // The click that closed the dialog is still held: it must not
        // also land on the caller's window, now under the mouse.
        gt_consume_press();
    }
    gt_window_close(win);
    return confirmed;
}
