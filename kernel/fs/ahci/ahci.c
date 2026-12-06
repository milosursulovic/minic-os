// Hand-written AHCI driver (Faza I point 9) - see ahci.h. Register
// layout and command structures per the AHCI 1.3.1 specification.
//
// Per port, one 4KB frame holds all of its DMA structures:
//   +0x000 command list (32 headers x 32 bytes; only slot 0 is used)
//   +0x400 received-FIS area (256 bytes)
//   +0x500 command table for slot 0 (0x80 header + 1 PRDT entry)
// plus one 4KB bounce frame for data. Frames come from the identity-
// mapped low memory, so their virtual and physical addresses are equal;
// callers' buffers (possibly on a heap-allocated task stack, which isn't
// identity-mapped) are copied through the bounce frame.

#include "ahci.h"
#include "../../drivers/pci/pci.h"
#include "../../drivers/device_manager/device_manager.h"
#include "../../drivers/io/io.h"
#include "../../mm/frames/frames.h"
#include "../../mm/paging/paging.h"

static const uint64_t AHCI_MMIO_VADDR = 0x69000000;
#define AHCI_MMIO_PAGES 2  // ABAR: 0x100 global + 32 ports x 0x80 = 0x1100 bytes

// HBA global registers.
#define HBA_CAP 0x00
#define HBA_GHC 0x04
#define HBA_PI 0x0C
#define GHC_AE (1u << 31)

// Port registers (base 0x100 + port * 0x80).
#define PX_CLB 0x00
#define PX_CLBU 0x04
#define PX_FB 0x08
#define PX_FBU 0x0C
#define PX_IS 0x10
#define PX_IE 0x14
#define PX_CMD 0x18
#define PX_TFD 0x20
#define PX_SIG 0x24
#define PX_SSTS 0x28
#define PX_SERR 0x30
#define PX_CI 0x38

#define PX_CMD_ST (1u << 0)
#define PX_CMD_FRE (1u << 4)
#define PX_CMD_FR (1u << 14)
#define PX_CMD_CR (1u << 15)
#define PX_IS_TFES (1u << 30)
#define PX_TFD_ERR 0x01
#define PX_TFD_BSY 0x80
#define PX_TFD_DRQ 0x08

#define SATA_SIG_ATA 0x00000101
#define SSTS_DET_PRESENT 3
#define SSTS_IPM_ACTIVE 1

#define FIS_TYPE_REG_H2D 0x27

#define ATA_CMD_IDENTIFY 0xEC
#define ATA_CMD_READ_DMA_EXT 0x25
#define ATA_CMD_WRITE_DMA_EXT 0x35
#define ATA_CMD_FLUSH_CACHE_EXT 0xEA

#define SPIN_LIMIT 5000000

typedef struct {
    int port;
    uint8_t* structures;  // command list / FIS / command table frame
    uint8_t* bounce;
    uint64_t sectors;
} ahci_disk;

static uint64_t g_abar;
static int g_disk_count;
static ahci_disk g_disks[AHCI_MAX_DISKS];
static int g_controller_node = -1;

static uint32_t hba_read(uint32_t offset) {
    return *(volatile uint32_t*) (g_abar + offset);
}

static void hba_write(uint32_t offset, uint32_t value) {
    *(volatile uint32_t*) (g_abar + offset) = value;
}

static uint32_t port_read(int port, uint32_t reg) {
    return hba_read(0x100 + (uint32_t) port * 0x80 + reg);
}

static void port_write(int port, uint32_t reg, uint32_t value) {
    hba_write(0x100 + (uint32_t) port * 0x80 + reg, value);
}

static void zero_bytes(uint8_t* p, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        p[i] = 0;
        i = i + 1;
    }
}

static void copy_bytes(uint8_t* dst, const uint8_t* src, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = src[i];
        i = i + 1;
    }
}

static bool wait_clear(int port, uint32_t reg, uint32_t bits) {
    uint32_t spins = 0;
    while ((port_read(port, reg) & bits) != 0) {
        spins = spins + 1;
        if (spins > SPIN_LIMIT) {
            return false;
        }
    }
    return true;
}

static bool stop_port(int port) {
    port_write(port, PX_CMD, port_read(port, PX_CMD) & ~(PX_CMD_ST | PX_CMD_FRE));
    return wait_clear(port, PX_CMD, PX_CMD_CR | PX_CMD_FR);
}

static void start_port(int port) {
    port_write(port, PX_CMD, port_read(port, PX_CMD) | PX_CMD_FRE);
    port_write(port, PX_CMD, port_read(port, PX_CMD) | PX_CMD_ST);
}

