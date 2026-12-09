// Bochs/QEMU VBE "DISPI" extension: sets a linear framebuffer mode via
// plain port I/O, no VESA BIOS calls needed (real/unreal mode only, and
// we're already in long mode by the time any driver runs). The LFB's
// physical base comes from the VGA-class PCI device's own BAR0 - same
// discover-then-map_page() pattern net/e1000.c already established for
// its MMIO registers.

#include "vbe.h"
#include "../io/io.h"
#include "../pci/pci.h"
#include "../device_manager/device_manager.h"
#include "../../mm/paging/paging.h"
#include "../../mm/frames/frames.h"
#include "../../gfx/font/font.h"

static const uint16_t VBE_DISPI_IOPORT_INDEX = 0x01CE;
static const uint16_t VBE_DISPI_IOPORT_DATA = 0x01CF;

static const uint16_t VBE_DISPI_INDEX_ID = 0;
static const uint16_t VBE_DISPI_INDEX_XRES = 1;
static const uint16_t VBE_DISPI_INDEX_YRES = 2;
static const uint16_t VBE_DISPI_INDEX_BPP = 3;
static const uint16_t VBE_DISPI_INDEX_ENABLE = 4;
static const uint16_t VBE_DISPI_INDEX_VIRT_WIDTH = 6;
static const uint16_t VBE_DISPI_INDEX_X_OFFSET = 8;
static const uint16_t VBE_DISPI_INDEX_Y_OFFSET = 9;

static const uint16_t VBE_DISPI_DISABLED = 0x00;
static const uint16_t VBE_DISPI_ENABLED = 0x01;
// With this set in ENABLE, XRES/YRES/BPP read back the adapter's maximums
// instead of the current mode.
static const uint16_t VBE_DISPI_GETCAPS = 0x02;
static const uint16_t VBE_DISPI_LFB_ENABLED = 0x40;

// Below this, port 0x1CE/0x1CF isn't a real DISPI interface. NOT
// sufficient on its own though - an unassigned real I/O port typically
// reads back as 0xFFFF (floating bus), which is >= this threshold and
// would pass the check on real hardware even though no DISPI interface
// exists there at all. See the real vendor/device ID check in
// find_vga_device() below, added after this exact false positive let
// vbe_init() proceed on a real Intel HD Graphics laptop, map that GPU's
// real MMIO register aperture (its PCI BAR0, discovered as a genuine
// class-0x03 VGA device) as if it were a Bochs-style linear framebuffer,
// and blast raw pixel writes into real display-controller registers -
// breaking the physical display within seconds. Real hardware simply
// does not implement this Bochs/QEMU-specific "DISPI" register
// interface; only emulated/paravirtualized VGA adapters do.
static const uint16_t VBE_DISPI_ID_MIN = 0xB0C0;

// The only VGA-class devices known to implement the Bochs DISPI register
// interface this driver relies on: QEMU/Bochs standard VGA (vendor
// 0x1234 - the well-known "Plex86/Bochs VGA" ID QEMU's `-vga std` uses)
// and VirtualBox's VBoxVGA (vendor 0x80EE), which emulates the same
// DISPI registers for compatibility. Any other vendor (Intel/AMD/Nvidia
// real hardware included) is real silicon this driver must never touch.
static const uint16_t VBE_VENDOR_QEMU_BOCHS = 0x1234;
static const uint16_t VBE_VENDOR_VIRTUALBOX = 0x80EE;

static const uint64_t FB_VADDR = 0x70000000;

uint64_t g_fb_vaddr;
uint32_t g_fb_width;
uint32_t g_fb_height;
uint32_t g_fb_pitch;
bool g_fb_enabled;

