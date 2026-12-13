// Kernel entry point, reached from boot.s in 64-bit long mode with the
// first 1GB of physical memory identity-mapped.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kernel/drivers/io/io.h"
#include "kernel/drivers/acpi/acpi.h"
#include "kernel/drivers/usb/usb_bus.h"
#include "kernel/smp/smp.h"
#include "kernel/drivers/interrupts_init/interrupts_init.h"
#include "kernel/drivers/keyboard/keyboard.h"
#include "kernel/drivers/device_manager/device_manager.h"
#include "kernel/drivers/usb/usbhc.h"
#include "kernel/net/rtw89/rtw89.h"
#include "kernel/net/core/net_core.h"
#include "kernel/drivers/usb/usb_hid.h"
#include "kernel/mm/frames/frames.h"
#include "kernel/mm/paging/paging.h"
#include "kernel/sched/task.h"
#include "proc/ipc/channel/channel.h"
#include "proc/ipc/pipe/pipe.h"
#include "proc/process.h"
#include "proc/ipc/io_request/io_request.h"
#include "proc/ipc/aio/aio.h"
#include "proc/demo/ring3prog/ring3prog_layout.h"
#include "proc/ipc/net_request/net_request.h"
#include "proc/ipc/wifi_request/wifi_request.h"
#include "proc/ipc/net_tcp_request/net_tcp_request.h"
#include "kernel/services/service_manager.h"
#include "kernel/security/users/users.h"
#include "kernel/lib/rand.h"
#include "kernel/fs/vfs/vfs.h"
#include "kernel/fs/minifs/minifs.h"
#include "kernel/fs/fat32/fat32.h"
#include "kernel/fs/ext2/ext2.h"
#include "kernel/fs/blockdev/blockdev.h"
#include "proc/ipc/object/object.h"
#include "kernel/drivers/io_port_range/io_port_range.h"
#include "shell/shell/shell.h"
#include "shell/editor/editor.h"
#include "kernel/lib/strings.h"
#include "kernel/drivers/sound/hda.h"
#include "kernel/audio/audio.h"

#pragma GCC visibility push(hidden)
extern uint8_t g_test_prog_start;
extern uint8_t g_test_prog_end;
extern uint8_t g_init_prog_start;
extern uint8_t g_init_prog_end;
extern uint8_t g_desktop_shell_prog_start;
extern uint8_t g_desktop_shell_prog_end;
extern uint8_t g_hello_service_prog_start;
extern uint8_t g_hello_service_prog_end;
extern uint8_t g_log_service_prog_start;
extern uint8_t g_log_service_prog_end;
extern uint8_t g_time_service_prog_start;
extern uint8_t g_time_service_prog_end;
extern uint8_t g_net_service_prog_start;
extern uint8_t g_net_service_prog_end;
#pragma GCC visibility pop

// "CPU " + 3 -> "CPU 3" (device-manager node names).
static void numbered_name(char* out, const char* prefix, int n) {
    int i = 0;
    while (prefix[i] != '\0') {
        out[i] = prefix[i];
        i = i + 1;
    }
    int len = format_decimal((uint64_t) n, (uint8_t*) &out[i]);
    out[i + len] = '\0';
}

