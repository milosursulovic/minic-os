// Block-device dispatch layer: minifs.c/fat32.c/ext2.c address logical
// devices (BLOCKDEV_SYSTEM/BLOCKDEV_FAT32/BLOCKDEV_EXT2), not a specific
// controller. blockdev_init() decides once, at boot, which real disk
// backs each one:
//   NVMe present  -> namespace (logical device + 1)
//   else AHCI     -> SATA disk N (port order), for every N that exists
//   otherwise     -> legacy ATA PIO drive N (0/1 primary, 2 secondary)
// Same plain if/else-on-a-tag idiom as the VFS's backend dispatch.

#include "blockdev.h"
#include "../ata/ata.h"
#include "../ahci/ahci.h"
#include "../nvme/nvme.h"
#include "../../drivers/pci/pci.h"
#include "../../drivers/device_manager/device_manager.h"

#define BLOCKDEV_COUNT (BLOCKDEV_EXT2 + 1)
#define BACKEND_ATA 0
#define BACKEND_AHCI 1
#define BACKEND_NVME 2

static uint8_t g_backend[BLOCKDEV_COUNT];

// Legacy ATA PIO drives the PCI IDE controller (class 01:01) through its
// compatibility-mode ports - claim that node.
static void bind_ide_controller(void) {
    pci_enumerate();
    int i = 0;
    while (i < g_pci_device_count) {
        if (g_pci_devices[i].class_code == 0x01 && g_pci_devices[i].subclass == 0x01) {
            device_manager_bind(g_pci_devices[i].node, "ATA PIO (legacy IDE)");
        }
        i = i + 1;
    }
}

void blockdev_init(void) {
    uint8_t fallback = BACKEND_ATA;
    if (nvme_init()) {
        fallback = BACKEND_NVME;
    }
    int sata_disks = fallback == BACKEND_NVME ? 0 : (ahci_init() ? ahci_disk_count() : 0);
    bool any_ata = false;
    int dev = 0;
    while (dev < BLOCKDEV_COUNT) {
        if (dev < sata_disks) {
            g_backend[dev] = BACKEND_AHCI;
        } else {
            g_backend[dev] = fallback;
            any_ata = any_ata || fallback == BACKEND_ATA;
        }
        dev = dev + 1;
    }
    if (any_ata) {
        bind_ide_controller();
    }
}

bool blockdev_read_sector(uint8_t dev, uint32_t lba, uint8_t* buffer) {
    if (dev >= BLOCKDEV_COUNT) {
        return false;
    }
    if (g_backend[dev] == BACKEND_NVME) {
        return nvme_read_sector((uint8_t) (dev + 1), lba, buffer);
    }
    if (g_backend[dev] == BACKEND_AHCI) {
        return ahci_read_sector(dev, lba, buffer);
    }
    return ata_read_sector_drive(dev, lba, buffer);
}

bool blockdev_write_sector(uint8_t dev, uint32_t lba, uint8_t* buffer) {
    if (dev >= BLOCKDEV_COUNT) {
        return false;
    }
    if (g_backend[dev] == BACKEND_NVME) {
        return nvme_write_sector((uint8_t) (dev + 1), lba, buffer);
    }
    if (g_backend[dev] == BACKEND_AHCI) {
        return ahci_write_sector(dev, lba, buffer);
    }
    return ata_write_sector_drive(dev, lba, buffer);
}
