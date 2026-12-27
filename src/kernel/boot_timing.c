/* ============================================================================
 * boot_timing.c -- Boot performance timeline
 *
 * Reads TSC timestamps captured by the bootloader at each phase boundary,
 * converts them to milliseconds using the calibrated TSC frequency, and
 * logs a detailed boot performance summary.
 *
 * Also parses FPDT (Firmware Performance Data Table) timestamps if
 * available -- these give firmware-phase durations (SEC, PEI, DXE, BDS).
 * ============================================================================ */

#include "kernel/boot_timing.h"
#include "kernel/time/mono_clock.h"
#include "kernel/boot_perf_budget.h"
#include "kernel/boot_init.h"
#include "kernel/boot_info.h"
#include "kernel/klog.h"
#include "kernel/config.h"   /* boot_arg_resolved_ival: test_no_tsc_rate */
#include "kernel/fs/vfs.h"
#include "libc/string.h"
#include "kernel/uefi_runtime.h"
#include "kernel/smp.h"   /* smp_cpu_count() for the perf config tag */

static uint64_t s_tsc_freq;

/* ---- Boot step timeline -------------------------------------------------- */

static struct {
    uint64_t    tsc;
    const char *step;
    uint8_t     phase;
    uint16_t    postcode;
} s_steps[BOOT_TIMING_MAX_STEPS];

static uint32_t s_step_count;

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

uint32_t boot_timing_get_steps(const boot_timing_step_t **out)
{
    /* The raw TSC stays here, so nobody makes a time of it past boot_perf_times(). */
    static boot_timing_step_t s_pub[BOOT_TIMING_MAX_STEPS];
    uint32_t i;
    for (i = 0; i < s_step_count; i++) {
        s_pub[i].phase    = s_steps[i].phase;
        s_pub[i].postcode = s_steps[i].postcode;
        s_pub[i].step     = s_steps[i].step;
    }
    if (out) *out = s_pub;
    return s_step_count;
}

uint64_t boot_timing_first_tsc(void)
{
    return s_step_count ? s_steps[0].tsc : 0;
}

static void record_step_at(uint8_t phase, const char *step, uint16_t postcode, uint64_t tsc)
{
    if (!step || !step[0]) return;
    if (s_step_count >= BOOT_TIMING_MAX_STEPS) return;
    uint32_t idx          = s_step_count++;
    s_steps[idx].tsc      = tsc;
    s_steps[idx].phase    = phase;
    s_steps[idx].postcode = postcode;
    s_steps[idx].step     = step;
}

void boot_timing_record_step(uint8_t phase, const char *step, uint16_t postcode)
{
    record_step_at(phase, step, postcode, rdtsc());
}

#ifdef KERNEL_TESTS
int boot_timing_test_step(uint64_t tsc)
{
    if (s_step_count == 0 || s_step_count == BOOT_TIMING_MAX_STEPS)
        return 0;
    record_step_at(0, "test", 0, tsc);
    return 1;
}

void boot_timing_test_unstep(void)
{
    s_step_count--;
}

uint64_t boot_timing_test_last(void)
{
    return s_step_count ? s_steps[s_step_count - 1u].tsc : 0;
}
#endif

/* The only two places where the boot's code takes one time from another. */
int boot_ms_at(uint64_t hz, uint64_t earlier, uint64_t later, uint32_t *ms)
{
    uint64_t ticks, whole;

    *ms = 0;
    if (hz < 1000u || later < earlier)
        return 0;
    ticks = later - earlier;
    if (ticks > 0xFFFFFFFFFFFFFFFFull / 1000u)      /* no 128-bit division in the kernel */
        return 0;
    whole = ticks * 1000u / hz;
    if (whole > 0xFFFFFFFFull)
        return 0;
    *ms = (uint32_t)whole;
    return 1;
}

int boot_ms_span(uint32_t earlier, uint32_t later, uint32_t *ms)
{
    *ms = later < earlier ? 0 : later - earlier;
    return later >= earlier;
}

int boot_ms_between(uint64_t earlier, uint64_t later, uint32_t *ms)
{
    /* The loader's rate until boot_timing_init() takes it over: nothing refuses the TSC before. */
    return boot_ms_at(s_tsc_freq ? boot_timing_tsc_freq() : g_boot_info.timing.tsc_freq,
                      earlier, later, ms);
}

uint32_t boot_ms_since_start(uint64_t now)
{
    uint32_t ms = 0;

    if (s_step_count != 0)
        (void)boot_ms_between(s_steps[0].tsc, now, &ms);
    return ms;
}

/* A TSC that was refused has stood still or swung for part of this boot, so none
 * of the times it stamped are shown, compared or kept as the next boot's measure. */
