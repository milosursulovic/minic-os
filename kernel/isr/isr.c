// Called from boot/interrupts.s's isr_common_stub for every known vector.

#include "isr.h"
#include "../audio/audio.h"
#include "../drivers/io/io.h"
#include "../drivers/keyboard/keyboard.h"
#include "../drivers/mouse/mouse.h"
#include "../drivers/vbe/vbe.h"
#include "../gfx/window/window.h"
#include "../lib/strings.h"
#include "../sched/task.h"
#include "../mm/paging/paging.h"
#include "../mm/frames/frames.h"
#include "../mm/cow/cow.h"
#include "../mm/mmap/mmap.h"
#include "../drivers/usb/usb_hid.h"
#include "../../shell/editor/editor.h"
#include "../../shell/shell/shell.h"
#include "../syscall/handlers/system.h"
#include "../../proc/process.h"
#include "../smp/smp.h"
#include "../syscall/syslat.h"
#include "../smp/lapic.h"
#include "../mm/ustack/ustack.h"
#include "../security/random/random.h"

uint64_t g_tick_count;
// PIT ticks that found the big kernel lock busy and were only charged
// (bkl_enter_tick()); the next tick that takes the lock counts them, so
// g_tick_count still never changes under a lock holder's feet.
static uint64_t g_pit_ticks_missed;

// Scancode set 1 sends an extended key (arrows, etc) as two separate IRQ1
// bytes: a 0xE0 prefix, then the actual code. Set on the prefix byte,
// consumed (and cleared) on the very next IRQ1 - real key events always
// arrive as consecutive interrupts, nothing else runs on this task in
// between (task 0's own scheduling invariant, see CLAUDE.md).
static bool g_extended_prefix;

// Real Shift/Ctrl/Alt tracking (Faza II point 17) - previously nothing
// tracked modifier state at all, so a shifted character (uppercase, `:`,
// etc) could never be typed anywhere, and a real modifier+key hotkey had
// nothing to check against. Left/right variants of Ctrl/Alt are treated
// identically (a real, honest simplification - this driver has never
// distinguished sides for anything).
bool g_shift_down;
bool g_ctrl_down;
bool g_alt_down;
// Guards the Ctrl+Alt+T hotkey below against firing once per BIOS/PS2
// key-repeat tick while T is held - reset on T's own release.
static bool g_hotkey_t_fired;
// Same press-edge guard, for the F11 fullscreen-toggle hotkey below.
static bool g_hotkey_f11_fired;

// Previous mouse button state, used only to detect real press/release
// EDGES for the input event queue below - kernel/gfx/window/window.c's
// own compositor_handle_mouse() tracks its own separate edge state for
// window-drag purposes; this is a second, independent edge detector
// feeding the focused window's event queue instead.
static uint8_t g_prev_mouse_buttons;

// Drives the mouse cursor's on-screen redraw (kernel/gfx/window.c's draw_cursor(),
// composited last in every compositor_redraw() call) independent of
// whatever else is or isn't changing on screen - without this, the cursor
// only moves when some unrelated window redraw happens to fire (a button
// state change, the uptime label's tick, etc), which looks frozen/laggy
// during a plain mouse move with no clicks. Same tick-delta-AND-real-change
// double guard as desktop_shell.c's uptime label and terminal.c's row
// redraw - a compositor_redraw() is a full 800x600 backbuffer pass, so
// firing it on every single timer tick (QEMU/TCG's PIT runs far faster
// than the nominal 100Hz - see CLAUDE.md) would reintroduce the same
// redraw-storm bug class already hit twice this session.
#define CURSOR_REDRAW_TICK_INTERVAL 3
static int32_t g_cursor_last_drawn_x = -1;
static int32_t g_cursor_last_drawn_y = -1;
static uint64_t g_cursor_last_redraw_tick;

uint64_t read_cr2(void) {
    uint64_t value;
    __asm__ volatile("mov %%cr2, %0" : "=r"(value));
    return value;
}

static bool kill_faulting_process(bool process_at_fault);

