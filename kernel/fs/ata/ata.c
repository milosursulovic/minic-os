// ATA (IDE) PIO driver, polling not interrupt-driven.

#include "ata.h"
#include "../../drivers/io/io.h"

// Register offsets from a channel's I/O base: 0x1F0 = primary channel
// (drives 0/1), 0x170 = secondary channel (drives 2/3 - the ext2 volume).
static const uint16_t ATA_PRIMARY_BASE = 0x1F0;
static const uint16_t ATA_SECONDARY_BASE = 0x170;
static const uint16_t ATA_REG_DATA = 0;
static const uint16_t ATA_REG_SECTOR_COUNT = 2;
static const uint16_t ATA_REG_LBA_LOW = 3;
static const uint16_t ATA_REG_LBA_MID = 4;
static const uint16_t ATA_REG_LBA_HIGH = 5;
static const uint16_t ATA_REG_DRIVE_HEAD = 6;
static const uint16_t ATA_REG_STATUS = 7;
static const uint16_t ATA_REG_COMMAND = 7;

static const uint8_t ATA_STATUS_ERR = 0x01;
static const uint8_t ATA_STATUS_DRQ = 0x08;
static const uint8_t ATA_STATUS_BSY = 0x80;

static const uint8_t ATA_CMD_READ = 0x20;
static const uint8_t ATA_CMD_WRITE = 0x30;
static const uint8_t ATA_CMD_FLUSH = 0xE7;
static const uint8_t ATA_CMD_IDENTIFY = 0xEC;

static uint16_t channel_base(uint8_t drive) {
    return drive < 2 ? ATA_PRIMARY_BASE : ATA_SECONDARY_BASE;
}

// Bounded spin, not `while (busy) {}` - avoids hanging forever if no disk is attached.
static bool wait_ready_on(uint16_t base) {
    uint32_t spins = 0;
    while (spins < 1000000) {
        if ((inb((uint16_t) (base + ATA_REG_STATUS)) & ATA_STATUS_BSY) == 0) {
            return true;
        }
        spins = spins + 1;
    }
    return false;
}

static bool wait_drq_on(uint16_t base) {
    uint32_t spins = 0;
    while (spins < 1000000) {
        uint8_t status = inb((uint16_t) (base + ATA_REG_STATUS));
        if ((status & ATA_STATUS_ERR) != 0) {
            return false;
        }
        if ((status & ATA_STATUS_BSY) == 0 && (status & ATA_STATUS_DRQ) != 0) {
            return true;
        }
        spins = spins + 1;
    }
    return false;
}

bool ata_wait_ready(void) {
    return wait_ready_on(ATA_PRIMARY_BASE);
}

bool ata_wait_drq(void) {
    return wait_drq_on(ATA_PRIMARY_BASE);
}

// Shared setup for read/write: drive 0/2 = master, 1/3 = slave on the
// primary/secondary channel, LBA28 mode.
static bool ata_setup(uint8_t drive, uint32_t lba, uint8_t sector_count) {
    uint16_t base = channel_base(drive);
    if (drive > 3 || !wait_ready_on(base)) {
        return false;
    }
    // 0xE0 (master) or 0xF0 (slave): LBA mode + drive-select bit, ORed
    // with LBA bits 24-27.
    uint8_t drive_bit = (drive & 1) == 0 ? 0xE0 : 0xF0;
    outb((uint16_t) (base + ATA_REG_DRIVE_HEAD), (uint8_t) (drive_bit | ((lba >> 24) & 0x0F)));
    outb((uint16_t) (base + ATA_REG_SECTOR_COUNT), sector_count);
    outb((uint16_t) (base + ATA_REG_LBA_LOW), (uint8_t) (lba & 0xFF));
    outb((uint16_t) (base + ATA_REG_LBA_MID), (uint8_t) ((lba >> 8) & 0xFF));
    outb((uint16_t) (base + ATA_REG_LBA_HIGH), (uint8_t) ((lba >> 16) & 0xFF));
    return true;
}

