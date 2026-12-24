---
schema_version: 1
id: clock-time
domain: 08-graphics-ui
status: active
title: "TODO-12 -- Kernel Time & Taskbar Clock"
---

# TODO-12 -- Kernel Time & Taskbar Clock

> **Goal:** Build the full kernel wall-clock API on top of the existing CMOS RTC driver -- `time_now()`, timezone handling, `time_to_datetime()`, NTP hook, `strftime`-style formatting, a minimal embedded timezone table with DST rules, the taskbar clock with a calendar flyout, and a Date/Time Control Panel applet.

The FILETIME wall clock in `src/kernel/time/wall_clock.c` owns the timestamp. It reads the CMOS RTC at boot. [Q81](../answers.md) excludes firmware GetTime on that path. A missing or invalid zone defaults to UTC. [D02 T08 §20](../02-kernel-core/TODO-08-time-filetime-management.md) owns the local versus UTC RTC basis.

Section 1 supplies the civil API in `include/kernel/time.h` and exposes Unix seconds through `SYS_TIME` (55). The existing `SYS_UPTIME` (12) measures elapsed time. The remaining work covers millisecond uptime, formatting, the timezone database, the taskbar flyout and settings.

## Inputs

- `include/kernel/drivers/rtc.h` -- `struct rtc_time`, `rtc_read()`, `rtc_init()` -- the existing wall clock reads CMOS
- `include/kernel/drivers/pit.h` -- `PIT_TARGET_FREQ=100`, `system_get_ticks()` -- §6 extends uptime
- `include/kernel/timer.h` -- `uptime()` (seconds, uint64) -- §6 extends this with `uptime_ms()`
- `include/kernel/sched/syscall.h` -- `SYS_UPTIME=12` exists; `SYS_TIME=55` added in §1
- `include/registry.h` -- `RegGetValue/SetValueEx` -- §2 reads `Use24Hour` + `DateFormat`; §4 stores timezone and NTP settings subject to hive durability; §5 timezone selection
- `include/kernel/time/timezone.h` supplies the active zone. Under Q81, boot never calls firmware GetTime.
- `include/desktop/systray.h` (`08-graphics-ui/TODO-11` §4, not built) -- system tray draw area -- §4 taskbar clock draws inside the tray right zone
- `include/kernel/gfx/anim_mgr.h` (`08-graphics-ui/TODO-04`, not built) -- `anim_mgr_add()` -- §3 flyout fade + 12 px rise (`THEME_MOTION_NORMAL_MS`)
- `include/gfx.h` -- `gfx_fill_rounded_rect()`, `gfx_acrylic()` -- §3 flyout panel, §4 Control Panel clock face
- `include/desktop/wm.h` -- `wm_create_window()`, `z_order` -- §3 the shared notifications-and-calendar flyout
- → XREF: `07-networking/TODO-06-ntp-status-winsock.md` -- NTP disciplines the FILETIME clock through `ke_ntp_adjtime()`. The civil setter serves privileged manual changes.
- → XREF: `02-kernel-core/TODO-08-time-filetime-management.md` -- the shipped FILETIME wall clock, NTP discipline and high-resolution monotonic clock live there; this TODO only handles the civil calendar (seconds resolution)
- → XREF: `08-graphics-ui/TODO-11-startmenu-tray-notifications.md §4` -- system tray provides the right-edge draw area where the clock lives (§3 draws inside it)

## Outcome

- `time_now()` converts the current FILETIME to seconds since 1970.
- `time_now_local()` adds timezone offset; `time_to_datetime()` converts to broken-down `struct datetime`.
- `time_format(dt, buf, fmt)` with `%H/%I/%M/%S/%p/%Y/%m/%d/%A/%a/%B/%b` and Registry 24h/date-format control.
- Embedded 30+ entry timezone table with DST rules; `time_set_timezone(offset_min)`.
- Taskbar clock draws the time over the date beside the bell; click → the shared 360 px notifications-and-calendar flyout (`docs/design/shell.md#notifications-and-calendar`).
- Date & time settings page (`timedate.cpl`, alias `datetime.cpl`): settings rows for time, date, timezone and NTP sync; no analog clock face.
- `uptime_ms()` (uint64) + `uptime` shell command. `SYS_TIME=55` syscall.