// Kernel code working for the current process - a syscall - faulted on one
// of that process's user addresses: a buffer it was handed is unmapped or
// read-only. Killing the process right here would abandon that kernel code
// half-way (its kalloc()s leaked, its structures half-updated), so instead a
// zeroed private page replaces whatever was mapped there, the access is
// retried and succeeds, the code finishes normally, and fault_kill makes
// sure the process never runs ring3 code again (process_kill_if_faulted()
// at syscall exit and interrupt return). False - kill it right away - only
// when there is no process or no free frame.
static bool stand_in_user_page(uint64_t fault_addr, uint64_t error_code) {
    int process_index = g_tasks[g_current_task].process_index;
    if (process_index < 0 || (error_code & 0x10) != 0) {  // 0x10: instruction fetch
        return false;
    }
    uint64_t page = fault_addr & ~((uint64_t) 0xFFF);
    if (page >= USER_SPACE_HIGH - 4096) {
        // Never the top page: a copy running on past it would reach a
        // non-canonical address - a #GP in the kernel, which halts.
        return false;
    }
    uint8_t* frame = (uint8_t*) alloc_frame();
    if (frame == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < 4096; i++) {
        frame[i] = 0;
    }
    uint64_t cr3 = g_tasks[g_current_task].cr3;
    if ((error_code & 0x1) != 0) {
        release_user_page(cr3, page);  // present but read-only
    }
    if (!map_page_in(cr3, page, (uint64_t) frame, 0x06 | PAGE_NX)) {
        free_frame(frame);
        return false;
    }
    g_tasks[g_current_task].fault_kill = true;
    return true;
}

