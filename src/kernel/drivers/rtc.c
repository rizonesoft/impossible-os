/* ============================================================================
 * rtc.c -- CMOS Real-Time Clock driver
 *
 * Reads the date/time from the MC146818-compatible CMOS RTC chip.
 * The CMOS is accessed via two I/O ports:
 *   - Port 0x70: index register (write the register number to read)
 *   - Port 0x71: data register (read the value)
 *
 * The RTC stores values in BCD format by default.  We check Status Register B
 * to determine if BCD conversion is needed.
 *
 * To avoid reading during an update, we poll Status Register A bit 7
 * (update-in-progress) and wait until it clears before reading.
 * ============================================================================ */

#include "kernel/drivers/rtc.h"
#include "kernel/acpi.h"
#include "kernel/klog.h"
#include "kernel/boot_probe.h"
#ifdef KERNEL_TESTS
#include "kernel/config.h"   /* boot_arg_resolved_ival: test_fail_rtc */
#include "kernel/sched/spinlock.h"  /* s_cmos_lock */
#endif

/* ---- Availability latch ----
 * Fail-closed: stays 0 (no CMOS) until rtc_probe_availability() proves a CMOS
 * RTC is present. Written once on the BSP at Phase-1 boot before any consumer
 * reads the clock and never mutated afterward, so plain reads are SMP-safe (no
 * concurrent writer exists once boot has moved past rtc_init()). */
static int s_rtc_available;

/* ---- I/O port helpers ---- */

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* ---- CMOS register numbers ---- */

#define CMOS_PORT_INDEX  0x70
#define CMOS_PORT_DATA   0x71

#define RTC_REG_SECONDS  0x00
#define RTC_REG_MINUTES  0x02
#define RTC_REG_HOURS    0x04
#define RTC_REG_WEEKDAY  0x06
#define RTC_REG_DAY      0x07
#define RTC_REG_MONTH    0x08
#define RTC_REG_YEAR     0x09
#define RTC_REG_CENTURY  0x32   /* Not always available */
#define RTC_REG_STATUS_A 0x0A
#define RTC_REG_STATUS_B 0x0B

/* Update-in-progress lasts at most ~2 ms; each poll is a port read (~1 us). */
#define RTC_UIP_POLL_BUDGET  20000u
/* Snapshot pairs tried before a read fails (one update per second at most). */
#define RTC_SNAPSHOT_TRIES   4u

/* ---- Internal helpers ---- */

/* Read a single CMOS register.
 * NMI is disabled by setting bit 7 of the index port.
 *
 * HARD GATE (safety boundary): this is the ONLY site that touches ports
 * 0x70/0x71, so the availability check lives here. On a no-CMOS platform
 * (hardware-reduced ACPI, or FADT CMOS_RTC_NOT_PRESENT) we must not drive the
 * index/data ports at all -- on such firmware those ports are reserved and a
 * write can have undefined side effects. Returning the bus-float value (0xFF)
 * keeps any missed consumer safe without an out-of-bounds port access. */
static uint8_t cmos_read(uint8_t reg)
{
    if (!s_rtc_available)
        return 0xFF;
    outb(CMOS_PORT_INDEX, (uint8_t)(0x80 | reg));  /* Disable NMI + select reg */
    return inb(CMOS_PORT_DATA);
}

/* Convert BCD to binary */
static uint8_t bcd_to_bin(uint8_t bcd)
{
    return (uint8_t)((bcd & 0x0F) + ((bcd >> 4) * 10));
}

/* Wait until the RTC update-in-progress flag clears. Returns 0 when it is
 * still set after the budget (a stuck or absent chip), so the caller fails
 * the read instead of decoding registers mid-update. */
static int rtc_wait_ready(void)
{
    uint32_t budget = RTC_UIP_POLL_BUDGET;
    while (cmos_read(RTC_REG_STATUS_A) & 0x80) {
        if (--budget == 0)
            return 0;
    }
    return 1;
}

/* Serializes the index/data port pair: two CPUs interleaving an index write
 * and a data read would each decode the other's register. */
static spinlock_t s_cmos_lock = SPINLOCK_INIT;

static void rtc_read_raw_once(struct rtc_raw *r, uint8_t century_idx)
{
    r->second   = cmos_read(RTC_REG_SECONDS);
    r->minute   = cmos_read(RTC_REG_MINUTES);
    r->hour     = cmos_read(RTC_REG_HOURS);
    r->weekday  = cmos_read(RTC_REG_WEEKDAY);
    r->day      = cmos_read(RTC_REG_DAY);
    r->month    = cmos_read(RTC_REG_MONTH);
    r->year     = cmos_read(RTC_REG_YEAR);
    r->century  = century_idx ? cmos_read(century_idx) : 0;
    r->status_b = cmos_read(RTC_REG_STATUS_B);
}