## Implementation Order

| ⭐  | Order | Deliverable                                                                              | Depends On                                                             | Status |
| --- | :---: | ---------------------------------------------------------------------------------------- | ---------------------------------------------------------------------- | :----: |
| 💎  |   1   | §1 Kernel time API -- `time_init/now/now_local/to_datetime/datetime_to_time/set/set_tz` | FILETIME, timezone snapshot, registry and `SYS_TIME=55`        |  [x]   |
| 💎  |   6   | §6 Monotonic uptime -- `uptime_ms()` uint64, `uptime` shell command                     | §1 (`time_init()` must run at boot before `uptime_ms()` callers)      |  [ ]   |
| 💎  |   2   | §2 Time formatting -- `time_format()` with strftime specifiers, Registry 24h/date-fmt   | §1 `struct datetime` must exist                                        |  [ ]   |
| 💎  |   5   | §5 Timezone database -- embedded `tz_entry[]` table, DST rules, `tz_find_by_name()`    | §2 formatting (DST applies before formatting local time)               |  [ ]   |
| 💎  |   3   | §3 Taskbar clock -- time over date, 1 s update, calendar in the shared 360 px flyout | §2 formatting (clock uses `time_format()`); §5 tz table; TODO-11 §4 tray |  [ ]   |
| 💎  |   4   | §4 Date/time settings page -- time, date, tz dropdown, NTP sync rows (no clock face)   | §3 clock flyout (calendar widget reused in the page); §5 tz table      |  [ ]   |

---

## 1. Kernel Time API

The API reads UTC seconds from the existing FILETIME wall clock. Local seconds use its active zone. The Gregorian conversion accepts years 1 through 65535 and offsets up to 24 hours east or west. Sunday is zero. Invalid dates return `TIME_INVALID`, and unrepresentable timestamps produce a zero date. Live FILETIME reads before 1970 return zero.

**Files:** `include/kernel/time.h`, `include/kernel/klog.h`, `src/kernel/klog.c`, `abi/generated/abi_contract.h`, `src/kernel/time.c`, `include/kernel/time/timezone.h`, `src/kernel/time/timezone.c`, `include/kernel/nt/kusd.h`, `user/include/kusd.h`, `src/kernel/main/boot_storage.c`, `src/kernel/registry.c`, `include/kernel/sched/syscall.h`, `src/kernel/sched/syscall.c`, `src/kernel/nt/pledge.c`, `user/include/syscall.h`, `src/kernel/test/test_time.c`, `user/test/test_syscall.c`

Changes to `HKLM\SYSTEM\DateTime\TimezoneOffsetMin` are kept across restarts ([D02 T35 §1](../02-kernel-core/TODO-35-unblocked-deferral-backfill.md)): the hives load before `timezone_init()` reads the value.

- [x] `typedef int64_t time_t;` in `include/kernel/time.h`
- [x] `struct datetime { uint16_t year; uint8_t month, day, hour, minute, second, weekday; int16_t tz_offset_min; };`
- [x] Keep clock state in `src/kernel/time/wall_clock.c`. Both civil readers use `KeQuerySystemTime()`. The local reader applies the atomic snapshot through `src/kernel/time/timezone.c` (`filetime_to_local()`).
- [x] In `src/kernel/time.c`, `time_init()` loads the signed DWORD at `HKLM\SYSTEM\DateTime\TimezoneOffsetMin` through `src/kernel/time/timezone.c` (`timezone_set()`) without seeding the clock. Use UTC for a missing or invalid value under Q81.
- [x] In `src/kernel/time.c`, `time_now()` returns FILETIME converted to signed Unix seconds.
- [x] In `src/kernel/time.c`, `time_now_local()` converts the local FILETIME to seconds.
- [x] In `src/kernel/time.c`, `time_to_datetime()` decomposes a timestamp with a minute offset into a Gregorian date and time, including leap years and weekday from elapsed days since Monday, 0001-01-01.
- [x] In `src/kernel/time.c`, `datetime_to_time()` converts days since the epoch and seconds since midnight to UTC by subtracting the offset in seconds.
- [x] In `src/kernel/time.c`, `time_set()` converts Unix seconds to FILETIME and calls `src/kernel/time/wall_clock.c` (`KeSetSystemTime()`) for privileged settings callers. NTP retains its existing discipline path.
- [x] In `src/kernel/time.c`, `time_set_timezone()` stores the signed minute offset in the session registry and publishes the new bias on successful write.
- [x] Define `SYS_TIME` as 55 in `include/kernel/sched/syscall.h`. In `src/kernel/sched/syscall.c`, route INT 0x80 number 55 to `src/kernel/time.c` (`time_now()`). Expose the zero-argument wrapper in `user/include/syscall.h` (`sys_time()`).
- [x] In `src/kernel/main/boot_storage.c`, call the `src/kernel/time.c` entry point `time_init()` after wall clock and zone initialization.
- [x] Commit: `"time: kernel time API -- time_init/now/local/to_datetime/set/set_tz, SYS_TIME=55"`