static void interrupt_handler_locked(uint64_t vector, uint64_t error_code, uint64_t saved_rip, uint64_t saved_cs) {
    if (vector == LAPIC_TIMER_VECTOR) {
        smp_timer_tick();  // an AP's scheduler tick
        return;
    }
    if (vector == 32) {
        uint64_t before = g_tick_count;
        g_tick_count = g_tick_count + 1 + g_pit_ticks_missed;
        g_pit_ticks_missed = 0;
        if (g_tick_count / 100 != before / 100) {
            serial_putc('.');  // one dot per ~1s at 100Hz, proves the timer keeps firing
        }

        if (g_fb_enabled) {
            // compositor_handle_mouse() tracks button-press edges itself,
            // so it must run every tick regardless of the redraw
            // throttle below - only the resulting compositor_redraw()
            // (an 800x600 backbuffer pass) is throttled, same reasoning
            // as the plain cursor-move check it's now combined with:
            // firing a full redraw on every single timer tick during an
            // active drag would be the same redraw-storm bug class
            // already fixed twice elsewhere this session.
            bool wm_changed = compositor_handle_mouse();

            // Real mouse-button-edge + wheel events into the focused
            // window's input event queue (Faza II point 17) - a second,
            // independent edge detector from compositor_handle_mouse()'s
            // own (that one drives window drag/resize/click, this one
            // feeds a real app-facing event stream). Deliberately only
            // while a window is focused, same gating the keyboard side
            // already uses - an unfocused desktop has nothing to deliver
            // these to.
            if (g_focused_window_id >= 0) {
                uint8_t buttons_now = g_mouse_buttons;
                uint8_t changed_buttons = (uint8_t) (buttons_now ^ g_prev_mouse_buttons);
                int bit = 0;
                while (bit < 3) {
                    if ((changed_buttons & (1 << bit)) != 0) {
                        input_event_t evt;
                        evt.type = INPUT_EVENT_MOUSE_BUTTON;
                        evt.ascii = 0;
                        evt.scancode = 0;
                        evt.modifiers = 0;
                        evt.button = (uint8_t) bit;
                        evt.pressed = (buttons_now & (1 << bit)) != 0;
                        evt.wheel_delta = 0;
                        window_push_event(evt);
                    }
                    bit = bit + 1;
                }
                g_prev_mouse_buttons = buttons_now;

                int32_t wheel = mouse_take_wheel_delta();
                if (wheel != 0) {
                    input_event_t evt;
                    evt.type = INPUT_EVENT_MOUSE_WHEEL;
                    evt.ascii = 0;
                    evt.scancode = 0;
                    // Held keys too: Ctrl+wheel zooms (the Terminal).
                    evt.modifiers = (uint8_t) ((g_shift_down ? INPUT_MODIFIER_SHIFT : 0)
                        | (g_ctrl_down ? INPUT_MODIFIER_CTRL : 0) | (g_alt_down ? INPUT_MODIFIER_ALT : 0));
                    evt.button = 0;
                    evt.pressed = false;
                    evt.wheel_delta = wheel;
                    window_push_event(evt);
                }
            }

            bool cursor_moved = (g_mouse_x != g_cursor_last_drawn_x || g_mouse_y != g_cursor_last_drawn_y);
            if (g_tick_count - g_cursor_last_redraw_tick >= CURSOR_REDRAW_TICK_INTERVAL
                && (cursor_moved || wm_changed)) {
                g_cursor_last_drawn_x = g_mouse_x;
                g_cursor_last_drawn_y = g_mouse_y;
                g_cursor_last_redraw_tick = g_tick_count;
                compositor_redraw();
            }
        }

        // Real polled USB HID completion (Faza I point 9, item 16) - no
        // PCI IRQ routed for UHCI (see kernel/drivers/usb/uhci.c's own
        // top comment), so this existing timer tick is where a
        // completed periodic transfer actually gets noticed.
        usb_hid_poll();

        outb(0x20, 0x20);  // EOI before yield() might switch away

        // Calling yield() from inside the timer ISR is what makes scheduling
        // preemptive: this call is just suspended mid-call like a voluntary
        // yield(), and the trap frame rides along for a correct iretq later.
        // scheduler_tick() only actually yields once the current task's
        // priority-weighted quantum is used up (Faza I point 3).
        scheduler_tick();
        return;
    }

    if (vector == 33) {
        uint8_t scancode = inb(0x60);

        if (scancode == 0xE0) {  // extended-key prefix - the real code follows on the next IRQ1
            g_extended_prefix = true;
            outb(0x20, 0x20);
            return;
        }
        bool extended = g_extended_prefix;
        g_extended_prefix = false;

        // Real Shift/Ctrl/Alt tracking (Faza II point 17) - checked on
        // BOTH the make (press) and break (release, top bit set) code,
        // unlike every scancode below which only ever looks at the
        // press. Must run before anything discards release codes, and
        // regardless of focus - modifier state is global, like a real OS.
        uint8_t base_scancode = (uint8_t) (scancode & 0x7F);
        bool is_release = (scancode & 0x80) != 0;
        if (base_scancode == 0x2A || base_scancode == 0x36) {  // Shift (left/right)
            g_shift_down = !is_release;
            outb(0x20, 0x20);
            return;
        }
        if (base_scancode == 0x1D) {  // Ctrl (left non-extended, right extended - treated the same)
            g_ctrl_down = !is_release;
            outb(0x20, 0x20);
            return;
        }
        if (base_scancode == 0x38) {  // Alt (left non-extended, right extended - treated the same)
            g_alt_down = !is_release;
            outb(0x20, 0x20);
            return;
        }

        // Real system-wide hotkey (Faza II point 17): Ctrl+Alt+T spawns
        // the Terminal app, reusing the exact same spawn path syscall 41
        // already uses (kernel/syscall/handlers/system.c's
        // spawn_gui_app_index() - no duplicated logic). Checked before
        // focus/console routing below, like a real OS hotkey - but only
        // actually intercepts the keystroke when both modifiers are
        // genuinely held, so plain 't' is completely unaffected otherwise.
        if (!extended && base_scancode == 0x14 && g_ctrl_down && g_alt_down) {
            if (!is_release && !g_hotkey_t_fired) {
                g_hotkey_t_fired = true;
                spawn_gui_app_index(0);
            }
            if (is_release) {
                g_hotkey_t_fired = false;
            }
            outb(0x20, 0x20);
            return;
        }

        // Real system-wide F11 hotkey (Faza II point 18) - toggles
        // fullscreen on whichever window currently has focus, real
        // desktop convention (no modifiers, unlike Ctrl+Alt+T above -
        // F11 is never a printable-character key so there's no plain-
        // typing case to protect against). A no-op when nothing is
        // focused (g_focused_window_id == -1, e.g. the console shell/
        // editor owns the keyboard) - matches real desktops.
        if (!extended && base_scancode == 0x57) {
            if (!is_release && !g_hotkey_f11_fired) {
                g_hotkey_f11_fired = true;
                if (g_focused_window_id >= 0 && g_fb_enabled) {
                    // Real, immediate redraw - unlike compositor_redraw()'s
                    // usual call site (kernel/isr/isr.c's own timer tick,
                    // throttled to real mouse-driven changes), this
                    // keyboard-triggered toggle has no other path that
                    // would ever pick it up, so it draws right here.
                    window_fullscreen_toggle(g_focused_window_id);
                    compositor_redraw();
                }
            }
            if (is_release) {
                g_hotkey_f11_fired = false;
            }
            outb(0x20, 0x20);
            return;
        }

        // Real keyboard-to-window routing (Faza II point 18, event queue
        // generalized in point 17) - a GUI window has focus, so real
        // keystrokes go to its own event queue instead of the console
        // shell/editor below, which stays 100% unchanged when nothing is
        // focused (g_focused_window_id == -1, the default, and everything
        // this project tested before this existed). Extended (0xE0-prefixed)
        // keys - arrows, Home/End, PgUp/PgDn, Insert/Delete - go through
        // as ascii 0 with INPUT_MODIFIER_EXTENDED set and their second
        // scancode byte (Faza II point 30, the text editor). Only a real
        // key-press scancode (top bit clear) is translated, same shift-aware table every console
        // keystroke below now uses too, plus a real Backspace (0x0E has
        // no g_scancode_table entry - the console handles it via its own
        // dedicated branch below, so a focused window needs the same
        // explicit case).
        // The Terminal window is the console shell's own GUI: its keys
        // fall through to the console below like with nothing focused -
        // except Ctrl+Shift combinations, the Terminal app's own
        // shortcuts (copy, paste, zoom), which no shell key uses.
        bool terminal_shortcut = g_focused_window_id == g_terminal_window_id && g_ctrl_down && g_shift_down;
        if (g_focused_window_id >= 0 && (g_focused_window_id != g_terminal_window_id || terminal_shortcut)) {
            if (extended && scancode < 0x80) {
                input_event_t evt;
                evt.type = INPUT_EVENT_KEY_DOWN;
                evt.ascii = 0;
                evt.scancode = scancode;
                evt.modifiers = (uint8_t) ((g_shift_down ? INPUT_MODIFIER_SHIFT : 0)
                    | (g_ctrl_down ? INPUT_MODIFIER_CTRL : 0)
                    | (g_alt_down ? INPUT_MODIFIER_ALT : 0) | INPUT_MODIFIER_EXTENDED);
                evt.button = 0;
                evt.pressed = false;
                evt.wheel_delta = 0;
                window_push_event(evt);
            }
            if (!extended && scancode < 0x80) {
                input_event_t evt;
                evt.type = INPUT_EVENT_KEY_DOWN;
                evt.scancode = scancode;
                evt.modifiers = (uint8_t) ((g_shift_down ? INPUT_MODIFIER_SHIFT : 0)
                    | (g_ctrl_down ? INPUT_MODIFIER_CTRL : 0)
                    | (g_alt_down ? INPUT_MODIFIER_ALT : 0));
                evt.button = 0;
                evt.pressed = false;
                evt.wheel_delta = 0;
                if (scancode == 0x0E) {
                    evt.ascii = (char) 0x08;
                    window_push_event(evt);
                } else {
                    // Keys with no character (Esc, F1-F10, Caps Lock...)
                    // still go through, as ascii 0 plus their scancode -
                    // apps bind them (F2 = rename in Files). Shift/Ctrl/
                    // Alt never get here: they returned above.
                    evt.ascii = g_shift_down ? g_scancode_table_shifted[scancode] : g_scancode_table[scancode];
                    window_push_event(evt);
                }
            }
            outb(0x20, 0x20);
            return;
        }

        if (extended) {
            if (!g_editor_active) {  // no arrow-key history recall/cursor movement inside a full-screen edit session
                if (scancode == 0x48) {  // Up arrow (press - its release is 0xE0 0xC8, ignored below)
                    shell_history_up();
                } else if (scancode == 0x50) {  // Down arrow
                    shell_history_down();
                } else if (scancode == 0x4B) {  // Left arrow
                    if (g_line_cursor > 0) {
                        g_line_cursor = g_line_cursor - 1;
                        g_vga_cursor = g_vga_cursor - 1;
                        vga_update_cursor(g_vga_cursor);
                        term_scrollback_cursor_left();
                    }
                } else if (scancode == 0x4D) {  // Right arrow
                    if (g_line_cursor < g_line_len) {
                        g_line_cursor = g_line_cursor + 1;
                        g_vga_cursor = g_vga_cursor + 1;
                        vga_update_cursor(g_vga_cursor);
                        term_scrollback_cursor_right();
                    }
                } else if (scancode == 0x53) {  // Delete (the dedicated key, not the numpad one)
                    if (g_line_cursor < g_line_len) {
                        int i = g_line_cursor;
                        while (i < g_line_len - 1) {
                            g_line_buffer[i] = g_line_buffer[i + 1];
                            i = i + 1;
                        }
                        g_line_len = g_line_len - 1;

                        int tail_len = g_line_len - g_line_cursor;
                        int j = g_line_cursor;
                        while (j < g_line_len) {
                            vga_putc(g_line_buffer[j]);
                            serial_putc((uint8_t) g_line_buffer[j]);
                            j = j + 1;
                        }
                        // The vacated trailing cell must go through vga_putc
                        // too (not a direct g_vga[] write) - it needs the
                        // exact same automatic scrollback mirroring every
                        // other character here gets, or the GUI terminal's
                        // own tracked cursor column would fall one short of
                        // where the "move cursor back" loop below assumes
                        // it landed.
                        vga_putc(' ');
                        serial_putc(' ');

                        int k = 0;
                        while (k < tail_len + 1) {
                            g_vga_cursor = g_vga_cursor - 1;
                            term_scrollback_cursor_left();
                            k = k + 1;
                        }
                        vga_update_cursor(g_vga_cursor);
                    }
                }
            }
            outb(0x20, 0x20);
            return;
        }

        if (scancode < 0x80) {  // top bit set = key release, ignore those
            if (g_editor_active) {  // shell/editor.c owns every keystroke while a full-screen edit session is open
                editor_handle_scancode(scancode);
            } else if (scancode == 0x0E) {  // Backspace - removes the char BEFORE the cursor, not always the last one
                if (g_line_cursor > 0) {
                    int i = g_line_cursor - 1;
                    while (i < g_line_len - 1) {
                        g_line_buffer[i] = g_line_buffer[i + 1];
                        i = i + 1;
                    }
                    g_line_len = g_line_len - 1;
                    g_line_cursor = g_line_cursor - 1;
                    g_vga_cursor = g_vga_cursor - 1;
                    // This initial one-column step (real cursor moving back
                    // to the deletion point, before anything's redrawn)
                    // needs its own mirror marker too - without it the
                    // mirror's net movement across this whole Backspace
                    // would come out zero (it gets this many chars forward
                    // from the redraw below, then the same number back at
                    // the end - this one extra step is what actually moves
                    // it left by one overall, matching the real cursor).
                    term_scrollback_cursor_left();

                    int tail_len = g_line_len - g_line_cursor;
                    int j = g_line_cursor;
                    while (j < g_line_len) {
                        vga_putc(g_line_buffer[j]);
                        serial_putc((uint8_t) g_line_buffer[j]);
                        j = j + 1;
                    }
                    // The vacated trailing cell must go through vga_putc too
                    // (not a direct g_vga[] write) - same reasoning as the
                    // Delete-key branch above: it needs the exact same
                    // automatic scrollback mirroring every other character
                    // here gets.
                    vga_putc(' ');
                    serial_putc(' ');

                    int k = 0;
                    while (k < tail_len + 1) {
                        g_vga_cursor = g_vga_cursor - 1;
                        term_scrollback_cursor_left();
                        k = k + 1;
                    }
                    vga_update_cursor(g_vga_cursor);
                }
            } else if (scancode == 0x0F) {  // Tab - shell/shell.c owns command/argument completion
                shell_tab_complete();
            } else {
                console_type_char(g_shift_down ? g_scancode_table_shifted[scancode] : g_scancode_table[scancode]);
            }
        }
        outb(0x20, 0x20);
        return;
    }

    if (vector == 44) {
        mouse_handle_byte(inb(0x60));
        outb(0xA0, 0x20);  // EOI to the slave PIC first - it's the one that actually saw this IRQ
        outb(0x20, 0x20);  // then the master, since IRQ12 reached it only via the cascade line
        return;
    }

    if (vector == 0) {
        serial_print("divide by zero, rip=0x");
        print_hex(saved_rip);
        if (kill_faulting_process((saved_cs & 3) == 3)) {
            return;
        }
        serial_print(", halting\n");
    } else if (vector == 13) {
        serial_print("general protection fault, error_code=0x");
        print_hex(error_code);
        serial_print(", rip=0x");
        print_hex(saved_rip);
        if (kill_faulting_process((saved_cs & 3) == 3)) {
            return;
        }
        serial_print(", halting\n");
    } else if (vector == 14) {
        uint64_t fault_addr = read_cr2();
        // A not-present page in a growable user stack reserve: map it and
        // retry - whether the program touched it or the kernel did, writing
        // a syscall result into a buffer on that stack. The reserve's
        // guard page instead means the stack overflowed.
        bool stack_overflow = false;
        if ((error_code & 0x1) == 0) {
            int stack = ustack_fault(g_tasks[g_current_task].process_index, g_tasks[g_current_task].cr3, fault_addr);
            if (stack == USTACK_FAULT_MAPPED) {
                return;
            }
            stack_overflow = stack == USTACK_FAULT_GUARD;
        }
        // Real copy-on-write fork() write-fault repair (Faza I point 4,
        // item 8) - a write (error_code bit 1) to a page that's present
        // (bit 0) but read-only because it's COW-shared gets a fresh
        // private copy - whether the program wrote it or the kernel did,
        // filling a syscall's output buffer (CR0.WP makes that fault too).
        // Every other page fault (NX, a genuinely bad access, a write to a
        // present-but-NOT-cow page) falls through to the kill/halt below.
        if ((error_code & 0x3) == 0x3) {
            uint64_t page_vaddr = fault_addr & ~((uint64_t) 0xFFF);
            uint64_t cr3 = g_tasks[g_current_task].cr3;
            uint64_t old_paddr = translate_in(cr3, page_vaddr);
            void* old_frame = (void*) (old_paddr & ~((uint64_t) 0xFFF));
            // A Memory.map region without MEM_PROT_WRITE must keep
            // faulting on writes even when its page is COW-shared, and a
            // writable region's private copy keeps that region's own
            // protection (NX included) - see mem_cow_flags().
            bool write_allowed;
            uint64_t copy_flags = mem_cow_flags(g_tasks[g_current_task].process_index, page_vaddr, pte_flags_in(cr3, page_vaddr), &write_allowed);
            if (old_paddr != 0 && write_allowed && cow_is_shared(old_frame)) {
                void* new_frame = alloc_frame();
                if (new_frame != NULL) {
                    uint8_t* src = (uint8_t*) old_frame;
                    uint8_t* dst = (uint8_t*) new_frame;
                    uint32_t i = 0;
                    while (i < 4096) {
                        dst[i] = src[i];
                        i = i + 1;
                    }
                    if (map_page_in(cr3, page_vaddr, (uint64_t) new_frame, copy_flags)) {
                        if (cow_should_free(old_frame)) {
                            free_frame(old_frame);
                        }
                        return;
                    }
                    free_frame(new_frame);
                }
            }
        }
        // In kernel mode, a fault on a user address is a syscall using a
        // buffer the process handed it: unmapped, or read-only (CR0.WP is
        // set - boot.s). That's the process's fault, not the kernel's. No
        // kernel mapping lives in that range (paging.h).
        bool user_address = fault_addr >= USER_SPACE_LOW && fault_addr < USER_SPACE_HIGH;
        bool in_kernel = (saved_cs & 3) != 3;
        int process_index = g_tasks[g_current_task].process_index;
        bool first_bad_access = !g_tasks[g_current_task].fault_kill;
        if (!in_kernel || !user_address || first_bad_access) {
            serial_print(stack_overflow ? "stack overflow: page fault at 0x" : "page fault at 0x");
            print_hex(fault_addr);
            serial_print(", error_code=0x");
            print_hex(error_code);
            serial_print(", rip=0x");
            print_hex(saved_rip);
        }
        if (in_kernel && user_address && stand_in_user_page(fault_addr, error_code)) {
            if (first_bad_access) {
                serial_print(", in a syscall: process 0x");
                serial_print_hex((uint64_t) process_index);
                serial_print(" dies when it ends\n");
            }
            return;
        }
        if (kill_faulting_process(!in_kernel || user_address)) {
            return;
        }
        serial_print(", halting\n");
    } else if (vector == 6 || vector == 7 || vector == 16 || vector == 19) {
        // 16/19: an x87/SSE operation hit an exception its program had
        // unmasked (FCW/MXCSR). 6/7 can't come from correct FP code at all
        // (CR0/CR4 are set up by kernel/sched/fpu.c) - from ring3 they
        // still mean only that program is broken.
        serial_print(vector == 6    ? "invalid opcode, rip=0x"
                     : vector == 7  ? "device not available, rip=0x"
                     : vector == 16 ? "x87 floating-point exception, rip=0x"
                                    : "SIMD floating-point exception, rip=0x");
        print_hex(saved_rip);
        if (kill_faulting_process((saved_cs & 3) == 3)) {
            return;
        }
        serial_print(", halting\n");
    } else {
        serial_print("unhandled exception, halting\n");
    }
    for (;;) {
        __asm__ volatile("hlt");
    }
}

