#include "ring3prog_common.h"

// Extracted from the former single ring3prog.c (1380 lines) - see that
// file's own header comment and ring3prog_common.h for the split rationale.
// Returns true if trigger_value matched one of this group's own triggers
// (and was therefore handled - some branches below never return at all,
// looping forever, exactly as in the original single-file version).
// --- trigger 47 (ring3widgets2): Faza II point 21 widgets ---

static char g_w2_cell[32];

static uint32_t w2_append(char* out, uint32_t at, const char* s) {
    while (*s != '\0' && at < sizeof(g_w2_cell) - 1) {
        out[at] = *s;
        at = at + 1;
        s = s + 1;
    }
    out[at] = '\0';
    return at;
}

static uint32_t w2_append_number(char* out, uint32_t at, uint32_t v) {
    char digits[10];
    uint32_t n = 0;
    do {
        digits[n] = (char) ('0' + v % 10);
        v = v / 10;
        n = n + 1;
    } while (v != 0);
    while (n > 0 && at < sizeof(g_w2_cell) - 1) {
        n = n - 1;
        out[at] = digits[n];
        at = at + 1;
    }
    out[at] = '\0';
    return at;
}

// 60 rows of generated data: name, size, kind.
static const char* w2_cell(void* ctx, int row, int column) {
    (void) ctx;
    uint32_t at = 0;
    if (column == 0) {
        at = w2_append(g_w2_cell, 0, "Fajl ");
        w2_append_number(g_w2_cell, at, (uint32_t) row);
    } else if (column == 1) {
        at = w2_append_number(g_w2_cell, 0, (uint32_t) (row * 37 % 1000));
        w2_append(g_w2_cell, at, " KB");
    } else {
        w2_append(g_w2_cell, 0, (row % 3) == 0 ? "slika" : ((row % 3) == 1 ? "tekst" : "arhiva"));
    }
    return g_w2_cell;
}

// --- trigger 49 (ring3app): the Faza II point 28 application framework ---

static gt_app g_app;
static gt_widget* g_app_count;
static gt_widget* g_app_message;
static gt_widget* g_app_input;
static int g_app_clicks;
static char g_app_line[GT_APP_TEXT_MAX];

static void app_show_count(void) {
    uint32_t at = w2_append(g_app_line, 0, "Kliknuto: ");
    w2_append_number(g_app_line, at, (uint32_t) g_app_clicks);
    gt_widget_set_text(g_app_count, g_app_line);
}

static void app_on_plus(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    g_app_clicks = g_app_clicks + 1;
    app_show_count();
    do_syscall(1, (uint64_t) "app: clicks=0x", (uint64_t) g_app_clicks, 0);
}

static void app_on_reset(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    g_app_clicks = 0;
    app_show_count();
    do_syscall(1, (uint64_t) "app: reset, clicks=0x", (uint64_t) g_app_clicks, 0);
}

static void app_on_copy(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    gt_clipboard_set_text(gt_widget_text(g_app_input));
    do_syscall(1, (uint64_t) "app: copied text box:", 0, 0);
    do_syscall(1, (uint64_t) gt_widget_text(g_app_input), 0, 0);
}

static void app_on_message(gt_app* app, const uint8_t* msg, uint32_t len, int sender, uint8_t* reply,
                           uint32_t* reply_len) {
    (void) app;
    uint32_t at = w2_append(g_app_line, 0, "Poruka: ");
    uint32_t i = 0;
    while (i < len && at < sizeof(g_app_line) - 1) {
        g_app_line[at] = (char) msg[i];
        at = at + 1;
        i = i + 1;
    }
    g_app_line[at] = '\0';
    gt_widget_set_text(g_app_message, g_app_line);
    do_syscall(1, (uint64_t) "app: message from process 0x", (uint64_t) sender, 0);
    do_syscall(1, (uint64_t) g_app_line, 0, 0);
    const char* answer = "primljeno";
    uint32_t n = 0;
    while (answer[n] != '\0') {
        reply[n] = (uint8_t) answer[n];
        n = n + 1;
    }
    *reply_len = n;
}

static int g_app_ticks;

static void app_on_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    g_app_ticks = g_app_ticks + 1;
}

static gt_menu_bar g_w2_menu;
static gt_table g_w2_table;
static gt_tree_view g_w2_tree;
static gt_context_menu g_w2_ctx;