- [x] Saved timezone disappears on reboot
  - P2, plan pass at `ae931a089`, `todo/08-graphics-ui/TODO-12-clock-time.md:70-78`
  - Recommendation: Explicitly reference TODO-35 §1 as the dependency for cross-boot timezone persistence. Require a save, reboot and reload test on the same writable volume before claiming persistence. Until that integration lands, describe the setter and reload test as session-only.

The registry serializes handle reservation and release across unrelated opens. Enabling concurrent live settings and general registry tree mutation depends on D02 T35 §1. The setter orders its own writes and publishes a zone only on successful storage.

**Test checkpoint:** Round-trip every day of a 400-year Gregorian cycle, verify signed offsets and UTC fallback, compare user-mode UTC seconds with the shared FILETIME, and test a post-2038 setting on a sourced clock.

> **Test runner:** `scripts/debug/kernel/run-sched-tests.bat` runs the scheduler and time suites. `bash scripts/test.sh SUITE=sched` also runs `test_syscall.exe`. Expect zero failures.

- [x] [plan-delivery] The civil clock test can promote an unsourced clock to sourced
  - P2, completion pass at `018d089b8`, `src/kernel/test/test_time.c:666-686`
  - Recommendation: Capture wall_clock_time_sourced() before the test and use it to gate both absolute clock writes and the unsourced assertions. Verify that an unsourced run leaves the source flag false.
- [x] [record] The TODO still assigns NTP updates to the civil setter
  - P3, completion pass at `018d089b8`, `todo/08-graphics-ui/TODO-12-clock-time.md:31-32`
  - Recommendation: Align the Inputs cross-reference and preamble with FILETIME ownership, the existing NTP discipline path, the Q81 UTC fallback and the delivered civil API.

- [x] Civil clock restoration can leave the coarse-time test reading 2038
  - P2, reconciliation pass at `9d8d8a001`, `src/kernel/test/test_time.c:704-712`
  - Recommendation: Register the coarse-time invariant test before the civil test changes the live clock, or synchronize restoration with a bounded observation of a subsequent BSP cache publication. Preserve the existing coarse-time assertion.

- [x] Restoration test can pass with the clock still in 2038
  - P3, plan pass at `9044ff6d2`, `src/kernel/test/test_time.c:729-744`
  - Recommendation: Compare the restored precise and coarse readings against the saved FILETIME plus elapsed interrupt time, allowing bounded tick and sampling skew. Exercise restoration from dates on both sides of 2038.
- [x] The new base lacks the registry synchronization assumed by the session setter
  - P3, plan pass at `9044ff6d2`, `src/kernel/time.c:114-124`
  - Recommendation: Record the registry synchronization dependency in the plan and verify concurrent unrelated registry opens and timezone updates against the rebased implementation before enabling live settings callers. Restore synchronization at the registry layer.

- [x] [plan-delivery] Restoration from both sides of 2038 remains untested
  - P3, completion pass at `b11b68e5e`, `src/kernel/test/test_time.c:798-803`
  - Recommendation: On a sourced clock, exercise actual restoration to controlled anchors before and after the 2038 pivot, verify both precise and coarse readings after publication, and restore the original anchor plus elapsed interrupt time.
