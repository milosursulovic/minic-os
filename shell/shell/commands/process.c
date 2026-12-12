#include "process.h"
#include "../../../proc/demo/ring3prog/ring3prog_layout.h"
#include "../../../kernel/drivers/keyboard/keyboard.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/isr/isr.h"
#include "../../../kernel/syscall/syslat.h"
#include "../../../kernel/sched/task.h"
#include "../../../proc/process.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/channel/channel.h"
#include "../../../kernel/fs/vfs/vfs.h"
#include "../../../kernel/security/users/users.h"
#include "../../../kernel/security/exec_sign/exec_sign.h"
#include "../../../kernel/mm/frames/frames.h"
#include "../../../kernel/mm/heap/heap.h"
#include "../../../kernel/lib/rand.h"

#pragma GCC visibility push(hidden)
extern uint8_t g_test_prog_start;
extern uint8_t g_test_prog_end;
extern uint8_t g_ustack_test_prog_start;
extern uint8_t g_ustack_test_prog_end;
extern uint8_t g_fpu_test_prog_start;
extern uint8_t g_fpu_test_prog_end;
extern uint8_t g_rng_test_prog_start;
extern uint8_t g_rng_test_prog_end;
extern uint8_t g_crypto_test_prog_start;
extern uint8_t g_crypto_test_prog_end;
extern uint8_t g_tls_test_prog_start;
extern uint8_t g_tls_test_prog_end;
extern uint8_t g_net_test_prog_start;
extern uint8_t g_net_test_prog_end;
extern uint8_t g_gfx_test_prog_start;
extern uint8_t g_gfx_test_prog_end;
extern uint8_t g_browser_test_prog_start;
extern uint8_t g_browser_test_prog_end;
extern uint8_t g_app_test_prog_start;
extern uint8_t g_app_test_prog_end;
extern uint8_t g_wp_test_prog_start;
extern uint8_t g_wp_test_prog_end;
#pragma GCC visibility pop

void cmd_tasks(void) {
    vga_print("task1: 0x");
    serial_print("task1: 0x");
    print_hex(g_task1_ticks);
    vga_print(" task2: 0x");
    serial_print(" task2: 0x");
    print_hex(g_task2_ticks);
    vga_print(" task3: 0x");
    serial_print(" task3: 0x");
    print_hex(g_task3_ticks);
    vga_print(" task4: 0x");
    serial_print(" task4: 0x");
    print_hex(g_task4_ticks);
    vga_print(" ticks: 0x");
    serial_print(" ticks: 0x");
    print_hex(g_tick_count);
}

void cmd_procs(void) {
    vga_print("proc_a: 0x");
    serial_print("proc_a: 0x");
    print_hex((uint64_t) g_proc_a_value);
    vga_print(" @phys 0x");
    serial_print(" @phys 0x");
    print_hex(g_proc_a_phys);
    vga_print(" proc_b: 0x");
    serial_print(" proc_b: 0x");
    print_hex((uint64_t) g_proc_b_value);
    vga_print(" @phys 0x");
    serial_print(" @phys 0x");
    print_hex(g_proc_b_phys);
}

void cmd_chan(void) {
    vga_print("receiver got: 0x");
    serial_print("receiver got: 0x");
    print_hex((uint64_t) g_receiver_got_message);
    vga_print(" value=0x");
    serial_print(" value=0x");
    print_hex(g_receiver_value);
}

void cmd_send(void) {
    bool ok = channel_send(g_channel_demo, 0xC0FFEE1234);
    if (!ok) {
        vga_print("send failed - channel full");
        serial_print("send failed - channel full");
        return;
    }
    vga_print("sent 0xc0ffee1234");
    serial_print("sent 0xc0ffee1234");
}

void cmd_ps(void) {
    vga_print("processes: 0x");
    serial_print("processes: 0x");
    print_hex((uint64_t) g_process_count);
    int i = 0;
    while (i < g_process_count) {
        vga_print(" proc");
        serial_print(" proc");
        print_hex((uint64_t) i);
        vga_print(" task=0x");
        serial_print(" task=0x");
        print_hex((uint64_t) g_processes[i].task_index);
        vga_print(" cr3=0x");
        serial_print(" cr3=0x");
        print_hex(g_processes[i].cr3);
        vga_print(" entry=0x");
        serial_print(" entry=0x");
        print_hex(g_tasks[g_processes[i].task_index].ring3_entry_vaddr);
        vga_print(" exited=0x");
        serial_print(" exited=0x");
        print_hex((uint64_t) !g_processes[i].used);
        i = i + 1;
    }
}