// Builds slot 0's command (one H2D register FIS, at most one PRDT entry
// covering `bytes` of the bounce frame), issues it and polls to
// completion. False on a task-file error or timeout.
static bool run_command(ahci_disk* d, uint8_t command, uint64_t lba, uint16_t count, uint32_t bytes, bool write) {
    int port = d->port;
    if (!wait_clear(port, PX_TFD, PX_TFD_BSY | PX_TFD_DRQ)) {
        return false;
    }
    uint8_t* header = d->structures;
    uint8_t* table = d->structures + 0x500;
    uint64_t table_phys = (uint64_t) table;
    zero_bytes(header, 32);
    zero_bytes(table, 0x80 + 16);

    uint32_t prdtl = bytes > 0 ? 1 : 0;
    // DW0: CFL = 5 dwords (a 20-byte register FIS), W, PRDTL.
    uint32_t dw0 = 5 | (write ? (1u << 6) : 0) | (prdtl << 16);
    *(volatile uint32_t*) &header[0] = dw0;
    *(volatile uint32_t*) &header[4] = 0;  // PRDBC, filled by the HBA
    *(volatile uint32_t*) &header[8] = (uint32_t) table_phys;
    *(volatile uint32_t*) &header[12] = (uint32_t) (table_phys >> 32);

    uint8_t* fis = table;
    fis[0] = FIS_TYPE_REG_H2D;
    fis[1] = 0x80;  // C: this FIS carries a command
    fis[2] = command;
    fis[4] = (uint8_t) lba;
    fis[5] = (uint8_t) (lba >> 8);
    fis[6] = (uint8_t) (lba >> 16);
    fis[7] = 0x40;  // device: LBA mode
    fis[8] = (uint8_t) (lba >> 24);
    fis[9] = (uint8_t) (lba >> 32);
    fis[10] = (uint8_t) (lba >> 40);
    fis[12] = (uint8_t) count;
    fis[13] = (uint8_t) (count >> 8);

    if (bytes > 0) {
        uint8_t* prd = table + 0x80;
        uint64_t data_phys = (uint64_t) d->bounce;
        *(volatile uint32_t*) &prd[0] = (uint32_t) data_phys;
        *(volatile uint32_t*) &prd[4] = (uint32_t) (data_phys >> 32);
        *(volatile uint32_t*) &prd[12] = (bytes - 1) | (1u << 31);  // byte count - 1, interrupt on completion
    }

    port_write(port, PX_IS, 0xFFFFFFFF);  // write-1-to-clear stale status
    __asm__ volatile("" : : : "memory");
    port_write(port, PX_CI, 1);
    uint32_t spins = 0;
    for (;;) {
        if ((port_read(port, PX_IS) & PX_IS_TFES) != 0) {
            return false;
        }
        if ((port_read(port, PX_CI) & 1) == 0) {
            break;
        }
        spins = spins + 1;
        if (spins > SPIN_LIMIT) {
            return false;
        }
    }
    return (port_read(port, PX_TFD) & PX_TFD_ERR) == 0;
}

static bool find_hba(uint8_t* bus_out, uint8_t* device_out, uint8_t* function_out) {
    pci_enumerate();
    int i = 0;
    while (i < g_pci_device_count) {
        pci_device* p = &g_pci_devices[i];
        if (p->class_code == 0x01 && p->subclass == 0x06 && p->prog_if == 0x01) {
            *bus_out = p->bus;
            *device_out = p->device;
            *function_out = p->function;
            return true;
        }
        i = i + 1;
    }
    return false;
}

static void register_disk(ahci_disk* d, int index) {
    char name[16];
    const char* prefix = "SATA disk ";
    int i = 0;
    while (prefix[i] != '\0') {
        name[i] = prefix[i];
        i = i + 1;
    }
    name[i] = (char) ('0' + index);
    name[i + 1] = '\0';
    int node = device_manager_register_child(name, DEVICE_CATEGORY_STORAGE, (uint32_t) (d->sectors / 2048),
                                             g_controller_node);
    device_manager_bind(node, "AHCI disk");
}