void _start(void) {
    volatile vga_char* vga = (volatile vga_char*) 0xB8000;
    const char* message = "Hello from a C kernel!";
    int i = 0;
    while (message[i] != '\0') {
        vga[i].character = (uint8_t) message[i];
        vga[i].color = 0x0F;
        i = i + 1;
    }
    serial_print("Hello from a C kernel!\n");

    g_vga = (volatile vga_char*) 0xB8000;
    g_vga_cursor = 80;  // second row, leave the boot message on row 0
    vga_enable_cursor();
    vga_update_cursor(g_vga_cursor);
    init_scancode_table();
    users_init();
    device_manager_init();
    device_manager_register("PS/2 Keyboard", DEVICE_CATEGORY_INPUT, 1);
    // RTC has no init function at all (kernel/drivers/rtc/rtc.c only ever
    // reads on demand) - registered as an assumed-always-present
    // platform device, matching how that driver itself never actually
    // probes for its own presence.
    device_manager_register("CMOS RTC", DEVICE_CATEGORY_PLATFORM, 0);

    idt_init();
    pic_remap();
    pit_init();
    frames_init();
    read_pml4();

    // Faza I point 9: the platform's own description of itself (CPUs,
    // interrupt controllers, power-management ports) - after paging is
    // up, since tables above the identity map get mapped on demand.
    if (acpi_init()) {
        int acpi_node = device_manager_register("ACPI", DEVICE_CATEGORY_PLATFORM, (uint32_t) g_acpi.cpu_count);
        device_manager_bind(acpi_node, "ACPI tables");
        char node_name[24];
        int c = 0;
        while (c < g_acpi.cpu_count) {
            numbered_name(node_name, "CPU ", c);
            device_manager_register_child(node_name, DEVICE_CATEGORY_CPU, g_acpi.cpus[c].apic_id, acpi_node);
            c = c + 1;
        }
        int io = 0;
        while (io < g_acpi.ioapic_count) {
            numbered_name(node_name, "I/O APIC ", io);
            device_manager_register_child(node_name, DEVICE_CATEGORY_PLATFORM, g_acpi.ioapics[io].address,
                                          acpi_node);
            io = io + 1;
        }
    }

    // Real hand-written UHCI + xHCI USB drivers (Faza I point 9, item
    // 16, extended by the real-hardware driver arc's item 4) - a real,
    // honest no-op if neither controller exists, or nothing is attached
    // to any root hub, matching every other driver's own "lazily
    // reflects what's really there" convention. Must run after
    // frames_init()/read_pml4() above: unlike UHCI (static arrays, no
    // paging calls at all), xHCI's real MMIO register interface needs a
    // working alloc_frame()/map_page() - g_pml4_phys is still 0 before
    // read_pml4() runs, which silently wrote through a bogus "PML4" at
    // physical address 0 and corrupted real low memory (a genuine,
    // found-during-testing ordering bug - the first driver in this
    // codebase's own boot sequence to need paging this early).
    usbhc_init();
    usb_bus_probe();

    // Real hand-written Realtek RTL8852BE WiFi driver, Phase 1 (real-
    // hardware driver arc item 5) - firmware upload + chip bring-up
    // only (see kernel/net/rtw89/rtw89.h). Same paging-must-be-ready
    // requirement as xHCI above. No QEMU emulation exists for this
    // chip - unverified until tested on this dev laptop's real
    // hardware.
    rtw89_init();

    // Sound (Faza II point 26): Intel HD Audio, then the mixer the timer
    // interrupt drives. Both quietly do nothing without a sound card.
    if (hda_init()) {
        audio_init();
    }

    // Must run before `sti` - the timer ISR calls yield(), which divides by g_task_count.
    fpu_cpu_init();  // CPU 0 - each AP does its own in ap_main()
    scheduler_init();
    create_task(&task1_entry);
    create_task(&task2_entry);
    create_task(&task3_entry);
    create_task(&task4_entry);
    create_isolated_task(&proc_a_entry);
    create_isolated_task(&proc_b_entry);
    create_task(&io_worker_entry);
    create_task(&aio_worker_entry);  // Faza I point 7: async I/O + completion queues
    create_task(&net_worker_entry);
    create_task(&wifi_worker_entry);
    create_task(&tcp_worker_entry);
    create_task(&net_task_entry);  // TCP timers and ACKs for connections nobody is waiting on
    create_task(&service_manager_worker_entry);
    scheduler_start_idle();  // last, so the kernel tasks keep their indices
    // Creation order fixes each channel's index (0, 1) - must stay in this order.
    g_channel_demo = create_channel();
    g_ring3_channel_demo = create_channel();
    g_ring3_pipe_demo = alloc_pipe();  // same well-known-index convention, its own separate namespace
    // Deliberately NOT randomized (real ASLR - kernel/lib/rand.h - covers
    // every other spawn site below): ring3prog.c is a fixed-address-
    // anchored test harness, not an ordinary program - several of its own
    // triggers hardcode absolute addresses relative to this exact base
    // (ring3nx's RING3PROG_STACK_VADDR stack-execution target, ring3shm's
    // 0x80300000/0x80400000 mapping test, its own child-spawn's
    // RING3PROG_LOAD_VADDR/RING3PROG_STACK_VADDR via syscall 6) - randomizing this spawn was
    // tried and found to break ring3nx for real (its hardcoded stack
    // address stopped being its actual stack, turning a real NX fault
    // - error_code=0x15 - into a not-present fault - error_code=0x6 -
    // silently testing the wrong thing). stack_vaddr keeps the same
    // 128KB gap every call site here already relied on.
    process_set_name(spawn_process(&g_test_prog_start, &g_test_prog_end, RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR,
                                   false, NULL),
                     "ring3prog");
    create_isolated_task(&proc_receiver_entry);

    // Real block-device dispatch (kernel/fs/blockdev) - probes for a
    // real NVMe controller, falls back to legacy ATA drive 0/1 if none
    // is found. Must run before any MiniFS access below (the very next
    // real disk I/O is fs_create_dir("apps") further down).
    blockdev_init();
    vfs_mount("/system", BACKEND_MINIFS);
    vfs_mount("/devices", BACKEND_DEVICE);
    vfs_mount("/processes", BACKEND_PROCFS);

    // Faza I point 6, item 12: the remaining real mounts. /temp is a
    // genuinely ephemeral RAM-backed tmpfs (kernel/fs/tmpfs); /volumes
    // is an alias view of this same mount table (kernel/fs/vfs.c's
    // BACKEND_MOUNTS, no real second disk exists to represent
    // otherwise); /apps and /users are real MiniFS subdirectories
    // (fs_create_dir is already idempotent - fails harmlessly if the
    // name exists, same "ok if it didn't exist yet" pattern editor.c/
    // settings.c already rely on, safe to call every boot).
    vfs_mount("/temp", BACKEND_TMPFS);
    vfs_mount("/volumes", BACKEND_MOUNTS);
    vfs_mount_at("/apps", BACKEND_MINIFS, "apps");
    fs_create_dir("apps");
    vfs_mount_at("/users", BACKEND_MINIFS, "users");
    fs_create_dir("users");
    // Real per-user home directories for whichever accounts actually
    // exist (users_init() above seeded root/guest) - not hardcoded
    // names, so this stays correct if user_create() adds more later.
    int users_i = 0;
    while (users_i < MAX_USERS) {
        if (g_users[users_i].used) {
            char home_path[64];
            int p = 0;
            const char* prefix = "users/";
            while (prefix[p] != '\0') {
                home_path[p] = prefix[p];
                p = p + 1;
            }
            int q = 0;
            while (g_users[users_i].username[q] != '\0') {
                home_path[p] = g_users[users_i].username[q];
                p = p + 1;
                q = q + 1;
            }
            home_path[p] = '\0';
            fs_create_dir(home_path);
        }
        users_i = users_i + 1;
    }

    // Faza I point 6, item 15: a real, separate hand-written FAT32
    // driver (kernel/fs/fat32), on its own logical block device
    // (kernel/fs/blockdev's BLOCKDEV_FAT32 - real ATA drive 1/slave, or
    // NVMe namespace 2 if a real NVMe controller was found above) -
    // proves the VFS backend dispatch is genuinely pluggable, not
    // hardcoded to MiniFS.
    fat32_init();
    vfs_mount("/fat32", BACKEND_FAT32);

    // Faza I point 6: a hand-written ext2 driver (kernel/fs/ext2) on the
    // third logical block device (BLOCKDEV_EXT2 - ATA secondary master,
    // or NVMe namespace 3). Mounted only if a real ext2 volume is there:
    // unlike the always-present system disk, it's optional.
    if (ext2_init()) {
        vfs_mount("/ext2", BACKEND_EXT2);
        serial_print(ext2_writable() ? "ext2: mounted /ext2 read-write\n" : "ext2: mounted /ext2 read-only\n");
    } else {
        serial_print("ext2: no volume\n");
    }

    // Faza I point 11: the system services. Registered here (the images
    // are compiled in), started by init - the first userspace process -
    // through the service manager, which restarts any that exit or crash.
    // "time" drives the CMOS RTC itself, so the service manager hands it
    // ports 0x70-0x71 as handle 1 on every (re)spawn.
    service_register("log", &g_log_service_prog_start, &g_log_service_prog_end, true);
    service_register("time", &g_time_service_prog_start, &g_time_service_prog_end, true);
    service_set_io_ports("time", 0x70, 0x71);
    service_register("net", &g_net_service_prog_start, &g_net_service_prog_end, true);
    // Registered (available to "service start helloservice"), not started.
    service_register("helloservice", &g_hello_service_prog_start, &g_hello_service_prog_end, true);

    uint64_t init_load_vaddr = randomize_load_vaddr(0x80000000);
    int init_index = spawn_process(&g_init_prog_start, &g_init_prog_end, init_load_vaddr, init_load_vaddr + 0x20000,
                                   false, NULL);
    process_set_name(init_index, "init");
    if (init_index >= 0) {
        g_processes[init_index].critical = true;
    }

    // Desktop shell: wallpaper + taskbar + launcher, runs forever from
    // boot (not shell-triggered like ring3prog.c's demos) - activates the
    // framebuffer/graphics mode unconditionally on every boot from here on.
    // Terminal/File Manager/Settings are no longer auto-spawned here - the
    // taskbar's own MENU dropdown launches them on demand via syscall 41
    // (kernel/syscall/syscall.c's gui_app_bounds()), so only the shell
    // itself needs to exist at boot.
    uint64_t desktop_shell_load_vaddr = randomize_load_vaddr(0x80000000);
    // Like every compiled-in GUI app (system.c's spawn_gui_app_index):
    // the growable main stack (kernel/mm/ustack/ustack.h).
    int desktop_index = spawn_process_with_stack(&g_desktop_shell_prog_start, &g_desktop_shell_prog_end,
                                                 desktop_shell_load_vaddr, SPAWN_STACK_GROWABLE, 0, false, NULL);
    process_set_name(desktop_index, "desktop");
    if (desktop_index >= 0) {
        g_processes[desktop_index].critical = true;
    }

    __asm__ volatile("sti");

    serial_print("interrupts live\n");

    // Faza I point 1: start the other CPUs the MADT lists (needs the PIT
    // running - the APs' LAPIC timers are calibrated against it).
    int cpus = smp_init();
    serial_print("smp: cpus online=0x");
    serial_print_hex((uint64_t) cpus);
    serial_print("\n");
    print_prompt();

    for (;;) {
        cpu_idle_halt();  // hlt, without holding the big kernel lock meanwhile
        if (g_line_ready) {
            run_command();
            g_line_ready = false;
            g_line_len = 0;
            g_line_cursor = 0;
            // A full-screen `edit` session (shell/editor.c) has already
            // taken over the display by the time cmd_edit() returns here -
            // reprinting a prompt on top of it would stomp the freshly-
            // drawn editor screen. editor_save_and_exit() prints the next
            // real prompt itself once the screen is normal shell output's
            // to draw on again.
            if (!g_editor_active) {
                new_line();
                print_prompt();
            }
        }
    }
}
