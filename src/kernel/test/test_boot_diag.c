/* Unit tests for boot diagnostics (TODO-14). Currently: the bootloader
 * build-identity formatter (section 10) + the shared ISO-8601 helper.
 * The section 1-3 / 4-9 cases ship with their own sections. */

#include "kernel/test/test.h"
#include "kernel/boot_version.h"
#include "kernel/boot_info.h"
#include "kernel/boot_load_status.h"
#include "kernel/boot_probe.h"
#include "kernel/boot_progress.h"   /* boot_get_elapsed_ms */
#include "kernel/panic.h"
#include "kernel/klog.h"
#include "kernel/mm/memmap.h"     /* mm_hhdm_to_phys */
#include "kernel/mm/pmm.h"
#include "kernel/time_iso.h"
#include "kernel/kchecksum.h"   /* kcrc32 -- the panic record's checksum */
#include "kernel/cache.h"       /* cross-boot durability primitives */
#include "kernel/drivers/serial.h"  /* PANIC_CTX_* -- the declared panic context */
#include "kernel/cpu_security.h"    /* kstr_read_guarded_calls -- ctx gate probe */
#include "libc/string.h"
#include "kernel/test/scratch.h"

/* Off-stack restore target (struct panic_evidence is one 4 KiB page). */
static struct panic_evidence s_pe_out;

/* Off-stack FIXTURE page for the evidence-lifecycle cases (section 23). Never
 * the live 0x80000 page and never the live collector: panic_evidence_take
 * mutates boot-global ownership, so exercising it from a test would lock a later
 * REAL panic out of the record. The _at() helpers run the identical publish /
 * revoke / consume / restore logic against this page instead. */
static struct panic_evidence s_pe_fixture;

/* Off-stack fixture: the formatter buffer is 512 bytes. */
static char s_fmt[512];

/* Off-stack fixtures for the load-status log (section 11): a full pool
 * snapshot (~3 KiB) + a format buffer big enough for 64 lines. */
static struct boot_load_test_state s_blsave;
static struct boot_load_test_state s_bldur;
/* The format buffer is taken per run (test_scratch), not from .bss: the
 * kernel image must stay below the 8 MiB firmware floor. */
#define S_BLBUF_SIZE 8192u

static int buf_has(const char *hay, uint32_t hlen, const char *needle)
{
    uint32_t nl = 0, i;
    while (needle[nl]) nl++;
    if (nl == 0u || nl > hlen) return 0;
    for (i = 0; i + nl <= hlen; i++)
        if (memcmp(hay + i, needle, nl) == 0) return 1;
    return 0;
}

static uint32_t cstr_len(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static void test_loader_identity_format(void)
{
    struct boot_loader_identity id;
    uint32_t n, i;

    /* Populated identity: git_sha 0x10..0x23, a known build time, a label. */
    memset(&id, 0, sizeof id);
    for (i = 0; i < 20u; i++) id.git_sha[i] = (uint8_t)(0x10u + i);
    id.build_unix_time = 1700000000ull;            /* 2023-11-14T22:13:20Z */
    memcpy(id.build_label, "v1.0-3-gabc123", 15);  /* 14 chars + NUL */
    n = boot_loader_identity_format(&id, s_fmt, sizeof s_fmt);
    TEST_ASSERT(n > 0u && n < sizeof s_fmt, "format returns a bounded length");
    TEST_ASSERT(buf_has(s_fmt, n, "10111213"), "git_sha hex encoded (0x10,0x11,..)");
    TEST_ASSERT(buf_has(s_fmt, n, "1700000000"), "build_unix_time decimal present");
    TEST_ASSERT(buf_has(s_fmt, n, "2023-11-14T22:13:20Z"), "ISO-8601 build time present");
    TEST_ASSERT(buf_has(s_fmt, n, "v1.0-3-gabc123"), "build_label present");
    TEST_ASSERT(!buf_has(s_fmt, n, "unavailable"), "populated identity is not unavailable");

    /* Zero sentinel: all-zero sha/time/label -> "unavailable", never 000..0. */
    memset(&id, 0, sizeof id);
    n = boot_loader_identity_format(&id, s_fmt, sizeof s_fmt);
    TEST_ASSERT(n > 0u && n < sizeof s_fmt, "zero-sentinel format bounded");
    TEST_ASSERT(buf_has(s_fmt, n, "unavailable"), "zero sentinel renders unavailable");
    TEST_ASSERT(!buf_has(s_fmt, n, "0000000000000000000000000000000000000000"),
                "all-zero git_sha is NOT presented as a real commit");

    /* Zero git_sha but a real build time + label (the no-git fallback record).
     * The git_sha sentinel gates the WHOLE identity: no half-populated record
     * that disagrees with the fault-transcript renderer. */
    memset(&id, 0, sizeof id);
    id.build_unix_time = 1700000000ull;
    memcpy(id.build_label, "v9.9-fallback", 14);
    n = boot_loader_identity_format(&id, s_fmt, sizeof s_fmt);
    TEST_ASSERT(buf_has(s_fmt, n, "unavailable"), "zero sha gates whole identity");
    TEST_ASSERT(!buf_has(s_fmt, n, "1700000000"), "no build_unix_time when sha is zero");
    TEST_ASSERT(!buf_has(s_fmt, n, "v9.9-fallback"), "no build_label when sha is zero");

    /* Bounds contract: fail closed on cap 0, NUL-terminate at any cap. */
    TEST_ASSERT_EQ((uint32_t)boot_loader_identity_format(&id, s_fmt, 0u), 0u,
                   "cap 0 -> returns 0, no underflow/write");
    s_fmt[0] = 'X';
    TEST_ASSERT_EQ((uint32_t)boot_loader_identity_format(&id, s_fmt, 1u), 0u,
                   "cap 1 -> returns 0 (only the NUL fits)");
    TEST_ASSERT_EQ((uint32_t)s_fmt[0], 0u, "cap 1 NUL-terminates");
    n = boot_loader_identity_format(&id, s_fmt, sizeof s_fmt);
    TEST_ASSERT_EQ((uint32_t)s_fmt[n], 0u, "output NUL-terminated at the returned length");
}

static void test_kdate_iso8601_fmt(void)
{
    char buf[21];
    kdate_iso8601(0, buf);
    TEST_ASSERT_EQ(memcmp(buf, "1970-01-01T00:00:00Z", 21), 0, "unix 0 -> epoch ISO");
    kdate_iso8601(1700000000ull, buf);
    TEST_ASSERT_EQ(memcmp(buf, "2023-11-14T22:13:20Z", 21), 0, "known timestamp -> correct ISO");
}

/* A driver probe's result maps onto exactly one load state. ABSENT is the
 * historical -1 so existing `rc < 0` callers keep meaning "not present";
 * FAILED and any unknown value (negative or positive) are never reported as
 * loaded, because a value nobody defined is not evidence of success. */
static void test_boot_probe_mapping(void)
{
    TEST_ASSERT_EQ(boot_probe_load_state(BOOT_PROBE_OK), BOOT_LOAD_LOADED,
                   "probe OK -> LOADED");
    TEST_ASSERT_EQ(boot_probe_load_state(BOOT_PROBE_ABSENT), BOOT_LOAD_SKIPPED,
                   "probe ABSENT -> SKIPPED");
    TEST_ASSERT_EQ(boot_probe_load_state(BOOT_PROBE_FAILED), BOOT_LOAD_FAILED,
                   "probe FAILED -> FAILED");
    TEST_ASSERT_EQ(boot_probe_load_state(-7), BOOT_LOAD_FAILED,
                   "unknown negative -> FAILED");
    TEST_ASSERT_EQ(boot_probe_load_state(1), BOOT_LOAD_FAILED,
                   "positive is not success -> FAILED");
    TEST_ASSERT(BOOT_PROBE_ABSENT < 0 && BOOT_PROBE_FAILED < 0,
                "both non-OK results stay negative for rc < 0 callers");

    /* Multi-instance probes: attempted vs usable. */
    TEST_ASSERT_EQ(boot_probe_count_state(0, 0), BOOT_LOAD_SKIPPED,
                   "no instances -> SKIPPED");
    TEST_ASSERT_EQ(boot_probe_count_state(2, 0), BOOT_LOAD_FAILED,
                   "all instances failed -> FAILED");
    TEST_ASSERT_EQ(boot_probe_count_state(2, 1), BOOT_LOAD_DEGRADED,
                   "partial failure -> DEGRADED");
    TEST_ASSERT_EQ(boot_probe_count_state(2, 2), BOOT_LOAD_LOADED,
                   "all usable -> LOADED");
    TEST_ASSERT_EQ(boot_probe_count_state(1, 1), BOOT_LOAD_LOADED,
                   "single usable -> LOADED");
    TEST_ASSERT_EQ(boot_probe_count_state(0, 1), BOOT_LOAD_SKIPPED,
                   "usable without attempts -> SKIPPED");
    TEST_ASSERT_EQ(boot_probe_count_state(1, 2), BOOT_LOAD_LOADED,
                   "usable above attempted -> LOADED");
    TEST_ASSERT_EQ(boot_probe_count_state(0xFFFFFFFFu, 0xFFFFFFFEu),
                   BOOT_LOAD_DEGRADED, "max attempts, one short -> DEGRADED");
    TEST_ASSERT_EQ(boot_probe_load_state(-2147483647 - 1), BOOT_LOAD_FAILED,
                   "INT_MIN -> FAILED");
    TEST_ASSERT_EQ(boot_probe_load_state(2147483647), BOOT_LOAD_FAILED,
                   "INT_MAX -> FAILED");

    /* combined: OK is refined by counts; a non-OK result stands on its own. */
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_OK, 2, 1),
                   BOOT_LOAD_DEGRADED, "OK with one of two usable -> DEGRADED");
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_OK, 2, 2),
                   BOOT_LOAD_LOADED, "OK with all usable -> LOADED");
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_FAILED, 0, 0),
                   BOOT_LOAD_FAILED, "controller FAILED without counts -> FAILED");
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_ABSENT, 0, 0),
                   BOOT_LOAD_SKIPPED, "ABSENT -> SKIPPED");
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_FAILED, 1, 0),
                   BOOT_LOAD_FAILED, "stuck bus (1 attempted) -> FAILED");
    /* OK from the driver with nothing usable: an identified ATAPI drive whose
     * capacity probe failed is a complete failure, and OK with no devices at
     * all is an empty bus. */
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_OK, 1, 0),
                   BOOT_LOAD_FAILED, "OK with none usable -> FAILED");
    TEST_ASSERT_EQ(boot_probe_combined_state(BOOT_PROBE_OK, 0, 0),
                   BOOT_LOAD_SKIPPED, "OK with no devices -> SKIPPED");

    /* err code: never negates, so garbage cannot wrap into a small code. */
    TEST_ASSERT_EQ(boot_probe_err_code(BOOT_PROBE_OK), 0, "err OK -> 0");
    TEST_ASSERT_EQ(boot_probe_err_code(BOOT_PROBE_ABSENT), 1, "err ABSENT -> 1");
    TEST_ASSERT_EQ(boot_probe_err_code(BOOT_PROBE_FAILED), 2, "err FAILED -> 2");
    TEST_ASSERT_EQ(boot_probe_err_code(-2147483647 - 1), 2, "err INT_MIN -> 2");
    TEST_ASSERT_EQ(boot_probe_err_code(5), 2, "err positive -> 2");
}

