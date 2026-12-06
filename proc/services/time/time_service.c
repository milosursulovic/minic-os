// The "time" service (Faza I point 11) - wall clock + uptime for any
// process, over the named port "time" (proc/gui_toolkit/services.h has
// the protocol and the gt_get_time()/gt_get_date() clients). Grew out of
// the ring3 RTC driver (Faza I point 14, item 14): the CMOS port I/O
// still happens here in ring3, through the capability-gated syscall 99,
// and kernel/drivers/rtc/rtc.c stays only for the kernel's early-boot
// ASLR seed. What changed is reach: the driver used to answer exactly one
// client (desktop_shell) over two channels kmain.c hand-wired at boot;
// as a service-manager-run service it answers anyone, and a crash just
// means the service manager starts it again.
//
// Handle layout: 0 = self, 1 = OBJ_IO_PORT_RANGE for ports 0x70-0x71,
// granted by the service manager on every (re)spawn
// (service_set_io_ports in kmain.c).
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define IO_HANDLE 1

#define CMOS_INDEX_PORT 0x70
#define CMOS_DATA_PORT 0x71
#define CMOS_REG_SECONDS 0x00
#define CMOS_REG_MINUTES 0x02
#define CMOS_REG_HOURS 0x04
#define CMOS_REG_DAY 0x07
#define CMOS_REG_MONTH 0x08
#define CMOS_REG_YEAR 0x09
#define CMOS_REG_STATUS_A 0x0A
#define CMOS_REG_STATUS_B 0x0B
#define STATUS_A_UPDATE_IN_PROGRESS 0x80
#define STATUS_B_BINARY_MODE 0x04
#define STATUS_B_24_HOUR_MODE 0x02
#define HOUR_PM_BIT 0x80

static uint8_t cmos_read(uint8_t reg) {
    gt_port_outb(IO_HANDLE, CMOS_INDEX_PORT, reg);
    return (uint8_t) gt_port_inb(IO_HANDLE, CMOS_DATA_PORT);
}

static uint8_t bcd_to_binary(uint8_t value) {
    return (uint8_t) (((value >> 4) * 10) + (value & 0x0F));
}

static void wait_for_update_complete(void) {
    int wait_iterations = 0;
    while ((cmos_read(CMOS_REG_STATUS_A) & STATUS_A_UPDATE_IN_PROGRESS) != 0
           && wait_iterations < 100000) {
        wait_iterations = wait_iterations + 1;
    }
}

static void read_time(uint8_t* hour, uint8_t* minute, uint8_t* second) {
    wait_for_update_complete();
    uint8_t raw_seconds = cmos_read(CMOS_REG_SECONDS);
    uint8_t raw_minutes = cmos_read(CMOS_REG_MINUTES);
    uint8_t raw_hours = cmos_read(CMOS_REG_HOURS);
    uint8_t status_b = cmos_read(CMOS_REG_STATUS_B);

    bool is_pm = (raw_hours & HOUR_PM_BIT) != 0;
    uint8_t hour_value = (uint8_t) (raw_hours & ~HOUR_PM_BIT);
    uint8_t minute_value = raw_minutes;
    uint8_t second_value = raw_seconds;

    if ((status_b & STATUS_B_BINARY_MODE) == 0) {
        hour_value = bcd_to_binary(hour_value);
        minute_value = bcd_to_binary(minute_value);
        second_value = bcd_to_binary(second_value);
    }

    if ((status_b & STATUS_B_24_HOUR_MODE) == 0) {
        if (is_pm && hour_value != 12) {
            hour_value = (uint8_t) (hour_value + 12);
        } else if (!is_pm && hour_value == 12) {
            hour_value = 0;
        }
    }

    *hour = hour_value;
    *minute = minute_value;
    *second = second_value;
}

static void read_date(uint8_t* day, uint8_t* month, uint16_t* year) {
    wait_for_update_complete();
    uint8_t raw_day = cmos_read(CMOS_REG_DAY);
    uint8_t raw_month = cmos_read(CMOS_REG_MONTH);
    uint8_t raw_year = cmos_read(CMOS_REG_YEAR);
    uint8_t status_b = cmos_read(CMOS_REG_STATUS_B);

    uint8_t day_value = raw_day;
    uint8_t month_value = raw_month;
    uint8_t year_value = raw_year;

    if ((status_b & STATUS_B_BINARY_MODE) == 0) {
        day_value = bcd_to_binary(day_value);
        month_value = bcd_to_binary(month_value);
        year_value = bcd_to_binary(year_value);
    }

    *day = day_value;
    *month = month_value;
    *year = (uint16_t) (2000 + year_value);
}

__attribute__((section(".text.start")))
void _start(void) {
    int port = gt_port_create("time", 0);
    if (port < 0) {
        gt_syscall(12, 0, 0, 0);  // couldn't claim the name - exit, the service manager decides
    }
    for (;;) {
        uint8_t request[GT_PORT_MSG_MAX];
        uint32_t call_id;
        int client;
        int n = gt_port_receive(port, request, sizeof(request), &call_id, &client);
        if (n < 1) {
            continue;
        }
        if (request[0] == TIME_OP_TIME) {
            uint8_t hour, minute, second;
            read_time(&hour, &minute, &second);
            gt_time_reply r;
            r.hour = hour;
            r.minute = minute;
            r.second = second;
            gt_port_reply(port, call_id, &r, sizeof(r));
        } else if (request[0] == TIME_OP_DATE) {
            uint8_t day, month;
            uint16_t year;
            read_date(&day, &month, &year);
            gt_date_reply r;
            r.day = day;
            r.month = month;
            r.year = year;
            gt_port_reply(port, call_id, &r, sizeof(r));
        } else if (request[0] == TIME_OP_UPTIME) {
            uint64_t ticks = gt_get_ticks();
            gt_port_reply(port, call_id, &ticks, sizeof(ticks));
        } else {
            gt_port_reply(port, call_id, NULL, 0);  // unknown op: empty reply
        }
    }
}