void cmd_objs(void) {
    vga_print("objects: 0x");
    serial_print("objects: 0x");
    print_hex((uint64_t) g_object_count);
    if (g_object_count > 0) {
        vga_print(" obj0 type=0x");
        serial_print(" obj0 type=0x");
        print_hex((uint64_t) g_objects[0].type);
        vga_print(" data_index=0x");
        serial_print(" data_index=0x");
        print_hex((uint64_t) g_objects[0].data_index);
    }
    // Handles in use per live process (of HANDLES_PER_PROCESS each) - a
    // count that keeps growing with use is a handle leak.
    for (int p = 0; p < MAX_PROCESSES; p++) {
        if (!g_processes[p].used) {
            continue;
        }
        int used = 0;
        for (int h = 0; h < HANDLES_PER_PROCESS; h++) {
            used += g_handle_tables[p][h].used ? 1 : 0;
        }
        vga_print("\nhandles: ");
        serial_print("\nhandles: ");
        vga_print(g_processes[p].name);
        serial_print(g_processes[p].name);
        vga_print("=");
        serial_print("=");
        print_decimal((uint64_t) used);
    }
}

// Faza I point 14, item 17: spawn_process_from_path() now refuses
// anything that doesn't carry a valid kernel/security/exec_sign/
// signature - self-sign this one builtin demo blob in-kernel (reusing
// the exact same exec_sign_produce()/hmac_sha256() the kernel's own
// verifier uses, no host tool needed for this path) so the existing
// install-then-spawn shell demo keeps working end-to-end through the
// new verification gate.
#define INSTALL_SIGN_BUF_SIZE (512 * 1024)  // room for the ring3prog demo blob, signed
static uint8_t g_install_sign_buf[INSTALL_SIGN_BUF_SIZE];

void cmd_install(void) {
    uint32_t len = (uint32_t) ((uint64_t) &g_test_prog_end - (uint64_t) &g_test_prog_start);
    if (sizeof(exec_sign_header) + (uint64_t) len > INSTALL_SIGN_BUF_SIZE) {
        vga_print("install failed - blob too large to sign");
        serial_print("install failed - blob too large to sign");
        return;
    }
    exec_sign_header header;
    exec_sign_produce(&g_test_prog_start, len, &header);
    uint8_t* dst = &g_install_sign_buf[0];
    uint32_t i = 0;
    while (i < sizeof(exec_sign_header)) {
        dst[i] = ((uint8_t*) &header)[i];
        i = i + 1;
    }
    uint32_t j = 0;
    while (j < len) {
        dst[sizeof(exec_sign_header) + j] = (&g_test_prog_start)[j];
        j = j + 1;
    }
    uint32_t signed_len = (uint32_t) sizeof(exec_sign_header) + len;
    bool ok = vfs_write("/system/testprog.bin", dst, signed_len, 0);  // shell acts as root
    if (!ok) {
        vga_print("install failed");
        serial_print("install failed");
        return;
    }
    vga_print("installed /system/testprog.bin, 0x");
    serial_print("installed /system/testprog.bin, 0x");
    print_hex((uint64_t) signed_len);
    vga_print(" bytes (signed)");
    serial_print(" bytes (signed)");
}

void cmd_spawn(void) {
    int idx = spawn_process_from_path("/system/testprog.bin", RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR, 1);
    if (idx < 0) {
        vga_print("spawn failed");
        serial_print("spawn failed");
        return;
    }
    vga_print("spawned process 0x");
    serial_print("spawned process 0x");
    print_hex((uint64_t) idx);
}

// Real user-account table (Faza I point 14, kernel/security/users/) -
// lists every registered account, same introspection precedent as
// commands/hardware.c's cmd_devices/commands/service.c's cmd_service.
void cmd_users(void) {
    int i = 0;
    while (i < g_user_count) {
        vga_print(g_users[i].username);
        serial_print(g_users[i].username);
        vga_print(" uid=0x");
        serial_print(" uid=0x");
        print_hex((uint64_t) g_users[i].uid);
        vga_print(" gid=0x");
        serial_print(" gid=0x");
        print_hex((uint64_t) g_users[i].primary_gid);
        vga_print("  ");
        serial_print("  ");
        i = i + 1;
    }
}

