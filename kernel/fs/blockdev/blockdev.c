// Block-device dispatch layer: minifs.c/fat32.c/ext2.c address logical
// devices (BLOCKDEV_SYSTEM/BLOCKDEV_FAT32/BLOCKDEV_EXT2), not a specific
// controller. blockdev_init() decides once, at boot, which real disk
// backs each one:
//   NVMe present  -> namespace (logical device + 1)
//   else AHCI     -> SATA disk N (port order), for every N that exists
//   else ATA      -> legacy ATA PIO drive N (0/1 primary, 2 secondary),
//                    if IDENTIFY finds a disk there
//   else USB      -> the next unclaimed USB mass-storage device
//   else none     -> every read/write fails at once.
// "None" matters: probing an absent (or ATAPI CD-ROM) ATA drive spins a
// bounded-but-long poll per sector, and under a hypervisor every one of
// those port reads is a VM exit - booting from an ISO with no disk.img
// attached looked like a hard freeze (2026-12-06).
// Same plain if/else-on-a-tag idiom as the VFS's backend dispatch.

#include "blockdev.h"
#include "../ata/ata.h"
#include "../ahci/ahci.h"
#include "../nvme/nvme.h"
#include "../../audio/audio.h"
#include "../../drivers/usb/usb_storage.h"
#include "../../drivers/pci/pci.h"
#include "../../drivers/device_manager/device_manager.h"

#define BLOCKDEV_COUNT (BLOCKDEV_EXT2 + 1)
#define BACKEND_ATA 0
#define BACKEND_AHCI 1
#define BACKEND_NVME 2
#define BACKEND_USB 3
#define BACKEND_NONE 4

static uint8_t g_backend[BLOCKDEV_COUNT];
static uint8_t g_usb_index[BLOCKDEV_COUNT];
// An ATA drive written to since its last cache flush.
static bool g_ata_dirty[BLOCKDEV_COUNT];
// Sectors on the device (from ATA IDENTIFY), 0 = not known.
static uint32_t g_sectors[BLOCKDEV_COUNT];

// Legacy ATA PIO drives the PCI IDE controller (class 01:01) through its
// compatibility-mode ports - claim that node. Returns it (-1 if none).
static int bind_ide_controller(void) {
    pci_enumerate();
    int i = 0;
    while (i < g_pci_device_count) {
        if (g_pci_devices[i].class_code == 0x01 && g_pci_devices[i].subclass == 0x01) {
            device_manager_bind(g_pci_devices[i].node, "ATA PIO (legacy IDE)");
            return g_pci_devices[i].node;
        }
        i = i + 1;
    }
    return -1;
}

static void register_ata_disk(int controller_node, int drive, uint32_t sectors) {
    char name[12];
    const char* prefix = "ATA disk ";
    int i = 0;
    while (prefix[i] != '\0') {
        name[i] = prefix[i];
        i = i + 1;
    }
    name[i] = (char) ('0' + drive);
    name[i + 1] = '\0';
    int node = device_manager_register_child(name, DEVICE_CATEGORY_STORAGE, sectors / 2048,
                                             controller_node >= 0 ? controller_node : g_device_bus_platform);
    device_manager_bind(node, "ATA PIO disk");
}

void blockdev_init(void) {
    bool nvme = nvme_init();
    int sata_disks = nvme ? 0 : (ahci_init() ? ahci_disk_count() : 0);
    int ide_node = -1;
    bool ide_bound = false;
    int next_usb = 0;
    int dev = 0;
    while (dev < BLOCKDEV_COUNT) {
        uint32_t ata_sectors = 0;
        if (nvme) {
            g_backend[dev] = BACKEND_NVME;
        } else if (dev < sata_disks) {
            g_backend[dev] = BACKEND_AHCI;
        } else if (ata_identify((uint8_t) dev, &ata_sectors)) {
            g_backend[dev] = BACKEND_ATA;
            g_sectors[dev] = ata_sectors;
            if (!ide_bound) {
                ide_node = bind_ide_controller();
                ide_bound = true;
            }
            register_ata_disk(ide_node, dev, ata_sectors);
        } else if (next_usb < usb_storage_count()) {
            g_backend[dev] = BACKEND_USB;
            g_usb_index[dev] = (uint8_t) next_usb;
            next_usb = next_usb + 1;
        } else {
            g_backend[dev] = BACKEND_NONE;
        }
        dev = dev + 1;
    }
}

// Disk access runs with interrupts off (syscalls enter that way, and the
// filesystems keep them off), and a whole-file read takes up to a second
// - far past the sound mixer's lead. Every sector feeds it on the way.
bool blockdev_read_sector(uint8_t dev, uint32_t lba, uint8_t* buffer) {
    if (dev >= BLOCKDEV_COUNT || g_backend[dev] == BACKEND_NONE) {
        return false;
    }
    audio_tick();
    if (g_backend[dev] == BACKEND_NVME) {
        return nvme_read_sector((uint8_t) (dev + 1), lba, buffer);
    }
    if (g_backend[dev] == BACKEND_AHCI) {
        return ahci_read_sector(dev, lba, buffer);
    }
    if (g_backend[dev] == BACKEND_USB) {
        return usb_storage_read_sector(g_usb_index[dev], lba, buffer);
    }
    return ata_read_sector_drive(dev, lba, buffer);
}

// `count` consecutive sectors. ATA reads them with one command per
// BLOCKDEV_RUN_MAX sectors (the sound mixer is fed between runs); the
// other backends go a sector at a time.
bool blockdev_read_sectors(uint8_t dev, uint32_t lba, uint32_t count, uint8_t* buffer) {
    if (dev >= BLOCKDEV_COUNT || g_backend[dev] != BACKEND_ATA) {
        for (uint32_t i = 0; i < count; i++) {
            if (!blockdev_read_sector(dev, lba + i, &buffer[i * 512])) {
                return false;
            }
        }
        return true;
    }
    while (count > 0) {
        uint32_t run = count < BLOCKDEV_RUN_MAX ? count : BLOCKDEV_RUN_MAX;
        audio_tick();
        if (!ata_read_sectors_drive(dev, lba, run, buffer)) {
            return false;
        }
        lba += run;
        buffer += run * 512;
        count -= run;
    }
    return true;
}

bool blockdev_write_sector(uint8_t dev, uint32_t lba, uint8_t* buffer) {
    if (dev >= BLOCKDEV_COUNT || g_backend[dev] == BACKEND_NONE) {
        return false;
    }
    audio_tick();
    if (g_backend[dev] == BACKEND_NVME) {
        return nvme_write_sector((uint8_t) (dev + 1), lba, buffer);
    }
    if (g_backend[dev] == BACKEND_AHCI) {
        return ahci_write_sector(dev, lba, buffer);
    }
    if (g_backend[dev] == BACKEND_USB) {
        return usb_storage_write_sector(g_usb_index[dev], lba, buffer);
    }
    g_ata_dirty[dev] = true;
    return ata_write_sector_drive(dev, lba, buffer);
}

uint32_t blockdev_sector_count(uint8_t dev) {
    return dev < BLOCKDEV_COUNT ? g_sectors[dev] : 0;
}

void blockdev_flush_dirty(void) {
    for (uint8_t dev = 0; dev < BLOCKDEV_COUNT; dev++) {
        if (g_ata_dirty[dev]) {
            g_ata_dirty[dev] = false;
            ata_flush_drive(dev);
        }
    }
}