// Faza I point 11: a fault in ring3 code is that process's problem, not
// the kernel's. Real bug fixed 2026-12-06: every ring3 page fault/GPF/
// divide error used to halt the whole machine, so one crashing service
// took the OS down with it and the service manager's restart could
// never happen. Kernel-mode faults (CPL 0) still halt - there the
// kernel's own state is what's broken - except a page fault on a user
// address, which is a syscall handed a bad buffer (see vector 14).
static bool kill_faulting_process(bool process_at_fault) {
    int process_index = g_tasks[g_current_task].process_index;
    if (!process_at_fault || process_index < 0) {
        return false;
    }
    serial_print(", killing process 0x");
    serial_print_hex((uint64_t) process_index);
    serial_print("\n");
    process_terminate(process_index);
    yield();  // never returns: this task is no longer schedulable
    return true;
}

// Every interrupt and exception enters here (boot/interrupts.s). The
// TLB-sync IPI is answered before anything else - without the big kernel
// lock, since the CPU that sent it holds the lock while it waits.
// Everything else runs under the lock (kernel/smp/smp.h), taken here
// only if the interrupted context didn't already hold it.
// One typed character into the console shell's input line, as if it came
// from the keyboard: Enter submits the line, anything printable is
// inserted at the cursor (the keyboard ISR below, and syscall 160 -
// the Terminal window's paste).
void console_type_char(char c) {
    if (c == '\n') {
        // A trailing space (e.g. Tab-completing a no-argument
        // command, which appends one ready for a next argument
        // that never comes) would otherwise break every
        // exact-match dispatch check in shell.c (streq(...,
        // "help") doesn't match "help ") - trim it here, same
        // as any real shell silently ignoring trailing
        // whitespace on a submitted line.
        while (g_line_len > 0 && g_line_buffer[g_line_len - 1] == ' ') {
            g_line_len = g_line_len - 1;
        }
        g_line_buffer[g_line_len] = '\0';
        new_line();
        shell_history_add(g_line_buffer);
        g_line_ready = true;
    } else if (c != '\0' && g_line_len < 127) {
        // Inserts AT the cursor (shifts the tail right first) -
        // this is a strict superset of plain append: when the
        // cursor is already at the end (the common case),
        // tail_len below is 0 and the "move cursor back" loop
        // never runs, so this behaves exactly like the old
        // append-only code.
        int i = g_line_len;
        while (i > g_line_cursor) {
            g_line_buffer[i] = g_line_buffer[i - 1];
            i = i - 1;
        }
        g_line_buffer[g_line_cursor] = c;
        g_line_len = g_line_len + 1;

        int j = g_line_cursor;
        while (j < g_line_len) {
            vga_putc(g_line_buffer[j]);
            serial_putc((uint8_t) g_line_buffer[j]);
            j = j + 1;
        }
        g_line_cursor = g_line_cursor + 1;

        int tail_len = g_line_len - g_line_cursor;
        int k = 0;
        while (k < tail_len) {
            g_vga_cursor = g_vga_cursor - 1;
            term_scrollback_cursor_left();
            k = k + 1;
        }
        vga_update_cursor(g_vga_cursor);
    }
}

