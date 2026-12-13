// Driver for the Intel 8254x (e1000) gigabit NICs: 82540EM, 82545EM and
// 82543GC - the three QEMU and VirtualBox emulate (and real boards had).
// Unlike every earlier driver, its registers are memory-mapped (MMIO),
// not port I/O: BAR0 gives a physical address that must be map_page()'d
// before use.

#include "e1000.h"
#include "../../drivers/pci/pci.h"
#include "../../drivers/device_manager/device_manager.h"
#include "../../mm/paging/paging.h"
#include "../../mm/frames/frames.h"

// Where the card is: found by a PCI scan (QEMU and VirtualBox both put the
// first NIC at 0:3.0, real machines anywhere).
static uint8_t g_bus, g_dev, g_fn;
static uint16_t g_device_id;

static const uint32_t E1000_REG_CTRL = 0x0000;
static const uint32_t E1000_REG_STATUS = 0x0008;
static const uint32_t E1000_REG_EERD = 0x0014;
static const uint32_t E1000_REG_IMC = 0x00D8;

// CTRL: ASDE (speed detection), SLU (set link up - without it a real card,
// and VirtualBox's, never brings the link up; QEMU doesn't care), and the
// bits a firmware may have left set that keep the link or MAC down.
static const uint32_t E1000_CTRL_LRST = 1u << 3;
static const uint32_t E1000_CTRL_ASDE = 1u << 5;
static const uint32_t E1000_CTRL_SLU = 1u << 6;
static const uint32_t E1000_CTRL_ILOS = 1u << 7;
static const uint32_t E1000_CTRL_VME = 1u << 30;
static const uint32_t E1000_CTRL_PHY_RST = 1u << 31;
static const uint32_t E1000_RAH_AV = 1u << 31;
static const uint32_t E1000_REG_RAL0 = 0x5400;
static const uint32_t E1000_REG_RAH0 = 0x5404;

// STATUS register bit 1 = Link Up.
static const uint32_t E1000_STATUS_LU = 0x2;

static const uint64_t E1000_MMIO_VADDR = 0x60000000;
static const uint64_t E1000_MMIO_PAGES = 8;

static uint64_t g_e1000_mmio_base;

uint32_t e1000_read_reg(uint32_t offset) {
    volatile uint32_t* reg = (volatile uint32_t*) (g_e1000_mmio_base + (uint64_t) offset);
    return *reg;
}

void e1000_write_reg(uint32_t offset, uint32_t value) {
    volatile uint32_t* reg = (volatile uint32_t*) (g_e1000_mmio_base + (uint64_t) offset);
    *reg = value;
}

static const uint8_t PCI_REG_COMMAND = 0x04;
static const uint32_t PCI_COMMAND_MEMORY_SPACE = 0x2;
static const uint32_t PCI_COMMAND_BUS_MASTER = 0x4;

static bool supported(uint16_t vendor, uint16_t device) {
    return vendor == 0x8086 && (device == 0x100E || device == 0x100F || device == 0x1004);
}

// The first supported card on any bus.
static bool find_card(void) {
    for (uint32_t bus = 0; bus < 256; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            uint16_t v0 = pci_config_read_word((uint8_t) bus, dev, 0, 0x00);
            if (v0 == 0xFFFF) {
                continue;
            }
            bool multi = (pci_config_read_byte((uint8_t) bus, dev, 0, 0x0E) & 0x80) != 0;
            for (uint8_t fn = 0; fn < (multi ? 8 : 1); fn++) {
                uint16_t v = pci_config_read_word((uint8_t) bus, dev, fn, 0x00);
                uint16_t d = pci_config_read_word((uint8_t) bus, dev, fn, 0x02);
                if (supported(v, d)) {
                    g_bus = (uint8_t) bus;
                    g_dev = dev;
                    g_fn = fn;
                    g_device_id = d;
                    return true;
                }
            }
        }
    }
    return false;
}