// Transfers 256 16-bit words - the ATA data port is 16 bits wide.
bool ata_read_sector_drive(uint8_t drive, uint32_t lba, uint8_t* buffer) {
    if (!ata_setup(drive, lba, 1)) {
        return false;
    }
    uint16_t base = channel_base(drive);
    outb((uint16_t) (base + ATA_REG_COMMAND), ATA_CMD_READ);
    if (!wait_drq_on(base)) {
        return false;
    }
    insw((uint16_t) (base + ATA_REG_DATA), (uint16_t*) buffer, 256);
    return true;
}

// Leaves the sector in the drive's write cache (reads see it anyway):
// flushing after every sector cost a host fsync each under QEMU, ~6ms a
// sector. blockdev_flush_dirty() flushes once a whole operation is done.
bool ata_write_sector_drive(uint8_t drive, uint32_t lba, uint8_t* buffer) {
    if (!ata_setup(drive, lba, 1)) {
        return false;
    }
    uint16_t base = channel_base(drive);
    outb((uint16_t) (base + ATA_REG_COMMAND), ATA_CMD_WRITE);
    if (!wait_drq_on(base)) {
        return false;
    }
    outsw((uint16_t) (base + ATA_REG_DATA), (const uint16_t*) buffer, 256);
    return wait_ready_on(base);
}

bool ata_flush_drive(uint8_t drive) {
    if (!ata_setup(drive, 0, 0)) {
        return false;
    }
    uint16_t base = channel_base(drive);
    outb((uint16_t) (base + ATA_REG_COMMAND), ATA_CMD_FLUSH);
    return wait_ready_on(base);
}

bool ata_read_sector(uint32_t lba, uint8_t* buffer) {
    return ata_read_sector_drive(0, lba, buffer);
}

bool ata_write_sector(uint32_t lba, uint8_t* buffer) {
    return ata_write_sector_drive(0, lba, buffer);
}

// IDENTIFY DEVICE: whether a real ATA disk answers as `drive`, and its
// size. A floating bus (0xFF) or a status of 0 after the command means
// nothing is there; a non-zero LBA mid/high signature means a packet
// (ATAPI) or SATA-bridge device, which this PIO driver doesn't handle.
bool ata_identify(uint8_t drive, uint32_t* sectors_out) {
    if (drive > 3) {
        return false;
    }
    uint16_t base = channel_base(drive);
    if (inb((uint16_t) (base + ATA_REG_STATUS)) == 0xFF) {
        return false;
    }
    outb((uint16_t) (base + ATA_REG_DRIVE_HEAD), (drive & 1) == 0 ? 0xA0 : 0xB0);
    outb((uint16_t) (base + ATA_REG_SECTOR_COUNT), 0);
    outb((uint16_t) (base + ATA_REG_LBA_LOW), 0);
    outb((uint16_t) (base + ATA_REG_LBA_MID), 0);
    outb((uint16_t) (base + ATA_REG_LBA_HIGH), 0);
    outb((uint16_t) (base + ATA_REG_COMMAND), ATA_CMD_IDENTIFY);
    if (inb((uint16_t) (base + ATA_REG_STATUS)) == 0 || !wait_ready_on(base)) {
        return false;
    }
    if (inb((uint16_t) (base + ATA_REG_LBA_MID)) != 0 || inb((uint16_t) (base + ATA_REG_LBA_HIGH)) != 0) {
        return false;
    }
    if (!wait_drq_on(base)) {
        return false;
    }
    uint16_t id[256];
    int i = 0;
    while (i < 256) {
        id[i] = inw((uint16_t) (base + ATA_REG_DATA));
        i = i + 1;
    }
    *sectors_out = (uint32_t) id[60] | ((uint32_t) id[61] << 16);  // LBA28 addressable sectors
    return true;
}
