// USB mass storage, Bulk-Only Transport (USB MSC BOT 1.0) + SCSI block
// commands - see usb_storage.h.
//
// Every command is three bulk transfers: a 31-byte Command Block Wrapper
// (OUT), an optional data stage (IN or OUT), and a 13-byte Command
// Status Wrapper (IN) whose tag must echo the CBW's. One identity-mapped
// frame per device holds the CBW, CSW and a 512-byte data bounce area,
// since the controller DMAs directly into it. Each public call runs with
// interrupts off: the timer ISR polls HID devices on the same xHCI event
// ring, and must not consume this command's completion events.

#include "usb_storage.h"
#include "xhci.h"
#include "../device_manager/device_manager.h"
#include "../../mm/frames/frames.h"

#define CBW_SIGNATURE 0x43425355  // "USBC"
#define CSW_SIGNATURE 0x53425355  // "USBS"
#define CBW_LEN 31
#define CSW_LEN 13
#define CBW_FLAG_IN 0x80
#define BLOCK_SIZE 512

#define SCSI_TEST_UNIT_READY 0x00
#define SCSI_REQUEST_SENSE 0x03
#define SCSI_INQUIRY 0x12
#define SCSI_READ_CAPACITY_10 0x25
#define SCSI_READ_10 0x28
#define SCSI_WRITE_10 0x2A

// Offsets inside the per-device DMA frame.
#define FRAME_CBW 0
#define FRAME_CSW 64
#define FRAME_DATA 512

typedef struct {
    uint8_t hw_slot;
    uint8_t* frame;
    uint32_t tag;
    uint32_t sectors;
    char vendor[9];
    char product[17];
} usb_storage_device;

static usb_storage_device g_devices_msc[USB_STORAGE_MAX];
static int g_count;

static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    if ((saved_flags & 0x200) != 0) {
        __asm__ volatile("sti" : : : "memory");
    }
}

static void wr32le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16);
    p[3] = (uint8_t) (v >> 24);
}

static uint32_t rd32le(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint32_t rd32be(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static void zero_bytes(uint8_t* p, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        p[i] = 0;
        i = i + 1;
    }
}

static void copy_bytes(uint8_t* dst, const uint8_t* src, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = src[i];
        i = i + 1;
    }
}

// Bulk-Only Mass Storage Reset + clearing both endpoints' halts: the
// recovery the BOT spec prescribes after a phase error or bad CSW.
static void reset_recovery(usb_storage_device* d) {
    uint8_t setup[8] = { 0x21, 0xFF, 0, 0, 0, 0, 0, 0 };  // class, interface 0, BOMSR
    xhci_device_control(d->hw_slot, setup, NULL, 0, true);
}

// One SCSI command. data_len bytes move through the frame's data area
// (at most BLOCK_SIZE). True only if the CSW is valid, matches the tag
// and reports status 0 (command passed).
static bool scsi_command(usb_storage_device* d, const uint8_t* cdb, uint8_t cdb_len, bool data_in, uint32_t data_len) {
    uint8_t* cbw = &d->frame[FRAME_CBW];
    uint8_t* csw = &d->frame[FRAME_CSW];
    d->tag = d->tag + 1;
    zero_bytes(cbw, CBW_LEN);
    wr32le(&cbw[0], CBW_SIGNATURE);
    wr32le(&cbw[4], d->tag);
    wr32le(&cbw[8], data_len);
    cbw[12] = data_in ? CBW_FLAG_IN : 0;
    cbw[13] = 0;  // LUN 0
    cbw[14] = cdb_len;
    copy_bytes(&cbw[15], cdb, cdb_len);
    if (xhci_bulk_transfer(d->hw_slot, false, cbw, CBW_LEN) != CBW_LEN) {
        reset_recovery(d);
        return false;
    }
    if (data_len > 0) {
        int n = xhci_bulk_transfer(d->hw_slot, data_in, &d->frame[FRAME_DATA], data_len);
        if (n == -1) {
            reset_recovery(d);
            return false;
        }
        // n == -2: the device stalled the data stage (already cleared) -
        // the CSW below still reports what happened.
    }
    zero_bytes(csw, CSW_LEN);
    int got = xhci_bulk_transfer(d->hw_slot, true, csw, CSW_LEN);
    if (got == -2) {
        got = xhci_bulk_transfer(d->hw_slot, true, csw, CSW_LEN);  // spec: retry the CSW once after a stall
    }
    if (got != CSW_LEN || rd32le(&csw[0]) != CSW_SIGNATURE || rd32le(&csw[4]) != d->tag) {
        reset_recovery(d);
        return false;
    }
    return csw[12] == 0;
}