- [x] [record] Verification still requires an absolute CMOS comparison
  - P3, completion pass at `b11b68e5e`, `todo/08-graphics-ui/TODO-12-clock-time.md:217`
  - Recommendation: Compare time_now() with the kernel FILETIME conversion and verify elapsed seconds against interrupt time. Leave raw CMOS basis verification to D02 T08 section 20.

- [x] Section file inventory omits the new logging probe
  - P3, reconciliation pass at `4d6509645`, `todo/08-graphics-ui/TODO-12-clock-time.md:60`
  - Recommendation: Add include/kernel/klog.h and src/kernel/klog.c to the section 1 file inventory.

> **Verified:** 2026-12-13 | commit `865c57089` | 21/21 items | build OK | tests 43335/43335 PASS (CI parity 43318 kernel + 17 user-mode), smoke matrix 50/50, WHPX DESKTOP_READY with VFS and EXEC timing misses and idle cutoff
> **Quality reviewed:** 2026-12-13 | Codex 17x (2 plans, 5 rounds, 5 performance, 2 completion, 3 reconciliation) | 6M+14L fixed, 0 open | scope: kernel-code-quality

## 2. Time Formatting

**Release:** 1

`time_format(dt, buf, size, fmt)` with strftime-style specifiers: `%H` (00–23), `%I` (01–12), `%M`, `%S`, `%p` (AM/PM), `%Y`, `%m`, `%d`, `%A` (full weekday), `%a` (abbr), `%B` (full month), `%b` (abbr). Registry `HKLM\SYSTEM\DateTime\Use24Hour` + `DateFormat` ("MM/DD/YYYY" etc.).

**Files:** `src/kernel/time.c` (extend), `include/kernel/time.h` (extend)

> [!NOTE]
> `time_format()` scans `fmt` char-by-char; on `%`: consume next char; look up in a switch; emit formatted segment into `buf` with `snprintf`-style length tracking (no libc; use `ksnprintf` or hand-coded decimal formatter since `-nostdinc`). Weekday names: `static const char *g_weekday_abbr[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"}` and full equivalents (0-indexed, Sunday=0). Month names: same pattern. `%p`: if hour < 12 → "AM"; else "PM". `%I`: `h = hour % 12; if (h==0) h=12;`. **Registry-driven defaults**: `time_format_clock(dt, buf, size)` reads `Use24Hour` and emits `%H:%M` or `%I:%M %p`. `time_format_date(dt, buf, size)` reads `DateFormat` string from Registry and maps it to a `time_format()` call.

- [ ] `int time_format(const struct datetime *dt, char *buf, uint32_t size, const char *fmt)` -- returns bytes written; no libc; uses hand-coded decimal/string helpers
- [ ] `static const char *g_weekday_full[7]` + `g_weekday_abbr[7]` + `g_month_full[12]` + `g_month_abbr[12]` -- static string tables in `time.c`
- [ ] Specifiers: `%H`, `%I`, `%M`, `%S`, `%p`, `%Y`, `%y` (2-digit year), `%m`, `%d`, `%A`, `%a`, `%B`, `%b` -- 13 specifiers
- [ ] `void time_format_clock(const struct datetime *dt, char *buf, uint32_t size)`: read `HKLM\SYSTEM\DateTime\Use24Hour`; call `time_format(dt, buf, size, "%H:%M")` or `"%I:%M %p"`
- [ ] `void time_format_date(const struct datetime *dt, char *buf, uint32_t size)`: read `HKLM\SYSTEM\DateTime\DateFormat` ("MM/DD/YYYY" | "DD/MM/YYYY" | "YYYY-MM-DD"); map to `time_format()` call
- [ ] Commit: `"time: time_format() -- 13 strftime specifiers, Registry 24h/date-format, no libc dependency"`

## 3. Taskbar Clock

**Release:** 1