bool run_trigger_gui(uint64_t trigger_value) {
    if (trigger_value == 49) {
        bool registered = gt_app_init(&g_app, "demo");
        do_syscall(1, (uint64_t) "app: registered app.demo=0x", (uint64_t) registered, 0);
        do_syscall(1, (uint64_t) "app: non-app port name refused=0x", (uint64_t) (gt_port_create("log", 0) < 0), 0);
        do_syscall(1, (uint64_t) "app: app.demo taken twice refused=0x",
                   (uint64_t) (gt_port_create("app.demo", 0) < 0), 0);
        gt_app_on_message(&g_app, &app_on_message);
        gt_app_add_timer(&g_app, 10, &app_on_timer, NULL);

        gt_app_window* w = gt_app_window_create(&g_app, "Broja\xC4\x8D" " klikova", 380, 260);
        gt_widget* root = gt_app_window_root(w);
        g_app_count = gt_label(root, "Kliknuto: 0");
        gt_widget* buttons = gt_row(root);
        gt_button(buttons, "+1", &app_on_plus, NULL);
        gt_button(buttons, "Reset", &app_on_reset, NULL);
        g_app_input = gt_textbox(root, "");
        gt_widget* actions = gt_row(root);
        gt_button(actions, "Kopiraj", &app_on_copy, NULL);
        g_app_message = gt_label(root, "Poruka: (nema)");
        gt_app_window_show(w);
        do_syscall(1, (uint64_t) "app: shown", 0, 0);

        // Another process talks to this app by name.
        uint64_t child = do_syscall(95, 0, 0, 0);  // fork
        if (child == 0) {
            gt_sleep_ticks(30);
            char reply[32];
            const char* text = "zdravo iz drugog procesa";
            uint32_t len = 0;
            while (text[len] != '\0') {
                len = len + 1;
            }
            int n = gt_app_send("demo", text, len, reply, sizeof(reply) - 1);
            if (n >= 0) {
                reply[n] = '\0';
            }
            do_syscall(1, (uint64_t) "app child: reply len=0x", (uint64_t) (int64_t) n, 0);
            do_syscall(1, (uint64_t) reply, 0, 0);
            do_syscall(12, 0, 0, 0);
        }

        gt_app_run(&g_app);
        do_syscall(1, (uint64_t) "app: run returned, timer fired >= 3=0x", (uint64_t) (g_app_ticks >= 3), 0);
        do_syscall(1, (uint64_t) "app: port released=0x", (uint64_t) (gt_port_connect("app.demo") < 0), 0);
        for (;;) {
            gt_sleep_ticks(100);
        }
    }
    if (trigger_value == 48) {
        // Clipboard round trip + sequence numbers.
        uint32_t seq0 = gt_clipboard_sequence();
        uint32_t seq1 = gt_clipboard_set_text("pozdrav iz ring3");
        char clip[64];
        uint32_t clip_type = 0;
        int clip_len = gt_clipboard_get(clip, sizeof(clip) - 1, &clip_type);
        if (clip_len >= 0 && clip_len < (int) sizeof(clip)) {
            clip[clip_len] = '\0';
        }
        do_syscall(1, (uint64_t) "dsk: clipboard seq advanced=0x", (uint64_t) (seq1 == seq0 + 1), 0);
        do_syscall(1, (uint64_t) "dsk: clipboard len=0x", (uint64_t) (int64_t) clip_len, 0);
        do_syscall(1, (uint64_t) "dsk: clipboard type=0x", clip_type, 0);
        do_syscall(1, (uint64_t) "dsk: clipboard text:", 0, 0);
        do_syscall(1, (uint64_t) clip, 0, 0);
        uint32_t note = gt_notify("MiniC-OS", "Pozdrav iz ring3 aplikacije!");
        do_syscall(1, (uint64_t) "dsk: notification id=0x", note, 0);

        // Window A: a text box (clipboard shortcuts) and a drag source.
        // Window B: a drop target. Window A's "Otvori..." opens the file
        // dialog.
        int a = gt_window_create(40, 60, 340, 220, 0xFFFFFF, 0x2D5A9E);
        int b = gt_window_create(420, 60, 340, 220, 0xFFFFFF, 0x6A3D9A);
        text_box box;
        gt_rect drag_item = gt_make_rect(10, 60, 150, 40);
        gt_rect open_button = gt_make_rect(180, 60, 140, 40);
        gt_batch_begin(a);
        gt_fill(a, gt_make_rect(0, 0, 340, 200), 0xF5F6F8);
        text_box_init(&box, a, 10, 10, 300, 24, 0xFFFFFF, 0x101010, 0x9AA5B5, "kopiraj me");
        gt_fill(a, drag_item, 0xF2C14E);
        gt_text_in_box(a, drag_item.x + 10, drag_item.y, drag_item.height, 0x202020, "Prevuci me");
        gt_fill(a, open_button, 0x3875D7);
        gt_text_in_box(a, open_button.x + 22, open_button.y, open_button.height, 0xFFFFFF, "Otvori...");
        gt_batch_end(a);
        gt_batch_begin(b);
        gt_fill(b, gt_make_rect(0, 0, 340, 200), 0xEDE7F6);
        gt_text_in_box(b, 10, 10, 24, 0x404040, "Pusti ovde");
        gt_batch_end(b);
        gt_focus_window(a);
        do_syscall(1, (uint64_t) "dsk: ready", 0, 0);

        bool was_down = false;
        for (;;) {
            int32_t x;
            int32_t y;
            uint8_t mb;
            if (gt_mouse_local(a, &x, &y, &mb)) {
                bool down = (mb & 1) != 0;
                bool press = gt_widget_press(a, down, was_down);
                was_down = down;
                if (press && gt_rect_contains(drag_item, x, y)) {
                    const char* payload = "/ext2/hello.txt";
                    do_syscall(1, (uint64_t) "dsk: drag started=0x",
                               (uint64_t) gt_dnd_begin(a, GT_CLIP_FILES, payload, 15), 0);
                } else if (press && gt_rect_contains(open_button, x, y)) {
                    char path[GT_FD_PATH_MAX];
                    bool chosen = gt_file_dialog(false, "/ext2/docs", path, sizeof(path));
                    do_syscall(1, (uint64_t) "dsk: dialog chosen=0x", (uint64_t) chosen, 0);
                    if (chosen) {
                        do_syscall(1, (uint64_t) "dsk: dialog path:", 0, 0);
                        do_syscall(1, (uint64_t) path, 0, 0);
                        uint8_t content[64];
                        int n = gt_vfs_read(path, content, sizeof(content) - 1);
                        if (n >= 0) {
                            content[n] = 0;
                            do_syscall(1, (uint64_t) "dsk: dialog file content:", 0, 0);
                            do_syscall(1, (uint64_t) content, 0, 0);
                        }
                    }
                    gt_focus_window(a);
                }
            }
            gt_input_event_t evt;
            while (gt_read_event(a, &evt)) {
                if (text_box_on_event(&box, &evt)) {
                    do_syscall(1, (uint64_t) "dsk: textbox now:", 0, 0);
                    do_syscall(1, (uint64_t) box.text, 0, 0);
                }
            }
            while (gt_read_event(b, &evt)) {
                if (evt.type == GT_INPUT_EVENT_DROP) {
                    char dropped[64];
                    uint32_t type = 0;
                    int32_t dx = 0;
                    int32_t dy = 0;
                    int n = gt_dnd_take(b, dropped, sizeof(dropped) - 1, &type, &dx, &dy);
                    if (n >= 0) {
                        dropped[n] = '\0';
                    }
                    do_syscall(1, (uint64_t) "dsk: drop len=0x", (uint64_t) (int64_t) n, 0);
                    do_syscall(1, (uint64_t) "dsk: drop type=0x", type, 0);
                    do_syscall(1, (uint64_t) "dsk: drop at x/y=0x", ((uint64_t) (uint32_t) dx << 16) | (uint32_t) dy, 0);
                    do_syscall(1, (uint64_t) "dsk: drop payload:", 0, 0);
                    do_syscall(1, (uint64_t) dropped, 0, 0);
                    do_syscall(1, (uint64_t) "dsk: second take (must fail)=0x",
                               (uint64_t) (int64_t) gt_dnd_take(b, dropped, sizeof(dropped), &type, &dx, &dy), 0);
                    gt_focus_window(a);
                }
            }
            gt_sleep_ticks(1);
        }
    }
    if (trigger_value == 47) {
        // Layout arithmetic, checked against hand computation: a 400x300
        // vertical box, padding 8, spacing 4, items fixed 24 / stretch 1 /
        // stretch 2 / fixed 30. Leftover = 300 - 16 - 12 - 54 = 218, so
        // the stretches get 72 and (the remainder) 146: y = 8, 36, 112, 262.
        gt_layout check;
        gt_layout_init(&check, gt_make_rect(0, 0, 400, 300), true, 8, 4);
        gt_layout_add_fixed(&check, 24);
        gt_layout_add_stretch(&check, 1);
        gt_layout_add_stretch(&check, 2);
        gt_layout_add_fixed(&check, 30);
        gt_layout_compute(&check);
        int li = 0;
        while (li < 4) {
            do_syscall(1, (uint64_t) "w2: layout item y/h=0x",
                       ((uint64_t) (uint32_t) check.item[li].y << 16) | check.item[li].height, 0);
            li = li + 1;
        }
        do_syscall(1, (uint64_t) "w2: layout width=0x", check.item[0].width, 0);

        int win = gt_window_create(20, 20, 760, 540, 0xFFFFFF, 0x2D5A9E);
        int32_t bx;
        int32_t by;
        uint32_t bw;
        uint32_t bh;
        gt_window_query(win, &bx, &by, &bw, &bh);
        gt_layout outer;
        gt_layout_init(&outer, gt_make_rect(0, 0, bw, bh), true, 0, 0);
        gt_layout_add_fixed(&outer, GT_MENU_BAR_HEIGHT);
        gt_layout_add_stretch(&outer, 1);
        gt_layout_compute(&outer);
        gt_layout body;
        gt_layout_init(&body, outer.item[1], false, 8, 8);
        gt_layout_add_fixed(&body, 220);
        gt_layout_add_stretch(&body, 1);
        gt_layout_compute(&body);

        gt_batch_begin(win);
        gt_fill(win, gt_make_rect(0, 0, bw, bh), 0xF5F6F8);
        gt_menu_bar_init(&g_w2_menu, win, bw);
        const char* file_items[] = { "Otvori", "Sacuvaj", "Zatvori" };
        const char* edit_items[] = { "Kopiraj", "Nalepi" };
        const char* view_items[] = { "Uvecaj", "Umanji", "Osvezi" };
        gt_menu_bar_add(&g_w2_menu, "Fajl", file_items, 3);
        gt_menu_bar_add(&g_w2_menu, "Izmena", edit_items, 2);
        gt_menu_bar_add(&g_w2_menu, "Prikaz", view_items, 3);
        gt_menu_bar_draw(&g_w2_menu);

        gt_tree_view_init(&g_w2_tree, win, body.item[0]);
        int sys = gt_tree_view_add(&g_w2_tree, "Sistem", -1);
        gt_tree_view_add(&g_w2_tree, "kernel", sys);
        int drv = gt_tree_view_add(&g_w2_tree, "drajveri", sys);
        gt_tree_view_add(&g_w2_tree, "usb", drv);
        gt_tree_view_add(&g_w2_tree, "net", drv);
        gt_tree_view_add(&g_w2_tree, "fs", sys);
        int users = gt_tree_view_add(&g_w2_tree, "Korisnici", -1);
        gt_tree_view_add(&g_w2_tree, "root", users);
        gt_tree_view_add(&g_w2_tree, "milos", users);
        gt_tree_view_add(&g_w2_tree, "Aplikacije", -1);
        gt_tree_view_refresh(&g_w2_tree);

        gt_table_init(&g_w2_table, win, body.item[1], &w2_cell, NULL);
        gt_table_add_column(&g_w2_table, "Ime", 200);
        gt_table_add_column(&g_w2_table, "Velicina", 120);
        gt_table_add_column(&g_w2_table, "Vrsta", 140);
        gt_table_set_rows(&g_w2_table, 60);
        const char* ctx_items[] = { "Obrisi", "Preimenuj", "Svojstva" };
        gt_context_menu_init(&g_w2_ctx, win, body.item[1], ctx_items, 3);
        gt_batch_end(win);
        gt_focus_window(win);

        do_syscall(1, (uint64_t) "w2: window body x/y=0x", ((uint64_t) (uint32_t) bx << 16) | (uint32_t) by, 0);
        do_syscall(1, (uint64_t) "w2: tree rect x/y=0x",
                   ((uint64_t) (uint32_t) body.item[0].x << 16) | (uint32_t) body.item[0].y, 0);
        do_syscall(1, (uint64_t) "w2: table rect x/y/w=0x",
                   ((uint64_t) (uint32_t) body.item[1].x << 32) | ((uint64_t) (uint32_t) body.item[1].y << 16)
                       | body.item[1].width, 0);
        do_syscall(1, (uint64_t) "w2: tree visible rows=0x", (uint64_t) g_w2_tree.visible_count, 0);
        do_syscall(1, (uint64_t) "w2: table visible rows=0x", (uint64_t) gt_scroll_view_visible_rows(&g_w2_table.sv), 0);
        do_syscall(1, (uint64_t) "w2: ready", 0, 0);

        for (;;) {
            int pick = gt_menu_bar_poll(&g_w2_menu);
            if (pick != GT_MENU_NONE) {
                do_syscall(1, (uint64_t) "w2: menu pick=0x", (uint64_t) pick, 0);
            }
            int ctx_pick = gt_context_menu_poll(&g_w2_ctx);
            if (ctx_pick != GT_MENU_NONE) {
                do_syscall(1, (uint64_t) "w2: context pick=0x", (uint64_t) ctx_pick, 0);
            }
            if (!gt_context_menu_is_open(&g_w2_ctx) && g_w2_menu.open_menu < 0) {
                int t = gt_table_poll(&g_w2_table);
                if (t == GT_TABLE_ROW_SELECTED) {
                    do_syscall(1, (uint64_t) "w2: table row=0x", (uint64_t) g_w2_table.sv.selected, 0);
                } else if (t == GT_TABLE_HEADER_CLICKED) {
                    do_syscall(1, (uint64_t) "w2: table header=0x", (uint64_t) g_w2_table.clicked_column, 0);
                } else if (t == GT_TABLE_SCROLLED) {
                    do_syscall(1, (uint64_t) "w2: table first_row=0x", (uint64_t) g_w2_table.sv.first_row, 0);
                }
                int tr = gt_tree_view_poll(&g_w2_tree);
                if (tr == GT_TREE_SELECTED) {
                    do_syscall(1, (uint64_t) "w2: tree selected node=0x", (uint64_t) gt_tree_view_selected_node(&g_w2_tree), 0);
                } else if (tr == GT_TREE_TOGGLED) {
                    do_syscall(1, (uint64_t) "w2: tree toggled node=0x", (uint64_t) g_w2_tree.toggled_node, 0);
                    do_syscall(1, (uint64_t) "w2: tree visible rows=0x", (uint64_t) g_w2_tree.visible_count, 0);
                }
            }
            gt_input_event_t evt;
            while (gt_read_event(win, &evt)) {
                if (gt_scroll_view_on_event(&g_w2_table.sv, &evt)) {
                    do_syscall(1, (uint64_t) "w2: table first_row=0x", (uint64_t) g_w2_table.sv.first_row, 0);
                }
            }
            gt_sleep_ticks(1);
        }
    }
    if (trigger_value == 11) {
        // trigger 11 (ring3win): create/raise/move/close real windows via syscalls.
        window a;
        bool created_a = window_create(&a, 50, 50, 200, 150, 0x00FF0000, 0x00800000);
        do_syscall(1, (uint64_t) "window_create(a) ok=0x", (uint64_t) created_a, 0);
        do_syscall(1, (uint64_t) "window a.id=0x", (uint64_t) a.id, 0);

        window b;
        bool created_b = window_create(&b, 150, 120, 200, 150, 0x0000FF00, 0x00008000);
        do_syscall(1, (uint64_t) "window_create(b) ok=0x", (uint64_t) created_b, 0);
        do_syscall(1, (uint64_t) "window b.id=0x", (uint64_t) b.id, 0);

        window c;
        bool created_c = window_create(&c, 600, 50, 100, 100, 0x000000FF, 0x00000080);
        do_syscall(1, (uint64_t) "window_create(c) ok=0x", (uint64_t) created_c, 0);
        do_syscall(1, (uint64_t) "window c.id=0x", (uint64_t) c.id, 0);

        bool raised = window_raise(&a);
        do_syscall(1, (uint64_t) "window_raise(a) ok=0x", (uint64_t) raised, 0);

        bool moved = window_move(&c, 600, 400);
        do_syscall(1, (uint64_t) "window_move(c) ok=0x", (uint64_t) moved, 0);

        bool closed = window_close(&c);
        do_syscall(1, (uint64_t) "window_close(c) ok=0x", (uint64_t) closed, 0);

        // Real app-drawn content, not a flat placeholder - a base fill plus
        // an accent rect, left open (unlike c) so its result is checkable.
        window d;
        bool created_d = window_create(&d, 50, 300, 150, 150, 0x00444444, 0x00222222);
        do_syscall(1, (uint64_t) "window_create(d) ok=0x", (uint64_t) created_d, 0);
        do_syscall(1, (uint64_t) "window d.id=0x", (uint64_t) d.id, 0);

        bool filled_base = window_fill_rect(&d, 0, 0, 150, 130, 0x00333333);
        do_syscall(1, (uint64_t) "window_fill_rect(d, base) ok=0x", (uint64_t) filled_base, 0);
        bool filled_accent = window_fill_rect(&d, 20, 20, 50, 50, 0x00FFFF00);
        do_syscall(1, (uint64_t) "window_fill_rect(d, accent) ok=0x", (uint64_t) filled_accent, 0);
    } else if (trigger_value == 12) {
        // trigger 12 (ring3mouse): polls real mouse state 3 times, real work
        // in between - proves it tracks live state, not one frozen snapshot.
        int p = 0;
        while (p < 3) {
            mouse_state m;
            mouse_query(&m);
            do_syscall(1, (uint64_t) "mouse_query() x=0x", (uint64_t) m.x, 0);
            do_syscall(1, (uint64_t) "mouse_query() y=0x", (uint64_t) m.y, 0);
            do_syscall(1, (uint64_t) "mouse_query() buttons=0x", (uint64_t) m.buttons, 0);

            int q = 0;
            while (q < 3) {
                do_syscall(1, (uint64_t) "doing other work, iteration 0x", (uint64_t) q, 0);
                q = q + 1;
            }
            p = p + 1;
        }
    } else if (trigger_value == 13) {
        // trigger 13 (ring3text): draws real text into a window via the new
        // window_draw_text syscall - end-to-end through the same clipping/
        // content-buffer/compositor path window_fill_rect already proved.
        window e;
        bool created_e = window_create(&e, 300, 300, 150, 100, 0x00444444, 0x00222222);
        do_syscall(1, (uint64_t) "window_create(e) ok=0x", (uint64_t) created_e, 0);
        do_syscall(1, (uint64_t) "window e.id=0x", (uint64_t) e.id, 0);

        bool drew_text = window_draw_text(&e, 10, 10, "OS", 0x00FFFFFF, 0x00444444);
        do_syscall(1, (uint64_t) "window_draw_text(e) ok=0x", (uint64_t) drew_text, 0);
    } else if (trigger_value == 14) {
        // trigger 14 (ring3button): a real interactive Button widget
        // (gui_toolkit.h) - polls real mouse+window state via syscalls
        // 31/33, hit-tests, and renders a pressed/normal visual state.
        window f;
        bool created_f = window_create(&f, 400, 200, 200, 120, 0x00444444, 0x00222222);
        do_syscall(1, (uint64_t) "window_create(f) ok=0x", (uint64_t) created_f, 0);
        do_syscall(1, (uint64_t) "window f.id=0x", (uint64_t) f.id, 0);

        button btn;
        button_init(&btn, f.id, 20, 30, 100, 30, "OK", 0x00888888, 0x0000FF00, 0x00FFFFFF);

        int p = 0;
        while (p < 6) {
            bool clicked = button_poll(&btn);
            do_syscall(1, (uint64_t) "button_poll() clicked=0x", (uint64_t) clicked, 0);
            int q = 0;
            while (q < 3) {
                do_syscall(1, (uint64_t) "doing other work, iteration 0x", (uint64_t) q, 0);
                q = q + 1;
            }
            p = p + 1;
        }
    } else if (trigger_value == 21) {
        // trigger 21 (ring3widgets): real lowercase font glyphs
        // (kernel/gfx/font.c) plus six new gui_toolkit.h widgets - Label
        // (consolidates the draw_static_label/draw_row_text duplication
        // already in settings.c/device_manager.c), Checkbox (a real
        // persistent-toggle interaction model, unlike Button's momentary
        // press), RadioButton (exclusive-selection variant of Checkbox),
        // ProgressBar (non-interactive), Slider (real continuous
        // click-and-drag-to-scrub, not click-edge-detection), and
        // ListView (extracted from file_manager.c/service_manager.c's own
        // independently-duplicated row-select-with-highlight pattern -
        // demoed here only, neither app retrofitted to use it yet). Window
        // at a fixed screen position so cmd_checkboxcontent/
        // cmd_radiocontent/cmd_progresscontent/cmd_slidercontent/
        // cmd_listcontent (shell.c) can read back known pixels, same
        // technique buttoncontent already uses for trigger 14.
        window w;
        bool created_w = window_create(&w, 400, 340, 200, 220, 0x00444444, 0x00222222);
        do_syscall(1, (uint64_t) "window_create(w) ok=0x", (uint64_t) created_w, 0);

        label lbl;
        label_init(&lbl, w.id, 10, 10, "hello world 123", 0x00FFFFFF, 0x00444444);

        checkbox cb;
        checkbox_init(&cb, w.id, 10, 40, 16, 0x00888888, 0x0000FF00, 0x00444444, false);

        // RadioButton group: radio0 starts selected (matches a real form's
        // "one option pre-selected" convention), radio1 starts unselected.
        int radio_selected = 0;
        radio_button radio0, radio1;
        radio_button_init(&radio0, w.id, 10, 70, 14, 0x00888888, 0x0000FF00, 0x00444444, 0, &radio_selected);
        radio_button_init(&radio1, w.id, 40, 70, 14, 0x00888888, 0x0000FF00, 0x00444444, 1, &radio_selected);

        progress_bar pbar;
        progress_bar_init(&pbar, w.id, 10, 100, 150, 12, 0x00222222, 0x0000AAFF, 30);

        slider sld;
        slider_init(&sld, w.id, 10, 120, 150, 12, 0x00222222, 0x0000FF00, 0, 100, 50);

        list_view lst;
        list_view_init(&lst, w.id, 10, 140, 150, 14, 0x00101010, 0x00405070, 0x00FFFFFF, 0x00444444);
        char* fruit_labels[3] = {"apple", "banana", "cherry"};
        list_view_set_rows(&lst, fruit_labels, 3);

        // Polls forever, same shape as every real interactive GUI app in
        // this codebase (desktop_shell.c/settings.c/service_manager.c's
        // own for(;;) toolbars) - NOT a fixed small-count loop, which
        // completes almost instantly under QEMU/TCG and leaves no real
        // wall-clock window to click during (memory documents trigger
        // 14/ring3button's own positive click path was never actually
        // verified for exactly this reason). Only prints on a real
        // click, not every poll, so the log stays readable across a
        // long real-world test.
        for (;;) {
            if (checkbox_poll(&cb)) {
                do_syscall(1, (uint64_t) "checkbox_poll() clicked, checked=0x", (uint64_t) cb.checked, 0);
            }
            int prev_selected = radio_selected;
            if (radio_button_poll(&radio0) || radio_button_poll(&radio1)) {
                // A real click already redrew whichever radio was clicked
                // (sets its own dot_color fill) - the toolkit's own stated
                // convention is the app redraws the REST of the group,
                // since there is no observer/event system here.
                if (prev_selected != radio_selected) {
                    if (prev_selected == 0) {
                        radio_button_draw(&radio0);
                    } else if (prev_selected == 1) {
                        radio_button_draw(&radio1);
                    }
                }
                do_syscall(1, (uint64_t) "radio clicked, selected=0x", (uint64_t) radio_selected, 0);
                // A real, hand-picked visible effect tying two widgets
                // together: selecting radio1 fills the progress bar to
                // 80%, radio0 back to 30% - proves progress_bar_set_percent
                // genuinely redraws (real value, not a one-shot init only).
                progress_bar_set_percent(&pbar, radio_selected == 1 ? 80 : 30);
            }
            if (slider_poll(&sld)) {
                do_syscall(1, (uint64_t) "slider_poll() value=0x", (uint64_t) sld.value, 0);
            }
            int clicked_row = list_view_poll(&lst);
            if (clicked_row >= 0) {
                do_syscall(1, (uint64_t) "list_view_poll() clicked_row=0x", (uint64_t) clicked_row, 0);
            }
        }
    } else if (trigger_value == 22) {
        // trigger 22 (ring3focus): real window focus + keyboard-to-window
        // routing (kernel/gfx/window/window.h/.c, syscalls 69/70). A
        // SEPARATE window/trigger from ring3widgets (21) - deliberately:
        // grabbing focus here would divert the keyboard away from the
        // console shell, breaking every *content command (checkboxcontent/
        // radiocontent/etc) trigger 21's own verification relies on typing
        // via sendkey while that window polls in the background.
        window fw;
        bool created_fw = window_create(&fw, 400, 60, 300, 100, 0x00303030, 0x00222222);
        do_syscall(1, (uint64_t) "window_create(fw) ok=0x", (uint64_t) created_fw, 0);

        bool focused_ok = gt_focus_window(fw.id);
        do_syscall(1, (uint64_t) "gt_focus_window(fw) ok=0x", (uint64_t) focused_ok, 0);

        label prompt_label;
        label_init(&prompt_label, fw.id, 10, 10, "type here:", 0x00FFFFFF, 0x00303030);

        // Real TextBox widget (gui_toolkit.h) - the ONE consumer of
        // gt_read_key in this trigger. It used to be a raw manual
        // gt_read_key-into-label echo (this milestone's own predecessor
        // proof, before text_box existed); that's replaced now rather
        // than left running alongside the real widget - both would drain
        // the SAME shared per-window keystroke queue, splitting keys
        // unpredictably between them (see gui_toolkit.h's own stated
        // "one shared queue per focused window" limitation).
        text_box tb;
        text_box_init(&tb, fw.id, 10, 40, 200, 18, 0x00000000, 0x00FFFFFF, 0x00888888, "");

        // Polls forever, same shape every real interactive GUI app here
        // uses - real keys arrive whenever the console shell's own
        // keyboard IRQ handler sees g_focused_window_id == fw.id.
        for (;;) {
            if (text_box_poll(&tb)) {
                do_syscall(1, (uint64_t) "text_box_poll() length=0x", (uint64_t) tb.length, 0);
            }
        }
    } else if (trigger_value == 36) {
        // trigger 36 (ring3inputevents): real input event queue (Faza II
        // point 17) - a SEPARATE window/trigger from ring3focus (22)/
        // ring3widgets (21), same reasoning as those: grabbing focus here
        // would divert the keyboard away from whatever else needs it.
        // Polls gt_read_event() (syscall 100) and prints every field of
        // every KEY_DOWN/MOUSE_BUTTON/MOUSE_WHEEL event it receives - a
        // real, decisive per-field check (scancode/modifiers/button id/
        // wheel sign), not just "an event arrived."
        window ie;
        bool created_ie = window_create(&ie, 450, 200, 250, 100, 0x00303030, 0x00222222);
        do_syscall(1, (uint64_t) "window_create(ie) ok=0x", (uint64_t) created_ie, 0);

        bool focused_ie = gt_focus_window(ie.id);
        do_syscall(1, (uint64_t) "gt_focus_window(ie) ok=0x", (uint64_t) focused_ie, 0);

        for (;;) {
            gt_input_event_t evt;
            if (gt_read_event(ie.id, &evt)) {
                if (evt.type == GT_INPUT_EVENT_KEY_DOWN) {
                    do_syscall(1, (uint64_t) "KEY_DOWN scancode=0x", (uint64_t) evt.scancode, 0);
                    do_syscall(1, (uint64_t) "KEY_DOWN modifiers=0x", (uint64_t) evt.modifiers, 0);
                    do_syscall(1, (uint64_t) "KEY_DOWN ascii=0x", (uint64_t) evt.ascii, 0);
                } else if (evt.type == GT_INPUT_EVENT_MOUSE_BUTTON) {
                    do_syscall(1, (uint64_t) "MOUSE_BUTTON button=0x", (uint64_t) evt.button, 0);
                    do_syscall(1, (uint64_t) "MOUSE_BUTTON pressed=0x", (uint64_t) evt.pressed, 0);
                } else if (evt.type == GT_INPUT_EVENT_MOUSE_WHEEL) {
                    do_syscall(1, (uint64_t) "MOUSE_WHEEL delta=0x", (uint64_t) evt.wheel_delta, 0);
                }
            }
        }
    } else {
        return false;
    }
    return true;
}
