/* Civil UTC seconds and Gregorian dates. The FILETIME service owns the clock. */
#pragma once

#include "kernel/types.h"

typedef int64_t time_t;

struct datetime {
    uint16_t year;
    uint8_t month, day, hour, minute, second, weekday;
    int16_t tz_offset_min;
};

/* Invalid calendar inputs return this sentinel or a zeroed date. Years
 * 1..65535, Sunday = 0, east-positive minutes. Weekday is output only. */
#define TIME_INVALID (-9223372036854775807LL - 1)
void time_to_datetime(time_t ts, int16_t tz_offset_min, struct datetime *out);
time_t datetime_to_time(const struct datetime *dt);

/* Boot only, after timezone_init and registry population. */
void time_init(void);
/* FILETIME conversion yields zero for unsourced and pre-1970 clocks. */
time_t time_now(void);
time_t time_now_local(void);
/* Privileged kernel settings callers only. Accept nonnegative Unix
 * seconds in the wall clock range. Zone changes run at thread level. */
void time_set(time_t new_unix);
void time_set_timezone(int16_t offset_min);

#ifdef KERNEL_TESTS
int time_test_loaded(void);
void time_test_watch_zone_log(void);
void time_test_note_zone_log(void);
int time_test_zone_logged_unlocked(void);
void time_test_reload_zone(void);
long time_test_readonly_zone(int16_t offset);
int32_t time_test_saved_offset(void);
#endif