/* The BSP's per-driver storage verdict, on caller-owned slots: an excluded
 * driver is FAILED even after its worker publishes success, an unpublished
 * slot is FAILED (never SKIPPED), and a published slot reports exactly what
 * the probing CPU wrote. */
static void test_boot_probe_slot_verdict(void)
{
    struct boot_probe_slot loaded, failed, unpub;
    uint8_t st = 0xEE; uint16_t er = 0xEEEE; uint32_t du = 0xEEEEEEEEu;

    memset(&loaded, 0, sizeof loaded);
    memset(&failed, 0, sizeof failed);
    memset(&unpub, 0, sizeof unpub);
    boot_probe_slot_publish(&loaded, BOOT_LOAD_LOADED, 0u, 100u, 130u);
    boot_probe_slot_publish(&failed, BOOT_LOAD_FAILED, 2u, 50u, 50u);

    TEST_ASSERT_EQ(loaded.done, 1, "publish sets done");
    TEST_ASSERT_EQ(loaded.duration_ms, 30, "duration is now - t0");
    TEST_ASSERT_EQ(failed.duration_ms, 0, "equal stamps -> 0 ms");

    boot_probe_slot_verdict(&loaded, 0, &st, &er, &du);
    TEST_ASSERT_EQ(st, BOOT_LOAD_LOADED, "published LOADED -> LOADED");
    TEST_ASSERT_EQ(er, 0, "published LOADED keeps err 0");
    TEST_ASSERT_EQ(du, 30, "published duration carried");

    boot_probe_slot_verdict(&failed, 0, &st, &er, &du);
    TEST_ASSERT_EQ(st, BOOT_LOAD_FAILED, "published FAILED -> FAILED");
    TEST_ASSERT_EQ(er, 2, "published FAILED keeps its err");

    boot_probe_slot_verdict(&unpub, 0, &st, &er, &du);
    TEST_ASSERT_EQ(st, BOOT_LOAD_FAILED, "unpublished -> FAILED, not SKIPPED");
    TEST_ASSERT_EQ(er, BOOT_FATAL, "unpublished err is BOOT_FATAL");
    TEST_ASSERT_EQ(du, 0, "unpublished duration 0");

    boot_probe_slot_verdict(&loaded, 1, &st, &er, &du);
    TEST_ASSERT_EQ(st, BOOT_LOAD_FAILED, "unsafe beats a published LOADED");
    TEST_ASSERT_EQ(er, BOOT_FATAL, "unsafe err is BOOT_FATAL");

    /* A late worker publishing success AFTER exclusion changes nothing. */
    boot_probe_slot_publish(&unpub, BOOT_LOAD_LOADED, 0u, 10u, 20u);
    boot_probe_slot_verdict(&unpub, 1, &st, &er, &du);
    TEST_ASSERT_EQ(st, BOOT_LOAD_FAILED, "late success after exclusion stays FAILED");

    /* A clock that ran backwards records 0, not a wrapped duration. */
    boot_probe_slot_publish(&failed, BOOT_LOAD_FAILED, 2u, 90u, 10u);
    TEST_ASSERT_EQ(failed.duration_ms, 0, "reversed stamps -> 0 ms");
}

