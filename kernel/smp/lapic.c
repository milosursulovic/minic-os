// Local APIC register access - see lapic.h. Offsets per Intel SDM vol. 3
// ch. 11 (xAPIC mode).

#include "lapic.h"
#include "../mm/paging/paging.h"

static const uint64_t LAPIC_VADDR = 0x6A000000;

#define LAPIC_ID 0x020
#define LAPIC_EOI 0x0B0
#define LAPIC_SVR 0x0F0
#define LAPIC_ICR_LOW 0x300
#define LAPIC_ICR_HIGH 0x310
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_TIMER_INITIAL 0x380
#define LAPIC_TIMER_CURRENT 0x390
#define LAPIC_TIMER_DIVIDE 0x3E0

#define SVR_ENABLE (1u << 8)
#define ICR_DELIVERY_PENDING (1u << 12)
#define ICR_LEVEL_ASSERT (1u << 14)
#define ICR_INIT (5u << 8)
#define ICR_STARTUP (6u << 8)
#define LVT_MASKED (1u << 16)
#define LVT_PERIODIC (1u << 17)
#define DIVIDE_BY_16 0x3

static volatile uint32_t* reg(uint32_t offset) {
    return (volatile uint32_t*) (LAPIC_VADDR + offset);
}

bool lapic_map(uint64_t phys) {
    return map_page(LAPIC_VADDR, phys & ~0xFFFULL, 0x02 | 0x10 | PAGE_NX);  // RW, cache-disabled
}

void lapic_enable(void) {
    *reg(LAPIC_SVR) = SVR_ENABLE | LAPIC_SPURIOUS_VECTOR;
}

uint8_t lapic_id(void) {
    return (uint8_t) (*reg(LAPIC_ID) >> 24);
}

void lapic_eoi(void) {
    *reg(LAPIC_EOI) = 0;
}

static void wait_delivered(void) {
    uint32_t spins = 0;
    while ((*reg(LAPIC_ICR_LOW) & ICR_DELIVERY_PENDING) != 0 && spins < 1000000) {
        spins = spins + 1;
    }
}

static void send(uint8_t apic_id, uint32_t low) {
    *reg(LAPIC_ICR_HIGH) = (uint32_t) apic_id << 24;
    *reg(LAPIC_ICR_LOW) = low;  // writing the low half sends it
    wait_delivered();
}

void lapic_send_init(uint8_t apic_id) {
    send(apic_id, ICR_INIT | ICR_LEVEL_ASSERT);
}

void lapic_send_startup(uint8_t apic_id, uint8_t page) {
    send(apic_id, ICR_STARTUP | ICR_LEVEL_ASSERT | page);
}

void lapic_send_ipi(uint8_t apic_id, uint8_t vector) {
    send(apic_id, ICR_LEVEL_ASSERT | vector);  // fixed delivery
}

void lapic_timer_periodic(uint32_t initial_count) {
    *reg(LAPIC_TIMER_DIVIDE) = DIVIDE_BY_16;
    *reg(LAPIC_LVT_TIMER) = LVT_PERIODIC | LAPIC_TIMER_VECTOR;
    *reg(LAPIC_TIMER_INITIAL) = initial_count;
}

void lapic_timer_start_calibration(void) {
    *reg(LAPIC_TIMER_DIVIDE) = DIVIDE_BY_16;
    *reg(LAPIC_LVT_TIMER) = LVT_MASKED;
    *reg(LAPIC_TIMER_INITIAL) = 0xFFFFFFFF;
}

uint32_t lapic_timer_elapsed(void) {
    return 0xFFFFFFFF - *reg(LAPIC_TIMER_CURRENT);
}

void lapic_timer_stop(void) {
    *reg(LAPIC_TIMER_INITIAL) = 0;
    *reg(LAPIC_LVT_TIMER) = LVT_MASKED;
}
