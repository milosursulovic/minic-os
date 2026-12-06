// Shared config-descriptor walk - see usb_descriptor.h. Extracted
// verbatim from uhci.c's own uhci_enumerate_port() (pure refactor, zero
// behavior change) so kernel/drivers/usb/xhci.c can reuse the identical
// parse instead of a second, drifting copy.

#include "usb_descriptor.h"

bool parse_hid_endpoint(const uint8_t* config_buf, int len, uint8_t* endpoint_out, uint8_t* protocol_out) {
    uint8_t pending_protocol = 0;
    uint8_t found_endpoint = 0;
    uint8_t found_protocol = 0;
    int pos = 0;
    while (pos + 1 < len) {
        uint8_t desc_len = config_buf[pos];
        uint8_t desc_type = config_buf[pos + 1];
        if (desc_len == 0) {
            break;
        }
        if (desc_type == 0x04 && pos + 7 < len) {  // INTERFACE descriptor
            pending_protocol = config_buf[pos + 7];  // bInterfaceProtocol
        } else if (desc_type == 0x05 && pos + 6 < len) {  // ENDPOINT descriptor
            uint8_t ep_addr = config_buf[pos + 2];
            uint8_t ep_attr = config_buf[pos + 3];
            if ((ep_addr & 0x80) != 0 && (ep_attr & 0x03) == 0x03 && found_endpoint == 0) {
                found_endpoint = (uint8_t) (ep_addr & 0x0F);
                found_protocol = pending_protocol;
            }
        }
        pos = pos + desc_len;
    }
    if (found_endpoint == 0) {
        return false;
    }
    *endpoint_out = found_endpoint;
    *protocol_out = found_protocol;
    return true;
}

bool parse_mass_storage(const uint8_t* config_buf, int len, usb_device_info* info) {
    bool in_msc_interface = false;
    uint8_t bulk_in = 0;
    uint8_t bulk_out = 0;
    uint16_t max_packet = 0;
    int pos = 0;
    while (pos + 1 < len) {
        uint8_t desc_len = config_buf[pos];
        uint8_t desc_type = config_buf[pos + 1];
        if (desc_len == 0 || pos + desc_len > len) {
            break;
        }
        if (desc_type == 0x04 && desc_len >= 9) {  // INTERFACE
            if (bulk_in != 0 && bulk_out != 0) {
                break;  // already have a complete one
            }
            in_msc_interface = config_buf[pos + 5] == USB_CLASS_MASS_STORAGE
                && config_buf[pos + 6] == USB_MSC_SUBCLASS_SCSI && config_buf[pos + 7] == USB_MSC_PROTOCOL_BOT;
            bulk_in = 0;
            bulk_out = 0;
        } else if (desc_type == 0x05 && desc_len >= 7 && in_msc_interface) {  // ENDPOINT
            uint8_t ep_addr = config_buf[pos + 2];
            uint8_t ep_attr = config_buf[pos + 3];
            uint16_t mps = (uint16_t) (config_buf[pos + 4] | (config_buf[pos + 5] << 8));
            if ((ep_attr & 0x03) == 0x02) {  // bulk
                if ((ep_addr & 0x80) != 0) {
                    bulk_in = (uint8_t) (ep_addr & 0x0F);
                } else {
                    bulk_out = (uint8_t) (ep_addr & 0x0F);
                }
                max_packet = (uint16_t) (mps & 0x7FF);
            }
        }
        pos = pos + desc_len;
    }
    if (!in_msc_interface || bulk_in == 0 || bulk_out == 0) {
        return false;
    }
    info->is_mass_storage = true;
    info->bulk_in_endpoint = bulk_in;
    info->bulk_out_endpoint = bulk_out;
    info->bulk_max_packet = max_packet;
    return true;
}