static void test_boot_load_status(void)
{
    uint32_t n, count, sl;
    struct boot_load_test_state empty;
    TEST_SCRATCH_KBUF(blbuf_mem, S_BLBUF_SIZE);
    char *s_blbuf = (char *)blbuf_mem;

    /* Protect the live boot log; restoring an all-zero state == reset. */
    boot_load_status_test_save(&s_blsave);
    memset(&empty, 0, sizeof empty);
    boot_load_status_test_restore(&empty);

    /* Synthetic mix: LOADED + FAILED + DEGRADED + LOADED. */
    boot_load_record("ata",     BOOT_LOAD_CLASS_STORAGE, BOOT_LOAD_LOADED,   0u,      0u);
    boot_load_record("nvme",    BOOT_LOAD_CLASS_STORAGE, BOOT_LOAD_FAILED,   0x0005u, 0u);
    boot_load_record("ahci",    BOOT_LOAD_CLASS_STORAGE, BOOT_LOAD_DEGRADED, 0x0003u, 0u);
    boot_load_record("network", BOOT_LOAD_CLASS_NET,     BOOT_LOAD_LOADED,   0u,      0u);

    n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
    TEST_ASSERT(n > 0u && n < S_BLBUF_SIZE, "format bounded");
    TEST_ASSERT(buf_has(s_blbuf, n, "4 recorded / 64 cap, 0 dropped"), "header counts");
    TEST_ASSERT(!buf_has(s_blbuf, n, "TRUNCATED"), "no truncation under capacity");
    TEST_ASSERT(buf_has(s_blbuf, n, "FAILED"), "FAILED state rendered");
    TEST_ASSERT(buf_has(s_blbuf, n, "DEGRADED"), "DEGRADED state rendered");
    TEST_ASSERT(buf_has(s_blbuf, n, "nvme"), "entry name rendered");
    TEST_ASSERT(buf_has(s_blbuf, n, "err=0x0005"), "err code hex rendered");

    /* Degraded summary: FAILED + DEGRADED counted; LOADED entries excluded. */
    count = boot_load_status_degraded_summary(s_blbuf, S_BLBUF_SIZE);
    sl = cstr_len(s_blbuf);
    TEST_ASSERT_EQ(count, 2u, "summary counts FAILED + DEGRADED only");
    TEST_ASSERT(buf_has(s_blbuf, sl, "2 degraded"), "summary prefix");
    TEST_ASSERT(buf_has(s_blbuf, sl, "nvme(0x0005)"), "summary names the failed entry");
    TEST_ASSERT(buf_has(s_blbuf, sl, "ahci(0x0003)"), "summary names the degraded entry");

    /* All-LOADED pool -> empty summary string, returns 0. */
    boot_load_status_test_restore(&empty);
    boot_load_record("core1", BOOT_LOAD_CLASS_CORE, BOOT_LOAD_LOADED, 0u, 0u);
    boot_load_record("core2", BOOT_LOAD_CLASS_CORE, BOOT_LOAD_LOADED, 0u, 0u);
    s_blbuf[0] = 'X';
    count = boot_load_status_degraded_summary(s_blbuf, S_BLBUF_SIZE);
    TEST_ASSERT_EQ(count, 0u, "all-LOADED pool -> zero degraded");
    TEST_ASSERT_EQ((uint32_t)s_blbuf[0], 0u, "all-LOADED pool -> empty summary string");

    /* SKIPPED (absent optional device, e.g. no NIC) is NOT degraded -- it must
     * render in the log but never trip the degraded summary/warning. */
    boot_load_status_test_restore(&empty);
    boot_load_record("network", BOOT_LOAD_CLASS_NET,     BOOT_LOAD_SKIPPED, 0u, 0u);
    boot_load_record("ahci",    BOOT_LOAD_CLASS_STORAGE, BOOT_LOAD_LOADED,  0u, 0u);
    s_blbuf[0] = 'X';
    count = boot_load_status_degraded_summary(s_blbuf, S_BLBUF_SIZE);
    TEST_ASSERT_EQ(count, 0u, "SKIPPED absent device is not counted degraded");
    TEST_ASSERT_EQ((uint32_t)s_blbuf[0], 0u, "SKIPPED -> empty degraded summary");
    n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
    TEST_ASSERT(buf_has(s_blbuf, n, "SKIPPED"), "SKIPPED state rendered in the log");

    /* begin/finish: measured-duration span with a final state. */
    boot_load_status_test_restore(&empty);
    {
        int tok = boot_load_begin("span", BOOT_LOAD_CLASS_CORE);
        TEST_ASSERT(tok >= 0, "begin returns a valid token");
        boot_load_finish(tok, BOOT_LOAD_LOADED, 0u, 0u);
        n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        TEST_ASSERT(buf_has(s_blbuf, n, "span"), "spanned entry rendered");
        TEST_ASSERT(buf_has(s_blbuf, n, "dur="), "duration field present");
    }

    /* finish_ex stores the caller-measured duration as given, zero included: a
     * sub-millisecond probe must not inherit the time its dispatcher spent
     * waiting on the rest of the group. STRUCTURAL PIN while the boot clock is
     * not running (boot_get_elapsed_ms() stays 0 until the named-stage API
     * records KERNEL_ENTRY): a "measure it here" fallback would also yield 0,
     * so only the explicit non-zero case discriminates today. The start is
     * rewound through the snapshot seam so the pin turns into a guard the
     * moment the clock moves. */
    boot_load_status_test_restore(&empty);
    {
        int tz = boot_load_begin("fastprobe", BOOT_LOAD_CLASS_STORAGE);
        int tn = boot_load_begin("slowprobe", BOOT_LOAD_CLASS_STORAGE);
        TEST_ASSERT(tz >= 0 && tn >= 0, "probe begins return tokens");
        boot_load_status_test_save(&s_bldur);
        s_bldur.saved[tz].start_ms = 0u;
        boot_load_status_test_restore(&s_bldur);
        boot_load_finish_ex(tz, BOOT_LOAD_SKIPPED, 1u, 0u, 0u);
        boot_load_finish_ex(tn, BOOT_LOAD_LOADED, 0u, 0u, 7u);
        n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        TEST_ASSERT(buf_has(s_blbuf, n, "ms dur=0ms"), "finish_ex keeps a zero duration");
        TEST_ASSERT(buf_has(s_blbuf, n, "ms dur=7ms"), "finish_ex keeps a measured duration");
    }

    /* Overflow: 70 records into a 64-slot pool -> 6 dropped, TRUNCATED, no wrap. */
    boot_load_status_test_restore(&empty);
    {
        uint32_t i;
        for (i = 0; i < 70u; i++)
            boot_load_record("flood", BOOT_LOAD_CLASS_CORE, BOOT_LOAD_FAILED, 0x00FFu, 0u);
        n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        TEST_ASSERT(buf_has(s_blbuf, n, "64 recorded / 64 cap, 6 dropped TRUNCATED"),
                    "overflow header reports dropped + TRUNCATED");
        count = boot_load_status_degraded_summary(s_blbuf, S_BLBUF_SIZE);
        sl = cstr_len(s_blbuf);
        TEST_ASSERT_EQ(count, 64u, "summary counts only the 64 recorded entries");
        TEST_ASSERT(buf_has(s_blbuf, sl, "dropped"), "summary notes the dropped overflow");
        /* The dropped marker must survive a report-sized (256-byte) buffer even
         * when 64 degraded names would otherwise fill it -- it is emitted before
         * the variable-length name list (matches report_summary's sum[256]). */
        {
            char small[256];
            (void)boot_load_status_degraded_summary(small, sizeof small);
            TEST_ASSERT(buf_has(small, cstr_len(small), "dropped"),
                        "dropped marker survives the 256-byte report buffer");
        }
    }

    /* Fail-closed: NULL / zero-cap / cap-1 / tiny-cap on both pure helpers,
     * with a FAILED record present so the formatters have real content. */
    boot_load_status_test_restore(&empty);
    boot_load_record("x", BOOT_LOAD_CLASS_CORE, BOOT_LOAD_FAILED, 0x0001u, 0u);
    TEST_ASSERT_EQ(boot_load_status_format((char *)0, 64u), 0u, "format NULL buf -> 0");
    TEST_ASSERT_EQ(boot_load_status_format(s_blbuf, 0u), 0u, "format cap 0 -> 0");
    TEST_ASSERT_EQ(boot_load_status_degraded_summary((char *)0, 64u), 0u, "summary NULL buf -> 0");
    TEST_ASSERT_EQ(boot_load_status_degraded_summary(s_blbuf, 0u), 0u, "summary cap 0 -> 0");
    s_blbuf[0] = 'Z';
    TEST_ASSERT_EQ(boot_load_status_format(s_blbuf, 1u), 0u, "format cap 1 -> 0");
    TEST_ASSERT_EQ((uint32_t)s_blbuf[0], 0u, "format cap 1 NUL-terminates");
    {
        char tiny[8];
        uint32_t t = boot_load_status_format(tiny, sizeof tiny);
        TEST_ASSERT(t < sizeof tiny, "tiny-cap format stays in bounds");
        TEST_ASSERT_EQ((uint32_t)tiny[t], 0u, "tiny-cap format NUL-terminated");
        (void)boot_load_status_degraded_summary(tiny, sizeof tiny);
        TEST_ASSERT_EQ((uint32_t)tiny[cstr_len(tiny)], 0u, "tiny-cap summary NUL-terminated");
    }

    /* Capacity boundary: exactly 64 -> 0 dropped/no TRUNCATED; the 65th -> 1 dropped. */
    boot_load_status_test_restore(&empty);
    {
        uint32_t i;
        for (i = 0; i < 64u; i++)
            boot_load_record("d", BOOT_LOAD_CLASS_CORE, BOOT_LOAD_LOADED, 0u, 0u);
        n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        TEST_ASSERT(buf_has(s_blbuf, n, "64 recorded / 64 cap, 0 dropped"), "exactly 64 -> 0 dropped");
        TEST_ASSERT(!buf_has(s_blbuf, n, "TRUNCATED"), "exactly 64 -> no TRUNCATED marker");
        boot_load_record("over", BOOT_LOAD_CLASS_CORE, BOOT_LOAD_LOADED, 0u, 0u);
        n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        TEST_ASSERT(buf_has(s_blbuf, n, "64 recorded / 64 cap, 1 dropped TRUNCATED"),
                    "the 65th record -> exactly 1 dropped");
    }

    /* Pool-full token path: begin returns -1; finish(-1) is a no-op. */
    boot_load_status_test_restore(&empty);
    {
        uint32_t i, before;
        int tok;
        for (i = 0; i < 64u; i++)
            (void)boot_load_begin("b", BOOT_LOAD_CLASS_CORE);
        tok = boot_load_begin("overflow", BOOT_LOAD_CLASS_CORE);
        TEST_ASSERT(tok < 0, "begin at pool-full returns -1");
        before = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        boot_load_finish(-1, BOOT_LOAD_FAILED, 0xBEEFu, 0u);   /* must be inert */
        n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
        TEST_ASSERT_EQ(n, before, "finish(-1) does not mutate the log");
        TEST_ASSERT(!buf_has(s_blbuf, n, "overflow"), "pool-full begin stored nothing");
        TEST_ASSERT(!buf_has(s_blbuf, n, "beef"), "finish(-1) wrote no err code");
    }

    /* Name truncation: a 36-char name keeps its 31-char prefix, no 32nd byte. */
    boot_load_status_test_restore(&empty);
    boot_load_record("abcdefghijklmnopqrstuvwxyz0123456789", BOOT_LOAD_CLASS_CORE,
                     BOOT_LOAD_FAILED, 0x0007u, 0u);
    n = boot_load_status_format(s_blbuf, S_BLBUF_SIZE);
    TEST_ASSERT(buf_has(s_blbuf, n, "abcdefghijklmnopqrstuvwxyz01234"), "name keeps 31-char prefix");
    TEST_ASSERT(!buf_has(s_blbuf, n, "abcdefghijklmnopqrstuvwxyz012345"), "name truncated at 31 bytes");

    boot_load_status_test_restore(&s_blsave);   /* restore the live boot log */
}

