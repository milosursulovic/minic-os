// Hand-written ACPI table parsing (Faza I point 9) - see acpi.h.
//
// Layouts follow the ACPI spec; everything is little-endian and read
// byte-wise (tables are only byte-aligned). Table memory below 1GB is
// reached through the kernel's identity map; anything above is mapped
// read-only into a small window at ACPI_WINDOW_VADDR.

#include "acpi.h"
#include "../io/io.h"
#include "../../mm/frames/frames.h"
#include "../../mm/paging/paging.h"

acpi_info g_acpi;

#define IDENTITY_LIMIT 0x40000000ULL  // the boot-time identity map covers the low 1GB
static const uint64_t ACPI_WINDOW_VADDR = 0x68000000;
#define ACPI_WINDOW_PAGES 256

#define MULTIBOOT2_TAG_TYPE_ACPI_OLD 14
#define MULTIBOOT2_TAG_TYPE_ACPI_NEW 15

#define SDT_HEADER_LEN 36

#define PM1_SCI_EN 0x0001
#define PM1_SLP_TYP_SHIFT 10
#define PM1_SLP_TYP_MASK (7 << 10)
#define PM1_SLP_EN (1 << 13)
#define FADT_RESET_REG_SUP (1u << 10)
#define GAS_SPACE_IO 1

static uint32_t g_window_used;

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t) (p[0] | ((uint16_t) p[1] << 8));
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint64_t rd64(const uint8_t* p) {
    return (uint64_t) rd32(p) | ((uint64_t) rd32(&p[4]) << 32);
}

static bool bytes_equal(const uint8_t* p, const char* s, int n) {
    int i = 0;
    while (i < n) {
        if (p[i] != (uint8_t) s[i]) {
            return false;
        }
        i = i + 1;
    }
    return true;
}

static bool checksum_ok(const uint8_t* p, uint32_t len) {
    uint8_t sum = 0;
    uint32_t i = 0;
    while (i < len) {
        sum = (uint8_t) (sum + p[i]);
        i = i + 1;
    }
    return sum == 0;
}

// A pointer through which [phys, phys+len) can be read, or NULL.
static const uint8_t* phys_ptr(uint64_t phys, uint32_t len) {
    if (phys == 0) {
        return NULL;
    }
    if (phys + len <= IDENTITY_LIMIT) {
        return (const uint8_t*) phys;
    }
    uint64_t first = phys & ~0xFFFULL;
    uint64_t last = (phys + len - 1) & ~0xFFFULL;
    uint32_t pages = (uint32_t) ((last - first) / 4096 + 1);
    if (g_window_used + pages > ACPI_WINDOW_PAGES) {
        return NULL;
    }
    uint64_t vbase = ACPI_WINDOW_VADDR + (uint64_t) g_window_used * 4096;
    uint32_t i = 0;
    while (i < pages) {
        if (!map_page(vbase + (uint64_t) i * 4096, first + (uint64_t) i * 4096, PAGE_NX)) {
            return NULL;
        }
        i = i + 1;
    }
    g_window_used = g_window_used + pages;
    return (const uint8_t*) (vbase + (phys - first));
}

// A checksum-verified table at phys, or NULL.
static const uint8_t* map_table(uint64_t phys) {
    const uint8_t* header = phys_ptr(phys, SDT_HEADER_LEN);
    if (header == NULL) {
        return NULL;
    }
    uint32_t len = rd32(&header[4]);
    if (len < SDT_HEADER_LEN || len > 0x100000) {
        return NULL;
    }
    const uint8_t* table = phys_ptr(phys, len);
    if (table == NULL || !checksum_ok(table, len)) {
        return NULL;
    }
    return table;
}

static bool rsdp_valid(const uint8_t* p) {
    if (!bytes_equal(p, "RSD PTR ", 8) || !checksum_ok(p, 20)) {
        return false;
    }
    if (p[15] >= 2) {
        uint32_t len = rd32(&p[20]);
        return len >= 36 && len <= 4096 && checksum_ok(p, len);
    }
    return true;
}

