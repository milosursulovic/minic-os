// Platform inspection commands (Faza I point 9): `acpi` dumps what
// kernel/drivers/acpi decoded from the firmware's tables.

#include "platform.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/drivers/acpi/acpi.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/smp/smp.h"
#include "../../../kernel/sched/task.h"
#include "../../../kernel/isr/isr.h"

static void out(const char* s) {
    serial_print(s);
    vga_print(s);
}

static void out_hex(const char* label, uint64_t value) {
    out(label);
    out("0x");
    print_hex(value);
}

void cmd_acpi(void) {
    if (!g_acpi.present) {
        out("acpi: no valid RSDP found\n");
        return;
    }
    out("acpi: oem=");
    out(g_acpi.oem_id);
    out_hex(" rsdp_rev=", g_acpi.rsdp_revision);
    out(g_acpi.use_xsdt ? " root=XSDT" : " root=RSDT");
    out_hex(" tables=", (uint64_t) g_acpi.table_count);
    out("\n");
    int i = 0;
    while (i < g_acpi.table_count) {
        acpi_table_info* t = &g_acpi.tables[i];
        out("acpi: table ");
        out(t->signature);
        out_hex(" at=", t->phys);
        out_hex(" len=", t->length);
        out_hex(" rev=", t->revision);
        out("\n");
        i = i + 1;
    }
    out_hex("acpi: lapic=", g_acpi.lapic_address);
    out_hex(" pic8259=", g_acpi.has_8259);
    out_hex(" cpus=", (uint64_t) g_acpi.cpu_count);
    out("\n");
    i = 0;
    while (i < g_acpi.cpu_count) {
        out_hex("acpi: cpu processor_id=", g_acpi.cpus[i].processor_id);
        out_hex(" apic_id=", g_acpi.cpus[i].apic_id);
        out_hex(" enabled=", g_acpi.cpus[i].enabled);
        out("\n");
        i = i + 1;
    }
    i = 0;
    while (i < g_acpi.ioapic_count) {
        out_hex("acpi: ioapic id=", g_acpi.ioapics[i].id);
        out_hex(" address=", g_acpi.ioapics[i].address);
        out_hex(" gsi_base=", g_acpi.ioapics[i].gsi_base);
        out("\n");
        i = i + 1;
    }
    i = 0;
    while (i < g_acpi.override_count) {
        out_hex("acpi: irq override source=", g_acpi.overrides[i].source);
        out_hex(" gsi=", g_acpi.overrides[i].gsi);
        out_hex(" flags=", g_acpi.overrides[i].flags);
        out("\n");
        i = i + 1;
    }
    out_hex("acpi: pm1a_cnt=", g_acpi.pm1a_control);
    out_hex(" pm1b_cnt=", g_acpi.pm1b_control);
    out_hex(" smi_cmd=", g_acpi.smi_command);
    out_hex(" acpi_enable=", g_acpi.acpi_enable_value);
    out_hex(" sci_irq=", g_acpi.sci_irq);
    out_hex(" century_reg=", g_acpi.century_register);
    out("\n");
    out_hex("acpi: s5 found=", g_acpi.have_s5);
    out_hex(" slp_typ_a=", g_acpi.s5_type_a);
    out_hex(" slp_typ_b=", g_acpi.s5_type_b);
    out_hex(" reset_reg=", g_acpi.reset_supported);
    out_hex(" reset_port=", g_acpi.reset_port);
    out_hex(" reset_value=", g_acpi.reset_value);
    out("\n");
}

// Per-CPU scheduler state (kernel/smp): which CPUs are online, what each
// is running right now, and how many of its own timer ticks it took.
void cmd_smp(void) {
    out_hex("smp: cpus=", (uint64_t) g_cpu_count);
    out_hex(" mask=", g_online_cpu_mask);
    out("\n");
    int i = 0;
    while (i < MAX_CPUS) {
        cpu_state* c = &g_cpus[i];
        if (c->online) {
            out_hex("smp: cpu ", (uint64_t) i);
            out_hex(" apic=", c->apic_id);
            out_hex(" task=", (uint64_t) (int64_t) c->current_task);
            out_hex(" idle_task=", (uint64_t) (int64_t) c->idle_task);
            out_hex(" lapic_ticks=", c->timer_ticks);
            out_hex(" idle_ticks=", c->idle_ticks);
            out("\n");
        }
        i = i + 1;
    }
    // Every live task: where it may run, where it is, and the timer
    // ticks it has used - shows what keeps a CPU busy.
    int t = 0;
    while (t < g_task_count) {
        task* k = &g_tasks[t];
        if (k->used) {
            out_hex("smp: task ", (uint64_t) t);
            out_hex(" proc=", (uint64_t) (int64_t) k->process_index);
            out_hex(" affinity=", k->affinity & g_online_cpu_mask);
            out_hex(" on_cpu=", (uint64_t) (int64_t) k->on_cpu);
            out_hex(" blocked=", k->blocked);
            out_hex(" ticks_run=", k->ticks_run);
            out("\n");
        }
        t = t + 1;
    }
}