static void test_panic_evidence(void)
{
    /* THE FIXTURE PAGE, never the live 0x80000 one.
     *
     * These cases memset the page they are given. Boot tests run from
     * boot_desktop.c BEFORE panic_evidence_write_blackbox(), so aliasing the
     * real evidence page meant a test-enabled boot following a crash destroyed
     * the retained record before it was durably emitted -- and the retained copy
     * is precisely the next-boot retry the lifecycle promises when that write
     * fails. */
    volatile struct panic_evidence *ev = &s_pe_fixture;
    uint32_t off = (uint32_t)__builtin_offsetof(struct panic_evidence, boot_seq);

    /* Canonical IEEE CRC-32 check value: crc32("123456789") == 0xCBF43926. */
    TEST_ASSERT_EQ(kcrc32("123456789", 9u), 0xCBF43926u, "CRC-32 check value");
    TEST_ASSERT_EQ(kcrc32("", 0u), 0u, "CRC-32 of empty input is 0");
    TEST_ASSERT_EQ(kcrc32("a", 1u), 0xE8B7BE43u, "CRC-32 single-byte known vector");

    /* Well-formed record built in place is restored, then the magic is cleared
     * so the same crash is never reported twice. (Built manually -- not via the
     * live collector -- to avoid mutating its first-caller-wins guard.) */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version       = PANIC_EVIDENCE_VERSION;
    ev->size          = (uint32_t)sizeof *ev;
    ev->bugcheck_code = 0xABCDu;
    ev->rip           = 0x1234u;
    ev->crc32         = kcrc32((const uint8_t *)(uintptr_t)ev + off, ev->size - off);
    ev->magic         = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1, "valid record restored");
    TEST_ASSERT_EQ(s_pe_out.bugcheck_code, 0xABCDu, "restored bugcheck_code matches");
    TEST_ASSERT_EQ((uint32_t)s_pe_out.rip, 0x1234u, "restored rip matches");
    /* Restore RETAINS the page (the record is durable only after the file
     * write) so a boot that dies before emission retries; it is repeatable
     * until panic_evidence_consume() clears it. */
    TEST_ASSERT_EQ((uint32_t)ev->magic, PANIC_EVIDENCE_MAGIC, "magic retained after restore (retry)");
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1, "restore is repeatable until consumed");
    /* consume is conditional: it must NOT erase a page record that does not
     * match the boot-restored s_prev_crash (a fresh crash from another CPU).
     * This hand-built record does not match, so consume is a safe no-op. The
     * matching-record clear is exercised by the crash_test smoke path. */
    panic_evidence_consume_at(ev, 0xDEADu);   /* an epoch this record does not carry */
    TEST_ASSERT_EQ((uint32_t)ev->magic, PANIC_EVIDENCE_MAGIC, "consume does NOT erase a non-matching record");
    ev->magic = 0u;   /* manual cleanup of the test record */
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "after manual clear -> nothing");

    /* Bad crc32 is rejected (stale 0x80000 never misread as a valid crash). */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version = PANIC_EVIDENCE_VERSION;
    ev->size    = (uint32_t)sizeof *ev;
    ev->crc32   = 0x0BADBAD0u;
    ev->magic   = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "bad crc32 rejected");
    TEST_ASSERT_EQ((uint32_t)ev->magic, 0u, "bad-crc record dropped");

    /* Wrong version is rejected even with a self-consistent crc. */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version = PANIC_EVIDENCE_VERSION + 99u;
    ev->size    = (uint32_t)sizeof *ev;
    ev->crc32   = kcrc32((const uint8_t *)(uintptr_t)ev + off, ev->size - off);
    ev->magic   = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "wrong version rejected");

    /* Right version, WRONG size -> rejected (an old-layout record must never be
     * misread; the size gate fires before the crc check). */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version = PANIC_EVIDENCE_VERSION;
    ev->size    = (uint32_t)sizeof *ev - 8u;
    ev->crc32   = kcrc32((const uint8_t *)(uintptr_t)ev + off, ev->size - off);
    ev->magic   = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "size mismatch rejected");
    TEST_ASSERT_EQ((uint32_t)ev->magic, 0u, "size-mismatch record dropped");

    /* Over-cap counts with a VALID crc -> rejected: the cross-boot page is
     * untrusted, so an in-range count is required before any consumer iterates
     * stages[]/klogs[] (else an OOB read in the artifact writer). */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version     = PANIC_EVIDENCE_VERSION;
    ev->size        = (uint32_t)sizeof *ev;
    ev->stage_count = PANIC_EVIDENCE_STAGES + 1u;
    ev->crc32       = kcrc32((const uint8_t *)(uintptr_t)ev + off, ev->size - off);
    ev->magic       = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "over-cap stage_count rejected");
    TEST_ASSERT_EQ((uint32_t)ev->magic, 0u, "over-cap stage_count record dropped");
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version    = PANIC_EVIDENCE_VERSION;
    ev->size       = (uint32_t)sizeof *ev;
    ev->klog_count = PANIC_EVIDENCE_KLOGS + 1u;
    ev->crc32      = kcrc32((const uint8_t *)(uintptr_t)ev + off, ev->size - off);
    ev->magic      = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "over-cap klog_count rejected");

    /* Untrusted unterminated strings: a valid-crc record whose message/file
     * lack a NUL must be force-terminated on restore so no downstream reader
     * over-reads. */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch   = 1u;      /* epoch 0 is the no-record sentinel; see below */
    ev->version = PANIC_EVIDENCE_VERSION;
    ev->size    = (uint32_t)sizeof *ev;
    memset((void *)(uintptr_t)ev->message, 'A', sizeof ev->message);   /* no NUL anywhere */
    memset((void *)(uintptr_t)ev->file,    'B', sizeof ev->file);
    ev->crc32   = kcrc32((const uint8_t *)(uintptr_t)ev + off, ev->size - off);
    ev->magic   = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1, "valid record with unterminated strings restored");
    TEST_ASSERT_EQ((uint32_t)s_pe_out.message[sizeof s_pe_out.message - 1u], 0u, "message force-terminated");
    TEST_ASSERT_EQ((uint32_t)s_pe_out.file[sizeof s_pe_out.file - 1u], 0u, "file force-terminated");

    /* No magic -> not a record. Leaves 0x80000 clean for a real panic. */
    ev->magic = 0u;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0, "absent magic -> no record");
}

/* Section 23: the publication epoch, and the lifecycle transitions keyed by it.
 * All over a FIXTURE page -- see s_pe_fixture. */
