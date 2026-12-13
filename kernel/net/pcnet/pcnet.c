// Driver for AMD's PCnet-PCI II / PCnet-FAST III (Am79C970A / Am79C973,
// PCI 1022:2000) - VirtualBox's default "PCnet-FAST III" adapter, and QEMU's
// `-device pcnet`. Registers are I/O ports behind BAR0, used in 16-bit
// mode (WIO, the state after reset): the station address PROM at +0x00,
// then RDP/RAP/RESET/BDP. CSRs are read and written by putting their number
// in RAP and going through RDP, BCRs the same through BDP.
//
// Software style 2 (BCR20): 32-bit addresses in the initialization block
// and 16-byte descriptors, so the rings and buffers just have to sit below
// 4GB - every frame this kernel allocates does. Polled, like the e1000:
// every interrupt source is masked (CSR3) and IENA stays clear.

#include "pcnet.h"
#include "../../drivers/pci/pci.h"
#include "../../drivers/io/io.h"
#include "../../drivers/device_manager/device_manager.h"
#include "../../mm/frames/frames.h"

// Word I/O offsets.
#define PCNET_APROM 0x00
#define PCNET_RDP 0x10
#define PCNET_RAP 0x12
#define PCNET_RESET 0x14
#define PCNET_BDP 0x16

// CSR0 bits.
#define CSR0_INIT (1u << 0)
#define CSR0_STRT (1u << 1)
#define CSR0_STOP (1u << 2)
#define CSR0_TDMD (1u << 3)
#define CSR0_IDON (1u << 8)
// CSR3: the interrupt masks (MISSM, MERRM, RINTM, TINTM, IDONM).
#define CSR3_MASK_ALL 0x1F00u
// CSR4: pad short frames to 64 bytes on transmit (APAD_XMT), as the
// e1000's PSP does - the stack sends ARP and the like below 60 bytes.
#define CSR4_APAD_XMT (1u << 11)

// Descriptor bits (the upper half of their second dword).
#define DESC_OWN (1u << 31)
#define DESC_ERR (1u << 30)
#define DESC_STP (1u << 25)
#define DESC_ENP (1u << 24)

typedef struct {
    uint32_t addr;
    uint32_t flags;  // status (31:16), ones (15:12), -byte count (11:0)
    uint32_t misc;   // receive: message byte count (11:0)
    uint32_t user;
} pcnet_desc;

typedef struct {
    uint16_t mode;
    uint8_t rlen;  // log2 of the receive ring's length, in bits 7:4
    uint8_t tlen;  // the same for transmit
    uint8_t padr[6];
    uint16_t reserved;
    uint32_t ladrf[2];
    uint32_t rdra;
    uint32_t tdra;
} __attribute__((packed)) pcnet_init_block;

#define TX_COUNT (1u << PCNET_TX_RING_LOG2)
#define RX_COUNT (1u << PCNET_RX_RING_LOG2)

static uint16_t g_io;  // 0: no card
static uint8_t g_mac[6];
static volatile pcnet_desc* g_tx;
static volatile pcnet_desc* g_rx;
static uint8_t* g_tx_buffer;
static uint8_t* g_rx_buffers[RX_COUNT];
static uint32_t g_tx_next, g_rx_next;

static uint16_t csr_read(uint16_t n) {
    outw((uint16_t) (g_io + PCNET_RAP), n);
    return inw((uint16_t) (g_io + PCNET_RDP));
}

static void csr_write(uint16_t n, uint16_t v) {
    outw((uint16_t) (g_io + PCNET_RAP), n);
    outw((uint16_t) (g_io + PCNET_RDP), v);
}

static uint16_t bcr_read(uint16_t n) {
    outw((uint16_t) (g_io + PCNET_RAP), n);
    return inw((uint16_t) (g_io + PCNET_BDP));
}

static void bcr_write(uint16_t n, uint16_t v) {
    outw((uint16_t) (g_io + PCNET_RAP), n);
    outw((uint16_t) (g_io + PCNET_BDP), v);
}

// A buffer's byte count as the descriptors hold it: two's complement,
// bits 15:12 set.
static uint32_t bcnt(uint32_t len) {
    return 0xF000u | ((0u - len) & 0x0FFFu);
}