// Faza I point 14: the same demo blob signed as SGN2 with an app
// manifest (kernel/security/manifest/manifest.h) granting file access
// under /temp and nothing else. `installm tamper` flips one manifest byte
// AFTER signing (the HMAC must catch it); `installm bad` signs a manifest
// with an unknown permission (the parser must refuse it). spawnm runs it.
static const char MANIFEST_OK[] = "name: testprog\npermission: files /temp\n";
static const char MANIFEST_BAD[] = "name: testprog\npermission: everything\n";

void cmd_installm(void) {
    const char* arg = g_line_buffer[8] == ' ' ? &g_line_buffer[9] : "";
    bool tamper = streq(arg, "tamper");
    const char* manifest = streq(arg, "bad") ? MANIFEST_BAD : MANIFEST_OK;
    uint32_t mlen = (uint32_t) strlen_(manifest);
    uint32_t len = (uint32_t) ((uint64_t) &g_test_prog_end - (uint64_t) &g_test_prog_start);
    uint32_t header_len = (uint32_t) sizeof(exec_sign_header_v2);
    if ((uint64_t) header_len + mlen + len > INSTALL_SIGN_BUF_SIZE) {
        vga_print("installm failed - blob too large to sign");
        serial_print("installm failed - blob too large to sign");
        return;
    }
    uint8_t* dst = &g_install_sign_buf[0];
    uint32_t i = 0;
    while (i < mlen) {
        dst[header_len + i] = (uint8_t) manifest[i];
        i = i + 1;
    }
    i = 0;
    while (i < len) {
        dst[header_len + mlen + i] = (&g_test_prog_start)[i];
        i = i + 1;
    }
    exec_sign_finalize_v2(dst, mlen, len);
    if (tamper) {
        // "files /temp" -> "files /tem/" would still be refused by the
        // parser; make it a VALID wider grant instead, so only the HMAC
        // can be what stops it: "/temp" -> "/" plus spaces.
        uint32_t k = header_len;
        while (k + 5 < header_len + mlen) {
            if (dst[k] == '/' && dst[k + 1] == 't' && dst[k + 2] == 'e') {
                dst[k + 1] = ' '; dst[k + 2] = ' '; dst[k + 3] = ' '; dst[k + 4] = ' ';
                break;
            }
            k = k + 1;
        }
    }
    vfs_delete("/system/testprogm.bin", 0);  // MiniFS is write-once per name - replace, don't fail
    bool ok = vfs_write("/system/testprogm.bin", dst, header_len + mlen + len, 0);
    vga_print(ok ? "installed /system/testprogm.bin (SGN2 + manifest)" : "installm failed");
    serial_print(ok ? "installed /system/testprogm.bin (SGN2 + manifest)" : "installm failed");
}

void cmd_spawnm(void) {
    int idx = spawn_process_from_path("/system/testprogm.bin", RING3PROG_LOAD_VADDR, RING3PROG_STACK_VADDR, 1);
    vga_print("spawnm result=0x");
    serial_print("spawnm result=0x");
    print_hex((uint64_t) (int64_t) idx);
}

// ustacktest [main|thread] - runs proc/demo/ustack_test with the growable
// main stack (kernel/mm/ustack/ustack.h), USTACK_MODE = the argument, and
// waits for it to end. The program prints its own checks; this prints
// the free frame count before the spawn and after the exit, which must
// match: its stacks went with its address space.
// Runs a test program built into the kernel with a growable main stack
// and env_key=mode, waits for it to exit (up to max_ticks) and reports
// that plus the free frame count before/after - its own checks are the
// lines it prints itself.
// manifest: NULL for an unrestricted test program, else it runs sandboxed
// to exactly what the manifest grants.
static void run_test_program_for(uint8_t* start, uint8_t* end, const char* name, const char* env_key, const char* mode,
                                 const app_manifest* manifest, uint64_t max_ticks) {
    uint32_t frames_before = g_free_frame_count;
    uint64_t heap_before = heap_free_bytes();
    int index = spawn_process_with_stack(start, end, randomize_load_vaddr(0x80000000), SPAWN_STACK_GROWABLE, 0,
                                         manifest != NULL, manifest);
    if (index < 0) {
        vga_print(name);
        serial_print(name);
        vga_print(": spawn failed\n");
        serial_print(": spawn failed\n");
        return;
    }
    process_set_name(index, name);
    // Set before it can ask: it needs the kernel lock for that, which this
    // shell holds until it yields below.
    env_set(index, env_key, mode);
    uint64_t begin = g_tick_count;
    while (g_processes[index].used && g_tick_count - begin < max_ticks) {
        yield();
    }
    vga_print(name);
    serial_print(name);
    vga_print(": exited=0x");
    serial_print(": exited=0x");
    print_hex((uint64_t) !g_processes[index].used);
    vga_print(" free frames before=0x");
    serial_print(" free frames before=0x");
    print_hex(frames_before);
    vga_print(" after=0x");
    serial_print(" after=0x");
    print_hex(g_free_frame_count);
    vga_print(" heap free before=0x");
    serial_print(" heap free before=0x");
    print_hex(heap_before);
    vga_print(" after=0x");
    serial_print(" after=0x");
    print_hex(heap_free_bytes());
    vga_print("\n");
    serial_print("\n");
}

