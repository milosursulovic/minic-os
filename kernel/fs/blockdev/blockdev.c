// Real block-device dispatch layer: minifs.c/fat32.c address logical
// devices (BLOCKDEV_SYSTEM/BLOCKDEV_FAT32/BLOCKDEV_EXT2), not a specific controller.
// blockdev_init() decides once, at boot, whether NVMe or legacy ATA is
// the real backend - the same plain if/else-on-a-tag idiom vfs.c's own
// BACKEND_MINIFS/BACKEND_DEVICE/etc dispatch already uses (this
// codebase has no function-pointer dispatch anywhere).

#include "blockdev.h"
#include "../ata/ata.h"
#include "../nvme/nvme.h"

static bool g_use_nvme;

void blockdev_init(void) {
    g_use_nvme = nvme_init();
}

// Logical device -> NVMe namespace (1-based) or legacy ATA drive index
// (0/1 primary master/slave, 2 secondary master).
static uint8_t nvme_nsid(uint8_t dev) {
    return (uint8_t) (dev + 1);
}

static uint8_t ata_drive(uint8_t dev) {
    return dev;
}

bool blockdev_read_sector(uint8_t dev, uint32_t lba, uint8_t* buffer) {
    if (dev > BLOCKDEV_EXT2) {
        return false;
    }
    if (g_use_nvme) {
        return nvme_read_sector(nvme_nsid(dev), lba, buffer);
    }
    return ata_read_sector_drive(ata_drive(dev), lba, buffer);
}

bool blockdev_write_sector(uint8_t dev, uint32_t lba, uint8_t* buffer) {
    if (dev > BLOCKDEV_EXT2) {
        return false;
    }
    if (g_use_nvme) {
        return nvme_write_sector(nvme_nsid(dev), lba, buffer);
    }
    return ata_write_sector_drive(ata_drive(dev), lba, buffer);
}