// The shell (task 0) blocking while nothing else may run on CPU 0: every
// other runnable task CPU 0 could pick is parked on a flag, the shell
// sleeps IDLETEST_TICKS, then releases them. The sleep must last the full
// time (before CPU 0 had an idle task, yield() handed the CPU straight
// back to the blocked shell and the sleep ended at once) and CPU 0's idle
// task must have taken the ticks in between.
#define IDLETEST_TICKS 50
static volatile bool g_idletest_release;

void cmd_idletest(void) {
    int idle = g_cpus[0].idle_task;
    if (idle < 0) {
        out("idletest: FAIL no idle task on cpu 0\n");
        return;
    }
    uint64_t flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(flags) : : "memory");
    g_idletest_release = false;
    int parked = 0;
    int t = 0;
    while (t < g_task_count) {
        task* k = &g_tasks[t];
        if (t != g_current_task && k->used && !k->blocked && !k->is_idle && (k->affinity & 1) != 0 && k->on_cpu < 0) {
            k->blocked = true;
            k->waiting_on = (bool*) &g_idletest_release;
            parked = parked + 1;
        }
        t = t + 1;
    }
    uint64_t idle_before = g_tasks[idle].ticks_run;
    uint64_t start = g_tick_count;
    __asm__ volatile("push %0\n\tpopfq" : : "r"(flags) : "memory", "cc");
    sleep_ticks(IDLETEST_TICKS);
    uint64_t slept = g_tick_count - start;
    uint64_t idle_ran = g_tasks[idle].ticks_run - idle_before;
    g_idletest_release = true;
    yield();
    out_hex("idletest: parked=", (uint64_t) parked);
    out_hex(" slept=", slept);
    out_hex(" want>=", IDLETEST_TICKS);
    out_hex(" idle_ticks_run=", idle_ran);
    out(slept >= IDLETEST_TICKS && idle_ran > 0 ? " ok\n" : " FAIL\n");
}

#include "../../../kernel/gfx/desktop_ipc/desktop_ipc.h"

// The system clipboard as the kernel sees it (Faza II point 27) - shows
// that what one app copied is there for everyone else.
void cmd_clipboard(void) {
    static uint8_t data[CLIPBOARD_MAX];
    uint32_t type = 0;
    int len = clipboard_get(&type, data, sizeof(data) - 1);
    out_hex("clipboard: seq=", clipboard_sequence());
    out_hex(" type=", type);
    out_hex(" len=", (uint64_t) (int64_t) len);
    out("\n");
    if (len > 0) {
        data[len < (int) sizeof(data) - 1 ? len : (int) sizeof(data) - 1] = 0;
        out("clipboard: ");
        out((const char*) data);
        out("\n");
    }
}

#include "../../../kernel/syscall/handlers/system.h"

// `launch <app_id>`: spawns a menu GUI app exactly the way the desktop's
// MENU does (syscall 41's spawn_gui_app_index()) - for scripted tests.
void cmd_launch(const char* arg) {
    int id = 0;
    bool any = false;
    while (*arg >= '0' && *arg <= '9') {
        id = id * 10 + (*arg - '0');
        arg++;
        any = true;
    }
    if (!any) {
        out("usage: launch <app_id>\n");
        return;
    }
    int process = spawn_gui_app_index(id);
    out_hex("launch: process=", (uint64_t) (int64_t) process);
    out("\n");
}

#include "../../../kernel/security/random/random.h"

// `rngdump <kb>`: that many KB from the kernel CSPRNG, hex to the serial
// port only (64 hex digits per "RNG " line) - for statistics on the host.
// Also reports which hardware sources the CPU offers.
void cmd_rngdump(const char* arg) {
    uint32_t kb = 0;
    while (*arg >= '0' && *arg <= '9') {
        kb = kb * 10 + (uint32_t) (*arg - '0');
        arg++;
    }
    if (kb == 0 || kb > 4096) {
        out("usage: rngdump <kb, 1-4096>\n");
        return;
    }
    out_hex("rngdump: rdrand=", random_has_rdrand());
    out_hex(" rdseed=", random_has_rdseed());
    out("\n");
    static const char digits[] = "0123456789abcdef";
    char line[4 + 64 + 2];
    line[0] = 'R';
    line[1] = 'N';
    line[2] = 'G';
    line[3] = ' ';
    line[68] = '\n';
    line[69] = '\0';
    for (uint32_t n = 0; n < kb * 32; n++) {
        uint8_t bytes[32];
        random_bytes(bytes, sizeof(bytes));
        for (int i = 0; i < 32; i++) {
            line[4 + 2 * i] = digits[bytes[i] >> 4];
            line[5 + 2 * i] = digits[bytes[i] & 15];
        }
        serial_print(line);
    }
    out("rngdump: done\n");
}