static uint32_t g_fb_lfb_phys;
// Video memory the DISPI adapter really has (measured by probe_vram()),
// 0 when unknown (a bootloader-set framebuffer).
static uint32_t g_fb_vram_bytes;
// Pages of the LFB mapped at FB_VADDR so far - a mode switch to a bigger
// mode maps only the pages past this. The LFB base never moves.
static uint32_t g_fb_mapped_pages;
// The mode came from vbe_init() (DISPI), so vbe_set_mode() can change it;
// a bootloader-negotiated framebuffer stays at whatever it was given.
static bool g_fb_dispi;

static void vbe_write_reg(uint16_t index, uint16_t value) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
}

uint16_t vbe_read_reg(uint16_t index) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    return inw(VBE_DISPI_IOPORT_DATA);
}

uint32_t vbe_vram_bytes(void) {
    return g_fb_vram_bytes;
}

uint32_t vbe_lfb_phys(void) {
    return g_fb_lfb_phys;
}

static bool find_vga_device(uint8_t* bus_out, uint8_t* device_out, uint8_t* function_out) {
    pci_enumerate();
    int i = 0;
    while (i < g_pci_device_count) {
        if (g_pci_devices[i].class_code == 0x03
            && (g_pci_devices[i].vendor_id == VBE_VENDOR_QEMU_BOCHS
                || g_pci_devices[i].vendor_id == VBE_VENDOR_VIRTUALBOX)) {
            *bus_out = g_pci_devices[i].bus;
            *device_out = g_pci_devices[i].device;
            *function_out = g_pci_devices[i].function;
            return true;
        }
        i = i + 1;
    }
    return false;
}

// Shared by vbe_init() and vbe_init_multiboot() - maps `total_bytes`
// worth of pages starting at physical `phys` to FB_VADDR, writable/non-exec.
static bool map_framebuffer_pages(uint64_t phys, uint32_t total_bytes) {
    uint32_t pages = (total_bytes + 4095) / 4096;
    uint32_t page = g_fb_mapped_pages;
    while (page < pages) {
        uint64_t vaddr = FB_VADDR + ((uint64_t) page * 4096);
        uint64_t paddr = phys + ((uint64_t) page * 4096);
        if (!map_page(vaddr, paddr, 0x02 | PAGE_NX)) {  // framebuffer: writable, non-exec
            return false;
        }
        page = page + 1;
        g_fb_mapped_pages = page;
    }
    return true;
}

// Size of the adapter's memory BAR (standard PCI sizing: write all ones,
// read back the size mask, restore), with memory decoding off meanwhile
// so nothing is decoded at the bogus all-ones address.
static uint32_t pci_bar0_size(uint8_t bus, uint8_t device, uint8_t function) {
    uint32_t command = pci_config_read_dword(bus, device, function, 0x04);
    pci_config_write_dword(bus, device, function, 0x04, command & ~(uint32_t) 0x02);
    uint32_t original = pci_config_read_dword(bus, device, function, 0x10);
    pci_config_write_dword(bus, device, function, 0x10, 0xFFFFFFFFu);
    uint32_t mask = pci_config_read_dword(bus, device, function, 0x10) & ~(uint32_t) 0xF;
    pci_config_write_dword(bus, device, function, 0x10, original);
    pci_config_write_dword(bus, device, function, 0x04, command);
    return mask == 0 ? 0 : ~mask + 1;
}

#define VRAM_PROBE_STEP 0x10000u            // 64KB
#define VRAM_PROBE_MAX (64u * 1024 * 1024)  // more than any mode here needs

// Whether the last dword of the 64KB chunk `chunk` is real video memory:
// it keeps what's written there, and writing it doesn't alias offset 0
// (memory smaller than the BAR may wrap around). Both dwords restored.
static bool vram_chunk_backed(volatile uint32_t* lfb, uint32_t chunk) {
    volatile uint32_t* probe = &lfb[((chunk + 1) * VRAM_PROBE_STEP - 4) / 4];
    uint32_t saved_probe = *probe;
    uint32_t saved_first = lfb[0];
    lfb[0] = 0x5A5A5A5Au;
    *probe = 0xA5C3E10Fu;
    bool backed = *probe == 0xA5C3E10Fu && lfb[0] == 0x5A5A5A5Au;
    *probe = saved_probe;
    lfb[0] = saved_first;
    return backed;
}

