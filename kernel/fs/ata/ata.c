// ATA (IDE) PIO driver, polling not interrupt-driven.

#include "ata.h"
#include "../../drivers/io/io.h"

static const uint16_t ATA_DATA = 0x1F0;
static const uint16_t ATA_SECTOR_COUNT = 0x1F2;
static const uint16_t ATA_LBA_LOW = 0x1F3;
static const uint16_t ATA_LBA_MID = 0x1F4;
static const uint16_t ATA_LBA_HIGH = 0x1F5;
static const uint16_t ATA_DRIVE_HEAD = 0x1F6;
static const uint16_t ATA_STATUS = 0x1F7;
static const uint16_t ATA_COMMAND = 0x1F7;

static const uint8_t ATA_STATUS_ERR = 0x01;
static const uint8_t ATA_STATUS_DRQ = 0x08;
static const uint8_t ATA_STATUS_BSY = 0x80;

static const uint8_t ATA_CMD_READ = 0x20;
static const uint8_t ATA_CMD_WRITE = 0x30;
static const uint8_t ATA_CMD_FLUSH = 0xE7;

// Bounded spin, not `while (busy) {}` - avoids hanging forever if no disk is attached.
bool ata_wait_ready(void) {
    uint32_t spins = 0;
    while (spins < 1000000) {
        if ((inb(ATA_STATUS) & ATA_STATUS_BSY) == 0) {
            return true;
        }
        spins = spins + 1;
    }
    return false;
}

bool ata_wait_drq(void) {
    uint32_t spins = 0;
    while (spins < 1000000) {
        uint8_t status = inb(ATA_STATUS);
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

// Shared setup for read/write: selects drive 0 (master) or 1 (slave) on
// the primary channel, LBA28 mode.
static bool ata_setup(uint8_t drive, uint32_t lba, uint8_t sector_count) {
    if (!ata_wait_ready()) {
        return false;
    }
    // 0xE0 (master) or 0xF0 (slave): LBA mode + drive-select bit, ORed
    // with LBA bits 24-27.
    uint8_t drive_bit = drive == 0 ? 0xE0 : 0xF0;
    outb(ATA_DRIVE_HEAD, (uint8_t) (drive_bit | ((lba >> 24) & 0x0F)));
    outb(ATA_SECTOR_COUNT, sector_count);
    outb(ATA_LBA_LOW, (uint8_t) (lba & 0xFF));
    outb(ATA_LBA_MID, (uint8_t) ((lba >> 8) & 0xFF));
    outb(ATA_LBA_HIGH, (uint8_t) ((lba >> 16) & 0xFF));
    return true;
}

// Transfers 256 16-bit words - the ATA data port is 16 bits wide.
bool ata_read_sector_drive(uint8_t drive, uint32_t lba, uint8_t* buffer) {
    if (!ata_setup(drive, lba, 1)) {
        return false;
    }
    outb(ATA_COMMAND, ATA_CMD_READ);
    if (!ata_wait_drq()) {
        return false;
    }
    uint16_t* words = (uint16_t*) buffer;
    int i = 0;
    while (i < 256) {
        words[i] = inw(ATA_DATA);
        i = i + 1;
    }
    return true;
}

// Flushes the write cache after writing so an immediate re-read sees fresh data.
bool ata_write_sector_drive(uint8_t drive, uint32_t lba, uint8_t* buffer) {
    if (!ata_setup(drive, lba, 1)) {
        return false;
    }
    outb(ATA_COMMAND, ATA_CMD_WRITE);
    if (!ata_wait_drq()) {
        return false;
    }
    uint16_t* words = (uint16_t*) buffer;
    int i = 0;
    while (i < 256) {
        outw(ATA_DATA, words[i]);
        i = i + 1;
    }
    outb(ATA_COMMAND, ATA_CMD_FLUSH);
    return ata_wait_ready();
}

bool ata_read_sector(uint32_t lba, uint8_t* buffer) {
    return ata_read_sector_drive(0, lba, buffer);
}

bool ata_write_sector(uint32_t lba, uint8_t* buffer) {
    return ata_write_sector_drive(0, lba, buffer);
}
