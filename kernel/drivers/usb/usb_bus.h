#pragma once

#pragma GCC visibility push(hidden)

// USB device discovery (Faza I point 9): enumerates every port of every
// host controller usbhc_init() brought up and hands each device to the
// class driver that claims it - mass storage (usb_storage.c) or HID
// (usb_hid.c). A device no class driver recognizes stays unclaimed.
void usb_bus_probe(void);

#pragma GCC visibility pop
