#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written AHCI (SATA) driver (Faza I point 9 - the PCI storage
// branch of the device model, alongside ATA PIO and NVMe). Finds the
// HBA (PCI class 01:06, prog-if 01), brings up every implemented port
// with a SATA disk behind it, and does real DMA: IDENTIFY, READ DMA EXT,
// WRITE DMA EXT (+ FLUSH CACHE EXT), one command slot per port, polled.
//
// Disks are numbered 0..ahci_disk_count()-1 in port order;
// kernel/fs/blockdev maps its logical devices onto them.

#define AHCI_MAX_DISKS 6

bool ahci_init(void);
int ahci_disk_count(void);
// Size in 512-byte sectors (LBA48 count from IDENTIFY), 0 if no such disk.
uint64_t ahci_disk_sectors(int disk);
bool ahci_read_sector(int disk, uint64_t lba, uint8_t* buffer);
bool ahci_write_sector(int disk, uint64_t lba, const uint8_t* buffer);

#pragma GCC visibility pop