**Design:** [`shell.md#taskbar`](../../docs/design/shell.md#taskbar), [`shell.md#notifications-and-calendar`](../../docs/design/shell.md#notifications-and-calendar)

**Inventory:** `win11.taskbar.tray.clock`, `win11.taskbar.clock-menu`, `win11.taskbar.clock-tooltip`, `win11.flyouts.notifications.calendar`, `win11.flyouts.calendar-month`, `win11.flyouts.notifications.calendar-month-columns`, `win11.flyouts.notifications.calendar-month-rows`, `win11.flyouts.notifications.calendar-month-item`, `win11.flyouts.notifications.calendar-month-pitch`

Render the time over the date in the caption style (12/16), right-aligned in a `THEME_SIZE_TRAY_CLOCK_WIDTH` (76) wide, 40 px tall button beside the notification bell (`docs/design/shell.md#taskbar`). Update every 1 s (PIT tick counter). Click clock → the shared 360 px notifications-and-calendar flyout (`docs/design/shell.md#notifications-and-calendar`): the notification list of `08-graphics-ui/TODO-11 §6` above a month calendar (6 rows x 7 columns of 40 px cells), today as an accent circle.

**Files:** `src/desktop/clock_tray.c` (new), `include/desktop/clock_tray.h` (new)

> [!NOTE]
> 1 s check, not 1 s repaint: once a second, outside the paint path (not inside `systray_draw()`), format `time_now_local()` into a scratch buffer and call `wm_mark_dirty()` only when it differs from `g_clock_str`. The clock shows minutes, so it still repaints once a minute; every `wm_mark_dirty()` is a full composite today (`wm_composite()` redraws the wallpaper and every window). **Calendar**: drawn in the lower part of the shared 360 px notifications-and-calendar flyout (`docs/design/shell.md#notifications-and-calendar`), below the notification list of `08-graphics-ui/TODO-11 §6`; there is no separate clock popup and no large-time header. Layout: a month title row ("September 2026" in body strong) with previous/next chevron buttons on the right; 7-column day-of-week headers in the caption style, `text_secondary`; 6 rows x 7 columns of 40 px day cells. Today: `gfx_fill_circle(s, cx, cy, 20, theme_get()->colors.accent)` with the number in `text_on_accent`; other-month days in `text_tertiary`. Close on outside click. Month navigation: local `g_cal_year/month` state, not tied to system clock.

- [ ] Replace the clock in `desktop_draw_taskbar()` (not a new one); its `rtc_read()` fallback formats a zero date without CMOS, so check `rtc_try_read()` / `rtc_time_plausible()` first
- [ ] `void clock_tray_draw(gfx_surface_t *s, int32_t x, int32_t y, int32_t w)`: call `time_format_clock()` every `PIT_TARGET_FREQ` ticks; draw `g_clock_str` right-aligned in tray zone; date string below if taskbar height permits
- [ ] `void clock_flyout_open(void)`: open the shared 360 px flyout (flyout acrylic, radius 8, `THEME_ELEV_FLYOUT_*`) anchored 12 px from the right edge and 12 px above the taskbar; draw the notification list then the calendar
- [ ] `void clock_flyout_close(void)`: `wm_destroy_window(flyout_wh)`; called on outside click
- [ ] Calendar grid draw: `clock_draw_calendar(s, year, month)`: day-of-week header row; compute first weekday of month (`datetime_to_time()` then `time_to_datetime()`); fill 6×7 grid; today = accent circle; pad with prev/next month days in muted color
- [ ] Previous/next chevron click: `g_cal_month--/++` with year rollover; `clock_draw_calendar()` re-renders
- [ ] Clock click in `systray_mouse_handler()`: if hit-test in clock area → `clock_flyout_open()`
- [ ] Clock and calendar to `docs/design/shell.md#taskbar` and `docs/design/shell.md#notifications-and-calendar`: time over date in the caption style, right-aligned, beside the notification bell
  - Calendar: month title with previous/next buttons, 7-column grid of 40 px day cells, today as an accent circle, other-month days in `text_tertiary`, below the notification list of `08-graphics-ui/TODO-11 §6`
- [ ] Commit: `"clock: taskbar clock -- time over date, 1 s update, calendar in the shared notifications flyout"`

## 4. Date/Time Control Panel

**Release:** 1

**Design:** [`shell.md#settings-and-control-panel-frame`](../../docs/design/shell.md#settings-and-control-panel-frame), [`controls.md#cards-and-settings-rows`](../../docs/design/controls.md#cards-and-settings-rows)

The Date & time page of the Settings / Control Panel host (`09-desktop-shell/TODO-11`), reached as `timedate.cpl` (and its `datetime.cpl` alias): settings rows per `docs/design/controls.md#cards-and-settings-rows`, no standalone window and no analog clock face, as in Windows 11.

**Files:** `src/desktop/datetime_cpl.c` (new), `include/desktop/datetime_cpl.h` (new)

> [!NOTE]
> **Superseded by the lead above (no standalone window, no analog face); kept only for the calendar, timezone and Set details.** Open from Control Panel or right-click clock flyout "Adjust date/time". Window: 400×480 px. **Analog clock**: 120 px diameter circle; hour hand length 35 px, minute 50 px, second 60 px; angles computed from `%H/%M/%S` via integer trigonometry (`sin/cos` approximation using a 64-entry lookup table in `kmath.h` if it exists, else integer line drawing via Bresenham). Redraw every 1 s. **Digital**: `time_format()` "%H:%M:%S" below the dial. **Date picker**: reuse `clock_draw_calendar()` from §3 as a shared helper; user can click a day to select it. **Timezone dropdown**: `CTRL_DROPDOWN` populated from `tz_table[]` (§5); current selection from `g_tz_offset_min`; on select → `time_set_timezone()`. **"Set" button**: read time-field text inputs + selected date from calendar; call `datetime_to_time()` → `time_set()`; persist `HKLM\SYSTEM\DateTime\*` fields. **"Sync NTP Now" button**: call `ntp_sync_now()` stub (real implementation in `07-networking/TODO-06`); show "Syncing…" / "Synced" status label.

- [ ] `void datetime_page_build(settings_page_t *pg)`: registers as the `timedate.cpl` page with the host (`09-desktop-shell/TODO-11 §3`); page title "Date & time"
- [ ] Rows: "Set time automatically" (toggle, NTP), "Time zone" (combo box from `tz_get_all()` of §5), "Adjust for daylight saving time automatically" (toggle), "Use 24-hour clock" (toggle, `HKLM\SYSTEM\DateTime\Use24Hour`)
- [ ] "Set the date and time manually": "Change" button, disabled while automatic time is on, opens a dialog (`controls.md#dialog`) with a date picker (`controls.md#date-picker`) and hour/minute text boxes; OK → `datetime_to_time()` → `time_set()`
- [ ] "Sync now" row: button + caption "Last successful sync: HH:MM" (`text_secondary`); `ntp_sync()` (`07-networking/TODO-06`); shows a progress ring while syncing
- [ ] Commit: `"datetime: Date & time settings page -- automatic time, time zone, DST, 24-hour, manual change dialog, sync now"`

## 5. Timezone Database

**Release:** 1

Embedded minimal timezone table: UTC, UTC±1 through ±14, plus named entries (US/Eastern, US/Central, US/Pacific, Europe/London, Europe/Paris, Asia/Tokyo, Australia/Sydney, etc.). `struct tz_entry { name, offset_min, dst_offset_min, dst_start_rule, dst_end_rule }`. DST adjustment computed from rules on `time_now_local()`.

**Files:** `src/kernel/tz_table.c` (new), `include/kernel/tz_table.h` (new)

> [!NOTE]
> DST rules: `struct tz_dst_rule { uint8_t month; uint8_t week; uint8_t weekday; uint8_t hour; }` -- "Nth weekday of month M at HH:00" (covers US, EU, AU rules). Example: US Eastern DST start = 2nd Sunday of March at 02:00 (`{ 3, 2, 0, 2 }`); end = 1st Sunday of November at 02:00 (`{ 11, 1, 0, 2 }`). `tz_is_dst(ts, rule_start, rule_end)`: compute the exact Unix timestamp for that year's DST start/end boundary; return 1 if `ts` is between them. `time_now_local()`: `offset_sec = g_tz_entry->offset_min * 60`; if DST enabled and `tz_is_dst(time_now(), ...)`: `offset_sec += g_tz_entry->dst_offset_min * 60`; return `time_now() + offset_sec`. Table size: ~30 entries at ~40 bytes each = ~1.2 KB static data.

- [ ] `typedef struct { char name[32]; int16_t offset_min; int16_t dst_offset_min; struct tz_dst_rule dst_start; struct tz_dst_rule dst_end; } tz_entry_t;` in `tz_table.h`
- [ ] `static const tz_entry_t tz_table[]` in `tz_table.c` -- ~30 entries: UTC, UTC-12 through UTC+14, US/Eastern, US/Central, US/Mountain, US/Pacific, Europe/London, Europe/Paris, Europe/Berlin, Asia/Tokyo, Asia/Shanghai, Asia/Kolkata, Australia/Sydney, Pacific/Auckland
- [ ] `const tz_entry_t *tz_find_by_name(const char *name)` -- linear search `tz_table`; NULL if not found
- [ ] `const tz_entry_t *tz_find_by_offset(int16_t offset_min)` -- find first match; fallback for unnamed offsets
- [ ] `int tz_is_dst(int64_t ts, const tz_entry_t *tz)` -- compute DST boundary timestamps for current year; return 1 if in DST window; return 0 if `dst_offset_min == 0` (no DST)
- [ ] `void tz_get_all(const tz_entry_t **out, int *count)` -- expose full table to `CTRL_DROPDOWN` in §4
- [ ] Update `time_now_local()` to check `tz_is_dst()` when `g_tz_entry->dst_offset_min != 0`
- [ ] Commit: `"tz_table: embedded 30-entry timezone database with DST rules (Nth-weekday-of-month)"`

## 6. Monotonic Uptime Extension

**Release:** later

`uptime_ms()` returns uint64 milliseconds since boot (wraps at ~584M years, not 49 days). `SYS_UPTIME=12` already dispatches to seconds; extend `sys_uptime()` to return ms. `uptime` shell command: "Xd Xh Xm Xs". Used by: ping RTT, disk latency histogram.

**Files:** `src/kernel/timer.c` (extend), `include/kernel/timer.h` (extend)

> [!NOTE]
> `uptime_ms()`: `return (system_get_ticks() - g_boot_ticks) * 1000 / PIT_TARGET_FREQ`. With `PIT_TARGET_FREQ=100` and a uint64 counter this is safe for ~5.8 × 10¹⁵ ms. Existing `uptime()` returns seconds -- keep it; add `uptime_ms()` beside it. `sys_uptime()` (SYS_UPTIME=12) currently returns seconds; add an optional arg: if called with arg `1` → return ms (ABI-compatible: existing callers pass no arg / 0 and get seconds). Shell `uptime` command: `elapsed_s = uptime()`; `d = elapsed_s/86400; h = (elapsed_s%86400)/3600; m = (elapsed_s%3600)/60; s = elapsed_s%60`; `kprintf("Up %ud %uh %um %us\n", d, h, m, s)`.

- [ ] `uint64_t uptime_ms(void)` in `timer.c` / `timer.h`, from the monotonic clock (`uptime_ns()`), never from a tick count
  - The tick rate changes at run time (`lapic_timer_hz`, `src/kernel/drivers/lapic.c:1495-1528`, set by the timer resolution), so `ticks * 1000 / PIT_TARGET_FREQ` miscounts. A test raises the rate and checks that the time does not jump.
  - The lane copy of this work is dropped (`todo/answers.md` Q160) and built fresh here
- [ ] Verify `system_get_ticks()` returns `uint64_t` (not uint32 -- avoids 49-day wrap); fix return type in `pit.h` / `timer.h` if it's currently uint32_t
- [ ] `sys_uptime()` extended: argument 0 or absent → seconds; argument 1 → ms; update dispatch handler
- [ ] `uptime` shell command in `src/shell/cmds.c`: parse `uptime()`; format "Xd Xh Xm Xs"; `kprintf()`
- [ ] Callers: confirm `net_ping_rtt` and disk latency histogram use `uptime_ms()` where ms precision is needed
- [ ] Commit: `"timer: uptime_ms() uint64, sys_uptime ms arg, uptime shell command"`

---

## OS Comparison


| ⭐  | Feature                 | 🪟 Win11                                                               | 🐧 Linux                                                                    | 🚀 Impossible OS                                                            |
| --- | ----------------------- | ---------------------------------------------------------------------- | --------------------------------------------------------------------------- | --------------------------------------------------------------------------- |
| 💎  | Kernel time API         | ✅ `GetSystemTime`, `SystemTimeToTzSpecificLocalTime`, `SetSystemTime` | ✅ `clock_gettime(CLOCK_REALTIME)`, `mktime`, `localtime_r`, `settimeofday` | ⬜ §1 -- `time_now()` = boot CMOS +                                         |
| 💎  | Time formatting         | ✅ `strftime`, `GetTimeFormat`, locale-aware                           | ✅ `strftime()` + locale; `date` utility                                    | ⬜ §2 -- 13 specifiers; hand-coded (no `-nostdinc`                          |
| 💎  | Taskbar clock           | ✅ System tray clock; click →                                          | ✅ GNOME clock indicator; KDE clock                                         | ⬜ §3 -- shared 360 px flyout with calendar                                 |
| 💎  | Date/Time Control Panel | ✅ Settings → Time & Language                                          | ✅ GNOME Settings date-time; `timedatectl`; KDE                             | ⬜ §4 -- settings rows (no clock face); was: analog clock face with integer |
| 💎  | Timezone database       | ✅ Bundled `tzdata` in Windows; DST                                    | ✅ IANA `tzdata` package; `zoneinfo` files;                                 | ⬜ §5 -- 30-entry embedded table; `tz_is_dst()` Nth-weekday-of-month        |
| 💎  | Monotonic uptime        | ✅ `GetTickCount64()` (ms); `QueryPerformanceCounter()` (ns)           | ✅ `clock_gettime(CLOCK_MONOTONIC)`; `uptime` command; `/proc/uptime`       | ⬜ §6 -- `uptime_ms()` uint64; `uptime` shell cmd                           |

> **After §1–§6:** Impossible OS has a complete civil-time stack. No libc, no `tzdata` package -- the timezone table and `time_format()` are hand-coded directly in the kernel, making the total footprint under 2 KB of static data. The 30-entry timezone table covers all major world regions with proper DST rules.

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Serial log shows the boot UTC timestamp from `wall_clock_init()` or the explicit no-source warning
- [ ] On a sourced clock, bracket `time_now()` with kernel FILETIME readings converted to Unix seconds. Compare elapsed time with interrupt time, allowing for whole-second rounding. D02 T08 §20 owns the RTC basis.
- [ ] `time_format(&dt, buf, sizeof(buf), "%A, %B %d %Y %I:%M %p")` → e.g. `"Thursday, March 26 2026 10:30 AM"`
- [ ] `time_set_timezone(-300)` (US Eastern UTC-5) → `time_now_local()` = `time_now() - 18000`
- [ ] Taskbar clock shows `HH:MM`; updates every second; click → the shared 360 px flyout opens above the taskbar with notifications and the calendar; today is an accent circle; the chevrons navigate months
- [ ] Date & time page: time and date rows update every second; timezone dropdown populated with all 30 entries; select "US/Pacific" → clock shows PDT/PST offset; "Sync NTP Now" → serial log `[ntp] sync requested`
- [ ] DST test: set timezone "US/Eastern" + set date to second Sunday of March → `tz_is_dst()` returns 1 at 02:00 → clock shows UTC-4 instead of UTC-5
- [ ] `uptime` shell command → "Xd Xh Xm Xs" format; matches `SYS_UPTIME` syscall value
- [ ] `uptime_ms()` > 0 after boot; `system_get_ticks()` is uint64 (no overflow warning from compiler)
- [ ] Commit: `"time: full time stack -- kernel API, format, tz table, taskbar clock, Control Panel, uptime_ms"`