// VirtualBox accepts a DISPI mode bigger than the VM's video memory (it
// reads back as set), and every pixel written past the real memory then
// traps to the hypervisor - a desktop that big looks frozen. So measure:
// the BAR bounds the search, a binary search over 64KB chunks finds where
// the backed memory ends. `known` bytes (the boot mode) are certainly backed.
static uint32_t probe_vram(uint32_t bar_size, uint32_t known) {
    uint32_t limit = bar_size != 0 && bar_size < VRAM_PROBE_MAX ? bar_size : VRAM_PROBE_MAX;
    if (!map_framebuffer_pages((uint64_t) g_fb_lfb_phys, limit)) {
        return known;
    }
    volatile uint32_t* lfb = (volatile uint32_t*) FB_VADDR;
    uint32_t lo = known / VRAM_PROBE_STEP;  // chunks [0, lo) are backed
    uint32_t hi = limit / VRAM_PROBE_STEP;  // chunks [hi, ...) are not
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (vram_chunk_backed(lfb, mid)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo * VRAM_PROBE_STEP > known ? lo * VRAM_PROBE_STEP : known;
}

static void dispi_program(uint32_t width, uint32_t height) {
    vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    vbe_write_reg(VBE_DISPI_INDEX_XRES, (uint16_t) width);
    vbe_write_reg(VBE_DISPI_INDEX_YRES, (uint16_t) height);
    vbe_write_reg(VBE_DISPI_INDEX_BPP, 32);
    vbe_write_reg(VBE_DISPI_INDEX_VIRT_WIDTH, (uint16_t) width);
    vbe_write_reg(VBE_DISPI_INDEX_X_OFFSET, 0);
    vbe_write_reg(VBE_DISPI_INDEX_Y_OFFSET, 0);
    vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
}

void vbe_max_mode(uint32_t* width_out, uint32_t* height_out) {
    if (!g_fb_dispi) {
        *width_out = g_fb_width;
        *height_out = g_fb_height;
        return;
    }
    // Asked once: the capabilities never change, and each ENABLE write
    // makes QEMU rebuild the adapter's memory mapping (tens of ms, with
    // the timer interrupt held off - display_info is polled).
    static uint32_t max_w;
    static uint32_t max_h;
    if (max_w == 0) {
        vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED | VBE_DISPI_GETCAPS);
        max_w = vbe_read_reg(VBE_DISPI_INDEX_XRES);
        max_h = vbe_read_reg(VBE_DISPI_INDEX_YRES);
        vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
    }
    *width_out = max_w;
    *height_out = max_h;
}

bool vbe_set_mode(uint32_t width, uint32_t height) {
    if (!g_fb_enabled || !g_fb_dispi) {
        return false;
    }
    if (width == g_fb_width && height == g_fb_height) {
        return true;
    }
    uint32_t max_w;
    uint32_t max_h;
    vbe_max_mode(&max_w, &max_h);
    if (width < 640 || height < 480 || width > max_w || height > max_h || width % 8 != 0) {
        return false;
    }
    if (g_fb_vram_bytes != 0 && (uint64_t) width * 4 * height > g_fb_vram_bytes) {
        return false;  // doesn't fit the video memory (see probe_vram)
    }
    dispi_program(width, height);
    // The adapter shrinks a mode its video memory can't hold instead of
    // refusing it - read back what it actually took.
    bool took = vbe_read_reg(VBE_DISPI_INDEX_XRES) == width && vbe_read_reg(VBE_DISPI_INDEX_YRES) == height;
    if (!took || !map_framebuffer_pages((uint64_t) g_fb_lfb_phys, width * 4 * height)) {
        dispi_program(g_fb_width, g_fb_height);
        return false;
    }
    g_fb_width = width;
    g_fb_height = height;
    g_fb_pitch = width * 4;
    return true;
}