static void __attribute__((minsize)) test_panic_evidence_epoch(void)
{
    volatile struct panic_evidence *fx = &s_pe_fixture;

    /* --- epoch allocation: never 0, never either observed epoch ---
     * The interesting inputs are the wrapping ones. A plain max()+1 gets
     * standing=UINT32_MAX wrong (wraps to 0), and "wrap then skip 0" then lands
     * on 1 -- which collides when the restored epoch IS 1, and a consume keyed
     * by that value would erase the newly published record instead of the old
     * one it was aiming at. */
    /* A page the loader could not claim is nobody's to write. */
    TEST_ASSERT_EQ(panic_evidence_page_owned((uint64_t)BOOT_CAP_MASK_KNOWN & ~(uint64_t)BOOT_CAP_PANIC_PAGE), 0,
                   "an unclaimed crash page is left alone");
    TEST_ASSERT_EQ(panic_evidence_page_owned((uint64_t)BOOT_CAP_PANIC_PAGE), 1, "a claimed one is used");
    TEST_ASSERT_EQ(panic_evidence_next_epoch(0u, 0u), 1u, "first epoch of a clean boot is 1");
    TEST_ASSERT_EQ(panic_evidence_next_epoch(7u, 3u), 8u, "epoch advances past the standing record");
    TEST_ASSERT_EQ(panic_evidence_next_epoch(3u, 9u), 10u, "epoch advances past the restored record");
    TEST_ASSERT_EQ(panic_evidence_next_epoch(0xFFFFFFFFu, 0u), 1u, "wrap past UINT32_MAX yields a live epoch");
    TEST_ASSERT_EQ(panic_evidence_next_epoch(0xFFFFFFFFu, 1u), 2u,
                   "wrap skips the restored epoch, not just zero");
    TEST_ASSERT_EQ(panic_evidence_next_epoch(0xFFFFFFFFu, 2u), 1u,
                   "wrap skips a colliding restored epoch either way");
    {
        /* The property the three cases above are instances of, asserted
         * directly over every adversarial pair the wrap can produce. */
        uint32_t standing[4] = { 0u, 1u, 2u, 0xFFFFFFFFu };
        for (uint32_t i = 0u; i < 4u; i++) {
            for (uint32_t j = 0u; j < 4u; j++) {
                uint32_t e = panic_evidence_next_epoch(standing[i], standing[j]);
                TEST_ASSERT(e != 0u, "allocated epoch is never the no-record sentinel");
                TEST_ASSERT(e != standing[i], "allocated epoch never equals the standing epoch");
                TEST_ASSERT(e != standing[j], "allocated epoch never equals the restored epoch");
            }
        }
    }

    /* --- publish makes a record restorable, and carries its epoch --- */
    memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
    s_pe_fixture.bugcheck_code = 0x5150u;
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 0u), 0, "epoch 0 is not publishable");
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 42u), 1, "record published at epoch 42");
    TEST_ASSERT_EQ((uint32_t)fx->magic, PANIC_EVIDENCE_MAGIC, "publication set the magic");
    TEST_ASSERT_EQ((uint32_t)fx->epoch, 42u, "publication word carries the epoch");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 1, "published record restores");
    TEST_ASSERT_EQ(s_pe_out.bugcheck_code, 0x5150u, "restored payload matches");
    TEST_ASSERT_EQ(s_pe_out.epoch, 42u, "restore copies the epoch out for consume");

    /* --- revoke is generation-conditional --- */
    TEST_ASSERT_EQ(panic_evidence_revoke_at(fx, 41u), 0, "revoke of a different epoch is refused");
    TEST_ASSERT_EQ((uint32_t)fx->magic, PANIC_EVIDENCE_MAGIC, "refused revoke left the record");
    TEST_ASSERT_EQ(panic_evidence_revoke_at(fx, 42u), 1, "revoke of the standing epoch succeeds");
    TEST_ASSERT_EQ((uint32_t)fx->magic, 0u, "revoked record is gone");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 0, "revoked record does not restore");

    /* --- THE SECTION-23 DEFECT, asserted directly ---
     * A survivable fault publishes, then revokes on its way to parking; the
     * terminal fault that follows takes the slot rather than being refused it,
     * and the next boot restores the TERMINAL record, not the survived one. */
    memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
    s_pe_fixture.bugcheck_code = 0xA55Eu;                 /* survivable async fault */
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 7u), 1, "survivable fault published");
    TEST_ASSERT_EQ(panic_evidence_revoke_at(fx, 7u), 1, "survivable fault revoked at park");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 0,
                   "a fault the machine SURVIVED leaves no cross-boot record");
    memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
    s_pe_fixture.bugcheck_code = 0xDEADu;                 /* the fault that killed it */
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 8u), 1, "terminal fault takes the slot");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 1, "terminal record restores");
    TEST_ASSERT_EQ(s_pe_out.bugcheck_code, 0xDEADu,
                   "the restored record describes the fault that killed the machine");

    /* --- consume is keyed by epoch, so a concurrent fresh crash survives ---
     * This is the case the old compare-then-clear could not express: it compared
     * boot_seq + crc and cleared the magic as a separate store, so a panic
     * publishing in the gap lost its record. */
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 9u), 1, "republished at a newer epoch");
    panic_evidence_consume_at(fx, 8u);                    /* consume the OLD record */
    TEST_ASSERT_EQ((uint32_t)fx->magic, PANIC_EVIDENCE_MAGIC,
                   "consume of a superseded epoch does NOT erase the newer record");
    panic_evidence_consume_at(fx, 0u);
    TEST_ASSERT_EQ((uint32_t)fx->magic, PANIC_EVIDENCE_MAGIC, "consume of epoch 0 is inert");
    panic_evidence_consume_at(fx, 9u);                    /* consume the standing one */
    TEST_ASSERT_EQ((uint32_t)fx->magic, 0u, "consume of the standing epoch clears the page");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 0, "consumed record does not restore");

    /* --- epoch 0 is the no-record sentinel on EVERY path ---
     * A CRC-valid record carrying magic with epoch 0 must not restore. It would
     * otherwise be unconsumable -- publish refuses epoch 0 and consume is inert
     * for it -- so the same crash would be re-reported on every boot forever.
     * The page is untrusted cross-boot RAM, so this needs no bug on the writing
     * side to occur; stale contents with a plausible magic are exactly what the
     * header validation exists to reject. */
    {
        uint32_t off = (uint32_t)__builtin_offsetof(struct panic_evidence, boot_seq);
        memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
        s_pe_fixture.version = PANIC_EVIDENCE_VERSION;
        s_pe_fixture.size    = (uint32_t)sizeof s_pe_fixture;
        s_pe_fixture.crc32   = kcrc32((const uint8_t *)&s_pe_fixture + off,
                                           s_pe_fixture.size - off);
        s_pe_fixture.magic   = PANIC_EVIDENCE_MAGIC;    /* magic set, epoch 0 */
        TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 0,
                       "a valid-looking record with epoch 0 is rejected");
        TEST_ASSERT_EQ((uint32_t)fx->magic, 0u,
                       "the unconsumable epoch-0 record is dropped, not left to re-report");
    }

    /* --- a rejected record is dropped through the PUBLICATION WORD ---
     * Both halves are cleared, because the drop is one CAS on the 64-bit word
     * rather than a plain store to the magic. That is what stops a rejection
     * decided about an OLD record from erasing a newer one republished
     * underneath it: the CAS names the exact record that failed validation. */
    memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
    s_pe_fixture.epoch   = 21u;
    s_pe_fixture.version = PANIC_EVIDENCE_VERSION;
    s_pe_fixture.size    = (uint32_t)sizeof s_pe_fixture;
    s_pe_fixture.crc32   = 0x0BADBAD0u;                 /* deliberately wrong */
    s_pe_fixture.magic   = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 0, "bad crc rejected on the fixture");
    TEST_ASSERT_EQ((uint32_t)fx->magic, 0u, "rejected record cleared its magic");
    TEST_ASSERT_EQ((uint32_t)fx->epoch, 0u, "rejected record cleared its epoch too");

    /* --- and the drop is GENERATION-CONDITIONAL, not an unconditional clear ---
     * The two assertions above would pass just as well if the reject path stored
     * zero over whatever happened to be on the page. What distinguishes the two
     * implementations is a drop aimed at a generation that is no longer the one
     * standing: a CAS keyed on the observed word does nothing, a blind clear
     * erases the newer record. That is the difference between a rejection
     * decided about an old record and the loss of the terminal crash that
     * replaced it, so it is asserted directly rather than inferred. */
    memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
    s_pe_fixture.bugcheck_code = 0xFA7Au;
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 31u), 1, "newer record published at epoch 31");
    TEST_ASSERT_EQ(panic_evidence_revoke_at(fx, 30u), 0,
                   "a drop aimed at the superseded generation is refused");
    TEST_ASSERT_EQ((uint32_t)fx->magic, PANIC_EVIDENCE_MAGIC,
                   "the newer record survives a stale drop");
    TEST_ASSERT_EQ((uint32_t)fx->epoch, 31u, "and keeps its own generation");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 1, "newer record still restores");
    TEST_ASSERT_EQ(s_pe_out.bugcheck_code, 0xFA7Au, "with its own payload intact");

    /* --- restore still RETAINS, which is what the header now promises --- */
    memset(&s_pe_fixture, 0, sizeof s_pe_fixture);
    TEST_ASSERT_EQ(panic_evidence_publish_at(fx, 11u), 1, "record for the retain check");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 1, "first restore succeeds");
    TEST_ASSERT_EQ(panic_evidence_restore_at(fx, &s_pe_out), 1,
                   "restore is repeatable -- it does not consume");
    TEST_ASSERT_EQ((uint32_t)fx->magic, PANIC_EVIDENCE_MAGIC, "restore retained the page");
}

static void __attribute__((minsize)) test_klog_panic_snapshot(void)
{
    klog_entry_t out[4];
    const klog_entry_t *live, *want;
    uint32_t count, head, bad = 1, n, i;
    uint64_t seq;

    /* The live ring, while it is held: each entry is the one in its slot, whole, and
     * nothing is written past the copy. An append that began before the hold is let in first. */
    klog_ring_hold(1u);
    for (uint32_t tries = 0; tries < 100u && bad; tries++) {
        live = klog_get_ring_snapshot(&count, &head, &seq);
        for (bad = 0, n = 3u; n >= 2u; n--) {
            memset(out, 0xA5, sizeof out);
            bad += klog_panic_snapshot(out, n) != n || out[n].timestamp != 0xA5A5A5A5u;
            for (i = 0; i < n; i++) {
                want = &live[(head + KLOG_RING_SIZE - n + i) % KLOG_RING_SIZE];
                bad += memcmp(&out[i], want, sizeof *want) != 0;
            }
        }
        bad += klog_get_seq() != seq;
    }
    klog_ring_hold(0u);
    TEST_ASSERT_EQ(bad, 0u, "the newest entries of the live ring, oldest first");

    /* Degenerate inputs fail closed. */
    TEST_ASSERT_EQ(klog_panic_snapshot(out, 0u), 0u, "max 0 -> 0");
    TEST_ASSERT_EQ(klog_panic_snapshot((klog_entry_t *)0, 3u), 0u, "NULL out -> 0");

    /* A whole full ring that nobody writes to: all but the slot of the next entry. */
    const uint64_t pages = (2u * KLOG_RING_SIZE * sizeof(klog_entry_t) + 4095u) / 4096u;
    const uint64_t written = 2u * KLOG_RING_SIZE + 7u;
    klog_entry_t *ring = (klog_entry_t *)pmm_alloc_run(pages);
    TEST_ASSERT(ring != (klog_entry_t *)0, "a ring of its own");
    if (!ring)
        return;
    klog_entry_t *copy = ring + KLOG_RING_SIZE;
    for (i = 0; i < KLOG_RING_SIZE; i++) {
        memset(&ring[i], (int)i, sizeof ring[i]);
        ring[i].timestamp = i;
    }
    n = klog_ring_copy(ring, &written, copy, KLOG_RING_SIZE);
    bad = n != KLOG_RING_SIZE - 1u;
    for (i = 0; i < KLOG_RING_SIZE - 1u; i++)
        bad += memcmp(&copy[i], &ring[(8u + i) % KLOG_RING_SIZE], sizeof copy[i]) != 0;
    pmm_free_run(ring, pages);
    TEST_ASSERT_EQ(bad, 0u, "a full ring is copied, oldest to newest");
}

/* The RETIRED bit-at-a-time panic_crc32, kept here and nowhere else.
 *
 * Section 24 replaced it with the table-driven kcrc32 on the argument that both
 * are the reflected IEEE CRC-32 (poly 0xEDB88320, init/xorout 0xFFFFFFFF). That
 * argument is not what the collector and the Phase-0 restore rely on: they rely
 * on producing the SAME 32 bits over the SAME bytes, and a record written by an
 * older kernel is validated on the next boot by whichever routine is linked
 * then. So the retired algorithm lives on as the test oracle, and the identity
 * is asserted over the real record rather than reasoned about in a comment. */
