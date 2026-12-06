#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Reads the current wall-clock time from the standard PC CMOS RTC (index/
// data ports 0x70/0x71) - real hardware, and QEMU emulates it by default.
// Always returns 24-hour values regardless of what mode the RTC itself is
// configured in (BCD/binary, 12/24-hour) - see rtc.c for the conversion.
void rtc_read_time(uint8_t* hour, uint8_t* minute, uint8_t* second);

// Same CMOS RTC, its date registers - no century register read (not at a
// guaranteed-standard index across all real hardware, only conventional),
// so `year` is always `2000 + <RTC's 2-digit year>` - a deliberate, honest
// simplification, not correct past 2099.
void rtc_read_date(uint8_t* day, uint8_t* month, uint16_t* year);

#pragma GCC visibility pop