bool vbe_init(uint32_t width, uint32_t height) {
    if (vbe_read_reg(VBE_DISPI_INDEX_ID) < VBE_DISPI_ID_MIN) {
        return false;
    }

    uint8_t bus, device, function;
    if (!find_vga_device(&bus, &device, &function)) {
        return false;
    }
    uint32_t lfb_phys = pci_read_bar0(bus, device, function);
    if (lfb_phys == 0) {
        return false;
    }

    dispi_program(width, height);

    uint32_t pitch = width * 4;
    uint32_t total_bytes = pitch * height;
    if (!map_framebuffer_pages((uint64_t) lfb_phys, total_bytes)) {
        return false;
    }

    g_fb_lfb_phys = lfb_phys;
    g_fb_vaddr = FB_VADDR;
    g_fb_width = width;
    g_fb_height = height;
    g_fb_pitch = pitch;
    g_fb_enabled = true;
    g_fb_dispi = true;
    g_fb_vram_bytes = probe_vram(pci_bar0_size(bus, device, function), total_bytes);
    device_manager_bind(pci_node_of(bus, device, function), "Bochs VBE framebuffer");
    return true;
}

// Real linear framebuffer already negotiated by GRUB/QEMU's own
// multiboot loader via VESA/GOP before the kernel ran (boot.s's MB_FLAGS
// bit2 request) - works on any real GPU, since the bootloader/firmware
// did the mode-setting, not this driver. Reads back whatever was
// actually granted (which may differ from the 800x600/32bpp requested)
// rather than assuming it.
bool vbe_init_multiboot(void) {
    if (g_multiboot_info_ptr == 0) {
        return false;
    }
    if (g_multiboot_magic == MULTIBOOT2_BOOTLOADER_MAGIC) {
        // Real safety gate, not redundant: if we actually booted via
        // multiboot2, g_multiboot_info_ptr points at a completely
        // different tag-list structure (see vbe_init_multiboot2()
        // below) - reading it as the multiboot1 flat struct here would
        // interpret unrelated memory as "flags"/"framebuffer_*", the
        // same false-positive-read bug class already found once for
        // real Bochs-DISPI hardware detection (project_vbe_real_hardware_bug).
        return false;
    }
    multiboot_info* info = (multiboot_info*) ((uint64_t) g_multiboot_info_ptr);
    if ((info->flags & MULTIBOOT_INFO_FLAG_FRAMEBUFFER) == 0) {
        return false;
    }
    if (info->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_RGB) {
        return false;
    }
    if (info->framebuffer_bpp != 32) {
        return false;
    }
    if (info->framebuffer_addr == 0) {
        return false;
    }

    uint32_t pitch = info->framebuffer_pitch;
    uint32_t height = info->framebuffer_height;
    uint32_t total_bytes = pitch * height;
    if (!map_framebuffer_pages(info->framebuffer_addr, total_bytes)) {
        return false;
    }

    g_fb_lfb_phys = (uint32_t) info->framebuffer_addr;
    g_fb_vaddr = FB_VADDR;
    g_fb_width = info->framebuffer_width;
    g_fb_height = height;
    g_fb_pitch = pitch;
    g_fb_enabled = true;
    device_manager_register("Multiboot Framebuffer", DEVICE_CATEGORY_PLATFORM, 0);
    return true;
}

