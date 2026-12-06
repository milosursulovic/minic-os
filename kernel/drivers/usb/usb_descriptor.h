#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Shared USB device-enumeration result - filled identically by
// kernel/drivers/usb/uhci.c and kernel/drivers/usb/xhci.c's own
// enumerate-port sequences (both real host-controller drivers, sharing
// this shape and the descriptor-walk below rather than each defining
// their own).
typedef struct {
    bool valid;
    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t device_class;
    uint8_t address;
    uint8_t interface_protocol;  // 1=keyboard, 2=mouse (HID boot protocol), 0=unknown
    uint8_t endpoint;             // interrupt IN endpoint number
    uint8_t max_packet_size;      // of the interrupt endpoint (report size cap)
    // Mass storage (Bulk-Only Transport, SCSI) - set when the
    // configuration has a class 08 / subclass 06 / protocol 50 interface.
    bool is_mass_storage;
    uint8_t bulk_in_endpoint;
    uint8_t bulk_out_endpoint;
    uint16_t bulk_max_packet;
} usb_device_info;

// Walks a raw USB configuration descriptor (config + interface +
// endpoint descriptors back to back, as returned by a real
// GET_DESCRIPTOR(CONFIGURATION) request) looking for the first
// interrupt-IN endpoint and its interface's bInterfaceProtocol - the
// exact walk kernel/drivers/usb/uhci.c's own uhci_enumerate_port()
// used to do inline, now shared verbatim with xhci.c since both real
// host-controller drivers need the identical parse. Returns true and
// fills *endpoint_out/*protocol_out if an interrupt-IN endpoint was
// found; false (leaving both untouched) otherwise.
bool parse_hid_endpoint(const uint8_t* config_buf, int len, uint8_t* endpoint_out, uint8_t* protocol_out);

#define USB_CLASS_MASS_STORAGE 0x08
#define USB_MSC_SUBCLASS_SCSI 0x06
#define USB_MSC_PROTOCOL_BOT 0x50

// Same walk, for a Bulk-Only mass-storage interface: true and fills
// info's is_mass_storage/bulk_* fields if one with a bulk IN and a bulk
// OUT endpoint exists.
bool parse_mass_storage(const uint8_t* config_buf, int len, usb_device_info* info);

#pragma GCC visibility pop