static uint32_t crc32_bitwise_reference(const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; i++) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFu;
}

static void test_panic_crc_table_matches_bitwise(void)
{
    volatile struct panic_evidence *ev = &s_pe_fixture;
    uint32_t off  = (uint32_t)__builtin_offsetof(struct panic_evidence, boot_seq);
    uint32_t body = (uint32_t)sizeof *ev - off;
    const uint8_t *p;

    /* 1. Known vectors: the two routines agree with the published check value,
     *    so an oracle that drifted with the code would be caught here first. */
    TEST_ASSERT_EQ(crc32_bitwise_reference("123456789", 9u), 0xCBF43926u,
                   "reference oracle still produces the IEEE check value");
    TEST_ASSERT_EQ(kcrc32("123456789", 9u), 0xCBF43926u,
                   "kcrc32 produces the IEEE check value");
    TEST_ASSERT_EQ(kcrc32("", 0u), crc32_bitwise_reference("", 0u),
                   "empty input agrees");
    TEST_ASSERT_EQ(kcrc32("a", 1u), crc32_bitwise_reference("a", 1u),
                   "single byte agrees");

    /* 2. THE FULL RECORD, over the exact byte range the collector checksums.
     *    Filled with a non-repeating pattern so every table index is exercised
     *    (a zeroed page would agree under almost any bug). */
    p = (const uint8_t *)(uintptr_t)ev;
    for (uint32_t i = 0u; i < sizeof *ev; i++)
        ((volatile uint8_t *)ev)[i] = (uint8_t)(i * 31u + (i >> 3));

    TEST_ASSERT_EQ(kcrc32(p + off, body), crc32_bitwise_reference(p + off, body),
                   "full-record CRC is byte-identical to the retired routine");

    /* 3. THE PHASE-0 RESTORE PATH, end to end: a record checksummed by the
     *    RETIRED routine -- which is what a page written by an older kernel
     *    holds -- must still restore under the table-driven one. */
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
    ev->epoch         = 1u;
    ev->version       = PANIC_EVIDENCE_VERSION;
    ev->size          = (uint32_t)sizeof *ev;
    ev->bugcheck_code = 0x5A5Au;
    ev->crc32         = crc32_bitwise_reference(p + off, ev->size - off);
    ev->magic         = PANIC_EVIDENCE_MAGIC;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1,
                   "record checksummed by the retired routine still restores");
    TEST_ASSERT_EQ(s_pe_out.bugcheck_code, 0x5A5Au,
                   "restored payload survives the checksum swap");

    /* 4. And the swap did not make the check vacuous: one flipped bit in the
     *    covered body must still be rejected. */
    ((volatile uint8_t *)ev)[off] ^= 0x01u;
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0,
                   "a single flipped body bit is still rejected");
    memset((void *)(uintptr_t)ev, 0, sizeof *ev);
}

/* Record population against the FIXTURE page, which is the first test surface
 * this code has ever had: the collector proper can only run on the live 0x80000
 * page through panic_evidence_take, and taking it from a test would lock a later
 * real panic out of the record. Section 24 split the content half out for
 * exactly this.
 *
 * The load-bearing assertion is the CONTEXT one. Passing `ctx` down instead of
 * re-deriving it is the whole point of the change, and "derived once" cannot be
 * asserted from a signature -- so the derivation is counted. */
