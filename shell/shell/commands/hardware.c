#include "hardware.h"
#include "net.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/drivers/pci/pci.h"
#include "../../../kernel/drivers/device_manager/device_manager.h"
#include "../../../kernel/net/netdev/netdev.h"
#include "../../../kernel/net/pcnet/pcnet.h"
#include "../../../kernel/drivers/usb/usb_hid.h"
#include "../../../kernel/net/rtw89/rtw89.h"

void cmd_pci(void) {
    pci_enumerate();
    vga_print("pci devices: 0x");
    serial_print("pci devices: 0x");
    print_hex((uint64_t) g_pci_device_count);
    int i = 0;
    while (i < g_pci_device_count) {
        pci_device* d = &g_pci_devices[i];
        vga_print(" ");
        serial_print(" ");
        print_hex((uint64_t) d->bus);
        vga_print(":");
        serial_print(":");
        print_hex((uint64_t) d->device);
        vga_print(".");
        serial_print(".");
        print_hex((uint64_t) d->function);
        vga_print(" vendor=0x");
        serial_print(" vendor=0x");
        print_hex((uint64_t) d->vendor_id);
        vga_print(" device=0x");
        serial_print(" device=0x");
        print_hex((uint64_t) d->device_id);
        vga_print(" class=0x");
        serial_print(" class=0x");
        print_hex((uint64_t) d->class_code);
        vga_print(" subclass=0x");
        serial_print(" subclass=0x");
        print_hex((uint64_t) d->subclass);
        i = i + 1;
    }
}

static const char* category_label(int category) {
    if (category == DEVICE_CATEGORY_PCI) {
        return " [PCI]";
    }
    if (category == DEVICE_CATEGORY_PLATFORM) {
        return " [PLATFORM]";
    }
    if (category == DEVICE_CATEGORY_INPUT) {
        return " [INPUT]";
    }
    if (category == DEVICE_CATEGORY_BUS) {
        return " [BUS]";
    }
    if (category == DEVICE_CATEGORY_USB) {
        return " [USB]";
    }
    if (category == DEVICE_CATEGORY_CPU) {
        return " [CPU]";
    }
    if (category == DEVICE_CATEGORY_STORAGE) {
        return " [STORAGE]";
    }
    return " [?]";
}

static void print_device_subtree(int parent, int depth) {
    int i = 0;
    while (i < MAX_DEVICES) {
        int node_parent;
        char driver[DEVICE_DRIVER_NAME_MAX];
        char name[32];
        int category;
        uint32_t info;
        if (device_manager_node(i, &node_parent, driver) && node_parent == parent
            && device_manager_get(i, name, &category, &info)) {
            int d = 0;
            while (d < depth) {
                vga_print("  ");
                serial_print("  ");
                d = d + 1;
            }
            vga_print(name);
            serial_print(name);
            vga_print(category_label(category));
            serial_print(category_label(category));
            vga_print(" info=0x");
            serial_print(" info=0x");
            print_hex((uint64_t) info);
            if (driver[0] != '\0') {
                vga_print(" -> ");
                serial_print(" -> ");
                vga_print(driver);
                serial_print(driver);
            }
            vga_print("\n");
            serial_print("\n");
            print_device_subtree(i, depth + 1);
        }
        i = i + 1;
    }
}

// The device tree (kernel/drivers/device_manager): bus nodes at the
// root, each device under the bus or controller it was found on, with
// the driver that claimed it.
void cmd_devices(void) {
    print_device_subtree(-1, 0);
}

void cmd_nic(void) {
    bool ok = netdev_eth_init();
    if (!ok) {
        vga_print("nic: no e1000 or PCnet found");
        serial_print("nic: no e1000 or PCnet found");
        return;
    }
    uint8_t mac[6];
    netdev_eth_get_mac(&mac[0]);
    vga_print(netdev_eth_name());
    serial_print(netdev_eth_name());
    vga_print(" mac=");
    serial_print(" mac=");
    print_mac(&mac[0]);
    bool link_up = netdev_eth_link_up();
    vga_print(" link_up=0x");
    serial_print(" link_up=0x");
    print_hex((uint64_t) link_up);
    if (pcnet_present()) {
        vga_print(" csr0=0x");
        serial_print(" csr0=0x");
        print_hex(pcnet_csr0());
    }
}

// Real, hand-checkable window into kernel/drivers/usb/usb_hid.c's own
// live, polled state - same role cmd_mouse (shell/shell/commands/gui.c)
// plays for the PS/2 driver. Deliberately doesn't re-run usbhc_init()/
// usb_bus_probe() - those already ran once at boot (kmain.c); this just
// reports whatever they found.
void cmd_usbinfo(void) {
    vga_print("usb mouse present=0x");
    serial_print("usb mouse present=0x");
    print_hex((uint64_t) g_usb_mouse_present);
    vga_print(" x=0x");
    serial_print(" x=0x");
    print_hex((uint64_t) g_usb_mouse_x);
    vga_print(" y=0x");
    serial_print(" y=0x");
    print_hex((uint64_t) g_usb_mouse_y);
    vga_print(" buttons=0x");
    serial_print(" buttons=0x");
    print_hex((uint64_t) g_usb_mouse_buttons);
    vga_print(" reports=0x");
    serial_print(" reports=0x");
    print_hex((uint64_t) g_usb_mouse_report_count);
    vga_print("  usb keyboard present=0x");
    serial_print("  usb keyboard present=0x");
    print_hex((uint64_t) g_usb_keyboard_present);
    vga_print(" modifiers=0x");
    serial_print(" modifiers=0x");
    print_hex((uint64_t) g_usb_key_modifiers);
    vga_print(" keycodes=0x");
    serial_print(" keycodes=0x");
    int i = 0;
    while (i < 6) {
        print_hex((uint64_t) g_usb_last_keycodes[i]);
        vga_print(" ");
        serial_print(" ");
        i = i + 1;
    }
    vga_print("events=0x");
    serial_print("events=0x");
    print_hex((uint64_t) g_usb_key_event_count);
}

// Real, hand-checkable window into kernel/net/rtw89/rtw89.c's own
// boot-time firmware-download attempt (real-hardware driver arc item
// 5, Phase 1) - same "report already-run boot state, don't re-trigger
// a real hardware operation" convention as cmd_usbinfo() above.
// status: 0=initial,1=ongoing,2=checksum fail,3=security fail,
// 4=CV mismatch,6=WCPU_FWDL_RDY,7=WCPU_FW_INIT_RDY (real success).
void cmd_wifi(void) {
    vga_print("rtw89 fwdl_status=0x");
    serial_print("rtw89 fwdl_status=0x");
    print_hex((uint64_t) g_rtw89_fwdl_status);
}