// One 16-bit EEPROM word through EERD (82540EM/82545EM; the 82543GC has no
// EERD - its MAC is always in RAL/RAH after reset). 0xFFFF on timeout.
static uint16_t eeprom_read(uint8_t addr) {
    e1000_write_reg(E1000_REG_EERD, ((uint32_t) addr << 8) | 1u);
    for (uint32_t spins = 0; spins < 100000; spins++) {
        uint32_t v = e1000_read_reg(E1000_REG_EERD);
        if (v & (1u << 4)) {
            return (uint16_t) (v >> 16);
        }
    }
    return 0xFFFF;
}

// Returns false rather than mapping garbage if no supported card is present.
bool e1000_init(void) {
    if (!find_card()) {
        return false;
    }

    uint32_t command = pci_config_read_dword(g_bus, g_dev, g_fn, PCI_REG_COMMAND);
    command = command | PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER;
    pci_config_write_dword(g_bus, g_dev, g_fn, PCI_REG_COMMAND, command);

    uint32_t mmio_phys = pci_read_bar0(g_bus, g_dev, g_fn);
    if (mmio_phys == 0) {
        return false;
    }

    uint64_t page = 0;
    while (page < E1000_MMIO_PAGES) {
        uint64_t vaddr = E1000_MMIO_VADDR + (page * 4096);
        uint64_t paddr = ((uint64_t) mmio_phys) + (page * 4096);
        if (!map_page(vaddr, paddr, 0x02 | PAGE_NX)) {  // device regs: writable, non-exec, kernel-only
            return false;
        }
        page = page + 1;
    }
    g_e1000_mmio_base = E1000_MMIO_VADDR;
    // Polled: no interrupts. Then the link up (it comes up on its own a
    // little later: auto-negotiation, or VirtualBox's link-up delay).
    e1000_write_reg(E1000_REG_IMC, 0xFFFFFFFFu);
    uint32_t ctrl = e1000_read_reg(E1000_REG_CTRL);
    ctrl |= E1000_CTRL_SLU | E1000_CTRL_ASDE;
    ctrl &= ~(E1000_CTRL_LRST | E1000_CTRL_ILOS | E1000_CTRL_VME | E1000_CTRL_PHY_RST);
    e1000_write_reg(E1000_REG_CTRL, ctrl);
    // The MAC: RAL0/RAH0 when the reset loaded them, else the EEPROM's.
    if (!(e1000_read_reg(E1000_REG_RAH0) & E1000_RAH_AV) && g_device_id != 0x1004) {
        uint16_t w0 = eeprom_read(0), w1 = eeprom_read(1), w2 = eeprom_read(2);
        e1000_write_reg(E1000_REG_RAL0, (uint32_t) w0 | ((uint32_t) w1 << 16));
        e1000_write_reg(E1000_REG_RAH0, (uint32_t) w2 | E1000_RAH_AV);
    }
    // Claims the PCI function pci_enumerate() already registered,
    // rather than a second entry for the same card.
    device_manager_bind(pci_node_of(g_bus, g_dev, g_fn), "Intel e1000 NIC");
    return true;
}

// RAL0/RAH0 are pre-loaded by the (emulated) EEPROM at power-on.
void e1000_get_mac(uint8_t* mac_out) {
    uint32_t low = e1000_read_reg(E1000_REG_RAL0);
    uint32_t high = e1000_read_reg(E1000_REG_RAH0);
    mac_out[0] = (uint8_t) (low & 0xFF);
    mac_out[1] = (uint8_t) ((low >> 8) & 0xFF);
    mac_out[2] = (uint8_t) ((low >> 16) & 0xFF);
    mac_out[3] = (uint8_t) ((low >> 24) & 0xFF);
    mac_out[4] = (uint8_t) (high & 0xFF);
    mac_out[5] = (uint8_t) ((high >> 8) & 0xFF);
}

bool e1000_present(void) {
    return g_e1000_mmio_base != 0;
}

bool e1000_link_up(void) {
    if (!e1000_present()) {
        return false;  // no registers mapped to ask
    }
    uint32_t status = e1000_read_reg(E1000_REG_STATUS);
    return (status & E1000_STATUS_LU) != 0;
}

// TX/RX descriptor rings: the driver hands the hardware pointers to buffers
// in RAM, and it DMAs to/from them directly. packed matches hardware's 16-byte layout.
typedef struct __attribute__((packed)) {
    uint64_t buffer_addr;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} tx_descriptor;

