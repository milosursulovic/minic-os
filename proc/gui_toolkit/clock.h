#pragma once
#include "core.h"
#include "vfs.h"
#include "services.h"

// Local time (Faza II point 30, Settings > Date & Time): the time service
// keeps UTC (the RTC's own time); this turns it into the user's local
// time - a fixed offset plus an optional daylight-saving rule - and
// formats it. The desktop's taskbar clock and Settings share it.
//
// /system/clock.cfg holds one gt_clock_cfg; absent = Central European
// time (UTC+1, EU summer time), 24-hour.

#define GT_CLOCK_PATH "/system/clock.cfg"
#define GT_CLOCK_NAME "clock.cfg"  // gt_fs_delete takes the MiniFS-relative name

#define GT_DST_NONE 0
#define GT_DST_EU 1  // last Sunday of March 01:00 UTC to last Sunday of October 01:00 UTC
#define GT_DST_US 2  // second Sunday of March 02:00 to first Sunday of November 02:00, local

typedef struct {
    int32_t offset_minutes;  // standard time minus UTC
    uint32_t dst;            // GT_DST_*
    uint32_t hour12;         // 1 = "8:05 PM", 0 = "20:05"
} gt_clock_cfg;

typedef struct {
    uint32_t year;
    uint32_t month;
    uint32_t day;
    uint32_t hour;
    uint32_t minute;
} gt_datetime;

static __attribute__((unused)) void gt_clock_default(gt_clock_cfg* cfg) {
    cfg->offset_minutes = 60;
    cfg->dst = GT_DST_EU;
    cfg->hour12 = 0;
}

static __attribute__((unused)) void gt_clock_load(gt_clock_cfg* cfg) {
    gt_clock_cfg saved;
    if (gt_vfs_read(GT_CLOCK_PATH, (uint8_t*) &saved, sizeof(saved)) == (int) sizeof(saved)
        && saved.offset_minutes >= -14 * 60 && saved.offset_minutes <= 14 * 60 && saved.dst <= GT_DST_US
        && saved.hour12 <= 1) {
        *cfg = saved;
    } else {
        gt_clock_default(cfg);
    }
}

// Days since 1970-01-01 of a civil date, and back (the standard era-based
// conversion of the proleptic Gregorian calendar).
static __attribute__((unused)) int64_t gt_days_from_civil(int64_t y, uint32_t m, uint32_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = (uint32_t) (y - era * 400);
    uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t) doe - 719468;
}

static __attribute__((unused)) void gt_civil_from_days(int64_t z, uint32_t* y_out, uint32_t* m_out, uint32_t* d_out) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t) (z - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t) yoe + era * 400;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1;
    uint32_t m = mp < 10 ? mp + 3 : mp - 9;
    *y_out = (uint32_t) (y + (m <= 2));
    *m_out = m;
    *d_out = d;
}

// Day number of the n-th (1..) Sunday of a month, or of the last one (n = 0).
static __attribute__((unused)) int64_t gt_sunday_of(uint32_t year, uint32_t month, uint32_t n) {
    int64_t first = gt_days_from_civil(year, month, 1);
    if (n == 0) {
        uint32_t ny = month == 12 ? year + 1 : year;
        uint32_t nm = month == 12 ? 1 : month + 1;
        int64_t last = gt_days_from_civil(ny, nm, 1) - 1;
        int64_t wd = ((last % 7) + 7 + 4) % 7;  // 1970-01-01 was a Thursday (4); 0 = Sunday
        return last - wd;
    }
    int64_t wd = ((first % 7) + 7 + 4) % 7;
    return first + (7 - wd) % 7 + (int64_t) (n - 1) * 7;
}

// Whether daylight saving applies at `minutes` (since 1970, UTC).
static __attribute__((unused)) bool gt_clock_dst_at(const gt_clock_cfg* cfg, int64_t minutes) {
    if (cfg->dst == GT_DST_NONE) {
        return false;
    }
    uint32_t year;
    uint32_t month;
    uint32_t day;
    int64_t days = (minutes >= 0 ? minutes : minutes - 1439) / 1440;
    gt_civil_from_days(days, &year, &month, &day);
    int64_t start;
    int64_t end;
    if (cfg->dst == GT_DST_EU) {
        start = gt_sunday_of(year, 3, 0) * 1440 + 60;
        end = gt_sunday_of(year, 10, 0) * 1440 + 60;
    } else {
        // 02:00 local standard time / 02:00 local daylight time, in UTC.
        start = gt_sunday_of(year, 3, 2) * 1440 + 120 - cfg->offset_minutes;
        end = gt_sunday_of(year, 11, 1) * 1440 + 60 - cfg->offset_minutes;
    }
    return minutes >= start && minutes < end;
}

// The local time for a UTC date and time.
static __attribute__((unused)) void gt_clock_local(const gt_clock_cfg* cfg, uint32_t year, uint32_t month, uint32_t day,
                                                   uint32_t hour, uint32_t minute, gt_datetime* out) {
    int64_t utc = gt_days_from_civil(year, month, day) * 1440 + hour * 60 + minute;
    int64_t local = utc + cfg->offset_minutes + (gt_clock_dst_at(cfg, utc) ? 60 : 0);
    int64_t days = (local >= 0 ? local : local - 1439) / 1440;
    int64_t of_day = local - days * 1440;
    gt_civil_from_days(days, &out->year, &out->month, &out->day);
    out->hour = (uint32_t) (of_day / 60);
    out->minute = (uint32_t) (of_day % 60);
}

// Now, in local time; false if the time service doesn't answer.
static __attribute__((unused)) bool gt_clock_now(const gt_clock_cfg* cfg, gt_datetime* out) {
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t day;
    uint8_t month;
    uint16_t year;
    if (!gt_get_time(&hour, &minute, &second) || !gt_get_date(&day, &month, &year)) {
        return false;
    }
    gt_clock_local(cfg, year, month, day, hour, minute, out);
    return true;
}

static __attribute__((unused)) void gt_clock_put2(char* out, uint32_t value) {
    out[0] = (char) ('0' + (value / 10) % 10);
    out[1] = (char) ('0' + value % 10);
}

// "20:05" or "8:05 PM" into out (at least 9 bytes).
static __attribute__((unused)) void gt_clock_format_time(const gt_clock_cfg* cfg, const gt_datetime* t, char* out) {
    if (cfg->hour12 == 0) {
        gt_clock_put2(out, t->hour);
        out[2] = ':';
        gt_clock_put2(&out[3], t->minute);
        out[5] = '\0';
        return;
    }
    uint32_t h = t->hour % 12 == 0 ? 12 : t->hour % 12;
    int n = 0;
    if (h >= 10) {
        out[n++] = '1';
    }
    out[n++] = (char) ('0' + h % 10);
    out[n++] = ':';
    gt_clock_put2(&out[n], t->minute);
    n += 2;
    out[n++] = ' ';
    out[n++] = t->hour < 12 ? 'A' : 'P';
    out[n++] = 'M';
    out[n] = '\0';
}

// "08.12.2026" into out (at least 11 bytes).
static __attribute__((unused)) void gt_clock_format_date(const gt_datetime* t, char* out) {
    gt_clock_put2(out, t->day);
    out[2] = '.';
    gt_clock_put2(&out[3], t->month);
    out[5] = '.';
    gt_clock_put2(&out[6], t->year / 100);
    gt_clock_put2(&out[8], t->year % 100);
    out[10] = '\0';
}