static bool init_port(int port) {
    uint32_t ssts = port_read(port, PX_SSTS);
    if ((ssts & 0xF) != SSTS_DET_PRESENT || ((ssts >> 8) & 0xF) != SSTS_IPM_ACTIVE
        || port_read(port, PX_SIG) != SATA_SIG_ATA || g_disk_count >= AHCI_MAX_DISKS) {
        return false;  // empty port, or not a plain ATA disk (ATAPI, port multiplier)
    }
    if (!stop_port(port)) {
        return false;
    }
    uint8_t* structures = (uint8_t*) alloc_frame();
    uint8_t* bounce = (uint8_t*) alloc_frame();
    if (structures == NULL || bounce == NULL) {
        return false;
    }
    zero_bytes(structures, 4096);
    uint64_t clb = (uint64_t) structures;
    uint64_t fb = clb + 0x400;
    port_write(port, PX_CLB, (uint32_t) clb);
    port_write(port, PX_CLBU, (uint32_t) (clb >> 32));
    port_write(port, PX_FB, (uint32_t) fb);
    port_write(port, PX_FBU, (uint32_t) (fb >> 32));
    port_write(port, PX_SERR, 0xFFFFFFFF);
    port_write(port, PX_IS, 0xFFFFFFFF);
    port_write(port, PX_IE, 0);  // polled
    start_port(port);

    ahci_disk* d = &g_disks[g_disk_count];
    d->port = port;
    d->structures = structures;
    d->bounce = bounce;
    if (!run_command(d, ATA_CMD_IDENTIFY, 0, 0, 512, false)) {
        return false;
    }
    const uint16_t* id = (const uint16_t*) bounce;
    uint64_t sectors = (uint64_t) id[100] | ((uint64_t) id[101] << 16) | ((uint64_t) id[102] << 32)
        | ((uint64_t) id[103] << 48);
    if ((id[83] & (1u << 10)) == 0 || sectors == 0) {
        return false;  // no LBA48 - every disk this driver targets has it
    }
    d->sectors = sectors;
    register_disk(d, g_disk_count);
    g_disk_count = g_disk_count + 1;
    return true;
}

bool ahci_init(void) {
    uint8_t bus, device, function;
    if (!find_hba(&bus, &device, &function)) {
        return false;
    }
    uint32_t command = pci_config_read_dword(bus, device, function, 0x04);
    pci_config_write_dword(bus, device, function, 0x04, command | 0x2 | 0x4);  // memory space + bus master
    uint64_t abar_phys = pci_config_read_dword(bus, device, function, 0x24) & ~(uint32_t) 0xF;
    if (abar_phys == 0) {
        return false;
    }
    uint32_t page = 0;
    while (page < AHCI_MMIO_PAGES) {
        if (!map_page(AHCI_MMIO_VADDR + page * 4096, abar_phys + page * 4096, 0x02 | 0x10 | PAGE_NX)) {
            return false;  // 0x10: cache-disable, it's device registers
        }
        page = page + 1;
    }
    g_abar = AHCI_MMIO_VADDR;
    hba_write(HBA_GHC, hba_read(HBA_GHC) | GHC_AE);

    g_controller_node = pci_node_of(bus, device, function);
    device_manager_bind(g_controller_node, "AHCI SATA controller");

    uint32_t implemented = hba_read(HBA_PI);
    int port = 0;
    while (port < 32) {
        if ((implemented & (1u << port)) != 0) {
            init_port(port);
        }
        port = port + 1;
    }
    return g_disk_count > 0;
}

int ahci_disk_count(void) {
    return g_disk_count;
}

uint64_t ahci_disk_sectors(int disk) {
    return disk >= 0 && disk < g_disk_count ? g_disks[disk].sectors : 0;
}

bool ahci_read_sector(int disk, uint64_t lba, uint8_t* buffer) {
    if (disk < 0 || disk >= g_disk_count || lba >= g_disks[disk].sectors) {
        return false;
    }
    ahci_disk* d = &g_disks[disk];
    if (!run_command(d, ATA_CMD_READ_DMA_EXT, lba, 1, 512, false)) {
        return false;
    }
    copy_bytes(buffer, d->bounce, 512);
    return true;
}

// Flushes the drive's write cache after every write, the same guarantee
// kernel/fs/ata's PIO path gives: a write that returned true is on media.
bool ahci_write_sector(int disk, uint64_t lba, const uint8_t* buffer) {
    if (disk < 0 || disk >= g_disk_count || lba >= g_disks[disk].sectors) {
        return false;
    }
    ahci_disk* d = &g_disks[disk];
    copy_bytes(d->bounce, buffer, 512);
    return run_command(d, ATA_CMD_WRITE_DMA_EXT, lba, 1, 512, true)
        && run_command(d, ATA_CMD_FLUSH_CACHE_EXT, 0, 0, 0, false);
}