typedef struct __attribute__((packed)) {
    uint64_t buffer_addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} rx_descriptor;

static const uint32_t E1000_REG_TCTL = 0x0400;
static const uint32_t E1000_REG_TIPG = 0x0410;
static const uint32_t E1000_REG_TDBAL = 0x3800;
static const uint32_t E1000_REG_TDBAH = 0x3804;
static const uint32_t E1000_REG_TDLEN = 0x3808;
static const uint32_t E1000_REG_TDH = 0x3810;
static const uint32_t E1000_REG_TDT = 0x3818;

static const uint32_t E1000_REG_RCTL = 0x0100;
static const uint32_t E1000_REG_RDBAL = 0x2800;
static const uint32_t E1000_REG_RDBAH = 0x2804;
static const uint32_t E1000_REG_RDLEN = 0x2808;
static const uint32_t E1000_REG_RDH = 0x2810;
static const uint32_t E1000_REG_RDT = 0x2818;

// RS (report status) must be set or the hardware never sets DD and polling spins forever.
static const uint8_t TX_CMD_EOP = 0x01;
static const uint8_t TX_CMD_IFCS = 0x02;
static const uint8_t TX_CMD_RS = 0x08;
static const uint8_t TX_STATUS_DD = 0x01;

// Standard full-duplex config values from Intel's datasheet.
static const uint32_t E1000_TCTL_VALUE = 0x014000FA;
static const uint32_t E1000_TIPG_VALUE = 0x0060200A;
// Bit 4 (MPE, multicast promiscuous) added on top of the original
// 0x0400800A (Faza I point 10, networking-completion arc item 3: IPv6's
// Neighbor Discovery/Router Advertisement rely entirely on multicast
// destination addresses - without MPE the NIC hardware itself silently
// drops every one of those frames before the driver ever sees them, a
// real and easy-to-miss total-failure cause). UPE (bit 3, unicast
// promiscuous) was already set, broader than a correctly filtered
// receive path would strictly need - MPE matches that same already-
// permissive style rather than implementing Intel's real multicast hash
// filter table.
static const uint32_t E1000_RCTL_VALUE = 0x0400801A;

static tx_descriptor* g_tx_ring;
static uint32_t g_tx_tail;
static uint8_t* g_tx_buffer;

static rx_descriptor* g_rx_ring;
static uint8_t* g_rx_buffers[RX_RING_SIZE];

// Must run after e1000_init() - needs MMIO already mapped and bus-mastering enabled.
bool e1000_init_rings(void) {
    void* tx_ring_frame = alloc_frame();
    void* tx_buf_frame = alloc_frame();
    if (tx_ring_frame == NULL || tx_buf_frame == NULL) {
        return false;
    }
    g_tx_ring = (tx_descriptor*) tx_ring_frame;
    g_tx_buffer = (uint8_t*) tx_buf_frame;
    uint32_t i = 0;
    while (i < TX_RING_SIZE) {
        g_tx_ring[i].buffer_addr = 0;
        g_tx_ring[i].length = 0;
        g_tx_ring[i].cmd = 0;
        g_tx_ring[i].status = TX_STATUS_DD;   // every unused slot starts "done"
        i = i + 1;
    }
    g_tx_tail = 0;

    e1000_write_reg(E1000_REG_TDBAL, (uint32_t) ((uint64_t) tx_ring_frame));
    e1000_write_reg(E1000_REG_TDBAH, 0);
    e1000_write_reg(E1000_REG_TDLEN, TX_RING_SIZE * 16);
    e1000_write_reg(E1000_REG_TDH, 0);
    e1000_write_reg(E1000_REG_TDT, 0);
    e1000_write_reg(E1000_REG_TIPG, E1000_TIPG_VALUE);
    e1000_write_reg(E1000_REG_TCTL, E1000_TCTL_VALUE);

    void* rx_ring_frame = alloc_frame();
    if (rx_ring_frame == NULL) {
        return false;
    }
    g_rx_ring = (rx_descriptor*) rx_ring_frame;
    // RCTL.BSIZE = 2048: two receive buffers per 4KB frame. 256 of them
    // hold a full 64KB TCP window of 1514-byte frames several times over
    // - with the old 8, a burst of more than 8 frames between two polls
    // was dropped by the NIC itself.
    i = 0;
    while (i < RX_RING_SIZE) {
        uint8_t* frame = (uint8_t*) alloc_frame();
        if (frame == NULL) {
            return false;
        }
        for (uint32_t half = 0; half < 2; half++) {
            uint8_t* buf = frame + half * E1000_RX_BUFFER_SIZE;
            g_rx_buffers[i + half] = buf;
            g_rx_ring[i + half].buffer_addr = (uint64_t) buf;
            g_rx_ring[i + half].length = 0;
            g_rx_ring[i + half].status = 0;
        }
        i = i + 2;
    }

    e1000_write_reg(E1000_REG_RDBAL, (uint32_t) ((uint64_t) rx_ring_frame));
    e1000_write_reg(E1000_REG_RDBAH, 0);
    e1000_write_reg(E1000_REG_RDLEN, RX_RING_SIZE * 16);
    e1000_write_reg(E1000_REG_RDH, 0);
    e1000_write_reg(E1000_REG_RDT, RX_RING_SIZE - 1);  // all descriptors available to hardware
    e1000_write_reg(E1000_REG_RCTL, E1000_RCTL_VALUE);

    return true;
}