#ifdef KERNEL_TESTS
static uint32_t s_test_refuse_from;     /* the ask that is the first to be refused, 0 for none */

void boot_timing_test_refuse_from(uint32_t ask)
{
    s_test_refuse_from = ask;
}
#endif

int boot_perf_timed(void)
{
#ifdef KERNEL_TESTS
    if (s_test_refuse_from == 1u)
        return 0;
    if (s_test_refuse_from)
        s_test_refuse_from--;
#endif
    return boot_timing_tsc_freq() != 0 && s_step_count != 0;
}

uint32_t boot_perf_times(boot_step_time_t t[BOOT_TIMING_MAX_STEPS], int (*timed)(void))
{
    uint32_t n = s_step_count;
    int all = 1;

    memset(t, 0, BOOT_TIMING_MAX_STEPS * sizeof(t[0]));
    for (uint32_t i = 0; i < n; i++) {
        all &= boot_ms_between(s_steps[0].tsc, s_steps[i].tsc, &t[i].at_ms);
        if (i + 1u < n)
            all &= boot_ms_between(s_steps[i].tsc, s_steps[i + 1u].tsc, &t[i].took_ms);
    }
    if (timed() && all)
        return n;
    memset(t, 0, BOOT_TIMING_MAX_STEPS * sizeof(t[0]));
    return 0;
}

uint32_t boot_timing_print_steps(void)
{
    boot_step_time_t t[BOOT_TIMING_MAX_STEPS];
    uint32_t n = boot_perf_times(t, boot_perf_timed);

    if (!n) return 0;
    klog(LOG_INFO, "BOOT", "--- Boot step timing (%u steps, base=step0) ---", (uint64_t)n);
    for (uint32_t i = 0; i < n; i++) {
        klog(LOG_INFO, "BOOT", "  [PHASE%u] +%ums 0x%04x %s",
             (uint64_t)s_steps[i].phase, (uint64_t)t[i].at_ms,
             (uint64_t)s_steps[i].postcode, s_steps[i].step);
    }
    return n;
}

/* Convert FPDT nanoseconds to milliseconds */
static uint32_t ns_to_ms(uint64_t ns)
{
    return (uint32_t)(ns / 1000000);
}

/* ---- FPDT normalization helpers ----------------------------------------- */

/* 10 minutes in nanoseconds: any FPDT phase larger than this is implausible
 * (firmware boot never legitimately exceeds ~60s; 10min is a generous cap). */
#define FPDT_NS_SANITY_CAP (10ULL * 60ULL * 1000000000ULL)

int boot_timing_fpdt_unreliable_eval(int available,
                                     uint64_t reset_end,
                                     uint64_t os_loader_load_start,
                                     uint64_t os_loader_start_start,
                                     uint64_t exit_bs_entry,
                                     uint64_t exit_bs_exit)
{
    if (!available) return 1;

    uint64_t r  = reset_end;
    uint64_t ll = os_loader_load_start;
    uint64_t ls = os_loader_start_start;
    uint64_t be = exit_bs_entry;
    uint64_t bx = exit_bs_exit;

    /* All-zero record (VirtualBox EFI publishes FPDT with no data). */
    if (r == 0 && ll == 0 && ls == 0 && be == 0 && bx == 0) return 1;

    /* The unified timeline uses os_loader_start_start as its absolute
     * ms-since-reset anchor (boot_timing_bl_entry_ms_since_reset). A
     * record that left it zero cannot honestly label TSC entries as
     * unreliable=false, so reject the whole record. */
    if (ls == 0) return 1;

    /* Monotonicity: each phase must be >= the previous. Zero fields are
     * tolerated only at the head (firmware that did not record reset_end).
     * Treat any zero AFTER a non-zero predecessor as garbage. */
    uint64_t prev = 0;
    uint64_t seq[5] = { r, ll, ls, be, bx };
    for (int i = 0; i < 5; i++) {
        uint64_t v = seq[i];
        if (v == 0) {
            if (prev != 0) return 1;     /* zero after non-zero */
            continue;
        }
        if (v < prev) return 1;          /* non-monotonic */
        if (v > FPDT_NS_SANITY_CAP) return 1;
        prev = v;
    }

    return 0;
}

int boot_timing_fpdt_unreliable(void)
{
    return boot_timing_fpdt_unreliable_eval(
        g_boot_info.timing.fpdt_available ? 1 : 0,
        g_boot_info.timing.reset_end,
        g_boot_info.timing.os_loader_load_start,
        g_boot_info.timing.os_loader_start_start,
        g_boot_info.timing.exit_bs_entry,
        g_boot_info.timing.exit_bs_exit);
}

