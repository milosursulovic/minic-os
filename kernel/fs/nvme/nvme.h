#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real, hand-written NVMe driver: PCI-discovered controller bring-up
// (admin queue, one I/O queue pair), polling only (no interrupts - same
// documented scope limit kernel/drivers/usb/uhci.c already set), one
// command in flight at a time (matches kernel/fs/ata/ata.c's own fully
// synchronous style). False if no real NVMe controller is present -
// kernel/fs/blockdev/blockdev.c's real fallback-to-ATA signal.
bool nvme_init(void);
bool nvme_read_sector(uint8_t nsid, uint32_t lba, uint8_t* buffer);
bool nvme_write_sector(uint8_t nsid, uint32_t lba, uint8_t* buffer);

#pragma GCC visibility pop
