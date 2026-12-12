#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Logical block devices this kernel's filesystems address - not real
// hardware identifiers. blockdev_init() decides once, at boot, which
// real backend (legacy ATA drive index, or an NVMe namespace) each one
// maps to, so minifs.c/fat32.c never need to know or care which.
#define BLOCKDEV_SYSTEM 0  // MiniFS's own backing store (/system, /apps, /users)
#define BLOCKDEV_FAT32  1  // the FAT32-mounted backing store (/fat32)
#define BLOCKDEV_EXT2   2  // the ext2-mounted backing store (/ext2)

// Real probe: uses kernel/fs/nvme's nvme_init() if a real NVMe
// controller is found (this laptop's real hardware - no legacy IDE
// controller exists there at all); otherwise falls back to legacy ATA
// drive 0/1 exactly as every existing disk.img/fat32.img QEMU test and
// VirtualBox already use - zero regression when no NVMe is present.
void blockdev_init(void);
bool blockdev_read_sector(uint8_t dev, uint32_t lba, uint8_t* buffer);
bool blockdev_write_sector(uint8_t dev, uint32_t lba, uint8_t* buffer);
// Sectors one read command moves at most (64KB).
#define BLOCKDEV_RUN_MAX 128u
bool blockdev_read_sectors(uint8_t dev, uint32_t lba, uint32_t count, uint8_t* buffer);
// Flushes the write cache of every ATA drive written since its last flush
// (writes stay cached per sector) - after each VFS change and before
// power off/reboot.
void blockdev_flush_dirty(void);
// The device's size in 512-byte sectors; 0 if the backend doesn't report it.
uint32_t blockdev_sector_count(uint8_t dev);

#pragma GCC visibility pop
