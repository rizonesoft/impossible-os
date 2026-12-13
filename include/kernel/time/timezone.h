/* ============================================================================
 * timezone.h -- Timezone bias and DST management
 *
 * Stores the UTC offset for local-time conversions (FAT32 timestamps,
 * GetLocalTime). Defaults to UTC (bias=0) until set from registry or
 * user configuration.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/nt/filetime.h"

/* Timezone information.
 * INTERNAL convention: bias_minutes is a UTC OFFSET with WEST NEGATIVE
 * (local = UTC + bias). This is the OPPOSITE of the Win32/registry `Bias`
 * field (positive-west); a caller importing Win32/registry values MUST negate
 * before timezone_set(). timezone_set() clamps to a plausible range. */
struct tz_info {
    int32_t  bias_minutes;      /* UTC offset in minutes (negative = west) */
    int32_t  dst_bias_minutes;  /* additional DST offset (typically 60 or 0) */
    uint8_t  dst_active;        /* 1 if DST is currently in effect */
};

/* Start in UTC before time_init imports the signed session offset. */
void timezone_init(void);

/* Clamp and publish a coherent snapshot without I/O. The session setter
 * uses this inside its ordered registry update, then logs after unlock. */
struct tz_info timezone_publish(const struct tz_info *tz);

/* Report an already published snapshot after releasing any writer lock. */
void timezone_report(const struct tz_info *requested, struct tz_info applied);

/* Publish and log an in-memory change. */
void timezone_set(const struct tz_info *tz);

/* Get current timezone settings. */
void timezone_get(struct tz_info *out);

/* Get total bias (bias + DST if active) in minutes. */
int32_t timezone_total_bias(void);

/* Convert UTC FILETIME to local FILETIME. */
FILETIME filetime_to_local(FILETIME utc);

/* Convert local FILETIME to UTC FILETIME. */
FILETIME filetime_from_local(FILETIME local);