static bool find_card(uint8_t* bus_out, uint8_t* dev_out, uint8_t* fn_out) {
    for (uint32_t bus = 0; bus < 256; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            if (pci_config_read_word((uint8_t) bus, dev, 0, 0x00) == 0xFFFF) {
                continue;
            }
            bool multi = (pci_config_read_byte((uint8_t) bus, dev, 0, 0x0E) & 0x80) != 0;
            for (uint8_t fn = 0; fn < (multi ? 8 : 1); fn++) {
                if (pci_config_read_word((uint8_t) bus, dev, fn, 0x00) == 0x1022
                    && pci_config_read_word((uint8_t) bus, dev, fn, 0x02) == 0x2000) {
                    *bus_out = (uint8_t) bus;
                    *dev_out = dev;
                    *fn_out = fn;
                    return true;
                }
            }
        }
    }
    return false;
}

bool pcnet_init(void) {
    if (g_io != 0) {
        return true;
    }
    uint8_t bus, dev, fn;
    if (!find_card(&bus, &dev, &fn)) {
        return false;
    }
    uint32_t bar = pci_config_read_dword(bus, dev, fn, 0x10);
    if ((bar & 1u) == 0 || (bar & 0xFFFCu) == 0) {
        return false;  // not an I/O BAR
    }
    // I/O space and bus mastering (the card DMAs the rings and buffers).
    uint32_t command = pci_config_read_dword(bus, dev, fn, 0x04);
    pci_config_write_dword(bus, dev, fn, 0x04, command | 0x1u | 0x4u);
    uint16_t io = (uint16_t) (bar & 0xFFFCu);

    _Static_assert(RX_COUNT * 16 <= 4096 && 64 + TX_COUNT * 16 <= 4096, "each ring fits its frame");
    void* ring_frame = alloc_frame();  // the init block, then the transmit ring
    void* rx_frame = alloc_frame();    // the receive ring (4KB for 256)
    void* tx_frame = alloc_frame();
    if (ring_frame == NULL || rx_frame == NULL || tx_frame == NULL) {
        return false;
    }
    uint8_t* rings = (uint8_t*) ring_frame;
    pcnet_init_block* ib = (pcnet_init_block*) rings;
    g_tx = (volatile pcnet_desc*) (rings + 64);  // 16-byte aligned
    g_rx = (volatile pcnet_desc*) rx_frame;
    g_tx_buffer = (uint8_t*) tx_frame;
    for (uint32_t i = 0; i < RX_COUNT; i += 2) {
        uint8_t* frame = (uint8_t*) alloc_frame();
        if (frame == NULL) {
            return false;
        }
        g_rx_buffers[i] = frame;
        g_rx_buffers[i + 1] = frame + PCNET_BUFFER_SIZE;
    }

    g_io = io;
    // Reset (a read of RESET), then 32-bit structures (software style 2).
    (void) inw((uint16_t) (g_io + PCNET_RESET));
    for (volatile uint32_t spin = 0; spin < 10000; spin++) {
    }
    csr_write(0, CSR0_STOP);
    bcr_write(20, 2);
    for (uint32_t i = 0; i < 6; i++) {
        g_mac[i] = inb((uint16_t) (g_io + PCNET_APROM + i));
    }

    for (uint32_t i = 0; i < TX_COUNT; i++) {
        g_tx[i].addr = (uint32_t) (uint64_t) g_tx_buffer;
        g_tx[i].flags = 0;  // the driver's
        g_tx[i].misc = 0;
        g_tx[i].user = 0;
    }
    for (uint32_t i = 0; i < RX_COUNT; i++) {
        g_rx[i].addr = (uint32_t) (uint64_t) g_rx_buffers[i];
        g_rx[i].misc = 0;
        g_rx[i].user = 0;
        g_rx[i].flags = DESC_OWN | bcnt(PCNET_BUFFER_SIZE);  // the card's
    }
    g_tx_next = 0;
    g_rx_next = 0;
    // Every multicast frame accepted (the logical address filter all ones):
    // IPv6's neighbor discovery lives on multicast, as for the e1000's MPE.
    ib->mode = 0;
    ib->rlen = (uint8_t) (PCNET_RX_RING_LOG2 << 4);
    ib->tlen = (uint8_t) (PCNET_TX_RING_LOG2 << 4);
    for (uint32_t i = 0; i < 6; i++) {
        ib->padr[i] = g_mac[i];
    }
    ib->reserved = 0;
    ib->ladrf[0] = 0xFFFFFFFFu;
    ib->ladrf[1] = 0xFFFFFFFFu;
    ib->rdra = (uint32_t) (uint64_t) g_rx;
    ib->tdra = (uint32_t) (uint64_t) g_tx;
    __asm__ volatile("" : : : "memory");

    uint32_t ib_phys = (uint32_t) (uint64_t) ib;
    csr_write(1, (uint16_t) ib_phys);
    csr_write(2, (uint16_t) (ib_phys >> 16));
    csr_write(3, CSR3_MASK_ALL);
    csr_write(4, (uint16_t) (csr_read(4) | CSR4_APAD_XMT));
    csr_write(0, CSR0_INIT);
    bool done = false;
    for (uint32_t spins = 0; spins < 1000000 && !done; spins++) {
        done = (csr_read(0) & CSR0_IDON) != 0;
    }
    if (!done) {
        g_io = 0;
        return false;
    }
    csr_write(0, CSR0_IDON | CSR0_STRT);  // IDON is cleared by writing it
    device_manager_bind(pci_node_of(bus, dev, fn), "AMD PCnet NIC");
    return true;
}

