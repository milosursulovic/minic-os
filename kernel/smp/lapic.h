#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written local APIC (xAPIC, MMIO) access for SMP (Faza I point 1).
// The LAPIC's registers are at the same physical address on every CPU
// (the MADT's lapic_address), each CPU seeing its own - mapped once into
// the shared kernel region, so one mapping serves all CPUs and every
// address space.

#define LAPIC_TIMER_VECTOR 0x40
#define LAPIC_SYNC_VECTOR 0xF0
#define LAPIC_SPURIOUS_VECTOR 0xFF

bool lapic_map(uint64_t phys);
// Software-enables this CPU's LAPIC (spurious vector register).
void lapic_enable(void);
uint8_t lapic_id(void);
void lapic_eoi(void);
// INIT / STARTUP IPIs for AP bring-up; `page` is the 4KB-aligned
// real-mode start address >> 12.
void lapic_send_init(uint8_t apic_id);
void lapic_send_startup(uint8_t apic_id, uint8_t page);
void lapic_send_ipi(uint8_t apic_id, uint8_t vector);
// Periodic timer at `initial_count` ticks (divide-by-16), vector
// LAPIC_TIMER_VECTOR.
void lapic_timer_periodic(uint32_t initial_count);
// One-shot countdown from 0xFFFFFFFF, for calibration.
void lapic_timer_start_calibration(void);
uint32_t lapic_timer_elapsed(void);
void lapic_timer_stop(void);

#pragma GCC visibility pop
