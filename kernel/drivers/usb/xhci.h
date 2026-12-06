#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "usb_descriptor.h"

#pragma GCC visibility push(hidden)

// Real, hand-written xHCI (USB3-class host controller, spec 1.2) driver
// - real-hardware driver arc item 4/5. See xhci.c's own top comment for
// the design story and documented scope limits (polling not IRQ-driven,
// root-hub ports only - no external hubs). Low/Full/High/SuperSpeed
// devices; class support is boot-protocol HID (two periodic slots,
// mouse/keyboard) and bulk endpoints for mass storage (usb_storage.c).
// Up to XHCI_MAX_SLOTS (4) devices.

// Finds the controller via PCI (class 0x0C, subclass 0x03, prog_if
// 0x30), resets it, brings up the Command/Event rings, starts it.
// Returns false if no xHCI controller exists or bring-up failed - a
// real, honest "nothing to do", matching every other driver's own
// lazy/optional bring-up convention.
bool xhci_init(void);

// How many real root-hub ports this controller reported (HCSPARAMS1
// MaxPorts) - kernel/drivers/usb/usbhc.c iterates 1..this when probing
// for devices, the xHCI equivalent of uhci.c's own fixed two ports.
int xhci_port_count(void);

// Full per-port enumeration (reset, Enable Slot, Address Device,
// GET_DESCRIPTOR x2/x3, SET_CONFIGURATION, Configure Endpoint) - see
// xhci.c. out->address carries the real hardware-assigned Slot ID
// (xHCI's own handle for every later operation on this device, not a
// software-chosen USB address the way uhci.c's own out->address is).
// Returns false if no device is attached on that port, or any step
// fails. Also fills the mass-storage fields when the device has a
// Bulk-Only SCSI interface.
bool xhci_enumerate_port(int port, usb_device_info* out);

// Arms a periodic Interrupt-IN transfer for the given slot's HID
// endpoint (slot 0=mouse, 1=keyboard - usbhc.c's own fixed two-slot
// convention, mirroring uhci.c's). buf must stay valid/stable memory.
void xhci_arm_periodic(int slot, const usb_device_info* dev, uint8_t* buf);
// True + fills *actual_len if the given slot's endpoint received a new
// report since the last poll. Internally drains any newly-available
// Event Ring entries (shared across both slots) and re-arms the
// completed endpoint's ring on its own - the caller never needs to
// call xhci_arm_periodic() again itself, same contract as
// uhci_poll_periodic().
bool xhci_poll_periodic(int slot, uint32_t* actual_len);

// Device-manager node of the controller (-1 if not initialized).
int xhci_device_node(void);

// Bulk endpoints for a device enumerated on hw slot `hw_slot_id` (the
// usb_device_info.address xhci_enumerate_port filled in).
bool xhci_configure_bulk(uint8_t hw_slot_id, uint8_t in_endpoint, uint8_t out_endpoint, uint16_t max_packet);
// One bulk transfer, polled to completion. buf must be identity-mapped
// (alloc_frame) memory - the controller DMAs straight into it. Returns
// bytes transferred, -1 on error/timeout, -2 if the endpoint stalled
// (already recovered: halt cleared, ring moved past the failed TD).
int xhci_bulk_transfer(uint8_t hw_slot_id, bool in, uint8_t* buf, uint32_t len);
// A control transfer on the device's EP0 (class requests).
int xhci_device_control(uint8_t hw_slot_id, uint8_t setup[8], uint8_t* data, uint16_t data_len, bool data_is_in);

#pragma GCC visibility pop
