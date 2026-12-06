// PCI enumeration via legacy config mechanism #1 (CONFIG_ADDRESS/CONFIG_DATA,
// ports 0xCF8/0xCFC). Scoped to bus 0 only, no PCI-to-PCI bridge recursion.

#include "pci.h"
#include "../io/io.h"
#include "../device_manager/device_manager.h"

static const uint16_t PCI_CONFIG_ADDRESS = 0xCF8;
static const uint16_t PCI_CONFIG_DATA = 0xCFC;

// offset must be 4-byte aligned; config space is dword-addressed.
uint32_t pci_config_read_dword(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    uint32_t address = (((uint32_t) 1) << 31)
        | (((uint32_t) bus) << 16)
        | (((uint32_t) device) << 11)
        | (((uint32_t) function) << 8)
        | ((uint32_t) (offset & 0xFC));
    outl(PCI_CONFIG_ADDRESS, address);
    return inl(PCI_CONFIG_DATA);
}

uint16_t pci_config_read_word(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    uint32_t dword = pci_config_read_dword(bus, device, function, offset);
    uint32_t shift = ((uint32_t) (offset & 2)) * 8;
    return (uint16_t) ((dword >> shift) & 0xFFFF);
}

uint8_t pci_config_read_byte(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    uint32_t dword = pci_config_read_dword(bus, device, function, offset);
    uint32_t shift = ((uint32_t) (offset & 3)) * 8;
    return (uint8_t) ((dword >> shift) & 0xFF);
}

void pci_config_write_dword(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value) {
    uint32_t address = (((uint32_t) 1) << 31)
        | (((uint32_t) bus) << 16)
        | (((uint32_t) device) << 11)
        | (((uint32_t) function) << 8)
        | ((uint32_t) (offset & 0xFC));
    outl(PCI_CONFIG_ADDRESS, address);
    outl(PCI_CONFIG_DATA, value);
}

// Masks off the low 4 flag bits of BAR0 to get the physical base address.
// Assumes the BAR is already assigned (true under QEMU/SeaBIOS); no size probing.
uint32_t pci_read_bar0(uint8_t bus, uint8_t device, uint8_t function) {
    uint32_t bar0 = pci_config_read_dword(bus, device, function, 0x10);
    return bar0 & ~((uint32_t) 0xF);
}

pci_device g_pci_devices[16];
int g_pci_device_count;

// Small local decimal-digit formatter (bus/device/function are always
// small, at most 2 digits) - no shared string-building helper exists in
// lib/strings.c for this (print_decimal writes straight to vga/serial,
// not into a caller buffer).
static void append_decimal(char* buf, int* pos, uint32_t value) {
    if (value >= 10) {
        append_decimal(buf, pos, value / 10);
    }
    buf[*pos] = (char) ('0' + (value % 10));
    *pos = *pos + 1;
}

static void pci_record_device(uint8_t bus, uint8_t device, uint8_t function) {
    if (g_pci_device_count >= 16) {
        return;
    }
    uint16_t vendor_id = pci_config_read_word(bus, device, function, 0x00);
    uint16_t device_id = pci_config_read_word(bus, device, function, 0x02);
    uint8_t class_code = pci_config_read_byte(bus, device, function, 0x0B);
    uint8_t subclass = pci_config_read_byte(bus, device, function, 0x0A);
    uint8_t prog_if = pci_config_read_byte(bus, device, function, 0x09);
    uint8_t header_type = pci_config_read_byte(bus, device, function, 0x0E);

    int i = g_pci_device_count;
    g_pci_devices[i].bus = bus;
    g_pci_devices[i].device = device;
    g_pci_devices[i].function = function;
    g_pci_devices[i].vendor_id = vendor_id;
    g_pci_devices[i].device_id = device_id;
    g_pci_devices[i].class_code = class_code;
    g_pci_devices[i].subclass = subclass;
    g_pci_devices[i].prog_if = prog_if;
    g_pci_devices[i].header_type = header_type;
    g_pci_device_count = g_pci_device_count + 1;

    // "PCI <device>.<function>" (bus is always 0 - this driver's own
    // scope) - a real, distinguishing name so multiple different real
    // devices never collide under one generic "PCI Device" upsert key.
    // vendor_id/device_id (the real hardware identity) rides in info
    // instead, not the display name.
    char name[16];
    name[0] = 'P'; name[1] = 'C'; name[2] = 'I'; name[3] = ' ';
    int pos = 4;
    append_decimal(name, &pos, device);
    name[pos] = '.';
    pos = pos + 1;
    append_decimal(name, &pos, function);
    name[pos] = '\0';
    g_pci_devices[i].node = device_manager_register(name, DEVICE_CATEGORY_PCI, ((uint32_t) vendor_id << 16) | device_id);
}

// No separate "present" bit - vendor ID 0xFFFF means no device.
static void pci_check_device(uint8_t bus, uint8_t device) {
    uint16_t vendor_id = pci_config_read_word(bus, device, 0, 0x00);
    if (vendor_id == 0xFFFF) {
        return;
    }
    pci_record_device(bus, device, 0);

    // Bit 7 marks a multi-function device; only then check functions 1-7.
    uint8_t header_type = pci_config_read_byte(bus, device, 0, 0x0E);
    if ((header_type & 0x80) != 0) {
        uint8_t function = 1;
        while (function < 8) {
            uint16_t fn_vendor_id = pci_config_read_word(bus, device, function, 0x00);
            if (fn_vendor_id != 0xFFFF) {
                pci_record_device(bus, device, function);
            }
            function = function + 1;
        }
    }
}

void pci_enumerate(void) {
    g_pci_device_count = 0;
    uint16_t device = 0;
    while (device < 32) {
        pci_check_device(0, (uint8_t) device);
        device = device + 1;
    }
}

int pci_node_of(uint8_t bus, uint8_t device, uint8_t function) {
    pci_enumerate();
    int i = 0;
    while (i < g_pci_device_count) {
        if (g_pci_devices[i].bus == bus && g_pci_devices[i].device == device
            && g_pci_devices[i].function == function) {
            return g_pci_devices[i].node;
        }
        i = i + 1;
    }
    return -1;
}
