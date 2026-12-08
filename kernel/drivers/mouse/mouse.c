// PS/2 mouse, same 8042 controller the keyboard already sits on (aux
// device, IRQ12/vector 44 vs. the keyboard's IRQ1/vector 33). Real
// IntelliMouse wheel negotiation (Faza II point 17) - a real 3-step magic
// sample-rate sequence followed by an ID re-read, not assumed/faked; the
// packet size only grows to 4 bytes if the mouse actually confirms it.

#include "mouse.h"
#include "../io/io.h"
#include "../device_manager/device_manager.h"
#include "../../sched/task.h"
#include "../vbe/vbe.h"

static const uint16_t PS2_DATA = 0x60;
static const uint16_t PS2_STATUS_CMD = 0x64;
static const uint32_t PS2_WAIT_LIMIT = 100000;  // bounded poll, fail-clean like ata.c's waits

volatile int32_t g_mouse_x = 400;  // starts centered in the fb milestone's 800x600 space
volatile int32_t g_mouse_y = 300;

// Keeps the cursor on the current screen (800x600 before graphics mode).
// Pointer speed (Settings > Mouse): movement is scaled by
// SPEED_NUM/SPEED_DEN of the level, keeping each axis's remainder so slow
// speeds don't lose small movements.
static uint32_t g_mouse_speed = MOUSE_SPEED_DEFAULT;
static int32_t g_mouse_rem_x;
static int32_t g_mouse_rem_y;

static int32_t speed_num(void) {
    switch (g_mouse_speed) {
    case 1: return 1;   // x0.5
    case 2: return 3;   // x0.75
    case 4: return 3;   // x1.5
    case 5: return 2;   // x2
    default: return 1;  // x1
    }
}

static int32_t speed_den(void) {
    switch (g_mouse_speed) {
    case 1: return 2;
    case 2: return 4;
    case 4: return 2;
    default: return 1;
    }
}

// The scaled movement for raw delta d; *rem carries what's left over.
static int32_t scale_delta(int32_t d, int32_t* rem) {
    int32_t total = d * speed_num() + *rem;
    int32_t den = speed_den();
    int32_t out = total / den;  // truncates toward zero; the rest stays in *rem
    *rem = total - out * den;
    return out;
}

bool mouse_set_speed(uint32_t level) {
    if (level < MOUSE_SPEED_MIN || level > MOUSE_SPEED_MAX) {
        return false;
    }
    g_mouse_speed = level;
    g_mouse_rem_x = 0;
    g_mouse_rem_y = 0;
    return true;
}

uint32_t mouse_speed(void) {
    return g_mouse_speed;
}

void mouse_clamp(void) {
    int32_t max_x = g_fb_enabled ? (int32_t) g_fb_width - 1 : 799;
    int32_t max_y = g_fb_enabled ? (int32_t) g_fb_height - 1 : 599;
    if (g_mouse_x < 0) {
        g_mouse_x = 0;
    }
    if (g_mouse_x > max_x) {
        g_mouse_x = max_x;
    }
    if (g_mouse_y < 0) {
        g_mouse_y = 0;
    }
    if (g_mouse_y > max_y) {
        g_mouse_y = max_y;
    }
}
volatile uint8_t g_mouse_buttons;
volatile uint32_t g_mouse_packet_count;
bool g_mouse_has_wheel;
static volatile int32_t g_mouse_wheel_delta;

static uint8_t g_packet[4];
static int g_packet_index;

// bit1 of the status register: 1 = input buffer full, not safe to write yet.
static bool wait_input_clear(void) {
    uint32_t i = 0;
    while (i < PS2_WAIT_LIMIT) {
        if ((inb(PS2_STATUS_CMD) & 0x02) == 0) {
            return true;
        }
        i = i + 1;
    }
    return false;
}

// bit0 of the status register: 1 = output buffer full, a byte is ready to read.
static bool wait_output_full(void) {
    uint32_t i = 0;
    while (i < PS2_WAIT_LIMIT) {
        if ((inb(PS2_STATUS_CMD) & 0x01) != 0) {
            return true;
        }
        i = i + 1;
    }
    return false;
}

static void ctrl_write(uint8_t byte) {
    wait_input_clear();
    outb(PS2_STATUS_CMD, byte);
}

static void data_write(uint8_t byte) {
    wait_input_clear();
    outb(PS2_DATA, byte);
}

static uint8_t data_read(void) {
    wait_output_full();
    return inb(PS2_DATA);
}

// 0xD4 tells the controller the next data-port byte is for the mouse, not
// the keyboard - both share port 0x60, this is how the controller tells
// them apart on the way out.
static void mouse_write(uint8_t byte) {
    wait_input_clear();
    outb(PS2_STATUS_CMD, 0xD4);
    data_write(byte);
}