static bool inquiry(usb_storage_device* d) {
    uint8_t cdb[6] = { SCSI_INQUIRY, 0, 0, 0, 36, 0 };
    if (!scsi_command(d, cdb, 6, true, 36)) {
        return false;
    }
    const uint8_t* data = &d->frame[FRAME_DATA];
    if ((data[0] & 0x1F) != 0x00) {
        return false;  // not a direct-access block device (e.g. a CD-ROM)
    }
    int i = 0;
    while (i < 8) {
        d->vendor[i] = (char) data[8 + i];
        i = i + 1;
    }
    d->vendor[8] = '\0';
    i = 0;
    while (i < 16) {
        d->product[i] = (char) data[16 + i];
        i = i + 1;
    }
    d->product[16] = '\0';
    return true;
}

// A freshly attached unit commonly reports "not ready / unit attention"
// once; REQUEST SENSE clears that condition before the retry.
static bool wait_ready(usb_storage_device* d) {
    int attempt = 0;
    while (attempt < 5) {
        uint8_t cdb[6] = { SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0 };
        if (scsi_command(d, cdb, 6, false, 0)) {
            return true;
        }
        uint8_t sense[6] = { SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0 };
        scsi_command(d, sense, 6, true, 18);
        attempt = attempt + 1;
    }
    return false;
}

static bool read_capacity(usb_storage_device* d) {
    uint8_t cdb[10] = { SCSI_READ_CAPACITY_10, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (!scsi_command(d, cdb, 10, true, 8)) {
        return false;
    }
    uint32_t last_lba = rd32be(&d->frame[FRAME_DATA]);
    uint32_t block_size = rd32be(&d->frame[FRAME_DATA + 4]);
    if (block_size != BLOCK_SIZE || last_lba == 0xFFFFFFFF) {
        return false;  // 4K-sector media / >2TB need READ CAPACITY(16) - out of scope
    }
    d->sectors = last_lba + 1;
    return true;
}

static void register_node(usb_storage_device* d, const usbhc_device_info* info, int index) {
    char name[24];
    const char* prefix = "USB disk ";
    int i = 0;
    while (prefix[i] != '\0') {
        name[i] = prefix[i];
        i = i + 1;
    }
    name[i] = (char) ('0' + index);
    name[i + 1] = '\0';
    int node = device_manager_register_child(name, DEVICE_CATEGORY_STORAGE, d->sectors / 2048,
                                             usbhc_controller_node(info->is_xhci));
    device_manager_bind(node, "USB mass storage (BOT/SCSI)");
}

bool usb_storage_attach(const usbhc_device_info* info) {
    if (!info->is_mass_storage || !info->is_xhci || g_count >= USB_STORAGE_MAX) {
        return false;
    }
    usb_storage_device* d = &g_devices_msc[g_count];
    d->hw_slot = info->handle;
    d->tag = 0;
    d->frame = (uint8_t*) alloc_frame();
    if (d->frame == NULL) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    bool ok = xhci_configure_bulk(d->hw_slot, info->bulk_in_endpoint, info->bulk_out_endpoint, info->bulk_max_packet)
        && inquiry(d) && wait_ready(d) && read_capacity(d);
    restore_interrupts(flags);
    if (!ok) {
        free_frame(d->frame);
        return false;
    }
    register_node(d, info, g_count);
    g_count = g_count + 1;
    return true;
}

int usb_storage_count(void) {
    return g_count;
}

uint32_t usb_storage_sectors(int index) {
    return index >= 0 && index < g_count ? g_devices_msc[index].sectors : 0;
}

static bool transfer_sector(int index, uint32_t lba, uint8_t* buffer, bool write) {
    if (index < 0 || index >= g_count || lba >= g_devices_msc[index].sectors) {
        return false;
    }
    usb_storage_device* d = &g_devices_msc[index];
    uint8_t cdb[10] = { write ? SCSI_WRITE_10 : SCSI_READ_10, 0, (uint8_t) (lba >> 24), (uint8_t) (lba >> 16),
                        (uint8_t) (lba >> 8), (uint8_t) lba, 0, 0, 1, 0 };  // transfer length = 1 block
    uint64_t flags = disable_interrupts();
    if (write) {
        copy_bytes(&d->frame[FRAME_DATA], buffer, BLOCK_SIZE);
    }
    bool ok = scsi_command(d, cdb, 10, !write, BLOCK_SIZE);
    if (ok && !write) {
        copy_bytes(buffer, &d->frame[FRAME_DATA], BLOCK_SIZE);
    }
    restore_interrupts(flags);
    return ok;
}

bool usb_storage_read_sector(int index, uint32_t lba, uint8_t* buffer) {
    return transfer_sector(index, lba, buffer, false);
}

bool usb_storage_write_sector(int index, uint32_t lba, const uint8_t* buffer) {
    return transfer_sector(index, lba, (uint8_t*) buffer, true);
}
