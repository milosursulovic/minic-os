#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written ACPI table support (Faza I point 9 - the Platform branch
// of the device model). Finds the RSDP (multiboot2 ACPI tag, else the
// BIOS EBDA / 0xE0000-0xFFFFF scan), walks the XSDT/RSDT with every
// table's checksum verified, and decodes the tables this kernel uses:
//   MADT ("APIC") - CPUs (local APICs), I/O APICs, IRQ source overrides
//   FADT ("FACP") - PM1 control ports, SMI enable handshake, reset register
//   DSDT          - only the \_S5_ sleep-type package (a byte-pattern
//                   scan, not an AML interpreter - see acpi.c)
// The MADT data is what SMP bring-up (Faza I point 1) starts from.

#define ACPI_MAX_TABLES 32
#define ACPI_MAX_CPUS 16
#define ACPI_MAX_IOAPICS 4
#define ACPI_MAX_OVERRIDES 16

typedef struct {
    char signature[5];
    uint64_t phys;
    uint32_t length;
    uint8_t revision;
    char oem_id[7];
} acpi_table_info;

typedef struct {
    uint8_t processor_id;
    uint8_t apic_id;
    bool enabled;
} acpi_cpu;

typedef struct {
    uint8_t id;
    uint32_t address;
    uint32_t gsi_base;
} acpi_ioapic;

// Legacy ISA IRQ `source` is wired to global system interrupt `gsi`.
typedef struct {
    uint8_t source;
    uint32_t gsi;
    uint16_t flags;  // MPS INTI polarity (bits 0-1) / trigger mode (bits 2-3)
} acpi_override;

typedef struct {
    bool present;
    uint8_t rsdp_revision;
    char oem_id[7];
    bool use_xsdt;
    int table_count;
    acpi_table_info tables[ACPI_MAX_TABLES];

    // MADT
    bool have_madt;
    uint64_t lapic_address;
    bool has_8259;  // PCAT_COMPAT: legacy PICs present alongside the APICs
    int cpu_count;
    acpi_cpu cpus[ACPI_MAX_CPUS];
    int ioapic_count;
    acpi_ioapic ioapics[ACPI_MAX_IOAPICS];
    int override_count;
    acpi_override overrides[ACPI_MAX_OVERRIDES];

    // FADT
    bool have_fadt;
    uint32_t pm1a_control;
    uint32_t pm1b_control;
    uint32_t smi_command;
    uint8_t acpi_enable_value;
    uint16_t sci_irq;
    uint8_t century_register;
    bool reset_supported;      // FADT RESET_REG_SUP + an I/O-space reset register
    uint64_t reset_port;
    uint8_t reset_value;

    // DSDT \_S5_
    bool have_s5;
    uint8_t s5_type_a;
    uint8_t s5_type_b;
} acpi_info;

extern acpi_info g_acpi;

// Probes once at boot; false (g_acpi.present == false) if no valid RSDP.
bool acpi_init(void);
// Real S5 soft-off through PM1a/PM1b control. Returns only on failure.
void acpi_power_off(void);
// Writes the FADT reset register if the platform declares one. Returns
// only if it didn't take effect.
void acpi_reset(void);
// acpi_reset(), else the 8042 reset pulse. Never returns.
void power_reboot(void);

#pragma GCC visibility pop