static const uint8_t* scan_rsdp(uint64_t start, uint64_t len) {
    uint64_t at = start;
    while (at + 20 <= start + len) {
        const uint8_t* p = (const uint8_t*) at;
        if (rsdp_valid(p)) {
            return p;
        }
        at = at + 16;  // the RSDP is always 16-byte aligned
    }
    return NULL;
}

static const uint8_t* find_rsdp(void) {
    // UEFI boots have no BIOS areas to scan - GRUB hands the RSDP over
    // as a multiboot2 tag instead (a copy, inside the tag itself).
    if (g_multiboot_magic == MULTIBOOT2_BOOTLOADER_MAGIC && g_multiboot_info_ptr != 0) {
        multiboot2_info* mb2 = (multiboot2_info*) ((uint64_t) g_multiboot_info_ptr);
        multiboot2_tag* tag = (multiboot2_tag*) ((uint64_t) mb2 + sizeof(multiboot2_info));
        const uint8_t* best = NULL;
        while (tag->type != MULTIBOOT2_TAG_TYPE_END) {
            if (tag->type == MULTIBOOT2_TAG_TYPE_ACPI_NEW || tag->type == MULTIBOOT2_TAG_TYPE_ACPI_OLD) {
                const uint8_t* p = (const uint8_t*) tag + 8;
                if (rsdp_valid(p) && (best == NULL || tag->type == MULTIBOOT2_TAG_TYPE_ACPI_NEW)) {
                    best = p;
                }
            }
            tag = multiboot2_next_tag(tag);
        }
        if (best != NULL) {
            return best;
        }
    }
    // BIOS: first 1KB of the EBDA (segment at 0x40E), then 0xE0000-0xFFFFF.
    uint64_t ebda = (uint64_t) (*(const uint16_t*) 0x40E) << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000) {
        const uint8_t* p = scan_rsdp(ebda, 1024);
        if (p != NULL) {
            return p;
        }
    }
    return scan_rsdp(0xE0000, 0x20000);
}

static void record_table(uint64_t phys, const uint8_t* t) {
    if (g_acpi.table_count >= ACPI_MAX_TABLES) {
        return;
    }
    acpi_table_info* info = &g_acpi.tables[g_acpi.table_count];
    int i = 0;
    while (i < 4) {
        info->signature[i] = (char) t[i];
        i = i + 1;
    }
    info->signature[4] = '\0';
    i = 0;
    while (i < 6) {
        info->oem_id[i] = (char) t[10 + i];
        i = i + 1;
    }
    info->oem_id[6] = '\0';
    info->phys = phys;
    info->length = rd32(&t[4]);
    info->revision = t[8];
    g_acpi.table_count = g_acpi.table_count + 1;
}

static void parse_madt(const uint8_t* t) {
    uint32_t len = rd32(&t[4]);
    g_acpi.have_madt = true;
    g_acpi.lapic_address = rd32(&t[36]);
    g_acpi.has_8259 = (rd32(&t[40]) & 1) != 0;
    uint32_t at = 44;
    while (at + 2 <= len) {
        uint8_t type = t[at];
        uint8_t entry_len = t[at + 1];
        if (entry_len < 2 || at + entry_len > len) {
            break;  // malformed - stop rather than read past the table
        }
        const uint8_t* e = &t[at];
        if (type == 0 && entry_len >= 8 && g_acpi.cpu_count < ACPI_MAX_CPUS) {
            uint32_t flags = rd32(&e[4]);
            if ((flags & 3) != 0) {  // enabled, or online-capable
                acpi_cpu* cpu = &g_acpi.cpus[g_acpi.cpu_count];
                cpu->processor_id = e[2];
                cpu->apic_id = e[3];
                cpu->enabled = (flags & 1) != 0;
                g_acpi.cpu_count = g_acpi.cpu_count + 1;
            }
        } else if (type == 1 && entry_len >= 12 && g_acpi.ioapic_count < ACPI_MAX_IOAPICS) {
            acpi_ioapic* io = &g_acpi.ioapics[g_acpi.ioapic_count];
            io->id = e[2];
            io->address = rd32(&e[4]);
            io->gsi_base = rd32(&e[8]);
            g_acpi.ioapic_count = g_acpi.ioapic_count + 1;
        } else if (type == 2 && entry_len >= 10 && g_acpi.override_count < ACPI_MAX_OVERRIDES) {
            acpi_override* o = &g_acpi.overrides[g_acpi.override_count];
            o->source = e[3];
            o->gsi = rd32(&e[4]);
            o->flags = rd16(&e[8]);
            g_acpi.override_count = g_acpi.override_count + 1;
        } else if (type == 5 && entry_len >= 12) {
            g_acpi.lapic_address = rd64(&e[4]);
        }
        at = at + entry_len;
    }
}

