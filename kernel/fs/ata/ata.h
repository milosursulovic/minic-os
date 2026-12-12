#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

bool ata_wait_ready(void);
bool ata_wait_drq(void);
bool ata_read_sector(uint32_t lba, uint8_t* buffer);
bool ata_write_sector(uint32_t lba, uint8_t* buffer);
// Real second volume support (Faza I point 6, item 15 - the FAT32
// backend's own drive) - drive 0=master (what ata_read_sector/
// ata_write_sector above always used), 1=slave, same primary channel/
// ports, just the drive-select bit. 2/3 = master/slave on the secondary
// channel (0x170) - the ext2 volume's drive.
bool ata_read_sector_drive(uint8_t drive, uint32_t lba, uint8_t* buffer);
bool ata_read_sectors_drive(uint8_t drive, uint32_t lba, uint32_t count, uint8_t* buffer);
bool ata_write_sector_drive(uint8_t drive, uint32_t lba, uint8_t* buffer);
// FLUSH CACHE: everything written so far reaches the medium.
bool ata_flush_drive(uint8_t drive);

// True + size if a real ATA disk answers IDENTIFY as `drive` (0-3).
bool ata_identify(uint8_t drive, uint32_t* sectors_out);

#pragma GCC visibility pop