static int rtc_raw_equal(const struct rtc_raw *a, const struct rtc_raw *b)
{
    return a->second == b->second && a->minute == b->minute && a->hour == b->hour &&
           a->weekday == b->weekday && a->day == b->day && a->month == b->month &&
           a->year == b->year && a->century == b->century && a->status_b == b->status_b;
}

/* A coherent register snapshot: two consecutive reads, each started with the
 * update flag clear, that agree byte for byte. An update that lands between
 * two register reads (23:59:59 rolling into the next day) makes the pair
 * differ and the snapshot is taken again; a chip that never settles fails. */
static int rtc_read_coherent(struct rtc_raw *out, uint8_t century_idx)
{
    struct rtc_raw a, b;
    uint64_t flags;
    int ok = 0;

    spin_lock_irqsave(&s_cmos_lock, &flags);
    for (unsigned int tries = 0; tries < RTC_SNAPSHOT_TRIES; tries++) {
        if (!rtc_wait_ready())
            break;
        rtc_read_raw_once(&a, century_idx);
        if (!rtc_wait_ready())
            break;
        rtc_read_raw_once(&b, century_idx);
        if (rtc_raw_equal(&a, &b)) {
            *out = b;
            ok = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&s_cmos_lock, flags);
    return ok;
}

int rtc_decode_raw(const struct rtc_raw *r, int century_present, struct rtc_time *t)
{
    int binary = (r->status_b & 0x04) != 0;
    int h24    = (r->status_b & 0x02) != 0;
    int pm     = !h24 && (r->hour & 0x80);   /* saved BEFORE the hour is decoded */
    uint8_t hr = (uint8_t)(r->hour & 0x7F);
    uint8_t sec = r->second, min = r->minute, day = r->day, mon = r->month, yr = r->year;
    uint8_t century = r->century;

    if (!t)
        return 0;
    if (!binary) {
        sec = bcd_to_bin(sec);
        min = bcd_to_bin(min);
        hr  = bcd_to_bin(hr);
        day = bcd_to_bin(day);
        mon = bcd_to_bin(mon);
        yr  = bcd_to_bin(yr);
        if (century_present)
            century = bcd_to_bin(century);
    }
    if (!h24) {
        /* 12-hour clock: 12 AM is 00, 12 PM is 12, 1 PM is 13. */
        if (hr < 1 || hr > 12)
            return 0;
        hr = (uint8_t)(hr % 12u + (pm ? 12u : 0u));
    }
    t->second  = sec;
    t->minute  = min;
    t->hour    = hr;
    t->day     = day;
    t->month   = mon;
    t->weekday = r->weekday;
    t->year    = rtc_resolve_year(yr, century, century_present);
    return rtc_time_plausible(t);
}

/* ---- Public API ---- */

void rtc_probe_availability(void)
{
    /* acpi_has_cmos_rtc() is fail-OPEN: it reports "present" on a missing or
     * short FADT so legacy PCs keep their RTC. That is the wrong default for a
     * safety gate, so require acpi_is_ready() too -- if ACPI never validated,
     * we cannot trust the FADT CMOS bit and must refuse the ports. On the UEFI
     * platforms this OS targets ACPI is always present, so this only fails
     * closed on genuinely RTC-less (hardware-reduced) firmware. */
    s_rtc_available = (acpi_is_ready() && acpi_has_cmos_rtc()) ? 1 : 0;
}

int rtc_available(void)
{
    return s_rtc_available;
}

uint16_t rtc_resolve_year(uint8_t two_digit_year, uint8_t century,
                          int century_present)
{
    /* A valid RTC year byte is 0-99 in both BCD and binary mode; >99 means a
     * corrupt/absent register (bus-float 0xFF -> 165 BCD / 255 binary). Return
     * year 0 so rtc_time_plausible() REJECTS it -- folding garbage into a
     * plausible year (e.g. 2000 + 255 % 100) would silently seed a wrong clock
     * instead of failing closed to the UEFI GetTime source. */
    if (two_digit_year > 99)
        return 0;
    /* Trust the century only when advertised AND plausible (1900-2199); a
     * century-less register reads bus-float, which would otherwise yield a
     * wild year and -- via rtc_try_read() validation -- wrongly latch a
     * working RTC unavailable. */
    if (century_present && century >= 19 && century <= 21)
        return (uint16_t)(century * 100 + two_digit_year);
    return (uint16_t)(2000 + two_digit_year);
}

int rtc_time_plausible(const struct rtc_time *t)
{
    static const uint8_t dpm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    uint8_t maxday;
    int leap;

    if (!t)
        return 0;
    /* FILETIME epoch is 1601; the RTC century register tops out well under
     * 9999. Anything outside this band is a failed/absent read, not a date. */
    if (t->year < 1601 || t->year > 9999)
        return 0;
    if (t->month < 1 || t->month > 12)
        return 0;
    if (t->hour > 23 || t->minute > 59 || t->second > 59)
        return 0;

    leap = (t->year % 4 == 0 && (t->year % 100 != 0 || t->year % 400 == 0));
    maxday = dpm[t->month - 1];
    if (t->month == 2 && leap)
        maxday = 29;
    if (t->day < 1 || t->day > maxday)
        return 0;

    return 1;
}

int rtc_try_read(struct rtc_time *t)
{
    if (!t)
        return 0;
    if (!s_rtc_available)
        return 0;
    rtc_read(t);
    return rtc_time_plausible(t);
}

int rtc_init(void)
{
    struct rtc_time t;

    rtc_probe_availability();
    if (!s_rtc_available) {
        /* Refused because ACPI never validated is NOT an established
         * absence: the FADT bit cannot be read, so the RTC is FAILED
         * (degraded), and only a validated FADT saying "no CMOS" is ABSENT. */
        if (!acpi_is_ready()) {
            klog(LOG_WARN, "rtc", "RTC: ACPI not validated -- CMOS ports refused");
            return BOOT_PROBE_FAILED;
        }
        klog(LOG_INFO, "rtc", "RTC: no CMOS (ACPI gate) -- skipped");
        return BOOT_PROBE_ABSENT;
    }

    int read_ok = rtc_try_read(&t);
#ifdef KERNEL_TESTS
    if (read_ok && boot_arg_resolved_ival("test_fail_rtc") > 0) {
        klog(LOG_WARN, "rtc", "RTC: test_fail_rtc=1 -- failing the read on purpose");
        read_ok = 0;
    }
#endif
    if (!read_ok) {
        klog(LOG_WARN, "rtc",
             "RTC: read failed validation -- treating as unavailable");
        s_rtc_available = 0;
        return BOOT_PROBE_FAILED;
    }

    klog(LOG_INFO, "rtc", "RTC: %u-%u-%u %u:%u:%u",
           (uint64_t)t.year, (uint64_t)t.month, (uint64_t)t.day,
           (uint64_t)t.hour, (uint64_t)t.minute, (uint64_t)t.second);
    return BOOT_PROBE_OK;
}

void rtc_read(struct rtc_time *t)
{
    struct rtc_raw raw;
    uint8_t century_idx;

    if (!t)
        return;

    /* No CMOS RTC, or no coherent decodable snapshot: zero-fill with a
     * clearly-invalid sentinel (year 0) so a direct caller never mistakes a
     * refused read for midnight in year 2000. The absent case touches no
     * ports (cmos_read's gate). */
    if (s_rtc_available) {
        /* The century byte only from the register the FADT advertises (0 =
         * none); never the hardcoded 0x32 on a platform that lacks one. */
        century_idx = acpi_rtc_century_index();
        if (rtc_read_coherent(&raw, century_idx) &&
            rtc_decode_raw(&raw, century_idx != 0, t))
            return;
    }
    t->second = t->minute = t->hour = 0;
    t->day = t->month = t->weekday = 0;
    t->year = 0;
}

uint8_t rtc_get_second(void)
{
    struct rtc_time t;
    rtc_read(&t);
    return t.second;
}

uint8_t rtc_get_minute(void)
{
    struct rtc_time t;
    rtc_read(&t);
    return t.minute;
}

uint8_t rtc_get_hour(void)
{
    struct rtc_time t;
    rtc_read(&t);
    return t.hour;
}

uint8_t rtc_get_day(void)
{
    struct rtc_time t;
    rtc_read(&t);
    return t.day;
}

uint8_t rtc_get_month(void)
{
    struct rtc_time t;
    rtc_read(&t);
    return t.month;
}

uint16_t rtc_get_year(void)
{
    struct rtc_time t;
    rtc_read(&t);
    return t.year;
}