// Real multiboot2 framebuffer path - the actual fix for real UEFI
// hardware (multiboot1's own video-mode request hard-failed boot under
// this dev laptop's UEFI GRUB, see reference_multiboot1_uefi_video_limitation
// / boot.s's own comment). Walks the real multiboot2 tag list (shared
// walker, frames.h's multiboot2_next_tag()) looking for the
// framebuffer info tag - same honest "graceful false, not assumed"
// validation vbe_init_multiboot() already established for multiboot1.
bool vbe_init_multiboot2(void) {
    if (g_multiboot_magic != MULTIBOOT2_BOOTLOADER_MAGIC || g_multiboot_info_ptr == 0) {
        return false;
    }
    multiboot2_info* mb2 = (multiboot2_info*) ((uint64_t) g_multiboot_info_ptr);
    multiboot2_tag* tag = (multiboot2_tag*) ((uint64_t) mb2 + sizeof(multiboot2_info));
    while (tag->type != MULTIBOOT2_TAG_TYPE_END) {
        if (tag->type == MULTIBOOT2_TAG_TYPE_FRAMEBUFFER) {
            multiboot2_tag_framebuffer* fb = (multiboot2_tag_framebuffer*) tag;
            if (fb->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_RGB) {
                return false;
            }
            if (fb->framebuffer_bpp != 32) {
                return false;
            }
            if (fb->framebuffer_addr == 0) {
                return false;
            }
            uint32_t pitch = fb->framebuffer_pitch;
            uint32_t height = fb->framebuffer_height;
            uint32_t total_bytes = pitch * height;
            if (!map_framebuffer_pages(fb->framebuffer_addr, total_bytes)) {
                return false;
            }
            g_fb_lfb_phys = (uint32_t) fb->framebuffer_addr;
            g_fb_vaddr = FB_VADDR;
            g_fb_width = fb->framebuffer_width;
            g_fb_height = height;
            g_fb_pitch = pitch;
            g_fb_enabled = true;
            device_manager_register("Multiboot2 Framebuffer", DEVICE_CATEGORY_PLATFORM, 0);
            return true;
        }
        tag = multiboot2_next_tag(tag);
    }
    return false;
}

bool graphics_init(uint32_t preferred_width, uint32_t preferred_height) {
    if (vbe_init_multiboot2()) {
        return true;
    }
    if (vbe_init_multiboot()) {
        return true;
    }
    return vbe_init(preferred_width, preferred_height);
}

void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (!g_fb_enabled || x >= g_fb_width || y >= g_fb_height) {
        return;
    }
    volatile uint32_t* pixel = (volatile uint32_t*) (g_fb_vaddr + (uint64_t) y * g_fb_pitch + (uint64_t) x * 4);
    *pixel = color;
}

uint32_t fb_get_pixel(uint32_t x, uint32_t y) {
    if (!g_fb_enabled || x >= g_fb_width || y >= g_fb_height) {
        return 0;
    }
    volatile uint32_t* pixel = (volatile uint32_t*) (g_fb_vaddr + (uint64_t) y * g_fb_pitch + (uint64_t) x * 4);
    return *pixel;
}

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    uint32_t row = 0;
    while (row < h) {
        uint32_t col = 0;
        while (col < w) {
            fb_put_pixel(x + col, y + row, color);
            col = col + 1;
        }
        row = row + 1;
    }
}

void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg) {
    uint8_t rows[FONT_GLYPH_HEIGHT];
    if (!font_get_glyph(c, rows)) {
        return;  // unsupported character - leave the cell untouched
    }
    uint32_t row = 0;
    while (row < FONT_GLYPH_HEIGHT) {
        uint32_t col = 0;
        while (col < FONT_GLYPH_WIDTH) {
            bool on = (rows[row] >> (FONT_GLYPH_WIDTH - 1 - col)) & 1;
            fb_put_pixel(x + col, y + row, on ? fg : bg);
            col = col + 1;
        }
        row = row + 1;
    }
}

// Single line only, no wrapping - a known limitation, closed in a later
// milestone alongside the font's own limited character set.
void fb_draw_string(uint32_t x, uint32_t y, const char* s, uint32_t fg, uint32_t bg) {
    uint32_t cursor = x;
    int i = 0;
    while (s[i] != '\0') {
        fb_draw_char(cursor, y, s[i], fg, bg);
        cursor = cursor + FONT_GLYPH_WIDTH + 1;
        i = i + 1;
    }
}
