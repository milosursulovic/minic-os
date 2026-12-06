#include "usb_bus.h"
#include "usbhc.h"
#include "usb_hid.h"
#include "usb_storage.h"

void usb_bus_probe(void) {
    usbhc_device_info info;
    while (usbhc_enumerate_next(&info)) {
        if (!usb_storage_attach(&info)) {
            usb_hid_attach(&info);
        }
    }
}