// \_S5_ in the DSDT's AML: NameOp (0x08) "_S5_" PackageOp (0x12)
// PkgLength NumElements, then SLP_TYPa and SLP_TYPb as BytePrefix (0x0A)
// constants or ZeroOp/OneOp. Matching that exact encoding is how small
// kernels read it without an AML interpreter; firmware that computes
// _S5 with a method instead isn't covered (have_s5 stays false).
static void find_s5(const uint8_t* dsdt) {
    uint32_t len = rd32(&dsdt[4]);
    uint32_t at = SDT_HEADER_LEN;
    while (at + 4 < len) {
        if (bytes_equal(&dsdt[at], "_S5_", 4) && at >= 1
            && (dsdt[at - 1] == 0x08 || (at >= 2 && dsdt[at - 1] == '\\' && dsdt[at - 2] == 0x08))
            && at + 5 < len && dsdt[at + 4] == 0x12) {
            uint32_t p = at + 5;
            uint32_t pkg_len_bytes = (uint32_t) (dsdt[p] >> 6) + 1;
            p = p + pkg_len_bytes + 1;  // PkgLength, then NumElements
            uint8_t values[2];
            int v = 0;
            while (v < 2 && p < len) {
                if (dsdt[p] == 0x0A && p + 1 < len) {
                    values[v] = dsdt[p + 1];
                    p = p + 2;
                } else if (dsdt[p] == 0x00 || dsdt[p] == 0x01) {
                    values[v] = dsdt[p];
                    p = p + 1;
                } else {
                    return;  // not a constant - can't evaluate without AML
                }
                v = v + 1;
            }
            if (v == 2) {
                g_acpi.have_s5 = true;
                g_acpi.s5_type_a = values[0];
                g_acpi.s5_type_b = values[1];
            }
            return;
        }
        at = at + 1;
    }
}

static void parse_fadt(const uint8_t* t) {
    uint32_t len = rd32(&t[4]);
    if (len < 116) {
        return;
    }
    g_acpi.have_fadt = true;
    g_acpi.sci_irq = rd16(&t[46]);
    g_acpi.smi_command = rd32(&t[48]);
    g_acpi.acpi_enable_value = t[52];
    g_acpi.pm1a_control = rd32(&t[64]);
    g_acpi.pm1b_control = rd32(&t[68]);
    g_acpi.century_register = t[108];
    uint32_t flags = rd32(&t[112]);
    if (len >= 129 && (flags & FADT_RESET_REG_SUP) != 0 && t[116] == GAS_SPACE_IO) {
        g_acpi.reset_supported = true;
        g_acpi.reset_port = rd64(&t[120]);
        g_acpi.reset_value = t[128];
    }
    uint64_t dsdt_phys = rd32(&t[40]);
    if (len >= 148 && rd64(&t[140]) != 0) {
        dsdt_phys = rd64(&t[140]);  // X_DSDT wins when present
    }
    const uint8_t* dsdt = map_table(dsdt_phys);
    if (dsdt != NULL && bytes_equal(dsdt, "DSDT", 4)) {
        record_table(dsdt_phys, dsdt);
        find_s5(dsdt);
    }
}

