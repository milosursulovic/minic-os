#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "usbhc.h"

#pragma GCC visibility push(hidden)

// Hand-written USB mass-storage class driver (Faza I point 9 - the USB
// Storage branch of the device model): Bulk-Only Transport carrying SCSI
// commands (INQUIRY, TEST UNIT READY, READ CAPACITY(10), READ(10),
// WRITE(10)), LUN 0, 512-byte blocks only. Runs on xHCI (the UHCI
// driver has no bulk transfers). kernel/fs/blockdev hands a logical
// device with no other disk behind it to a USB storage device.

#define USB_STORAGE_MAX 2

// Takes over an enumerated device if it's a Bulk-Only SCSI disk.
bool usb_storage_attach(const usbhc_device_info* info);
int usb_storage_count(void);
uint32_t usb_storage_sectors(int index);
bool usb_storage_read_sector(int index, uint32_t lba, uint8_t* buffer);
bool usb_storage_write_sector(int index, uint32_t lba, const uint8_t* buffer);

#pragma GCC visibility pop