uint32_t boot_timing_uefi_total_ms(void)
{
    uint32_t ms = 0;

    /* The VPD asks in Phase 0, before boot_timing_init(). */
    if (g_boot_info.timing.bl_entry != 0)
        (void)boot_ms_between(g_boot_info.timing.bl_entry, g_boot_info.timing.kernel_jump, &ms);
    return ms;
}

int boot_loader_times(struct boot_loader_times *t)
{
    uint64_t entry = g_boot_info.timing.bl_entry, jump = g_boot_info.timing.kernel_jump;
    int all = entry != 0;

    all &= boot_ms_between(g_boot_info.timing.gop_start, g_boot_info.timing.gop_end, &t->gop);
    all &= boot_ms_between(g_boot_info.timing.conf_start, g_boot_info.timing.conf_end, &t->config);
    all &= boot_ms_between(g_boot_info.timing.kernel_load_start, g_boot_info.timing.kernel_load_end,
                           &t->kernel_load);
    all &= boot_ms_between(g_boot_info.timing.exit_bs, jump, &t->exit_bs);
    all &= boot_ms_between(entry, jump, &t->total);
    return all;
}

uint32_t boot_timing_bl_entry_ms_since_reset(void)
{
    if (boot_timing_fpdt_unreliable()) return 0;
    /* The bootloader's bl_entry TSC sample is taken at efi_main entry,
     * which is the closest moment to FPDT's os_loader_start_start. Use
     * that field as the absolute anchor. */
    return ns_to_ms(g_boot_info.timing.os_loader_start_start);
}

uint32_t boot_timing_get_fpdt_entries(boot_timing_fpdt_entry_t *out, uint32_t cap)
{
    if (!out || cap == 0) return 0;

    int unreliable = boot_timing_fpdt_unreliable();

    /* Fixed phase order: matches the FPDT FBPT record fields. Always emit
     * the full 5-phase set so JSON consumers see consistent shape. */
    const char *names[5] = {
        "fpdt:reset_end",
        "fpdt:os_loader_load",
        "fpdt:os_loader_start",
        "fpdt:exit_bs_entry",
        "fpdt:exit_bs_exit",
    };
    uint64_t vals[5] = {
        g_boot_info.timing.reset_end,
        g_boot_info.timing.os_loader_load_start,
        g_boot_info.timing.os_loader_start_start,
        g_boot_info.timing.exit_bs_entry,
        g_boot_info.timing.exit_bs_exit,
    };

    uint32_t n = 0;
    for (int i = 0; i < 5 && n < cap; i++) {
        out[n].stage       = names[i];
        out[n].start_ms    = unreliable ? 0 : ns_to_ms(vals[i]);
        out[n].unreliable  = (uint8_t)(unreliable ? 1 : 0);
        out[n].duration_ms = 0;
        n++;
    }
    /* Compute durations as deltas to the next entry. Only meaningful when
     * reliable; unreliable entries already have all-zero start_ms. */
    for (uint32_t i = 0; i + 1 < n; i++) {
        (void)boot_ms_span(out[i].start_ms, out[i + 1].start_ms, &out[i].duration_ms);
    }
    return n;
}

void boot_timing_init(void)
{
#ifdef KERNEL_TESTS
    if (boot_arg_resolved_ival("test_no_tsc_rate") > 0)
        g_boot_info.timing.tsc_freq = 0;
#endif
    s_tsc_freq = g_boot_info.timing.tsc_freq;

    if (s_tsc_freq == 0) {
        klog(LOG_WARN, "BOOT", "TSC frequency unknown, boot timing unavailable");
        return;
    }

    klog(LOG_INFO, "BOOT", "TSC frequency: %u MHz",
         s_tsc_freq / 1000000u);

    /* --- Bootloader phase timings (TSC-based) --- */
    uint64_t bl_entry = g_boot_info.timing.bl_entry;

    if (bl_entry == 0) {
        klog(LOG_WARN, "BOOT", "No bootloader timestamps available");
        return;
    }

    struct boot_loader_times lt;
    int timed = boot_loader_times(&lt);

    if (timed)
        klog(LOG_INFO, "BOOT", "Bootloader: GOP %ums, Config %ums, "
             "Kernel Load %ums, ExitBS %ums, Total %ums",
             (uint64_t)lt.gop, (uint64_t)lt.config, (uint64_t)lt.kernel_load,
             (uint64_t)lt.exit_bs, (uint64_t)lt.total);
    else
        klog(LOG_INFO, "BOOT", "Bootloader: no times, one of its readings went back or is missing");

    /* --- FPDT firmware phase timings (nanosecond-based) ---
     * Only print if the FPDT record passes sanity checks; VirtualBox EFI
     * publishes a zero-filled FPDT and would otherwise log "0ms" lines. */
    if (g_boot_info.timing.fpdt_available && !boot_timing_fpdt_unreliable()) {
        uint32_t fw_init_ms = ns_to_ms(g_boot_info.timing.reset_end);
        uint32_t loader_load_ms = ns_to_ms(
            g_boot_info.timing.os_loader_load_start);
        uint32_t loader_start_ms = ns_to_ms(
            g_boot_info.timing.os_loader_start_start);

        klog(LOG_INFO, "BOOT", "Firmware: Reset %ums, "
             "Loader Load @%ums, Loader Start @%ums",
             (uint64_t)fw_init_ms, (uint64_t)loader_load_ms, (uint64_t)loader_start_ms);

        /* Total firmware + bootloader time */
        uint64_t total_ns =
            g_boot_info.timing.os_loader_start_start;
        uint32_t fw_total_ms = ns_to_ms(total_ns);

        if (timed)
            klog(LOG_INFO, "BOOT", "Total: Firmware %ums + Bootloader %ums = %ums",
                 (uint64_t)fw_total_ms, (uint64_t)lt.total, (uint64_t)fw_total_ms + lt.total);
    } else if (g_boot_info.timing.fpdt_available) {
        klog(LOG_WARN, "BOOT",
             "FPDT present but unreliable (zero/garbage record)");
    } else {
        klog(LOG_INFO, "BOOT", "FPDT not available (firmware timing unknown)");
    }
}