static void interrupt_handler_timed(uint64_t vector, uint64_t error_code, uint64_t saved_rip, uint64_t saved_cs);

static uint64_t isr_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t) hi << 32) | lo;
}

// Times every interrupt for syslat (it runs inside whatever stretch it
// interrupted): until it returns, or until it switches tasks (yield() ends
// the timing there - syslat_interrupt_switch()).
void interrupt_handler(uint64_t vector, uint64_t error_code, uint64_t saved_rip, uint64_t saved_cs) {
    cpu_state* c = &g_cpus[cpu_index()];
    uint64_t outer_start = c->isr_start;  // nested in another one's timing
    c->isr_start = isr_rdtsc();
    c->isr_vector = vector;
    interrupt_handler_timed(vector, error_code, saved_rip, saved_cs);
    c = &g_cpus[cpu_index()];
    if (c->isr_start != 0) {
        syslat_interrupt(vector, isr_rdtsc() - c->isr_start);
    }
    c->isr_start = outer_start != 0 ? isr_rdtsc() : 0;
}

static void interrupt_handler_timed(uint64_t vector, uint64_t error_code, uint64_t saved_rip, uint64_t saved_cs) {
    // Every interrupt's arrival time (and where it landed) feeds the
    // CSPRNG's entropy pool - lock-free, safe before the kernel lock.
    random_add_event((vector << 56) ^ saved_rip);
    cpu_state* c = &g_cpus[cpu_index()];
    if (c->halted) {
        // This interrupt woke cpu_idle_halt()'s hlt. A timer tick that
        // finds the CPU there is an idle tick (System Monitor's per-CPU
        // load). Clear the flag here, not only once hlt returns: a tick
        // that switches to another task leaves the halted context
        // suspended, and that task's ticks are not idle.
        c->halted = false;
        if (vector == 32 || vector == LAPIC_TIMER_VECTOR) {
            c->idle_ticks = c->idle_ticks + 1;
        }
    }
    if (vector == LAPIC_SYNC_VECTOR) {
        if (!smp_handle_sync_ipi()) {
            return;
        }
        // Its task was killed: bkl_enter() below takes the lock and
        // switches away for good.
        bkl_exit(bkl_enter());
        return;
    }
    if (vector == LAPIC_TIMER_VECTOR && smp_timer_tick_entry()) {
        return;
    }
    if (vector == 32) {
        // The sound card's ring is fed outside the big kernel lock (the
        // mixer has its own), and a busy lock doesn't hold this CPU's
        // interrupts off: another CPU can keep it far longer than the
        // mixer's lead.
        audio_tick();
        int entry = bkl_enter_tick();
        if (entry == BKL_TICK_SKIPPED) {
            g_pit_ticks_missed = g_pit_ticks_missed + 1;
            outb(0x20, 0x20);
            return;
        }
        interrupt_handler_locked(vector, error_code, saved_rip, saved_cs);
        if ((saved_cs & 3) == 3) {
            process_kill_if_faulted();
        }
        bkl_exit(entry == BKL_TICK_TOOK);
        return;
    }
    bool took = bkl_enter();
    interrupt_handler_locked(vector, error_code, saved_rip, saved_cs);
    // Back to ring3 next: not if this interrupt's handler faulted on one of
    // the interrupted process's pages (stand_in_user_page()).
    if ((saved_cs & 3) == 3) {
        process_kill_if_faulted();
    }
    bkl_exit(took);
}