static bool g_mouse_initialized;

void mouse_init(void) {
    // Must run exactly once - re-enabling streaming mid-stream emits a fresh
    // report that misaligns mouse_handle_byte()'s packet framing.
    if (g_mouse_initialized) {
        return;
    }
    g_mouse_initialized = true;
    device_manager_register("PS/2 Mouse", DEVICE_CATEGORY_INPUT, 12);

    ctrl_write(0xA8);  // enable the auxiliary (mouse) port

    ctrl_write(0x20);  // read controller configuration byte
    uint8_t status = data_read();
    status = status | 0x02;   // enable IRQ12
    status = status & ~0x20;  // enable the mouse clock line
    ctrl_write(0x60);
    data_write(status);

    // These ACKs are still read by polling, not IRQ12 - unmasking first
    // would race the interrupt handler against data_read() for the same
    // single-byte output buffer.
    mouse_write(0xF6);  // set defaults
    data_read();         // ACK (0xFA)

    // Real IntelliMouse wheel negotiation - three "set sample rate" (0xF3)
    // commands with these exact magic values, back to back, then re-read
    // the device ID (0xF2). A real wheel mouse switches its own reported
    // ID from 0x00 to 0x03 in response; anything else (including a plain
    // non-wheel mouse, or QEMU's own default emulated mouse if it doesn't
    // implement this) leaves g_mouse_has_wheel false and packets stay
    // 3 bytes - this must run before 0xF4 enables streaming below, or the
    // report stream could interleave with these polled command/ACK pairs.
    mouse_write(0xF3);
    data_read();
    mouse_write(200);
    data_read();
    mouse_write(0xF3);
    data_read();
    mouse_write(100);
    data_read();
    mouse_write(0xF3);
    data_read();
    mouse_write(80);
    data_read();
    mouse_write(0xF2);  // get device ID
    data_read();          // ACK
    uint8_t device_id = data_read();
    g_mouse_has_wheel = (device_id == 0x03);

    mouse_write(0xF4);  // enable data reporting
    data_read();         // ACK (0xFA)

    // Only now is it safe to let IRQ12 start reaching mouse_handle_byte().
    // pic_remap() left IRQ2 (the cascade line to the slave PIC) and IRQ12
    // masked, since nothing needed the slave PIC before now - unmask both
    // (read-modify-write so the timer/keyboard's own mask bits are untouched).
    uint8_t master_mask = inb(0x21);
    outb(0x21, master_mask & ~0x04);
    uint8_t slave_mask = inb(0xA1);
    outb(0xA1, slave_mask & ~0x10);

    // Enabling streaming emits a stray byte or two shortly after (timing
    // not precise enough to drain deterministically) - let it settle, then
    // force realignment rather than let it misframe the first real packet.
    sleep_ticks(5);
    g_packet_index = 0;
}

uint32_t g_mouse_raw_byte_count;

void mouse_handle_byte(uint8_t byte) {
    g_mouse_raw_byte_count = g_mouse_raw_byte_count + 1;
    if (g_packet_index == 0 && (byte & 0x08) == 0) {
        return;  // bit3 always set on a real first byte - resync on garbage
    }
    g_packet[g_packet_index] = byte;
    g_packet_index = g_packet_index + 1;
    int packet_size = g_mouse_has_wheel ? 4 : 3;
    if (g_packet_index < packet_size) {
        return;
    }
    g_packet_index = 0;

    uint8_t flags = g_packet[0];
    int32_t dx = (int32_t) g_packet[1];
    int32_t dy = (int32_t) g_packet[2];
    if ((flags & 0x10) != 0) {
        dx = dx - 256;
    }
    if ((flags & 0x20) != 0) {
        dy = dy - 256;
    }

    g_mouse_x = g_mouse_x + scale_delta(dx, &g_mouse_rem_x);
    g_mouse_y = g_mouse_y - scale_delta(dy, &g_mouse_rem_y);  // PS/2's Y axis is inverted vs. screen coordinates
    mouse_clamp();

    g_mouse_buttons = flags & 0x07;
    if (g_mouse_has_wheel) {
        // The packet's Z is positive for a notch toward the user (scroll
        // down); the input event convention is positive = up, away from
        // the user - hence the negation.
        int8_t wheel_raw = (int8_t) g_packet[3];
        g_mouse_wheel_delta = g_mouse_wheel_delta - (int32_t) wheel_raw;
    }
    g_mouse_packet_count = g_mouse_packet_count + 1;
}

int32_t mouse_take_wheel_delta(void) {
    int32_t delta = g_mouse_wheel_delta;
    g_mouse_wheel_delta = 0;
    return delta;
}