uint64_t boot_timing_tsc_freq(void)
{
    /* Every wait that counts TSC cycles takes its rate here, and has a bound of
     * its own for 0: on a TSC that stands still it would never end. */
    return mono_clock_source_stopped(MONO_SRC_TSC) ? 0 : s_tsc_freq;
}

/* ---- Boot profile log writer --------------------------------------------- */

static uint32_t u32_to_dec(char *buf, uint32_t val)
{
    if (val == 0) { buf[0] = '0'; return 1; }
    char tmp[12];
    uint32_t n = 0;
    while (val) { tmp[n++] = (char)('0' + val % 10); val /= 10; }
    for (uint32_t i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    return n;
}

static uint32_t u16_to_hex4(char *buf, uint16_t val)
{
    static const char hex[] = "0123456789abcdef";
    buf[0] = hex[(val >> 12) & 0xf];
    buf[1] = hex[(val >>  8) & 0xf];
    buf[2] = hex[(val >>  4) & 0xf];
    buf[3] = hex[ val        & 0xf];
    return 4;
}

uint32_t boot_timing_write_report(void)
{
    boot_step_time_t times[BOOT_TIMING_MAX_STEPS];
    uint32_t n = boot_perf_times(times, boot_perf_timed);

    if (!n) return 0;   /* the last boot's report stays */

    /* Write to X:\Perf\ (BlackBox) or C:\Impossible\System\Logs\ (fallback) */
    const char *bp_dir = klog_using_blackbox ? "X:\\Perf\\" : klog_dir;
    char bp_path[64];
    {
        int bp = 0, bj;
        for (bj = 0; bp_dir[bj]; bj++) bp_path[bp++] = bp_dir[bj];
        const char *fn = "boot-profile.log";
        for (bj = 0; fn[bj]; bj++) bp_path[bp++] = fn[bj];
        bp_path[bp] = '\0';
    }
    struct vfs_node *file = vfs_open(bp_path,
                                     VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    if (!file) {
        klog(LOG_WARN, "BOOT", "boot-profile.log: cannot open for write");
        return n;
    }

    char line[128];
    uint32_t offset = 0;

    /* Header */
    static const char hdr[] = "# Impossible OS Boot Profile\n"
                               "# +NNNms [PHASEx] 0xNNNN step\n";
    vfs_write(file, offset, sizeof(hdr) - 1, (const uint8_t *)hdr);
    offset += sizeof(hdr) - 1;

    for (uint32_t i = 0; i < n; i++) {
        uint32_t ms  = times[i].at_ms;
        uint32_t pos = 0;

        line[pos++] = '+';
        pos += u32_to_dec(line + pos, ms);
        line[pos++] = 'm'; line[pos++] = 's';
        line[pos++] = ' ';
        line[pos++] = '['; line[pos++] = 'P'; line[pos++] = 'H';
        line[pos++] = 'A'; line[pos++] = 'S'; line[pos++] = 'E';
        line[pos++] = (char)('0' + (s_steps[i].phase & 0x0f));
        line[pos++] = ']'; line[pos++] = ' ';
        line[pos++] = '0'; line[pos++] = 'x';
        pos += u16_to_hex4(line + pos, s_steps[i].postcode);
        line[pos++] = ' ';
        /* Bound step name to remaining buffer space (leave room for newline) */
        {
            const char *sn = s_steps[i].step;
            uint32_t max = (pos + 2 < sizeof(line)) ? (uint32_t)(sizeof(line) - pos - 2) : 0;
            uint32_t j;
            for (j = 0; j < max && sn[j]; j++)
                line[pos + j] = sn[j];
            pos += j;
        }
        line[pos++] = '\n';

        vfs_write(file, offset, pos, (const uint8_t *)line);
        offset += pos;
    }

    vfs_close(file);
    klog(LOG_INFO, "BOOT", "Boot profile: %u steps written", (uint64_t)n);
    return n;
}

/* ---- POST code history log ----------------------------------------------- */

int boot_postcode_line(char *line, uint32_t size, const boot_step_time_t *time, const boot_timing_step_t *step)
{
    const char *name = step->step ? step->step : "?";

    if (!time)
        return snprintf(line, size, "[ no time] POST 0x%04X  P%u  %s\n", step->postcode, step->phase, name);
    return snprintf(line, size, "[%4u.%03u] POST 0x%04X  P%u  %s\n",
                    time->at_ms / 1000u, time->at_ms % 1000u, step->postcode, step->phase, name);
}

uint32_t boot_postcode_write_log(void)
{
    if (s_step_count == 0) return 0;

    const char *diag_dir = klog_using_blackbox ? "X:\\Diag\\" : klog_dir;
    char path[64];
    int pi = 0, j;
    for (j = 0; diag_dir[j]; j++) path[pi++] = diag_dir[j];
    { const char *fn = "postcode.log";
      for (j = 0; fn[j]; j++) path[pi++] = fn[j]; }
    path[pi] = '\0';

    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    if (!f) {
        klog(LOG_WARN, "BOOT", "postcode.log: cannot open %s for write", path);
        return 0;
    }

    char line[80];
    uint32_t offset = 0;
    boot_step_time_t times[BOOT_TIMING_MAX_STEPS];
    int write_ok = 1;

    uint32_t timed = boot_perf_times(times, boot_perf_timed);   /* the codes count without one too */

    for (uint32_t i = 0; i < s_step_count; i++) {
        boot_timing_step_t step = { s_steps[i].phase, s_steps[i].postcode, s_steps[i].step };
        int pos = boot_postcode_line(line, sizeof(line), timed ? &times[i] : NULL, &step);
        if (pos > 0) {
            /* snprintf returns the would-be length; on truncation only
             * sizeof(line)-1 bytes are actually resident in `line`. Clamp so
             * vfs_write never reads past the stack buffer. */
            uint32_t wlen = (pos < (int)sizeof(line)) ? (uint32_t)pos
                                                      : (uint32_t)(sizeof(line) - 1);
            int wr = vfs_write(f, offset, wlen, (const uint8_t *)line);
            if (wr < 0 || wr != (int)wlen) {
                klog(LOG_WARN, "BOOT",
                     "postcode.log entry %u write failed (%d of %u)",
                     (uint64_t)i, (int64_t)wr, (uint64_t)wlen);
                write_ok = 0;
                break;
            }
            offset += wlen;
        }
    }

    /* Durable boundary before declaring success (matches the X:\Crash and
     * X:\Perf writers). */
    if (write_ok && vfs_flush(f) != 0) {
        klog(LOG_WARN, "BOOT", "postcode.log flush failed -- artifact may not be durable");
        write_ok = 0;
    }
    vfs_close(f);
    if (write_ok)
        klog(LOG_INFO, "BOOT", "POST code history: %u entries written to %s",
             (uint64_t)s_step_count, path);
    return timed;
}

/* ---- Boot performance regression detection ------------------------------- */

/* GUID: same namespace as ImpossiblePOST -- all Impossible OS boot vars share it */
static const struct boot_uefi_guid s_perf_guid = {
    0x494D504F, 0x5354, 0x4F53,
    { 0x50, 0x4F, 0x53, 0x54, 0x47, 0x55, 0x49, 0x44 }
};

/* UCS-2 variable name: "ImpossibleBootPerf" */
static const uint16_t s_perf_name[] = {
    'I','m','p','o','s','s','i','b','l','e',
    'B','o','o','t','P','e','r','f', 0
};

#define PERF_ATTRS (EFI_VARIABLE_NON_VOLATILE | \
                    EFI_VARIABLE_BOOTSERVICE_ACCESS | \
                    EFI_VARIABLE_RUNTIME_ACCESS)

/* Previous boot's perf data, read from NVRAM at early boot */
static boot_perf_record_t s_prev_records[BOOT_PERF_MAX_RECORDS];
static uint32_t            s_prev_count;
/* Machine config the baseline was recorded under; compared in
 * boot_perf_compare(), not at read time -- see the note there. */
static uint32_t            s_prev_cpu_count;
static uint32_t            s_prev_tsc_khz;

static void str_copy_trunc(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i + 1 < max && src && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static int str_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

static int boot_perf_enabled(void)
{
    return !g_boot_info.config.test && !g_boot_info.config.debug;
}

void boot_perf_read_prev(void)
{
    /* Buffer: header + max records */
    static uint8_t buf[sizeof(boot_perf_header_t) +
                       BOOT_PERF_MAX_RECORDS * sizeof(boot_perf_record_t)];
    uint64_t sz = sizeof(buf);
    uint32_t attrs = 0;

    POST16(POST16_BOOTPERF);

    uint64_t status = uefi_get_variable(&s_perf_guid, s_perf_name,
                                        &attrs, &sz, buf);
    if (status != 0) {
        klog(LOG_INFO, "PERF", "No previous boot perf data (first boot or cleared)");
        POST16(POST16_BOOTPERF_READ);
        return;
    }

    if (sz < sizeof(boot_perf_header_t)) {
        klog(LOG_WARN, "PERF", "Boot perf NVRAM too small (%u bytes)", (uint32_t)sz);
        POST16(POST16_BOOTPERF_READ);
        return;
    }

    boot_perf_header_t *hdr = (boot_perf_header_t *)buf;
    if (hdr->magic != BOOT_PERF_MAGIC) {
        klog(LOG_WARN, "PERF", "Boot perf NVRAM bad magic (0x%08x)", (uint64_t)hdr->magic);
        POST16(POST16_BOOTPERF_READ);
        return;
    }

    /* Remember the baseline's machine config for boot_perf_compare().
     *
     * The comparison CANNOT be made here. boot_perf_read_prev() runs in the
     * hardware-init phase, before SMP brings up the APs and before the TSC is
     * calibrated, so smp_cpu_count() still reads 1 and s_tsc_freq is still 0.
     * Checking here declined every comparison with "cpus 2->1, tsc N->0"
     * (observed 2026-07-28), which suppresses the false regressions by
     * switching the feature off rather than fixing it. boot_perf_compare()
     * runs from the desktop phase where both values are real. */
    s_prev_cpu_count = hdr->cpu_count;
    s_prev_tsc_khz   = hdr->tsc_khz;

    uint32_t count = hdr->count;
    if (count > BOOT_PERF_MAX_RECORDS)
        count = BOOT_PERF_MAX_RECORDS;

    uint64_t expected = sizeof(boot_perf_header_t) + count * sizeof(boot_perf_record_t);
    if (sz < expected) {
        klog(LOG_WARN, "PERF", "Boot perf NVRAM truncated (%u < %u)",
             (uint32_t)sz, (uint32_t)expected);
        POST16(POST16_BOOTPERF_READ);
        return;
    }

    boot_perf_record_t *recs = (boot_perf_record_t *)(buf + sizeof(boot_perf_header_t));
    for (uint32_t i = 0; i < count; i++) {
        s_prev_records[i] = recs[i];
        /* NVRAM is untrusted: a corrupt/external record can fill all 16 name
         * bytes without a terminator (str_eq in the compare would then overread
         * past name[] into elapsed_ms/phase) and carry an implausible
         * elapsed_ms that overflows the regression arithmetic. Force a NUL
         * terminator and clamp elapsed_ms to a sane ceiling (10 minutes). */
        s_prev_records[i].name[BOOT_PERF_NAME_LEN - 1] = '\0';
        if (s_prev_records[i].elapsed_ms > BOOT_PERF_MS_SANITY_CAP)
            s_prev_records[i].elapsed_ms = BOOT_PERF_MS_SANITY_CAP;
    }
    s_prev_count = count;

    klog(LOG_INFO, "PERF", "Previous boot: %u step(s) loaded from NVRAM", count);
    POST16(POST16_BOOTPERF_READ);
}

uint32_t boot_perf_compare(void)
{
    boot_step_time_t times[BOOT_TIMING_MAX_STEPS];
    uint32_t n = boot_perf_times(times, boot_perf_timed);

    if (!n || s_prev_count == 0)
        return n;
    if (!boot_perf_enabled()) {
        klog(LOG_INFO, "PERF", "Boot perf comparison skipped in test/debug mode");
        return n;
    }

    /* Decline the comparison outright when the baseline came from a different
     * machine configuration. Differencing timings across accelerators is what
     * produced 30 false "regressed" warnings on 2026-07-28: a baseline saved
     * under one accelerator, compared against a boot under another, made every
     * step look ~3x slower. Reporting nothing is correct -- the data is not
     * comparable, and a warning would imply it was.
     *
     * Checked HERE and not in boot_perf_read_prev(): that runs before SMP and
     * before TSC calibration, so it would compare against cpu_count 1 and
     * tsc_khz 0 and decline every time. */
    {
        /* MACHINE CONFIGURATION, so the discovered slot count (TODO-10 S21).
         * The live count moves when a CPU parks mid-boot, which would report
         * two comparable boots of the same machine as different configurations
         * on the strength of one recovered async fault. */
        uint32_t cur_cpus = smp_cpu_present_count();
        uint32_t cur_khz  = (uint32_t)(boot_timing_tsc_freq() / 1000ULL);
        /* TSC frequency is compared with a tolerance: calibration jitters by a
         * few kHz between boots on the same host, which is not a config change.
         * 1% is far tighter than the gap between any two real configurations
         * and far looser than calibration noise. A zero on either side means
         * "unknown", and unknown is not evidence of a mismatch. */
        uint32_t tol = s_prev_tsc_khz / 100u;
        uint32_t lo  = s_prev_tsc_khz > tol ? s_prev_tsc_khz - tol : 0;
        uint32_t hi  = s_prev_tsc_khz + tol;
        int cpu_differs = (s_prev_cpu_count != 0 && cur_cpus != 0
                           && s_prev_cpu_count != cur_cpus);
        int tsc_differs = (s_prev_tsc_khz != 0 && cur_khz != 0
                           && (cur_khz < lo || cur_khz > hi));
        if (cpu_differs || tsc_differs) {
            klog(LOG_INFO, "PERF",
                 "Previous boot ran a different config (cpus %u->%u, tsc %u->%u kHz)"
                 " -- comparison skipped",
                 (uint64_t)s_prev_cpu_count, (uint64_t)cur_cpus,
                 (uint64_t)s_prev_tsc_khz, (uint64_t)cur_khz);
            return n;
        }
    }

    klog(LOG_INFO, "PERF", "--- Boot perf comparison (prev vs current) ---");

    /* COMPARE PER-STEP DURATIONS, NOT CUMULATIVE ARRIVAL TIMES.
     *
     * boot_perf_record_t.elapsed_ms is time since boot start (its own comment
     * reads "duration from boot start"), so differencing two of them compares
     * WHEN a step ran, not how long it took. One slow step early shifts every
     * later arrival time, and every subsequent step then reports a regression.
     * Observed 2026-07-28 on a 2-CPU WHPX boot: 30 consecutive "init regressed"
     * warnings, every one between 287% and 339%, with deltas growing
     * monotonically down the list (+16ms, +89ms, +92ms, +232ms ... +4285ms).
     * That is the signature of cumulative drift, not 30 independent
     * regressions, and all 30 lines were false.
     *
     * Records are stored in step order on both sides, so a per-step duration is
     * the delta to the next entry -- the same derivation the "Boot step
     * durations" report below already uses. The final entry of each array has
     * no successor and therefore no derivable duration; it is skipped rather
     * than guessed at. */
    for (uint32_t i = 0; i + 1 < n; i++) {
        uint64_t cur_dur = times[i].took_ms;
        if (cur_dur > BOOT_PERF_MS_SANITY_CAP)
            cur_dur = BOOT_PERF_MS_SANITY_CAP;  /* ceiling save/read enforce */
        const char *name = s_steps[i].step;

        /* Match by name, and the previous boot must have a successor entry too
         * or its duration is equally underivable. */
        for (uint32_t j = 0; j + 1 < s_prev_count; j++) {
            if (!str_eq(s_prev_records[j].name, name))
                continue;

            uint32_t prev_ms;
            if (!boot_ms_span(s_prev_records[j].elapsed_ms, s_prev_records[j + 1].elapsed_ms, &prev_ms))
                break;                  /* corrupt NVRAM ordering: skip */
            uint64_t prev_dur = prev_ms;

            /* 64-bit math throughout: both operands are clamped, but compute in
             * uint64 so prev*2 and cur*100 cannot wrap and the delta cannot hit
             * signed-overflow UB. Only a real slowdown is flagged, never a
             * speed-up. */
            int64_t delta = (int64_t)cur_dur - (int64_t)prev_dur;

            /* Regression threshold: >200% of previous OR >500ms absolute */
            if (prev_dur > 0 && cur_dur > prev_dur * 2) {
                klog(LOG_WARN, "PERF",
                     "[PERF] WARNING: %s step regressed: %ums -> %ums (+%ums, %u%%)",
                     name, (uint64_t)prev_dur, (uint64_t)cur_dur,
                     (uint64_t)delta,
                     (uint64_t)(cur_dur * 100 / prev_dur));
            } else if (delta > BOOT_PERF_ABS_REGRESS_MS) {
                klog(LOG_WARN, "PERF",
                     "[PERF] WARNING: %s step regressed: %ums -> %ums (+%ums)",
                     name, (uint64_t)prev_dur, (uint64_t)cur_dur, (uint64_t)delta);
            }
            break;
        }
    }

    POST16(POST16_BOOTPERF_CMP);
    return n;
}

uint32_t boot_perf_save(void)
{
    boot_step_time_t times[BOOT_TIMING_MAX_STEPS];
    uint32_t khz   = (uint32_t)(boot_timing_tsc_freq() / 1000ULL);
    uint32_t count = boot_perf_times(times, boot_perf_timed);

    if (!count)
        return 0;       /* the last boot's times stay the measure */

    /* Build the NVRAM payload: header + records */
    static uint8_t buf[sizeof(boot_perf_header_t) +
                       BOOT_PERF_MAX_RECORDS * sizeof(boot_perf_record_t)];

    if (count > BOOT_PERF_MAX_RECORDS)
        count = BOOT_PERF_MAX_RECORDS;

    boot_perf_header_t *hdr = (boot_perf_header_t *)buf;
    hdr->magic = BOOT_PERF_MAGIC;
    hdr->count = count;
    /* Stamp the machine configuration alongside the timings so the next boot
     * can tell whether they are comparable at all (see boot_perf_read_prev). */
    hdr->cpu_count = smp_cpu_present_count();   /* configuration, not live (S21) */
    hdr->tsc_khz   = khz;

    boot_perf_record_t *recs = (boot_perf_record_t *)(buf + sizeof(boot_perf_header_t));

    for (uint32_t i = 0; i < count; i++) {
        uint32_t ms = times[i].at_ms;
        if (ms > BOOT_PERF_MS_SANITY_CAP)
            ms = BOOT_PERF_MS_SANITY_CAP;   /* same ceiling the reader enforces */
        str_copy_trunc(recs[i].name, s_steps[i].step, BOOT_PERF_NAME_LEN);
        recs[i].elapsed_ms = ms;
        recs[i].phase      = s_steps[i].phase;
        recs[i]._pad[0]    = 0;
        recs[i]._pad[1]    = 0;
        recs[i]._pad[2]    = 0;
    }

    uint64_t total_sz = sizeof(boot_perf_header_t) + count * sizeof(boot_perf_record_t);

    if (!boot_perf_timed())
        return 0;       /* refused while the record was made */
    if (!boot_perf_enabled()) {
        klog(LOG_INFO, "PERF", "Boot perf save skipped in test/debug mode");
        return count;
    }

    uint64_t status = uefi_set_variable(&s_perf_guid, s_perf_name,
                                        PERF_ATTRS, total_sz, buf);
    if (status == 0) {
        klog(LOG_INFO, "PERF", "Boot perf saved to NVRAM (%u steps, %u bytes)",
             (uint64_t)count, total_sz);
    } else {
        klog(LOG_WARN, "PERF", "Boot perf NVRAM write failed (status 0x%x)",
             status);
    }

    POST16(POST16_BOOTPERF_WRITE);
    return count;
}

/* Pad a string to exactly `width` chars in `buf`, space-filled on right */
static void pad_right(char *buf, const char *src, uint32_t width)
{
    uint32_t i = 0;
    while (i < width && src && src[i]) { buf[i] = src[i]; i++; }
    while (i < width) buf[i++] = ' ';
    buf[width] = '\0';
}

uint32_t boot_perf_dump(void)
{
    /* Simple insertion sort by elapsed time (descending) for the dump */
    uint32_t indices[BOOT_TIMING_MAX_STEPS];
    boot_step_time_t t[BOOT_TIMING_MAX_STEPS];
    uint32_t n = boot_perf_times(t, boot_perf_timed);

    if (!n) return 0;
    for (uint32_t i = 0; i < n; i++)
        indices[i] = i;

    /* Sort indices by duration descending */
    for (uint32_t i = 1; i < n; i++) {
        uint32_t key_idx = indices[i];
        uint32_t key_dur = t[key_idx].took_ms;
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && t[indices[j]].took_ms < key_dur) {
            indices[j + 1] = indices[j];
            j--;
        }
        indices[j + 1] = key_idx;
    }

    klog(LOG_INFO, "PERF", "--- Boot step durations (sorted by time) ---");

    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = indices[i];
        if (idx == n - 1) continue;  /* skip last */
        char padded[20];
        pad_right(padded, s_steps[idx].step, 18);
        klog(LOG_INFO, "PERF", "  %s %5ums  %5ums  P%u",
             padded, (uint64_t)t[idx].at_ms, (uint64_t)t[idx].took_ms,
             (uint64_t)s_steps[idx].phase);
    }

    (void)boot_perf_budget_check();
    (void)boot_perf_total_check();
    return n;
}