bool pcnet_present(void) {
    return g_io != 0;
}

void pcnet_get_mac(uint8_t* mac_out) {
    for (uint32_t i = 0; i < 6; i++) {
        mac_out[i] = g_mac[i];
    }
}

// BCR4 is the LINK LED's register, its LEDOUT (bit 15) the link status
// with the default link-status LED function.
bool pcnet_link_up(void) {
    return g_io != 0 && (bcr_read(4) & 0x8000u) != 0;
}

uint32_t pcnet_csr0(void) {
    return g_io != 0 ? csr_read(0) : 0;
}

// One buffer, reused: waits (bounded) until the card has sent the frame.
bool pcnet_send(const uint8_t* data, uint16_t len) {
    if (g_io == 0 || len == 0 || len > 1518) {
        return false;
    }
    volatile pcnet_desc* d = &g_tx[g_tx_next];
    if (d->flags & DESC_OWN) {
        return false;  // the previous send never finished
    }
    for (uint32_t i = 0; i < len; i++) {
        g_tx_buffer[i] = data[i];
    }
    d->misc = 0;
    __asm__ volatile("" : : : "memory");
    d->flags = DESC_OWN | DESC_STP | DESC_ENP | bcnt(len);
    __asm__ volatile("" : : : "memory");
    g_tx_next = (g_tx_next + 1) % TX_COUNT;
    csr_write(0, CSR0_TDMD);
    for (uint32_t spins = 0; spins < 1000000; spins++) {
        uint32_t f = d->flags;
        if (!(f & DESC_OWN)) {
            return !(f & DESC_ERR);
        }
    }
    return false;
}

static uint16_t receive_spin(uint8_t* out, uint16_t max_len, uint32_t max_spins) {
    if (g_io == 0) {
        return 0;
    }
    for (uint32_t spins = 0; spins < max_spins; spins++) {
        volatile pcnet_desc* d = &g_rx[g_rx_next];
        uint32_t f = d->flags;
        if (f & DESC_OWN) {
            continue;
        }
        __asm__ volatile("" : : : "memory");
        // QEMU writes the whole descriptor front to back, so the status
        // word (OWN cleared) can land before the message count - which we
        // left 0 and a good frame never has: not done yet.
        if ((d->misc & 0x0FFFu) == 0 && !(f & DESC_ERR)) {
            continue;
        }
        // A whole frame in one buffer (it always fits 2KB) without errors;
        // anything else is dropped. The count includes the 4-byte FCS.
        uint32_t len = d->misc & 0x0FFFu;
        uint16_t got = 0;
        if ((f & (DESC_ERR | DESC_STP | DESC_ENP)) == (DESC_STP | DESC_ENP) && len > 4) {
            len -= 4;
            uint32_t copy = len < max_len ? len : max_len;
            const uint8_t* src = g_rx_buffers[g_rx_next];
            for (uint32_t i = 0; i < copy; i++) {
                out[i] = src[i];
            }
            got = (uint16_t) len;
        }
        d->misc = 0;
        __asm__ volatile("" : : : "memory");
        d->flags = DESC_OWN | bcnt(PCNET_BUFFER_SIZE);
        g_rx_next = (g_rx_next + 1) % RX_COUNT;
        if (got) {
            return got;
        }
    }
    return 0;
}

uint16_t pcnet_receive(uint8_t* out, uint16_t max_len) {
    return receive_spin(out, max_len, 20000);
}

uint16_t pcnet_try_receive(uint8_t* out, uint16_t max_len) {
    return receive_spin(out, max_len, 1);
}
