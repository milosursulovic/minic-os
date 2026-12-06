#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The device model (Faza I point 9): a tree, not a flat list.
//
//   Device Manager
//   ├── PCI bus                       (bus node)
//   │   ├── PCI 3.0  -> e1000         (a PCI function, bound to its driver)
//   │   ├── PCI 1.2  -> UHCI
//   │   │   └── USB Keyboard          (USB devices hang off their controller)
//   │   └── ...
//   └── Platform                      (bus node)
//       ├── ACPI
//       │   ├── CPU 0 ...
//       │   └── I/O APIC
//       ├── PS/2 Keyboard, CMOS RTC, ...
//
// Buses enumerate what physically exists (pci_enumerate() registers every
// function it finds); a driver that recognizes one binds to that node
// (device_manager_bind) instead of inventing a second entry. Platform
// devices with no enumerable bus register under the Platform node.
#define MAX_DEVICES 48

#define DEVICE_CATEGORY_PCI 1
#define DEVICE_CATEGORY_PLATFORM 2
#define DEVICE_CATEGORY_INPUT 3
#define DEVICE_CATEGORY_BUS 4
#define DEVICE_CATEGORY_USB 5
#define DEVICE_CATEGORY_CPU 6
#define DEVICE_CATEGORY_STORAGE 7

#define DEVICE_DRIVER_NAME_MAX 32

typedef struct {
    bool used;
    char name[32];
    int category;
    // Category-specific: PCI/USB pack (vendor_id << 16 | device_id);
    // INPUT is the IRQ number; CPU is the APIC id; STORAGE is the size in
    // MB; BUS is 0.
    uint32_t info;
    int parent;  // -1 = a root (bus) node
    char driver[DEVICE_DRIVER_NAME_MAX];  // "" = no driver bound
} device_entry;

extern device_entry g_devices[MAX_DEVICES];
extern int g_device_count;
extern int g_device_bus_pci;
extern int g_device_bus_platform;

// Creates the root bus nodes. Must run before any registration.
void device_manager_init(void);
// Under the default parent for the category (PCI -> PCI bus, everything
// else -> Platform). Re-registering the same name/category/parent
// updates info instead of adding a duplicate.
int device_manager_register(const char* name, int category, uint32_t info);
int device_manager_register_child(const char* name, int category, uint32_t info, int parent);
// Marks the node as claimed by a driver. False for a bad index.
bool device_manager_bind(int index, const char* driver);
bool device_manager_get(int index, char* name_out, int* category_out, uint32_t* info_out);
bool device_manager_get_in_category(int category, int category_index, char* name_out, uint32_t* info_out);
// Tree data for one node: its parent index and bound driver ("" if none).
bool device_manager_node(int index, int* parent_out, char* driver_out);

#pragma GCC visibility pop