bool acpi_init(void) {
    const uint8_t* rsdp = find_rsdp();
    if (rsdp == NULL) {
        return false;
    }
    g_acpi.rsdp_revision = rsdp[15];
    int i = 0;
    while (i < 6) {
        g_acpi.oem_id[i] = (char) rsdp[9 + i];
        i = i + 1;
    }
    g_acpi.oem_id[6] = '\0';

    uint64_t root_phys = rd32(&rsdp[16]);
    uint32_t entry_size = 4;
    if (rsdp[15] >= 2 && rd64(&rsdp[24]) != 0) {
        root_phys = rd64(&rsdp[24]);
        entry_size = 8;
        g_acpi.use_xsdt = true;
    }
    const uint8_t* root = map_table(root_phys);
    if (root == NULL || !bytes_equal(root, g_acpi.use_xsdt ? "XSDT" : "RSDT", 4)) {
        return false;
    }
    g_acpi.present = true;
    record_table(root_phys, root);

    uint32_t entries = (rd32(&root[4]) - SDT_HEADER_LEN) / entry_size;
    uint32_t e = 0;
    while (e < entries) {
        const uint8_t* slot = &root[SDT_HEADER_LEN + e * entry_size];
        uint64_t phys = entry_size == 8 ? rd64(slot) : rd32(slot);
        const uint8_t* t = map_table(phys);
        if (t != NULL) {  // a bad checksum just skips that one table
            record_table(phys, t);
            if (bytes_equal(t, "APIC", 4)) {
                parse_madt(t);
            } else if (bytes_equal(t, "FACP", 4)) {
                parse_fadt(t);
            }
        }
        e = e + 1;
    }
    return true;
}

void acpi_power_off(void) {
    if (!g_acpi.have_fadt || !g_acpi.have_s5 || g_acpi.pm1a_control == 0) {
        return;
    }
    uint16_t pm1a = (uint16_t) g_acpi.pm1a_control;
    // ACPI mode handshake: firmware still in legacy mode ignores PM1
    // writes until the OS asks for ACPI mode through SMI_CMD.
    if ((inw(pm1a) & PM1_SCI_EN) == 0 && g_acpi.smi_command != 0 && g_acpi.acpi_enable_value != 0) {
        outb((uint16_t) g_acpi.smi_command, g_acpi.acpi_enable_value);
        uint32_t spins = 0;
        while ((inw(pm1a) & PM1_SCI_EN) == 0 && spins < 3000000) {
            spins = spins + 1;
        }
    }
    uint16_t a = (uint16_t) ((inw(pm1a) & ~PM1_SLP_TYP_MASK) | ((g_acpi.s5_type_a & 7) << PM1_SLP_TYP_SHIFT));
    outw(pm1a, (uint16_t) (a | PM1_SLP_EN));
    if (g_acpi.pm1b_control != 0) {
        uint16_t pm1b = (uint16_t) g_acpi.pm1b_control;
        uint16_t b = (uint16_t) ((inw(pm1b) & ~PM1_SLP_TYP_MASK) | ((g_acpi.s5_type_b & 7) << PM1_SLP_TYP_SHIFT));
        outw(pm1b, (uint16_t) (b | PM1_SLP_EN));
    }
    uint32_t spins = 0;
    while (spins < 3000000) {
        spins = spins + 1;  // give the chipset time to cut power
    }
}

void acpi_reset(void) {
    if (!g_acpi.reset_supported || g_acpi.reset_port == 0 || g_acpi.reset_port > 0xFFFF) {
        return;
    }
    outb((uint16_t) g_acpi.reset_port, g_acpi.reset_value);
    uint32_t spins = 0;
    while (spins < 3000000) {
        spins = spins + 1;
    }
}

// Platform reset: the FADT reset register first, then the 8042 keyboard
// controller's CPU-reset pulse (drain its output buffer and wait for the
// input buffer to empty first - a command written mid-transaction is
// unreliable). Never returns.
void power_reboot(void) {
    acpi_reset();
    uint8_t status;
    do {
        status = inb(0x64);
        if (status & 1) {
            inb(0x60);
        }
    } while (status & 2);
    outb(0x64, 0xFE);
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}
