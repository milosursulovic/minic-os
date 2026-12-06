#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

typedef struct {
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t header_type;
    int node;  // its device-manager node index
} pci_device;

extern pci_device g_pci_devices[16];
extern int g_pci_device_count;

uint32_t pci_config_read_dword(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);
uint16_t pci_config_read_word(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);
uint8_t pci_config_read_byte(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);
void pci_config_write_dword(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value);
uint32_t pci_read_bar0(uint8_t bus, uint8_t device, uint8_t function);
void pci_enumerate(void);
// Device-manager node of the function at bus:device.function (enumerating
// first if needed), for a driver to bind to; -1 if there is none.
int pci_node_of(uint8_t bus, uint8_t device, uint8_t function);

#pragma GCC visibility pop