// Polls (bounded) for the descriptor's DD bit, the hardware's own completion signal.
bool e1000_send(uint8_t* data, uint16_t len) {
    uint32_t i = 0;
    while (i < (uint32_t) len) {
        g_tx_buffer[i] = data[i];
        i = i + 1;
    }

    uint32_t slot = g_tx_tail;
    g_tx_ring[slot].buffer_addr = (uint64_t) g_tx_buffer;
    g_tx_ring[slot].length = len;
    g_tx_ring[slot].cmd = TX_CMD_EOP | TX_CMD_IFCS | TX_CMD_RS;
    g_tx_ring[slot].status = 0;

    g_tx_tail = (slot + 1) % TX_RING_SIZE;
    e1000_write_reg(E1000_REG_TDT, g_tx_tail);

    uint32_t spins = 0;
    while (spins < 1000000) {
        if ((g_tx_ring[slot].status & TX_STATUS_DD) != 0) {
            return true;
        }
        spins = spins + 1;
    }
    return false;
}

// Short spin bound per call, since a real external reply takes wall-clock time
// a tight instruction spin can't reliably provide. Callers wanting to wait for
// a real reply should call this repeatedly against a tick-based timeout instead.
static uint32_t g_rx_head;

// One frame if the hardware has one ready - spins up to `spins` times
// waiting for it.
static uint16_t e1000_receive_spin(uint8_t* out, uint16_t max_len, uint32_t max_spins) {
    uint32_t spins = 0;
    while (spins < max_spins) {
        if ((g_rx_ring[g_rx_head].status & 0x01) != 0) {
            uint16_t len = g_rx_ring[g_rx_head].length;
            uint16_t copy_len = len;
            if (copy_len > max_len) {
                copy_len = max_len;
            }
            const uint8_t* src = g_rx_buffers[g_rx_head];
            uint16_t i = 0;
            while (i + 8 <= copy_len) {
                *(uint64_t*) (out + i) = *(const uint64_t*) (src + i);
                i = i + 8;
            }
            while (i < copy_len) {
                out[i] = src[i];
                i = i + 1;
            }
            g_rx_ring[g_rx_head].status = 0;
            e1000_write_reg(E1000_REG_RDT, g_rx_head);
            g_rx_head = (g_rx_head + 1) % RX_RING_SIZE;
            return len;
        }
        spins = spins + 1;
    }
    return 0;
}

uint16_t e1000_receive(uint8_t* out, uint16_t max_len) {
    return e1000_receive_spin(out, max_len, 20000);
}

uint16_t e1000_try_receive(uint8_t* out, uint16_t max_len) {
    return e1000_receive_spin(out, max_len, 1);
}