static void run_test_program(uint8_t* start, uint8_t* end, const char* name, const char* env_key, const char* mode,
                             const app_manifest* manifest) {
    run_test_program_for(start, end, name, env_key, mode, manifest, 3000);
}

void cmd_ustacktest(const char* mode) {
    run_test_program(&g_ustack_test_prog_start, &g_ustack_test_prog_end, "ustacktest", "USTACK_MODE", mode, NULL);
}

void cmd_fputest(const char* mode) {
    run_test_program(&g_fpu_test_prog_start, &g_fpu_test_prog_end, "fputest", "FPU_MODE", mode, NULL);
}

void cmd_rngtest(void) {
    run_test_program(&g_rng_test_prog_start, &g_rng_test_prog_end, "rngtest", "RNG_MODE", "", NULL);
}

void cmd_cryptotest(void) {
    run_test_program(&g_crypto_test_prog_start, &g_crypto_test_prog_end, "cryptotest", "CRYPTO_MODE", "", NULL);
}

// A network round trip plus a full handshake: more time than the others.
void cmd_tlstest(const char* args) {
    run_test_program_for(&g_tls_test_prog_start, &g_tls_test_prog_end, "tlstest", "TLS_ARGS", args, NULL, 12000);
}

// Large downloads and parallel transfers: the longest wait of all.
void cmd_nettest(const char* args) {
    run_test_program_for(&g_net_test_prog_start, &g_net_test_prog_end, "nettest", "NET_ARGS", args, NULL, 60000);
}

// The Image Viewer and Archive Manager driven over their ports (they
// keep running afterwards, like any app opened from the File Manager).
void cmd_apptest(void) {
    run_test_program_for(&g_app_test_prog_start, &g_app_test_prog_end, "apptest", "APP_MODE", "", NULL, 6000);
}

// The browser driven over its port through a list of loads (the browser
// keeps running afterwards). Prints how long syscalls held a CPU during
// the run (kernel/syscall/syslat.h) - the browser plan's risk 3.
void cmd_browsertest(const char* args) {
    syslat_reset();
    run_test_program_for(&g_browser_test_prog_start, &g_browser_test_prog_end, "browsertest", "BROWSER_ARGS", args,
                         NULL, 120000);
    syslat_report();
}

void cmd_gfxtest_ring3(void) {
    run_test_program_for(&g_gfx_test_prog_start, &g_gfx_test_prog_end, "gfxtest", "GFX_MODE", "", NULL, 6000);
}

void cmd_wptest(const char* mode) {
    if (streq(mode, "sb")) {
        // Two files one path byte apart; the manifest allows only the first.
        vfs_write("/temp/a", (uint8_t*) "allowed", 7, 0);
        vfs_write("/temp/b", (uint8_t*) "secret", 6, 0);
        const char* text = "name: wptest\npermission: files /temp/a\n";
        app_manifest manifest;
        if (!manifest_parse((const uint8_t*) text, (uint32_t) strlen_(text), &manifest)) {
            serial_print("wptest: manifest rejected\n");
            return;
        }
        run_test_program(&g_wp_test_prog_start, &g_wp_test_prog_end, "wptest", "WP_MODE", mode, &manifest);
        return;
    }
    run_test_program(&g_wp_test_prog_start, &g_wp_test_prog_end, "wptest", "WP_MODE", mode, NULL);
}