static void test_panic_evidence_populate_derives_ctx_once(void)
{
    struct panic_evidence *ev = &s_pe_fixture;
    uint32_t off  = (uint32_t)__builtin_offsetof(struct panic_evidence, boot_seq);
    uint64_t params[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
    uint32_t before;

    memset(ev, 0, sizeof *ev);

    /* The caller derives the context ONCE, exactly as panic_screen does. */
    panic_declared_ctx_calls_reset();
    {
        uint32_t ctx = panic_declared_ctx((struct interrupt_frame *)0);
        TEST_ASSERT_EQ(panic_declared_ctx_calls(), 1u,
                       "the entry derivation is the first and only one so far");
        TEST_ASSERT_EQ(ctx, PANIC_CTX_NORMAL,
                       "a NULL frame outside NMI is normal context");

        before = panic_declared_ctx_calls();
        panic_evidence_populate(ev, (struct interrupt_frame *)0, 0xDEADu,
                                params, "populated by the section-24 fixture",
                                "test_boot_diag.c", 4242u, 3u, ctx);
    }

    /* THE ASSERTION: population re-derived nothing. Before section 24 the
     * collector called panic_declared_ctx itself, which reads the NMI depth
     * through cpu_panic_safe_apic_id() -- a CPUID, serializing and a hypervisor
     * exit under KVM/WHPX -- inside the window before the record is durable. */
    TEST_ASSERT_EQ(panic_declared_ctx_calls(), before,
                   "populating the record derives the panic context ZERO times");

    /* And the record it produced is a real one: header, payload, and a checksum
     * that the restore path accepts. */
    TEST_ASSERT_EQ(ev->version, PANIC_EVIDENCE_VERSION, "version stamped");
    TEST_ASSERT_EQ(ev->size, (uint32_t)sizeof *ev, "size stamped");
    TEST_ASSERT_EQ(ev->bugcheck_code, 0xDEADu, "bugcheck code recorded");
    TEST_ASSERT_EQ((uint32_t)ev->bugcheck_params[3], 0x44u,
                   "all four STOP parameters recorded");
    TEST_ASSERT_EQ(ev->line, 4242u, "source line recorded");
    TEST_ASSERT_EQ(ev->cpu_id, 3u,
                   "the identity passed in is recorded, not re-derived");
    TEST_ASSERT_EQ((uint32_t)ev->message[0], (uint32_t)'p',
                   "the message was copied through the guarded string primitive");
    TEST_ASSERT_EQ((uint32_t)ev->file[0], (uint32_t)'t', "and so was the file");
    TEST_ASSERT_EQ(kcrc32((const uint8_t *)ev + off, ev->size - off), ev->crc32,
                   "the CRC populate wrote covers the record it wrote");

    /* Populate must NOT publish: the publication word is the collector's, and
     * an epoch or magic written here would make a half-built record readable. */
    TEST_ASSERT_EQ(ev->magic, 0u, "populate leaves the magic unpublished");
    TEST_ASSERT_EQ(ev->epoch, 0u, "and leaves the epoch unset");

    /* A NULL record is a no-op rather than a fault. */
    panic_evidence_populate((struct panic_evidence *)0,
                            (struct interrupt_frame *)0, 0u, params, "x", "y",
                            0u, 0u, PANIC_CTX_NORMAL);

    memset(ev, 0, sizeof *ev);
}

/* The record's string copies must HONOUR the context they are handed, and that
 * is not observable from the record: for a readable source the guarded and raw
 * paths write identical bytes, so a pe_copy that ignored `ctx` and always took
 * the guarded reader would satisfy every content assertion above. In NMI
 * context that regression is the dangerous one -- the guarded load's fixup
 * returns through IRETQ, re-arming NMI delivery while the outer NMI still owns
 * IST2 -- so the guarded reader is counted instead of inferred. */
static void test_panic_evidence_populate_honours_ctx(void)
{
    struct panic_evidence *ev = &s_pe_fixture;
    uint64_t params[4] = { 0u, 0u, 0u, 0u };
    uint32_t normal_calls, nmi_calls, unknown_calls;

    memset(ev, 0, sizeof *ev);

    /* Readable literals throughout: the point is WHICH path ran, not what it
     * produced, and a faulting source would confound the two. */
    kstr_read_guarded_calls_reset();
    panic_evidence_populate(ev, (struct interrupt_frame *)0, 1u, params,
                            "readable message", "readable file", 1u, 0u,
                            PANIC_CTX_NORMAL);
    normal_calls = kstr_read_guarded_calls();
    TEST_ASSERT(normal_calls > 0u,
                "NORMAL context routes the record's copies through the guarded reader");

    kstr_read_guarded_calls_reset();
    panic_evidence_populate(ev, (struct interrupt_frame *)0, 1u, params,
                            "readable message", "readable file", 1u, 0u,
                            PANIC_CTX_NMI);
    nmi_calls = kstr_read_guarded_calls();
    TEST_ASSERT_EQ(nmi_calls, 0u,
                   "NMI context never enters the guarded reader");

    kstr_read_guarded_calls_reset();
    panic_evidence_populate(ev, (struct interrupt_frame *)0, 1u, params,
                            "readable message", "readable file", 1u, 0u,
                            PANIC_CTX_UNKNOWN);
    unknown_calls = kstr_read_guarded_calls();
    TEST_ASSERT_EQ(unknown_calls, 0u,
                   "UNKNOWN context never enters the guarded reader either");

    /* The record is still populated on the forbidden paths -- the context gate
     * chooses the READER, never whether the crash gets recorded. */
    TEST_ASSERT_EQ((uint32_t)ev->message[0], (uint32_t)'r',
                   "the message is copied in NMI context too, just unguarded");

    memset(ev, 0, sizeof *ev);
}

/* ---- Cross-boot durability primitives (cache writeback) ----
 *
 * What these CAN assert: the line-size contract every caller's ordering
 * arithmetic depends on, and that flushing does not disturb the bytes it
 * commits. What no unit test can assert is the property the primitives exist
 * for -- that a record reaches DRAM before a reset -- because reaching it
 * requires resetting a machine with a real cache hierarchy, which is the
 * bare-metal item this section defers. */

/* Deliberately larger than any plausible cache line so a range flush spans
 * several, and static so the buffer is not on the test's stack. */
static uint8_t s_cache_buf[1024];

static void cache_buf_fill(void)
{
    for (uint32_t i = 0u; i < sizeof s_cache_buf; i++)
        s_cache_buf[i] = (uint8_t)(i * 7u + 1u);
}

static uint32_t cache_buf_mismatches(void)
{
    uint32_t bad = 0u;
    for (uint32_t i = 0u; i < sizeof s_cache_buf; i++)
        if (s_cache_buf[i] != (uint8_t)(i * 7u + 1u))
            bad++;
    return bad;
}

static void test_cache_line_size_contract(void)
{
    uint32_t line = cache_line_size();

    /* 0 is the honest "no targeted flush available" answer; any other value is
     * used as a stride and to align an address down, so it MUST be a power of
     * two inside the believable range. A non-power-of-two would corrupt the
     * align-down mask and a too-large stride would skip lines outright. */
    if (line != 0u) {
        TEST_ASSERT(line >= CACHE_LINE_MIN, "reported line size below the floor");
        TEST_ASSERT(line <= CACHE_LINE_MAX, "reported line size above the ceiling");
        TEST_ASSERT_EQ(line & (line - 1u), 0u, "line size is a power of two");
    }

    /* Re-probed per call rather than cached, so two calls on the same CPU must
     * still agree -- if they did not, the two-batch ordering in the evidence
     * publish path could split the record on one stride and commit it on
     * another, leaving a gap that neither batch covers. */
    TEST_ASSERT_EQ(cache_line_size(), line, "line size is stable across calls");
}

static void test_cache_writeback_preserves_contents(void)
{
    cache_buf_fill();

    /* Whole buffer, spanning several lines. */
    cache_writeback_range(s_cache_buf, sizeof s_cache_buf);
    TEST_ASSERT_EQ(cache_buf_mismatches(), 0u, "whole-range flush preserves bytes");

    /* Deliberately unaligned at BOTH ends, which is the shape the evidence and
     * klog callers actually pass: the start aligns down onto a line the caller
     * did not name, and the tail ends mid-line. */
    cache_writeback_range(s_cache_buf + 3, 101u);
    TEST_ASSERT_EQ(cache_buf_mismatches(), 0u, "unaligned flush preserves bytes");

    /* One byte, and a zero length that must do nothing at all rather than
     * flush a line the caller did not ask for. */
    cache_writeback_range(s_cache_buf + 511, 1u);
    cache_writeback_range(s_cache_buf, 0u);
    TEST_ASSERT_EQ(cache_buf_mismatches(), 0u, "single-byte and empty flush preserve bytes");
}

/* NO test_cache_writeback_all case, deliberately. An unconditional WBINVD from
 * the unit suite would be the only one in the tree outside a reset path, and it
 * writes back AND INVALIDATES the whole hierarchy on the executing CPU -- a
 * multi-millisecond stall plus a cold cache for every subsequent suite, on bare
 * metal, which is this section's stated acceptance platform. Both emulators
 * model it as a no-op, so the cost would be invisible exactly where the suite
 * is normally run and land only where it hurts. The instruction is exercised on
 * every reset path instead. */

static void test_cache_decode_line_size_rejections(void)
{
    /* Synthetic CPUID registers, so all three rejections are reachable. On
     * real silicon none of them fires -- the host either enumerates CLFLUSH
     * with a sane line size or it does not -- and they are what keep the panic
     * path off an unsupported instruction and off a stride that skips lines. */
    const uint32_t clfsh = 1u << 19;          /* CPUID.01H:EDX[19] */
    const uint32_t ebx64 = 8u << 8;           /* EBX[15:8] = 8 units of 8 = 64 */

    TEST_ASSERT_EQ(cache_decode_line_size(1u, ebx64, clfsh), 64u,
                   "a 64-byte line with CLFSH set decodes");
    TEST_ASSERT_EQ(cache_decode_line_size(0u, ebx64, clfsh), 0u,
                   "max basic leaf below 1 rejects: leaf 1 was never valid");
    TEST_ASSERT_EQ(cache_decode_line_size(1u, ebx64, 0u), 0u,
                   "CLFSH clear rejects even with a plausible size");
    TEST_ASSERT_EQ(cache_decode_line_size(1u, 0u, clfsh), 0u,
                   "a zero size rejects, below the floor");
    TEST_ASSERT_EQ(cache_decode_line_size(1u, 3u << 8, clfsh), 0u,
                   "24 bytes rejects: not a power of two");
    TEST_ASSERT_EQ(cache_decode_line_size(1u, 1u << 8, clfsh), 8u,
                   "the floor itself is accepted");
    /* EBX[15:8] is 8 bits and the unit is 8 bytes, so 255*8 = 2040 is the
     * largest value the field can express -- under the ceiling, which is why
     * the upper bound cannot be reached from real CPUID and is asserted here
     * as a decoder property rather than pretended to be host coverage. */
    TEST_ASSERT_EQ(cache_decode_line_size(1u, 0xFFu << 8, clfsh), 0u,
                   "2040 rejects: representable but not a power of two");
}

static void test_cache_plan_range_boundaries(void)
{
    uintptr_t first = 0xAAu;
    uint64_t  lines = 0xAAu;

    /* Zero length must do nothing at all, not flush the line it points into. */
    TEST_ASSERT_EQ(cache_plan_range(0x1000u, 0u, 64u, &first, &lines),
                   CACHE_PLAN_NONE, "zero length plans nothing");
    TEST_ASSERT_EQ((uint32_t)lines, 0u, "zero length plans no lines");

    /* No line granularity routes to a full writeback rather than a no-op:
     * degrading to nothing would silently drop the durability guarantee on
     * exactly the processors that cannot make it any other way. */
    TEST_ASSERT_EQ(cache_plan_range(0x1000u, 64u, 0u, &first, &lines),
                   CACHE_PLAN_ALL, "no line granularity plans a full writeback");

    /* Aligned, exactly one line. */
    TEST_ASSERT_EQ(cache_plan_range(0x1000u, 64u, 64u, &first, &lines),
                   CACHE_PLAN_RANGE, "an aligned single line is a range");
    TEST_ASSERT_EQ((uint64_t)first, 0x1000u, "aligned start is unchanged");
    TEST_ASSERT_EQ((uint32_t)lines, 1u, "one line covers one aligned line");

    /* Two bytes straddling a line boundary must plan TWO lines. Getting this
     * wrong leaves the tail of a record dirty with no symptom short of a
     * reset on real hardware. */
    TEST_ASSERT_EQ(cache_plan_range(0x103Fu, 2u, 64u, &first, &lines),
                   CACHE_PLAN_RANGE, "a straddling range is a range");
    TEST_ASSERT_EQ((uint64_t)first, 0x1000u, "start aligns down onto its line");
    TEST_ASSERT_EQ((uint32_t)lines, 2u, "a straddling range spans two lines");

    /* Unaligned at both ends, the shape the evidence and klog callers pass. */
    TEST_ASSERT_EQ(cache_plan_range(0x1003u, 101u, 64u, &first, &lines),
                   CACHE_PLAN_RANGE, "an unaligned range is a range");
    TEST_ASSERT_EQ((uint64_t)first, 0x1000u, "unaligned start aligns down");
    TEST_ASSERT_EQ((uint32_t)lines, 2u, "bytes 3..103 span two 64-byte lines");

    /* A range whose end wraps describes memory that does not exist; planning
     * a line walk over it would march the whole address space. */
    TEST_ASSERT_EQ(cache_plan_range((uintptr_t)0xFFFFFFFFFFFFFF00ull, 0x200u,
                                    64u, &first, &lines),
                   CACHE_PLAN_ALL, "a wrapping range plans a full writeback");

    /* The top-of-address-space partial line: a non-wrapping range ending at
     * the last byte. This is the case an end-bounded loop gets wrong -- its
     * `p += line` wraps to 0 and it restarts from the bottom forever. A COUNT
     * makes it terminate, and the count must be exact. */
    TEST_ASSERT_EQ(cache_plan_range((uintptr_t)0xFFFFFFFFFFFFFFC0ull, 64u,
                                    64u, &first, &lines),
                   CACHE_PLAN_RANGE, "the final line is a plain range");
    TEST_ASSERT_EQ((uint32_t)lines, 1u, "the final line is exactly one line");
    TEST_ASSERT_EQ(cache_plan_range((uintptr_t)0xFFFFFFFFFFFFFF80ull, 128u,
                                    64u, &first, &lines),
                   CACHE_PLAN_RANGE, "the final two lines are a plain range");
    TEST_ASSERT_EQ((uint32_t)lines, 2u, "the final two lines count exactly two");
}

static void test_evidence_record_survives_its_own_persist(void)
{
    volatile struct panic_evidence *ev = &s_pe_fixture;
    uint32_t restored;

    /* The live publish path flushes the whole record while its publication
     * word still reads zero, then stores and flushes that word. Publishing a
     * fixture runs the identical sequence, so a planner stride or align-down
     * error shows up as a record that no longer validates -- the CRC covers
     * every byte the range flush is responsible for. */
    memset((void *)ev, 0, sizeof *ev);
    TEST_ASSERT_EQ(panic_evidence_publish_at(ev, 0x51DEu), 1,
                   "fixture record publishes");
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1,
                   "record still validates after the two-batch persist");
    restored = s_pe_out.epoch;
    TEST_ASSERT_EQ(restored, 0x51DEu, "restored epoch is the published one");

    /* An explicit whole-page flush on top must be equally harmless -- the
     * reset tail issues a full writeback over already-persisted state. */
    cache_writeback_range((const void *)ev, sizeof *ev);
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1,
                   "record survives a redundant whole-page flush");

    /* REPUBLISH over a still-valid word, without revoking first. This is the
     * sequence that exposes a publisher which flushes a new body while an old
     * publication word still stands -- the old word and the new CRC share a
     * line, and the full-writeback fallback commits both at once. Publishing
     * must un-publish durably first, so the result is a record that validates
     * under the NEW epoch and not a mixture of the two. */
    TEST_ASSERT_EQ(panic_evidence_publish_at(ev, 0x62EFu), 1,
                   "republish over a valid word succeeds");
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 1,
                   "republished record validates");
    TEST_ASSERT_EQ(s_pe_out.epoch, 0x62EFu, "the republished epoch is the new one");
    TEST_ASSERT_EQ(panic_evidence_revoke_at(ev, 0x51DEu), 0,
                   "the superseded epoch can no longer revoke the record");

    /* Revoke persists too, and must still be the transition it always was. */
    TEST_ASSERT_EQ(panic_evidence_revoke_at(ev, 0x62EFu), 1, "fixture record revokes");
    TEST_ASSERT_EQ(panic_evidence_restore_at(ev, &s_pe_out), 0,
                   "revoked record no longer restores");

    memset((void *)ev, 0, sizeof *ev);
}

/* Fixture crash region. Never s_crash_region: klog_crash_persist() writes the
 * live one from panic context, so a test may not call it -- which is exactly
 * why the serialize-and-publish half takes the region as a parameter. */
static uint8_t s_klog_fixture[sizeof(klog_crash_header_t) +
                              8u * sizeof(klog_crash_entry_t)];

static void test_klog_crash_region_publishes_magic_last(void)
{
    klog_crash_header_t *hdr = (klog_crash_header_t *)s_klog_fixture;
    klog_crash_entry_t  *dst = (klog_crash_entry_t *)(s_klog_fixture +
                                                      sizeof(klog_crash_header_t));
    const uint32_t max_entries =
        (uint32_t)((sizeof s_klog_fixture - sizeof(klog_crash_header_t)) /
                   sizeof(klog_crash_entry_t));
    uint32_t count;

    /* Poison the region the way a REUSED one arrives: a previous tenant's
     * valid magic standing over its own entries. */
    memset(s_klog_fixture, 0xA5, sizeof s_klog_fixture);
    hdr->magic = KLOG_CRASH_MAGIC;

    count = klog_crash_serialize_region(s_klog_fixture, sizeof s_klog_fixture);

    TEST_ASSERT(count <= max_entries, "entry count is clamped to what fits");
    TEST_ASSERT_EQ(hdr->magic, KLOG_CRASH_MAGIC, "magic is published at the end");
    TEST_ASSERT_EQ(hdr->entry_count, count, "header count matches the return");
    TEST_ASSERT_EQ(hdr->crc32, kcrc32(dst, count * sizeof(klog_crash_entry_t)),
                   "published CRC covers exactly the serialized entries");

    /* The region keeps the newest entries when it is smaller than the ring, so the line
     * just logged is in it; and the live region is written through the direct map, which
     * every process has. */
    static const char marker[] = "crash region newest-entry marker";
    uint32_t seen = 0;
    klog_set_level("TESTCRASH", LOG_DEBUG);         /* the test level drops the line */
    klog_ring_hold(1u);
    klog(LOG_INFO, "TESTCRASH", "%s", marker);      /* kept out of a ring that is being copied */
    klog_ring_hold(0u);
    klog(LOG_INFO, "TESTCRASH", "%s", marker);
    count = klog_crash_serialize_region(s_klog_fixture, sizeof s_klog_fixture);
    klog_remove_override("TESTCRASH");
    TEST_ASSERT_EQ(count, max_entries, "the ring holds more than the region");
    for (uint32_t i = 0; i < count; i++)
        seen += memcmp(dst[i].message, marker, sizeof marker) == 0;
    TEST_ASSERT_EQ(seen, 1u, "the newest entry is kept, and nothing joins a held ring");
    static const struct { uint64_t seq; uint32_t count, start; } windows[] = {
        { 0, 0, 0 }, { 400, 400, 0 }, { 401, 401, 0 }, { 799, 799, 0 }, { 800, 799, 1 },
        { 1000, 799, 201 }, { 1300, 799, 501 }, { 4294967296300ull, 799, 501 },
    };
    uint32_t wrong = 0, ring_count, ring_head, start;
    uint64_t ring_seq;
#pragma clang loop unroll(disable)
    for (uint32_t i = 0; i < sizeof windows / sizeof windows[0]; i++)
        wrong += klog_ring_window(windows[i].seq, 799, &start) != windows[i].count || start != windows[i].start;
    (void)klog_get_ring_snapshot(&ring_count, &ring_head, &ring_seq);
    wrong += klog_ring_window(KLOG_RING_SIZE, ~0u, &start) != KLOG_RING_SIZE - 1 || start != 1;
    ring_count -= ring_count == KLOG_RING_SIZE;     /* one slot is the next entry's */
    wrong += klog_ring_window(ring_seq, ~0u, &start) != ring_count;     /* the live ring agrees */
    wrong += (start + ring_count) % KLOG_RING_SIZE != ring_head;
    TEST_ASSERT_EQ(wrong, 0u, "the sequence number alone gives count and start");
    TEST_ASSERT(mm_hhdm_to_phys(klog_test_crash_region()) != 0, "the direct map");

    /* A region too small to hold even a header is refused outright rather
     * than publishing a magic over bytes it never wrote. */
    TEST_ASSERT_EQ(klog_crash_serialize_region(s_klog_fixture,
                                               sizeof(klog_crash_header_t) - 1u),
                   0u, "an undersized region serializes nothing");
    TEST_ASSERT_EQ(klog_crash_serialize_region((uint8_t *)0,
                                               sizeof s_klog_fixture),
                   0u, "a NULL region serializes nothing");

    memset(s_klog_fixture, 0, sizeof s_klog_fixture);
}

void test_register_boot_diag(void)
{
    test_suite_register_cat("boot: panic forensic evidence",
                            test_panic_evidence, TEST_CAT_BOOT);
    test_suite_register_cat("boot: panic CRC table-vs-bitwise identity",
                            test_panic_crc_table_matches_bitwise, TEST_CAT_BOOT);
    test_suite_register_cat("boot: panic record population derives ctx once",
                            test_panic_evidence_populate_derives_ctx_once,
                            TEST_CAT_BOOT);
    test_suite_register_cat("boot: panic record population honours panic context",
                            test_panic_evidence_populate_honours_ctx,
                            TEST_CAT_BOOT);
    test_suite_register_cat("boot: panic evidence epoch lifecycle",
                            test_panic_evidence_epoch, TEST_CAT_BOOT);
    test_suite_register_cat("boot: klog panic snapshot",
                            test_klog_panic_snapshot, TEST_CAT_BOOT);
    test_suite_register_cat("boot: loader identity format",
                            test_loader_identity_format, TEST_CAT_BOOT);
    test_suite_register_cat("boot: kdate_iso8601 formatter",
                            test_kdate_iso8601_fmt, TEST_CAT_BOOT);
    test_suite_register_cat("boot: load/status log (ntbtlog parity)",
                            test_boot_load_status, TEST_CAT_BOOT);
    test_suite_register_cat("boot: driver probe result mapping",
                            test_boot_probe_mapping, TEST_CAT_BOOT);
    test_suite_register_cat("boot: storage probe slot verdict",
                            test_boot_probe_slot_verdict, TEST_CAT_BOOT);
    test_suite_register_cat("boot: cache line size contract",
                            test_cache_line_size_contract, TEST_CAT_BOOT);
    test_suite_register_cat("boot: cache range writeback preserves contents",
                            test_cache_writeback_preserves_contents, TEST_CAT_BOOT);
    test_suite_register_cat("boot: evidence record survives its own persist",
                            test_evidence_record_survives_its_own_persist, TEST_CAT_BOOT);
    test_suite_register_cat("boot: cache line size decoder rejections",
                            test_cache_decode_line_size_rejections, TEST_CAT_BOOT);
    test_suite_register_cat("boot: cache range planner boundaries",
                            test_cache_plan_range_boundaries, TEST_CAT_BOOT);
    test_suite_register_cat("boot: klog crash region publishes magic last",
                            test_klog_crash_region_publishes_magic_last, TEST_CAT_BOOT);
}
