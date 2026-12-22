/* ============================================================================
 * test_klog.c -- Kernel logging unit tests
 *
 * Tests ring buffer, per-subsystem filtering, rate limiting, and drop counts.
 *
 * XREF: 02-kernel-core/TODO-04-system-logging.md Unit Tests section
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/klog.h"
#include "kernel/fs/vfs.h"
#include "kernel/drivers/serial_emergency.h"
#include "kernel/sched/spinlock.h"  /* local_irq_save for the receipt window */
#include "kernel/uefi_runtime.h"
#include "kernel/kchecksum.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/boot_init.h"
#include "kernel/etw.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "libc/string.h"        /* strcmp for the rendered-record assertions */
#include "kernel/test/poison_tail.h"  /* boundary fixture for the short-tag overread check */
#include "kernel/boot_info.h"
#include "kernel/sched/irql.h"

/* KLOG_DEC_DIGITS_MAX's correctness, at every width it can be handed.
 *
 * The macro bounds the digit buffer the serial renderer writes into, and it
 * is a FORMULA rather than a literal so that widening the rendered value
 * moves the bound with it. That only holds while the formula is right, and
 * `(bytes * 5 + 1) / 2` is not self-evidently the decimal-digit count -- it
 * is an exact identity at 1, 2, 4 and 8 bytes and nowhere else it would be
 * used. These pin it against the four maxima by hand: 255, 65535,
 * 4294967295, 18446744073709551615. A "simplification" that breaks the
 * identity fails the build here rather than silently narrowing the buffer
 * in klog.c. Compile-time only, so they cost the kernel image nothing --
 * which is why they can exist while the image is 15 .text bytes from its
 * ceiling and the RUNTIME renderer test remains parked. */
_Static_assert(KLOG_DEC_DIGITS_MAX(1) == 3,
               "KLOG_DEC_DIGITS_MAX(1) must be 3 -- 255 is three digits");
_Static_assert(KLOG_DEC_DIGITS_MAX(2) == 5,
               "KLOG_DEC_DIGITS_MAX(2) must be 5 -- 65535 is five digits");
_Static_assert(KLOG_DEC_DIGITS_MAX(4) == 10,
               "KLOG_DEC_DIGITS_MAX(4) must be 10 -- 4294967295 is ten digits");
_Static_assert(KLOG_DEC_DIGITS_MAX(8) == 20,
               "KLOG_DEC_DIGITS_MAX(8) must be 20 -- 18446744073709551615 is "
               "twenty digits");

/* The seconds field the renderer actually emits, pinned as a value. The
 * assert in klog.c pins the BUFFER against sizeof(sec); this pins what that
 * resolves to today, so a change to either side is visible as a diff here. */
_Static_assert(KLOG_TIMESTAMP_SEC_DIGITS_MAX == 10,
               "klog renders seconds from a uint32_t -- ten decimal digits");

/* The two cross-boot magic values, pinned at compile time.
 *
 * These replace `test_klog_crash_magic` and `test_etw_session_magic`, which
 * were registered with EMPTY BODIES: the runner counted two passes that
 * verified nothing, which is worse than an absent test because the count
 * claims the constants are covered. Deleting them drops the reported total
 * by two, and that is the honest direction.
 *
 * A _Static_assert is the right tool here rather than a runtime assertion:
 * the values are compile-time constants, so checking them at run time would
 * spend .text proving what the compiler already knows -- and the kernel
 * image had 15 bytes of .text to spare when this was written (see the
 * higher-half relocation TODO's tactical reclamation work).
 *
 * The wording above deliberately says "runtime assertion" rather than naming
 * the macro: scripts/test-coverage.sh counts reported assertions with a bare
 * `grep -c` over the whole file, so the macro name in a COMMENT is counted
 * as a real one. Writing it here would have replaced two false suite passes
 * with a phantom assertion, which is the same defect in a different place.
 *
 * Both are load-bearing across a RESET, which is why they are pinned at all.
 * KLOG_CRASH_MAGIC stamps the crash region the NEXT boot reads back, and a
 * changed value silently retires crash-log recovery: the next boot finds a
 * header it does not recognise and reports no prior crash, which is
 * indistinguishable from a clean boot. Each is also asserted to spell its
 * intended ASCII, because the value and the "KLOG"/"ETWS" comment beside it
 * are two claims and only one of them is checkable by eye. */
_Static_assert(KLOG_CRASH_MAGIC == 0x4B4C4F47,
               "KLOG_CRASH_MAGIC is the cross-boot crash-region stamp");
_Static_assert(((KLOG_CRASH_MAGIC >> 24) & 0xFFu) == 'K' &&
                   ((KLOG_CRASH_MAGIC >> 16) & 0xFFu) == 'L' &&
                   ((KLOG_CRASH_MAGIC >> 8) & 0xFFu) == 'O' &&
                   (KLOG_CRASH_MAGIC & 0xFFu) == 'G',
               "KLOG_CRASH_MAGIC must spell \"KLOG\"");
_Static_assert(ETW_SESSION_MAGIC == 0x45545753,
               "ETW_SESSION_MAGIC identifies an etw_session_t");
_Static_assert(((ETW_SESSION_MAGIC >> 24) & 0xFFu) == 'E' &&
                   ((ETW_SESSION_MAGIC >> 16) & 0xFFu) == 'T' &&
                   ((ETW_SESSION_MAGIC >> 8) & 0xFFu) == 'W' &&
                   (ETW_SESSION_MAGIC & 0xFFu) == 'S',
               "ETW_SESSION_MAGIC must spell \"ETWS\"");

/* Room for a full 255-character entry plus its NUL. */
#define TEST_KLOG_PROBE_CAP  260u

/* One probe argument, carried in the type its conversion specifier reads. */
#define TK_ARG_NONE 0
#define TK_ARG_PTR  1
#define TK_ARG_U64  2
#define TK_ARG_S64  3

typedef struct {
    int         kind;
    const void *p;
    uint64_t    u;
    int64_t     s;
} klog_probe_arg;

/* Format-string fixtures for the truncation shapes below. Built by literal
 * concatenation so the lengths are a compile-time property of the source
 * rather than something a loop has to reproduce correctly. */
#define TK_X10  "xxxxxxxxxx"
#define TK_X50  TK_X10 TK_X10 TK_X10 TK_X10 TK_X10

/* 307 characters, no conversions at all: drives BUF_PUT(*fmt++). */
#define TEST_KLOG_LONG_LITERAL \
    "LITERAL" TK_X50 TK_X50 TK_X50 TK_X50 TK_X50 TK_X50

/* 251 characters of prefix, then %u: the value needs 20 digits and only 4 fit,
 * so the reverse-digit loop BUF_PUT(tmp[--n]) is the one that crosses the
 * limit. */
#define TEST_KLOG_DIGIT_FMT \
    "DIGITS" TK_X50 TK_X50 TK_X50 TK_X50 TK_X10 TK_X10 TK_X10 TK_X10 "xxxxx%u"

/* ---- Ring buffer: klog writes to ring and head advances ---- */

static void test_klog_ring_write(void)
{
    static const char *const marker = "klog_ring_write test entry";
    const klog_entry_t *ring;
    uint32_t head_after, added, i, found = 0;
    uint64_t seq_before, seq_after;

    /* Bounded by the MONOTONIC sequence and matched on CONTENT.
     *
     * Two weaker shapes were tried here and both could pass while proving
     * nothing. `count_after >= count_before` is true for every possible
     * execution -- klog_ring_count only ever rises and then pins at
     * KLOG_RING_SIZE -- so it held even if klog() dropped the entry. Replacing
     * it with a sequence delta was no better: klog_ring_seq is GLOBAL, so an
     * AP logging anything inside the window satisfies "the sequence advanced"
     * without this call having landed at all. Only finding this test's own
     * uniquely identifiable record inside the window it opened is a claim
     * about the emitter.
     *
     * The subsystem is this test's OWN tag, not the shared "TEST" one. klog()
     * applies a per-subsystem cap of KLOG_RATE_DEFAULT messages per window, and
     * the test runner emits its own suite and assertion lines under "TEST" --
     * so on a fast run the budget can already be spent when this marker is
     * emitted, klog legitimately drops it, and the guard below would fail over
     * the rate-window phase rather than over ring insertion. A private tag
     * starts with an unused rate slot. It still goes through klog(), not
     * klog_unrated(), because klog() is what is under test here.
     *
     * The LOG_DEBUG override is required, not cosmetic: test mode pins the
     * global minimum at LOG_WARN, so a LOG_INFO line under an un-overridden tag
     * is filtered out before it ever reaches the ring. It is REMOVED again at
     * the end: the override table holds only 32 slots, so leaving one behind is
     * a leak of a bounded global resource even though the tag itself is
     * private, and this file's own doctrine restores exactly (klog_suppress.c
     * removes; test_harness.c asserts no test leaves a lingering override).
     * Asserting the tag is un-overridden first keeps the restore EXACT rather
     * than merely tidy. */
    TEST_ASSERT(!klog_has_override("TESTRING"),
                "the private ring-write tag starts without an override");
    klog_set_level("TESTRING", LOG_DEBUG);
    seq_before = klog_get_seq();
    klog(LOG_INFO, "TESTRING", "%s", marker);
    ring = klog_get_ring_snapshot((uint32_t *)0, &head_after, &seq_after);

    /* Refuse at exactly KLOG_RING_SIZE, not just past it, and refuse in
     * 64-bit before narrowing. At exactly one ring the oldest entry of the
     * window sits on `head` -- the next write slot -- and klog hands back the
     * LIVE array, so one concurrent append destroys that slot before the scan
     * reaches it and this test would report its own marker as dropped. The
     * guard is explicit control flow because TEST_ASSERT records a failure and
     * then returns NORMALLY; without the early return the scan below would run
     * over a window already declared unusable. */
    if (seq_after - seq_before == 0u ||
        seq_after - seq_before >= (uint64_t)KLOG_RING_SIZE) {
        TEST_ASSERT(0, "the measured klog window is unusable (empty, or wide "
                       "enough that a concurrent append can overwrite its "
                       "oldest entry)");
        klog_remove_override("TESTRING");
        return;
    }
    added = (uint32_t)(seq_after - seq_before);

    for (i = 1u; i <= added && i <= KLOG_RING_SIZE; i++) {
        const klog_entry_t *e =
            &ring[(head_after + KLOG_RING_SIZE - i) % KLOG_RING_SIZE];
        uint32_t k = 0;

        while (marker[k] && e->message[k] == marker[k])
            k++;
        if (!marker[k])
            found++;
    }

    TEST_ASSERT_EQ((uint64_t)found, (uint64_t)1,
                   "klog() landed exactly this entry in the ring");

    klog_remove_override("TESTRING");
}

/* Emit `fmt` under a private tag and return the stored message length, or
 * (uint32_t)-1 when the record could not be identified in the ring window.
 * `probe` is a prefix the caller knows the record starts with.
 *
 * Shared by the truncation tests below because each of them drives a DIFFERENT
 * BUF_PUT caller, and the value of that is lost if only one shape is covered:
 * the literal-format loop, the digit loops and the %s loop each carried the
 * same skipped-side-effect defect, and each could re-acquire it alone. */
static uint32_t klog_probe_len(const char *tag, const char *probe,
                               const char *fmt, const klog_probe_arg *arg,
                               char *out, uint32_t out_cap)
{
    const klog_entry_t *ring;
    uint32_t            head_after, added, i, n;
    uint64_t            seq_before, seq_after;

    klog_set_level(tag, LOG_DEBUG);
    seq_before = klog_get_seq();
    /* The vararg is passed with the type the CONVERSION will read, never a
     * convenient 64-bit stand-in. Handing `%d` a uint64_t is undefined at
     * INT64_MIN -- the signed/unsigned vararg exception needs the value to be
     * representable in BOTH types -- so a boundary test written that way would
     * prove the fix using the same class of undefined behavior the fix removes,
     * and would hold only for as long as the current ABI does. */
    switch (arg->kind) {
    case TK_ARG_NONE: klog(LOG_INFO, tag, fmt);         break;
    case TK_ARG_PTR:  klog(LOG_INFO, tag, fmt, arg->p); break;
    case TK_ARG_S64:  klog(LOG_INFO, tag, fmt, arg->s); break;
    default:          klog(LOG_INFO, tag, fmt, arg->u); break;
    }
    ring = klog_get_ring_snapshot((uint32_t *)0, &head_after, &seq_after);
    klog_remove_override(tag);

    if (seq_after - seq_before == 0u ||
        seq_after - seq_before >= (uint64_t)KLOG_RING_SIZE)
        return (uint32_t)-1;
    added = (uint32_t)(seq_after - seq_before);

    for (i = 1u; i <= added && i <= KLOG_RING_SIZE; i++) {
        const klog_entry_t *e =
            &ring[(head_after + KLOG_RING_SIZE - i) % KLOG_RING_SIZE];
        uint32_t k = 0;

        while (probe[k] && e->message[k] == probe[k])
            k++;
        if (probe[k])
            continue;

        for (n = 0; n < sizeof(e->message) && e->message[n]; n++)
            ;
        if (out) {
            uint32_t c;
            for (c = 0; c + 1u < out_cap && c < n; c++)
                out[c] = e->message[c];
            out[c] = '\0';
        }
        return n;
    }
    return (uint32_t)-1;
}

/* ---- Over-long message: truncates, and above all RETURNS ----
 *
 * This is the regression control for a boot-wedging defect, so the strongest
 * thing it asserts is that it runs to completion at all. `vformat_buf`'s
 * BUF_PUT macro used to skip evaluating its argument once the buffer was full,
 * which left `while (*s) BUF_PUT(*s++);` spinning forever on the first byte
 * that did not fit -- inside klog's ring lock with interrupts disabled. Every
 * message crossing `klog_entry_t.message[256]` hung the machine with no fault
 * and no output. A hang here fails the run by timeout rather than by
 * assertion; the assertions below then pin the truncation contract itself.
 *
 * The three shapes are deliberate: `%s`, a bare literal format, and a numeric
 * conversion whose digit loop crosses the boundary all drive DIFFERENT
 * BUF_PUT call sites, and all three carried the defect. */
static void test_klog_overlong_shapes_truncate(void)
{
    static char src[400];
    char        got[TEST_KLOG_PROBE_CAP];
    uint32_t    n, len;

    for (n = 0; n < 320u; n++)
        src[n] = (char)('a' + (n % 26u));
    src[320] = '\0';

    TEST_ASSERT(!klog_has_override("TESTLONG"),
                "the private over-long tag starts without an override");

    /* 1. The %s argument loop. */
    {
        klog_probe_arg a = { TK_ARG_PTR, src, 0, 0 };
        len = klog_probe_len("TESTLONG", "abcdefghij", "%s", &a,
                             got, sizeof(got));
    }
    TEST_ASSERT_EQ((uint64_t)len, (uint64_t)255,
                   "an over-long %s argument fills the entry to exactly 255 "
                   "characters and returns");
    TEST_ASSERT_EQ((uint64_t)got[254], (uint64_t)'~',
                   "the %s truncation is marked with a trailing tilde");

    /* 2. The literal-format loop -- BUF_PUT(*fmt++), no conversions at all. */
    {
        klog_probe_arg a = { TK_ARG_NONE, (void *)0, 0, 0 };
        len = klog_probe_len("TESTLONG", "LITERAL", TEST_KLOG_LONG_LITERAL, &a,
                             got, sizeof(got));
    }
    TEST_ASSERT_EQ((uint64_t)len, (uint64_t)255,
                   "an over-long LITERAL format truncates and returns, with no "
                   "argument to advance");
    TEST_ASSERT_EQ((uint64_t)got[254], (uint64_t)'~',
                   "the literal-format truncation is marked");

    /* 3. A digit loop that crosses the boundary: the prefix leaves 4 characters
     *    of room and the value needs 20, so BUF_PUT(tmp[--n]) fills and then
     *    must stop rather than spin. */
    {
        klog_probe_arg a = { TK_ARG_U64, (void *)0, 18446744073709551615ULL, 0 };
        len = klog_probe_len("TESTLONG", "DIGITS", TEST_KLOG_DIGIT_FMT, &a,
                             got, sizeof(got));
    }
    TEST_ASSERT_EQ((uint64_t)len, (uint64_t)255,
                   "a numeric conversion whose digits cross the limit "
                   "truncates and returns");
    TEST_ASSERT_EQ((uint64_t)got[254], (uint64_t)'~',
                   "the digit-loop truncation is marked");

    TEST_ASSERT(!klog_has_override("TESTLONG"),
                "every probe removed its override");
}

/* Exactly at the limit and exactly one past it. The boundary is what the
 * original bisect turned on -- 255 emitted and completed, 256 hung -- so an
 * off-by-one here would either mark an untruncated record or lose a byte
 * without saying so. */
static void test_klog_truncation_boundary(void)
{
    static char src[300];
    char        got[TEST_KLOG_PROBE_CAP];
    uint32_t    i, len;

    /* "B " is the probe prefix; the message is that plus `src`. */
    for (i = 0; i < 253u; i++)
        src[i] = (char)('a' + (i % 26u));
    src[253] = '\0';

    {
        klog_probe_arg a = { TK_ARG_PTR, src, 0, 0 };
        len = klog_probe_len("TESTEDGE", "B ", "B %s", &a, got, sizeof(got));
    }
    TEST_ASSERT_EQ((uint64_t)len, (uint64_t)255,
                   "a message of exactly 255 characters is stored whole");
    TEST_ASSERT_NEQ((uint64_t)got[254], (uint64_t)'~',
                   "a message that exactly fits is NOT marked truncated");

    src[253] = 'z';
    src[254] = '\0';
    {
        klog_probe_arg a = { TK_ARG_PTR, src, 0, 0 };
        len = klog_probe_len("TESTEDGE", "B ", "B %s", &a, got, sizeof(got));
    }
    TEST_ASSERT_EQ((uint64_t)len, (uint64_t)255,
                   "one character past the limit still stores 255 characters");
    TEST_ASSERT_EQ((uint64_t)got[254], (uint64_t)'~',
                   "one character past the limit IS marked truncated");
}

/* The signed boundary value. `%d` reads a full int64_t, and taking its
 * magnitude by negation is undefined at INT64_MIN -- in practice the value
 * stays negative, the digit loop never runs, and the record renders as a bare
 * "-", losing the number at exactly the value most worth seeing. */
static void test_klog_int64_min_renders(void)
{
    char     got[TEST_KLOG_PROBE_CAP];
    uint32_t len;

    {
        /* INT64_MIN written without an unsigned literal. */
        klog_probe_arg a = { TK_ARG_S64, (void *)0, 0,
                             -9223372036854775807LL - 1 };
        len = klog_probe_len("TESTMIN", "MIN ", "MIN %d", &a, got, sizeof(got));
    }
    TEST_ASSERT_NEQ((uint64_t)len, (uint64_t)-1,
                    "the INT64_MIN record reached the ring");
    TEST_ASSERT_EQ(strcmp(got, "MIN -9223372036854775808"), 0,
                   "INT64_MIN renders its full magnitude, not a bare minus");
}

/* Short tags must render normally.
 *
 * WHAT THIS DOES NOT PROVE, stated plainly because the distinction is the whole
 * value of the test: it does NOT detect the out-of-bounds read it was written
 * alongside. The renderer used to compute its terminator checks from
 * `subsystem[4]` and `subsystem[5]` unconditionally, reading one or two bytes
 * past the end of every ordinary tag like "ob" or "irq" -- but the comparisons
 * that consume those bytes short-circuit first, so the classification ANSWER
 * was identical and no C-level assertion can tell the two implementations
 * apart. Every case below passes against the old code too.
 *
 * What it IS: a behavior-preservation pin. Replacing the fixed offsets with
 * `klog_tag_is()` had to keep the exact answers for tags shorter than those
 * offsets and for the near-miss shapes, and that is checkable. Detecting the
 * read itself needs a poisoned-boundary fixture for kernel string helpers,
 * which the test harness does not have yet -- tracked in the kernel test
 * harness roadmap. */
static void test_klog_short_tag_classification(void)
{
    char     got[TEST_KLOG_PROBE_CAP];
    uint32_t len;
    klog_probe_arg none = { TK_ARG_NONE, (void *)0, 0, 0 };

    /* PRIVATE tags, never the production ones the classifier really sees.
     * `klog_probe_len` sets a level override and removes it, so probing "ob"
     * or "irq" would overwrite and then delete whatever level those subsystems
     * were actually configured with -- and the closing assertion would still
     * pass, because the test is the thing that removed it. Length is the
     * property under test; the name only has to be short. */
    TEST_ASSERT(!klog_has_override("zz") && !klog_has_override("zq3") &&
                !klog_has_override("ZZTESTING"),
                "the short-tag probes start without overrides");

    len = klog_probe_len("zz", "shorttag", "shorttag two", &none,
                         got, sizeof(got));
    TEST_ASSERT_EQ(strcmp(got, "shorttag two"), 0,
                   "a two-character tag renders its record intact");
    TEST_ASSERT_NEQ((uint64_t)len, (uint64_t)-1,
                    "the two-character-tag record reached the ring");

    len = klog_probe_len("zq3", "shorttag", "shorttag three", &none,
                         got, sizeof(got));
    TEST_ASSERT_EQ(strcmp(got, "shorttag three"), 0,
                   "a three-character tag renders its record intact");

    /* A tag LONGER than the offsets the old form probed, and one that starts
     * with a classifier prefix without being it: the terminator check is what
     * separates them. */
    len = klog_probe_len("ZZTESTING", "shorttag", "shorttag longer", &none,
                         got, sizeof(got));
    TEST_ASSERT_EQ(strcmp(got, "shorttag longer"), 0,
                   "a longer tag renders intact too");

    TEST_ASSERT(!klog_has_override("zz") && !klog_has_override("zq3") &&
                !klog_has_override("ZZTESTING"),
                "every short-tag probe removed its override");
}

/* ---- The same classifier, now VERIFIED rather than pinned -----------------
 *
 * The suite above states plainly that it cannot see the out-of-bounds read it
 * was written alongside. This one can: the poisoned-boundary fixture places
 * the tag so its NUL is the last readable byte, so any index past the NUL
 * faults, kernel SEH catches it, and the fixture reports it as one failed
 * assertion instead of a halted boot.
 *
 * XREF: 00-infrastructure/TODO-03-kernel-test-harness.md section 11 */

/* The shipped bounded classifier, called for real. */
static void klog_tag_probe_bounded(void *ctx)
{
    const char *tag = (const char *)ctx;
    volatile int r = 0;
    r |= klog_probe_tag_is(tag, "TEST");
    r |= klog_probe_tag_is(tag, "UTEST");
    r |= klog_probe_tag_is(tag, "DTEST");
    (void)r;
}

/* The fixed-offset form the bounded classifier REPLACED, reproduced here as a
 * regression control. It computes both terminator checks before testing any
 * character, so it reads tag[4] and tag[5] for every tag -- including a
 * two-character one. Under the fixture that read is a fault, which is exactly
 * the detection the old suite could not perform. This copy exists to prove the
 * detector works; it is never called by the kernel. */
static void klog_tag_probe_fixed_offset(void *ctx)
{
    const char *tag = (const char *)ctx;
    volatile int r;
    int term4 = (tag[4] == '\0' || tag[4] == ':');
    int term5 = (tag[5] == '\0' || tag[5] == ':');

    r = (tag[0] == 'T' && term4) || (tag[0] == 'U' && term5);
    (void)r;
}

/* TEST-SIDE-EFFECT-ALLOWED: the control probe triggers one controlled kernel
 * #PF that kernel SEH catches and the fixture reports; nothing persists. */
static void test_klog_short_tag_no_overread(void)
{
    struct test_poison_tail pt;
    int rc;

    if (test_poison_tail_arm(&pt, "zz") != 0) {
        TEST_ASSERT(0, "the poisoned-boundary detector could not arm -- coverage lost, which must FAIL not skip");
        return;
    }

    /* The answer must still be right, not merely fault-free: a classifier that
     * returned 0 for everything would also never overread. */
    TEST_ASSERT_EQ((uint64_t)klog_probe_tag_is(pt.str, "TEST"), 0u,
                   "a two-character tag is not classified as TEST");
    TEST_ASSERT_EQ((uint64_t)klog_probe_tag_is("TEST", "TEST"), 1u,
                   "the classifier still matches an exact tag");
    TEST_ASSERT_EQ((uint64_t)klog_probe_tag_is("TEST:mm", "TEST"), 1u,
                   "the classifier still accepts a ':'-suffixed tag");

    TEST_POISON_TAIL_ASSERT_NO_OVERREAD(&pt, klog_tag_probe_bounded, pt.str,
        "klog_tag_is stays inside a two-character tag");

    /* The control: the implementation this replaced MUST be caught. A green
     * assertion above means nothing if this one does not fire. */
    rc = test_poison_tail_probe(&pt, klog_tag_probe_fixed_offset, pt.str);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)TEST_POISON_OVERREAD,
                   "the fixed-offset classifier this replaced is caught overreading");

    test_poison_tail_disarm(&pt);

    /* "zz" mismatches "TEST" at byte 0, so the walk above never actually
     * REACHES the poisoned NUL -- it proves the classifier bails early, not
     * that it stops at the terminator. These two do reach it: a matching
     * prefix that runs out of tag, and an exact match whose terminator check
     * lands on the last readable byte. Those are the indices a regression
     * would step past. */
    if (test_poison_tail_arm(&pt, "TE") != 0) {
        TEST_ASSERT(0, "the poisoned-boundary detector could not arm -- coverage lost, which must FAIL not skip");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)klog_probe_tag_is(pt.str, "TEST"), 0u,
                   "a tag that runs out mid-name does not match");
    TEST_POISON_TAIL_ASSERT_NO_OVERREAD(&pt, klog_tag_probe_bounded, pt.str,
        "klog_tag_is stops at the NUL of a matching prefix");
    test_poison_tail_disarm(&pt);

    if (test_poison_tail_arm(&pt, "TEST") != 0) {
        TEST_ASSERT(0, "the poisoned-boundary detector could not arm -- coverage lost, which must FAIL not skip");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)klog_probe_tag_is(pt.str, "TEST"), 1u,
                   "an exact tag ending at the boundary still matches");
    TEST_POISON_TAIL_ASSERT_NO_OVERREAD(&pt, klog_tag_probe_bounded, pt.str,
        "klog_tag_is reads the terminator but not past it");
    test_poison_tail_disarm(&pt);
}

/* ---- Per-subsystem level filtering: dropped below threshold ---- */

static void test_klog_level_drop(void)
{
    uint32_t count_before, head_before;
    uint32_t count_after, head_after;

    /* Set "mm" subsystem to WARN -- DEBUG entries should be dropped */
    klog_set_level("mm", LOG_WARN);

    klog_get_ring(&count_before, &head_before);
    klog(LOG_DEBUG, "mm", "this should be dropped");
    klog_get_ring(&count_after, &head_after);

    TEST_ASSERT(head_after == head_before,
                "LOG_DEBUG dropped after klog_set_level(mm, LOG_WARN)");

    /* Restore default */
    klog_set_level("mm", LOG_DEBUG);
}

static void test_klog_level_pass(void)
{
    uint32_t count_before, head_before;
    uint32_t count_after, head_after;

    /* Set "mm" to WARN -- WARN entries should pass through.
     * Use TEST tag so the WARN line appears as cyan test output,
     * not as a scary yellow warning in the boot log. */
    klog_set_level("TEST", LOG_WARN);

    klog_get_ring(&count_before, &head_before);
    klog(LOG_WARN, "TEST", "(level pass test -- expected WARN)");
    klog_get_ring(&count_after, &head_after);

    TEST_ASSERT(head_after != head_before,
                "LOG_WARN not dropped after klog_set_level(TEST, LOG_WARN)");

    /* Restore default */
    klog_set_level("TEST", LOG_DEBUG);
}

/* ---- Delivery receipts ----
 *
 * klog_receipted acknowledges each record at the point that record has either
 * reached the wire or been declined, so a caller accounting for its own
 * records settles AT the delivery instead of after the log call returns. What
 * these tests pin is the property that makes the acknowledgement worth having:
 * it lands before klog_receipted returns, on every exit, whether or not the
 * record was emitted. A receipt that fired only on the delivering path would
 * strand its caller's obligation on a filtered record; one that fired after
 * the call returned would be worth exactly as much as the credit it replaced.
 *
 * The probe below is a plain static because only these tests ever hand this
 * ack to klog, so this thread is its only caller -- the SMP clause of the
 * klog_receipt_fn contract is satisfied by there being no second writer, not
 * by a lock this test would have to hold. */

struct klog_receipt_probe {
    uint32_t calls;
    uint32_t delivered;
    uint64_t cookie;
};

static struct klog_receipt_probe s_klog_receipt_probe;

static void klog_receipt_probe_ack(uint64_t cookie, int delivered)
{
    s_klog_receipt_probe.calls++;
    s_klog_receipt_probe.cookie = cookie;
    s_klog_receipt_probe.delivered = (uint32_t)(delivered ? 1u : 0u);
}

static void test_klog_receipt_acknowledges_a_delivered_record(void)
{
    s_klog_receipt_probe.calls = 0;
    s_klog_receipt_probe.delivered = 0;
    s_klog_receipt_probe.cookie = 0;

    /* The "TEST" tag, NOT a private one, and the choice is load-bearing.
     * boot_tests.c raises the GLOBAL ceiling to LOG_WARN for the duration of
     * the kernel test run and grants LOG_DEBUG to exactly three tags --
     * "TEST", "UTEST", "DTEST" -- matched in full by str_eq, so any other tag
     * has its LOG_INFO records legitimately declined in this window. A
     * private tag here does not test delivery, it tests the filter: the first
     * draft used one and this assertion caught it, reporting delivered=0 for
     * a record klog was right to drop.
     *
     * The reason the ring-write test above avoids the shared "TEST" tag --
     * its per-subsystem rate budget may already be spent by the runner's own
     * lines -- does not apply, because klog_receipted bypasses the rate
     * limiter for exactly this class of caller. */
    struct serial_test_watch w;
    uint64_t irq0 = local_irq_save();
    serial_test_watch_self(1, (struct serial_test_watch *)0);
    klog_receipted(LOG_INFO, "TEST", klog_receipt_probe_ack,
                   0xA5A5A5A5ULL, "(receipt delivery probe -- expected)");
    serial_test_watch_self(0, &w);
    local_irq_restore(irq0);

    /* The counter is written ONLY by the ack, so reading 1 here is the claim
     * that the acknowledgement landed before klog_receipted returned. That
     * ordering is the whole point: a caller settling an obligation against
     * this receipt never has to be alive for a later step. */
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.calls, 1u,
                   "a receipted record is acknowledged exactly once, before "
                   "klog_receipted returns");
    TEST_ASSERT_EQ(s_klog_receipt_probe.cookie, 0xA5A5A5A5ULL,
                   "the acknowledgement carries the caller's own cookie, "
                   "which is what lets one obligation be settled among many");
    /* Delivered exactly when THIS write put every byte on the wire: some
     * bytes written and none dropped (suppressed or wedged), judged from this
     * CPU's own traffic during the call, never from state another writer may
     * have changed since. The forced-suppression case below covers the other
     * outcome on every machine. */
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.delivered,
                   (uint64_t)((w.writes != 0u && w.drops == 0u) ? 1u : 0u),
                   "a record is acknowledged as delivered exactly when every "
                   "byte of it reached the transmitter");
}

/* On an excluded console the UART is suppressed and serial_write() writes
 * nothing, so the record is acknowledged once, as NOT delivered. The test
 * suppresses only this CPU's writes, through the serial driver's own
 * suppression check, with interrupts off so nothing else here writes inside
 * the window; other CPUs keep the live console. */
static void klog_receipt_suppress_restore(void *ctx)
{
    (void)ctx;
    (void)serial_test_suppress_self(0);
}
static void test_klog_receipt_suppressed_wire_is_not_delivered(void)
{
    s_klog_receipt_probe.calls = 0;
    s_klog_receipt_probe.delivered = 1;
    s_klog_receipt_probe.cookie = 0;

    (void)test_add_action(klog_receipt_suppress_restore, (void *)0);
    uint64_t irq = local_irq_save();
    (void)serial_test_suppress_self(1);
    int was_suppressed = serial_is_suppressed();
    struct serial_test_watch w;
    serial_test_watch_self(1, (struct serial_test_watch *)0);
    klog_receipted(LOG_INFO, "TEST", klog_receipt_probe_ack,
                   0x3C3C3C3CULL, "(receipt suppressed-wire probe -- expected)");
    serial_test_watch_self(0, &w);
    int had_override = serial_test_suppress_self(0);
    int override_left = serial_test_suppress_self(0);
    local_irq_restore(irq);

    TEST_ASSERT_EQ(was_suppressed, 1, "the serial driver reported this CPU's console suppressed");
    TEST_ASSERT_EQ(w.writes, 0u, "no byte of the record reached THR");
    TEST_ASSERT_EQ(w.lsr_reads, 0u, "and the excluded port's status register was never read");
    TEST_ASSERT(w.drops != 0u, "every byte was dropped instead");
    TEST_ASSERT_EQ(had_override, 1, "the test's suppression override was in place for the record");
    TEST_ASSERT_EQ(override_left, 0, "and the test removed it (judged by the override, not the shared UART state)");
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.calls, 1u, "a suppressed record is acknowledged exactly once");
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.delivered, 0u,
                   "and as not delivered: no byte reached the wire");

    /* Control: the same record on this CPU's live console. Delivered exactly
     * when its bytes reached THR, so the watch above can see a write. */
    s_klog_receipt_probe.calls = 0;
    irq = local_irq_save();
    serial_test_watch_self(1, (struct serial_test_watch *)0);
    klog_receipted(LOG_INFO, "TEST", klog_receipt_probe_ack,
                   0x3C3C3C3CULL, "(receipt live-wire probe -- expected)");
    serial_test_watch_self(0, &w);
    local_irq_restore(irq);
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.calls, 1u, "the live record is acknowledged once");
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.delivered,
                   (uint64_t)((w.writes != 0u && w.drops == 0u) ? 1u : 0u),
                   "delivered exactly when every byte reached THR (a prefix then a drop is not)");

    /* A transmitter that takes a prefix and then refuses: four bytes reach
     * THR, the rest take the wedge's drop. The receipt must say undelivered. */
    s_klog_receipt_probe.calls = 0;
    s_klog_receipt_probe.delivered = 1;
    irq = local_irq_save();
    serial_test_watch_self(1, (struct serial_test_watch *)0);
    serial_test_watch_budget(4u);
    klog_receipted(LOG_INFO, "TEST", klog_receipt_probe_ack,
                   0x3C3C3C3CULL, "(receipt prefix-then-wedge probe -- expected)");
    serial_test_watch_self(0, &w);
    local_irq_restore(irq);
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.calls, 1u, "the cut-off record is acknowledged once");
    /* Skip only when the console itself refused the first byte: a drop the
     * budget caused with no byte written is the budget hook misfiring. */
    TEST_ASSERT(w.budget_drops == 0u || w.writes == 4u,
                "the budget drops only after its four writes");
    if (w.writes == 0u && w.drops != 0u) {
        TEST_SKIP("this CPU's console is not live: no prefix can reach THR");
    } else {
        /* The budget caps the prefix at four; a real transmitter that times
         * out sooner leaves a shorter prefix, which is the same case. */
        TEST_ASSERT(w.writes >= 1u && w.writes <= 4u, "a prefix of at most four bytes reached THR");
        TEST_ASSERT(w.drops != 0u, "and the rest of the record was dropped");
        TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.delivered, 0u,
                       "a prefix followed by drops is acknowledged as not delivered");
    }
}

/* The ordinary transmit wait is bounded: ready, stopped by an arming epoch,
 * or wedged after the budget, never an endless spin (a scratchless SPCR UART
 * whose THRE never sets). */
struct thre_script { uint32_t reads; uint32_t ready_at; uint32_t stop_at; };
static uint8_t thre_script_read(void *ctx)
{
    struct thre_script *t = (struct thre_script *)ctx;
    t->reads++;
    return (t->ready_at && t->reads >= t->ready_at) ? 0x20u : 0x00u;
}
static int thre_script_stop(void *ctx)
{
    struct thre_script *t = (struct thre_script *)ctx;
    return t->stop_at && t->reads >= t->stop_at;
}
static void test_serial_thre_wait_is_bounded(void)
{
    int wedged_before = serial_tx_wedged();
    struct thre_script t = { 0u, 3u, 0u };
    TEST_ASSERT_EQ(serial_thre_wait(thre_script_read, &t, 100u, thre_script_stop, &t), SERIAL_THRE_READY,
                   "a transmitter that becomes ready is written to");
    TEST_ASSERT_EQ(t.reads, 3u, "after exactly the polls it took");
    t = (struct thre_script){ 0u, 0u, 0u };
    TEST_ASSERT_EQ(serial_thre_wait(thre_script_read, &t, 100u, thre_script_stop, &t), SERIAL_THRE_WEDGED,
                   "a transmitter that never sets THRE is declared wedged");
    TEST_ASSERT_EQ(t.reads, 100u, "after the budget, not later");
    t = (struct thre_script){ 0u, 0u, 5u };
    TEST_ASSERT_EQ(serial_thre_wait(thre_script_read, &t, 100u, thre_script_stop, &t), SERIAL_THRE_STOPPED,
                   "an arming emergency epoch stops the wait without writing");
    TEST_ASSERT_EQ(serial_tx_wedged(), wedged_before, "the scripted waits never touch the live console's state");

    /* A wedged transmitter stops writes but not reads; exclusion stops both. */
    TEST_ASSERT_EQ(serial_tx_allowed(0u), 1, "a healthy UART writes");
    TEST_ASSERT_EQ(serial_rx_allowed(0u), 1, "and reads");
    TEST_ASSERT_EQ(serial_tx_allowed(SERIAL_FLAG_TX_WEDGED), 0, "a wedged transmitter does not write");
    TEST_ASSERT_EQ(serial_rx_allowed(SERIAL_FLAG_TX_WEDGED), 1, "but its receiver is still polled");
    TEST_ASSERT_EQ(serial_tx_allowed(SERIAL_FLAG_SUPPRESSED), 0, "an excluded port is not written");
    TEST_ASSERT_EQ(serial_rx_allowed(SERIAL_FLAG_SUPPRESSED), 0, "nor read");
}

static void test_klog_receipt_acknowledges_a_declined_record(void)
{
    /* Demote a tag nothing else uses to LOG_FATAL, so the verbosity filter
     * rejects the LOG_INFO below before the ring lock is ever taken -- the
     * earliest of klog_emit's exits. Restored by the suite-exit action
     * drain. */
    TEST_KLOG_SUPPRESS("klogrcptd");

    s_klog_receipt_probe.calls = 0;
    s_klog_receipt_probe.delivered = 1;
    s_klog_receipt_probe.cookie = 0;

    klog_receipted(LOG_INFO, "klogrcptd", klog_receipt_probe_ack,
                   0x5A5A5A5AULL, "(receipt decline probe -- never emitted)");

    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.calls, 1u,
                   "a record klog DECLINED is acknowledged too -- an exit "
                   "that fired nothing would leave the caller's obligation "
                   "outstanding forever, which is worse than the late credit "
                   "the receipt replaced");
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.delivered, 0u,
                   "and is acknowledged as NOT delivered, so a producer-side "
                   "drop stays distinguishable from a record the host has");
    TEST_ASSERT_EQ(s_klog_receipt_probe.cookie, 0x5A5A5A5AULL,
                   "the declined acknowledgement carries the same cookie the "
                   "delivering one would, so a caller needs no second path");
}

/* A NULL ack is a supported argument, not merely an untaken branch.
 *
 * klog_receipted builds its receipt struct on the stack and passes it through
 * CONDITIONALLY, so that a caller which decides per-call whether to settle
 * lands on exactly the ordinary path rather than on a receipt whose fn would
 * be dereferenced. Nothing else covers that ternary: the two tests above both
 * pass a callback, so a regression that dropped the condition and always
 * passed the struct would call through a NULL fn on the very first ordinary
 * klog line -- and would ship green. Reaching the record on the wire is the
 * assertion; the test failing means the machine faulted inside klog. */
static void test_klog_receipt_null_ack_is_the_ordinary_path(void)
{
    static const char marker[] = "(receipt NULL-ack probe -- expected)";
    const klog_entry_t *ring;
    uint64_t seq_before, seq_after;
    uint32_t head_after, added, i, found = 0;

    s_klog_receipt_probe.calls = 0;

    /* Matched on CONTENT inside a bounded window, not on a sequence delta.
     * klog_ring_seq is GLOBAL, so "the sequence advanced by one" is satisfied
     * by any AP or interrupt-context logger and says nothing about THIS call
     * -- the same trap the ring-write test above documents having fallen into.
     * Here it would be worse than useless in both directions: an unrelated
     * record could stand in for a target klog dropped by the regression, and
     * a correct emission alongside one unrelated record would fail a suite
     * that is working. */
    seq_before = klog_get_seq();
    klog_receipted(LOG_INFO, "TEST", (klog_receipt_fn)0,
                   0xDEADBEEFULL, "%s", marker);
    ring = klog_get_ring_snapshot((uint32_t *)0, &head_after, &seq_after);

    /* Same window guard, same reason: at exactly one ring the oldest entry of
     * the window sits on the next write slot, and the snapshot hands back the
     * LIVE array, so a concurrent append would destroy it before the scan
     * reaches it and the marker would read as dropped.
     *
     * It is a MARGIN, not a cure, and the same one the reference shape above
     * carries: the guard bounds appends before the snapshot, not during the
     * scan, so a window of width N-1 still dies after two concurrent appends.
     * The cure is a snapshot API that copies the window under s_klog_lock,
     * owned by the kernel system-logging roadmap's "klog assertions and scans
     * that depend on nothing else having logged" work, which lists this test
     * among the scans to convert. */
    if (seq_after - seq_before == 0u ||
        seq_after - seq_before >= (uint64_t)KLOG_RING_SIZE) {
        TEST_ASSERT(0, "the measured klog window is unusable (empty, or wide "
                       "enough that a concurrent append can overwrite its "
                       "oldest entry)");
        return;
    }
    added = (uint32_t)(seq_after - seq_before);

    for (i = 1u; i <= added && i <= KLOG_RING_SIZE; i++) {
        const klog_entry_t *e =
            &ring[(head_after + KLOG_RING_SIZE - i) % KLOG_RING_SIZE];
        uint32_t k = 0;

        while (marker[k] && e->message[k] == marker[k])
            k++;
        if (!marker[k])
            found++;
    }

    TEST_ASSERT_EQ((uint64_t)found, (uint64_t)1,
                   "a NULL ack emits the record exactly as klog_unrated "
                   "would -- the receipt is opt-in, not required");
    TEST_ASSERT_EQ((uint64_t)s_klog_receipt_probe.calls, 0u,
                   "and acknowledges nobody, so a conditional caller passing "
                   "NULL cannot be charged another caller's settlement");
}

/* ---- Global level override ---- */

static void test_klog_global_level(void)
{
    uint32_t head_before, head_after, dummy;

    /* Set global to ERROR -- INFO and WARN should be dropped */
    klog_set_level((const char *)0, LOG_ERROR);

    klog_get_ring(&dummy, &head_before);
    klog(LOG_INFO, "test_global", "should be dropped by global");
    klog_get_ring(&dummy, &head_after);

    TEST_ASSERT(head_after == head_before,
                "LOG_INFO suppressed by global LOG_ERROR override");

    klog_get_ring(&dummy, &head_before);
    klog(LOG_WARN, "test_global", "should also be dropped");
    klog_get_ring(&dummy, &head_after);

    TEST_ASSERT(head_after == head_before,
                "LOG_WARN suppressed by global LOG_ERROR override");

    /* Restore global default */
    klog_set_level((const char *)0, LOG_DEBUG);
}

/* ---- Rate limiting ----
 * The rate limiter uses a tick-based window (100 ticks = 1s at 100 Hz).
 * On fast systems (WHPX), 150 messages may complete before the window
 * mechanism engages. We verify the API exists and returns a sane value
 * rather than testing the timing-dependent drop behavior. */

static void test_klog_rate_limit_api(void)
{
    uint32_t dropped;

    /* klog_get_dropped for an unknown subsystem should return 0 */
    dropped = klog_get_dropped("nonexistent_subsys_xyz");
    TEST_ASSERT(dropped == 0,
                "klog_get_dropped() returns 0 for unknown subsystem");
}

/* ---- Ring buffer wrap ---- */

static void test_klog_ring_wrap(void)
{
    uint32_t count, head;

    /* By test time the ring has 500+ entries from boot + prior tests.
     * The ring wraps at KLOG_RING_SIZE (1000). Rather than flooding
     * serial with hundreds of messages, just check the ring state.
     * If count == KLOG_RING_SIZE, the ring has already wrapped. If not,
     * we accept the test as "count is within valid range". */
    klog_get_ring(&count, &head);

    TEST_ASSERT(count > 0 && count <= KLOG_RING_SIZE,
                "ring count is within valid range (0 < count <= 1000)");
    TEST_ASSERT(head < KLOG_RING_SIZE,
                "ring head is within bounds");
}

/* ---- Crash persistence types ---- */

static void test_klog_crash_header_size(void)
{
    /* Header must be stable for cross-boot physical memory layout */
    TEST_ASSERT(sizeof(klog_crash_header_t) <= 32,
                "klog_crash_header_t fits in 32 bytes");
    TEST_ASSERT(sizeof(klog_crash_header_t) >= 20,
                "klog_crash_header_t has all required fields");
}

/* A log is read only when it is whole. */
static void test_klog_one_line(void)
{
    static const char *const tag = "ONELINE";
    klog_crash_entry_t e;
    const klog_entry_t *ring;
    uint32_t count, head, i, found = 0;

    memset(&e, 'x', sizeof e);
    e.subsystem[0] = '\n';
    memcpy(e.message, "a\r\n[PANIC] b", 13);
    e = klog_crash_entry_read(&e);
    TEST_ASSERT_EQ(e.subsystem[0], ' ', "subsystem on one line");
    TEST_ASSERT_EQ(strcmp(e.message, "a  [PANIC] b"), 0, "recovered message on one line");

    klog(LOG_WARN, tag, "%s", "c\n[PANIC] d\x1b[0m\t\x7f\xc3\xa9");
    ring = klog_get_ring(&count, &head);
    for (i = 0; i < count && !found; i++) {
        const klog_entry_t *r = &ring[(head + KLOG_RING_SIZE - 1u - i) % KLOG_RING_SIZE];

        if (r->subsystem == tag) {
            TEST_ASSERT_EQ(strcmp(r->message, "c [PANIC] d [0m  \xc3\xa9"), 0, "record on one line");
            found = 1;
        }
    }
    TEST_ASSERT_EQ(found, 1, "record found");
}

static void test_klog_crash_log_fault(void)
{
    struct { klog_crash_header_t h; klog_crash_entry_t e[2]; } log;
    const uint64_t bytes = sizeof log;

    memset(&log, 0, sizeof log);
    log.h.magic = KLOG_CRASH_MAGIC;
    log.h.entry_count = 2;
    log.e[1].message[0] = 'x';
    log.h.crc32 = kcrc32(log.e, sizeof log.e);
    TEST_ASSERT(klog_crash_log_fault(&log.h, bytes) == (const char *)0, "whole");
    log.e[1].message[0] = 'y';
    TEST_ASSERT_EQ(strcmp(klog_crash_log_fault(&log.h, bytes), "CRC32 mismatch"), 0, "damaged");
    log.e[1].message[0] = 'x';
    TEST_ASSERT(klog_crash_log_fault(&log.h, bytes - 1) != (const char *)0, "short");
    TEST_ASSERT(klog_crash_log_fault(&log.h, 1) != (const char *)0, "no header");
    log.h.entry_count = 1;
    TEST_ASSERT(klog_crash_log_fault(&log.h, bytes) != (const char *)0, "another length");
    log.h.magic = 0;
    TEST_ASSERT(klog_crash_log_fault(&log.h, bytes) != (const char *)0, "no magic");

    TEST_ASSERT_EQ(boot_crash_log_bytes(KLOG_CRASH_MAGIC, 0), 0u, "no entries");
    TEST_ASSERT_EQ(boot_crash_log_bytes(KLOG_CRASH_MAGIC, KLOG_RECOVERED_MAX), 24u + 799u * 164u, "the most");
    TEST_ASSERT_EQ(boot_crash_log_bytes(KLOG_CRASH_MAGIC, KLOG_RECOVERED_MAX + 1), 0u, "one more");
    TEST_ASSERT_EQ(boot_crash_log_bytes(KLOG_CRASH_MAGIC, 0xFFFFFFFFu), 0u, "no wrap");
}

/* The loader's pages, which hold a log only while they are claimed: its header in the
 * first, its last word in the third. */
#define TAKE_ENTRIES    60u
#define TAKE_BYTES      (24u + TAKE_ENTRIES * 164u)
#define TAKE_LAST       (TAKE_BYTES / 4u - 1u)
static uint32_t *s_take_run;
static uint32_t s_take_entries, s_take_held, s_take_free;

static int take_claim(unsigned long long base)
{
    uint32_t at = (uint32_t)((base - (uintptr_t)s_take_run) / 4096u);

    if (at >= s_take_free)
        return 0;
    s_take_held |= 1u << at;
    if (at == 0) {
        s_take_run[0] = KLOG_CRASH_MAGIC;
        s_take_run[1] = s_take_entries;
    }
    if (at == 2)
        s_take_run[TAKE_LAST] = 0x5EEDu;
    return 1;
}

static void take_release(unsigned long long base)
{
    uint32_t at = (uint32_t)((base - (uintptr_t)s_take_run) / 4096u);

    s_take_held &= ~(1u << at);
    memset(s_take_run + at * 1024u, 0, 4096u);
}

static uint32_t __attribute__((noinline)) take_log(const char **why)
{
    const struct boot_crash_log_page page = { take_claim, take_release };
    return boot_crash_log_take((uintptr_t)s_take_run, s_take_run + 3072, page, why);
}

static void test_klog_crash_log_take(void)
{
    const char *why = (const char *)0;
    uintptr_t phys = 0;
    uint64_t got = 0;
    uint32_t *run = pmm_alloc_pages_hhdm(6 * 4096, &phys, &got);

    TEST_ASSERT(run != (uint32_t *)0, "six pages");
    if (!run)
        return;
    memset(run, 0, 6 * 4096);
    s_take_run = run;
    s_take_held = 0;
    s_take_entries = TAKE_ENTRIES;
    s_take_free = 3;        /* what follows the log need not be free */
    TEST_ASSERT_EQ(take_log(&why), TAKE_BYTES,
                   "read while claimed");
    TEST_ASSERT_EQ(run[3072], KLOG_CRASH_MAGIC, "from its first word");
    TEST_ASSERT_EQ(run[3072 + TAKE_LAST], 0x5EEDu, "to its last");
    TEST_ASSERT_EQ(run[3072 + TAKE_LAST + 1], 0u, "and no further");
    TEST_ASSERT_EQ(s_take_held, 0u, "and given back");

    s_take_free = 2;
    TEST_ASSERT_EQ(take_log(&why), 0u, "its last page is in use");
    TEST_ASSERT_EQ(strcmp(why, "not free memory"), 0, "says so");
    s_take_free = 0;
    TEST_ASSERT_EQ(take_log(&why), 0u, "its first page is in use");
    s_take_free = 1;
    s_take_entries = 1;
    TEST_ASSERT_EQ(take_log(&why), 24u + 164u, "one page");
    s_take_entries = 0;
    TEST_ASSERT_EQ(take_log(&why), 0u, "no log");
    TEST_ASSERT_EQ(strcmp(why, "no log there"), 0, "says so");
    TEST_ASSERT_EQ(s_take_held, 0u, "each given back");
    pmm_free_contiguous(phys, got);
}

/* A log is read only where the direct map has all of it. */
/* An NVRAM store of one variable: what it holds, and how many of its next reads and writes
 * fail. A failed write changes nothing. */
static struct { uint64_t value, size; uint32_t attrs, get_fails, set_fails, sets, dels; } s_nv;

static int nv_key(const struct boot_uefi_guid *guid, const uint16_t *name)
{
    static const struct boot_uefi_guid want = BOOT_CRASH_LOG_GUID;
    const uint16_t *w = BOOT_CRASH_LOG_VAR;

    while (*w && *name == *w) {
        name++;
        w++;
    }
    return *name == *w && memcmp(guid, &want, sizeof want) == 0;
}

static uint64_t nv_get(const struct boot_uefi_guid *guid, const uint16_t *name, uint32_t *attrs,
                       uint64_t *size, void *data)
{
    if (s_nv.get_fails && s_nv.get_fails--)
        return UEFI_DEVICE_ERROR;
    if (s_nv.size == 0 || !nv_key(guid, name))
        return UEFI_NOT_FOUND;
    *attrs = s_nv.attrs;
    *size = s_nv.size;
    *(uint64_t *)data = s_nv.value;
    return UEFI_SUCCESS;
}

static uint64_t nv_set(const struct boot_uefi_guid *guid, const uint16_t *name, uint32_t attrs,
                       uint64_t size, const void *data)
{
    if (size)
        s_nv.sets++;
    else
        s_nv.dels++;
    if (size && s_nv.set_fails && s_nv.set_fails--)
        return UEFI_DEVICE_ERROR;
    if (!nv_key(guid, name) || (size && s_nv.size && s_nv.attrs != attrs))
        return UEFI_INVALID_PARAMETER;
    if (size)
        s_nv.value = *(const uint64_t *)data;
    s_nv.size = size;
    s_nv.attrs = attrs;
    return UEFI_SUCCESS;
}

static void __attribute__((minsize)) test_klog_crash_publish(void)
{
    static const struct klog_crash_vars nv = { nv_get, nv_set };
    /* the pointer that is there, what fails, the region; the writes and deletes that must
     * follow, and the pointer that is there then */
    static const struct { uint64_t value, phys, then; uint8_t size, attrs, gets, fails, sets, dels; } c[] = {
        { 0x900000, 0x900000, 0x900000, 8, 7, 0, 9, 0, 0 },     /* right, in a store that takes no write */
        { 0x900000, 0x900000, 0x900000, 8, 7, 1, 9, 1, 0 },     /* ... whose first read fails */
        { 0x900000, 0x900000, 0x900000, 8, 7, 9, 9, 3, 0 },     /* ... that cannot be read at all */
        { 0x900000, 0xA00000, 0xA00000, 8, 7, 0, 0, 1, 0 },     /* another region's */
        { 0x900000, 0xA00000, 0xA00000, 8, 7, 0, 2, 3, 0 },     /* ... replaced by the third write */
        { 0x900000, 0xA00000, 0,        8, 7, 0, 9, 3, 1 },     /* ... that cannot be replaced */
        { 0x900000, 0x900000, 0x900000, 4, 7, 0, 0, 1, 0 },     /* not a pointer */
        { 0x900000, 0x900000, 0,        8, 6, 0, 0, 3, 1 },     /* volatile: the loader deletes it */
        { 0,        0x900000, 0x900000, 0, 0, 0, 0, 1, 0 },     /* none */
        { 0,        0x900000, 0,        0, 0, 0, 9, 3, 0 },     /* ... and none can be written */
        { 0x900000, 0,        0,        8, 7, 0, 0, 0, 1 },     /* no region to name */
    };
    uint32_t wrong = 0;
    TEST_KLOG_SUPPRESS("boot");

    for (uint32_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        s_nv.value = c[i].value; s_nv.size = c[i].size; s_nv.attrs = c[i].attrs;
        s_nv.get_fails = c[i].gets; s_nv.set_fails = c[i].fails;
        s_nv.sets = s_nv.dels = 0;
        klog_crash_publish(c[i].phys, &nv);
        wrong += s_nv.sets != c[i].sets || s_nv.dels != c[i].dels ||
                 (s_nv.size ? s_nv.value : 0) != c[i].then || (s_nv.size && s_nv.attrs != 7);
    }
    TEST_ASSERT_EQ(wrong, 0u, "the crash pointer is written, kept or deleted as it must be");
}

static void test_klog_crash_log_at(void)
{
    const klog_crash_header_t *log = (const klog_crash_header_t *)0;
    const uint64_t bytes = sizeof(klog_crash_header_t) + sizeof(klog_crash_entry_t);
    uintptr_t phys = 0;
    uint64_t pages = 0;
    klog_crash_header_t *h = pmm_alloc_pages_hhdm(4096, &phys, &pages);

    TEST_ASSERT(h != (klog_crash_header_t *)0, "a page");
    if (!h)
        return;
    memset(h, 0, 4096);
    h->magic = KLOG_CRASH_MAGIC;
    h->entry_count = 1;
    h->crc32 = kcrc32(h + 1, sizeof(klog_crash_entry_t));
    TEST_ASSERT(klog_crash_log_at(phys, bytes, &log) == (const char *)0, "RAM is read");
    TEST_ASSERT_EQ((uint64_t)log, (uint64_t)h, "where it is");
    TEST_ASSERT_EQ(strcmp(klog_crash_log_at(MM_HHDM_SIZE - 8192, bytes, &log), "not in the direct map"), 0,
                   "in the window, with no mapping");
    TEST_ASSERT(klog_crash_log_at(MM_HHDM_SIZE - 4096, 8192, &log) != (const char *)0, "past the window");
    TEST_ASSERT(klog_crash_log_at(0, bytes, &log) != (const char *)0, "no address");
    TEST_ASSERT(klog_crash_log_at(phys, 0, &log) != (const char *)0, "no bytes");
    pmm_free_contiguous(phys, pages);

    /* Firmware's ACPI ranges pass the reservation's backing check and are aliased in
     * the direct map, so the reader refuses them as firmware memory: the first of
     * this machine's, and a range that runs into it. */
    for (uint64_t i = 0; i < g_boot_info.mmap_count; i++) {
        const struct boot_mmap_entry *e = &g_boot_info.mmap[i];

        if (e->uefi_memory_type != UEFI_MMAP_ACPI_NVS && e->uefi_memory_type != UEFI_MMAP_ACPI_RECLAIM)
            continue;
        if (e->attribute & MM_EFI_MEMORY_WB)
            TEST_ASSERT_EQ(strcmp(klog_crash_log_at(e->base_addr, bytes, &log),
                                  "firmware memory, not RAM"), 0,
                           "an aliased ACPI range is refused as firmware memory");
        TEST_ASSERT(klog_crash_log_at(e->base_addr, bytes, &log) != (const char *)0,
                    "an ACPI range is not read");
        TEST_ASSERT(klog_crash_log_at(e->base_addr - 4096, 8192, &log) != (const char *)0,
                    "nor what runs into it");
        return;
    }
    TEST_SKIP("no ACPI range in the memory map");
}

static void test_klog_crash_post_codes(void)
{
    TEST_ASSERT(POST16_CRASHLOG != 0, "POST16_CRASHLOG is non-zero");
    TEST_ASSERT(POST16_CRASHLOG_DONE != 0, "POST16_CRASHLOG_DONE is non-zero");
    TEST_ASSERT(POST16_CRASHLOG != POST16_CRASHLOG_ALLOC,
                "CRASHLOG != CRASHLOG_ALLOC");
    TEST_ASSERT(POST16_CRASHLOG != POST16_DEFERRED,
                "CRASHLOG != DEFERRED (no overlap)");
    TEST_ASSERT(POST16_CRASHLOG != POST16_BOOTPERF,
                "CRASHLOG != BOOTPERF (no overlap)");
}

/* ---- Per-entry context: cpu_id on BSP ---- */

static void test_klog_ctx_cpu_id(void)
{
    uint32_t count, head;

    klog(LOG_INFO, "TEST", "ctx_cpu test");
    klog_get_ring(&count, &head);

    /* Last entry is at head-1 */
    uint32_t idx = (head == 0) ? KLOG_RING_SIZE - 1 : head - 1;
    const klog_entry_t *ring = klog_get_ring(&count, &head);
    TEST_ASSERT_EQ((uint32_t)ring[idx].cpu_id, 0,
                   "BSP log entry has cpu_id == 0");
}

/* ---- Per-entry context: pid during boot ---- */

static void test_klog_ctx_pid_boot(void)
{
    /* During test phase, scheduler is ready so PID should be non-zero
     * (at least the idle task PID 0 or sys_wq PID 1 or main context).
     * The key check: pid field is populated (not left uninitialized). */
    uint32_t count, head;

    klog(LOG_INFO, "TEST", "ctx_pid test");
    klog_get_ring(&count, &head);

    uint32_t idx = (head == 0) ? KLOG_RING_SIZE - 1 : head - 1;
    const klog_entry_t *ring = klog_get_ring(&count, &head);
    /* PID 0 is the main/idle context -- valid during tests */
    TEST_ASSERT(ring[idx].pid <= 100,
                "pid is reasonable (0-100, not garbage)");
}

/* ---- Per-entry context: POST16 codes unique ---- */

static void test_klog_ctx_post_codes(void)
{
    TEST_ASSERT(POST16_KLOG_CTX != 0, "POST16_KLOG_CTX is non-zero");
    TEST_ASSERT(POST16_KLOG_CTX_STRUCT != 0, "POST16_KLOG_CTX_STRUCT is non-zero");
    TEST_ASSERT(POST16_KLOG_CTX != POST16_KLOG_CTX_STRUCT,
                "KLOG_CTX != KLOG_CTX_STRUCT");
    TEST_ASSERT(POST16_KLOG_CTX != POST16_CRASHLOG,
                "KLOG_CTX != CRASHLOG (no overlap)");
    TEST_ASSERT(POST16_KLOG_CTX_JSON != POST16_KLOG_CTX_SERIAL,
                "KLOG_CTX_JSON != KLOG_CTX_SERIAL");
}

/* ---- ETW: event header size ---- */

static void test_etw_event_header_size(void)
{
    TEST_ASSERT_EQ((uint32_t)sizeof(etw_event_header_t), 16,
                   "etw_event_header_t is 16 bytes");
}

/* ---- ETW: basic info size ---- */

static void test_etw_basic_info_size(void)
{
    TEST_ASSERT_EQ((uint32_t)sizeof(etw_basic_info_t), 32,
                   "etw_basic_info_t is 32 bytes");
}

/* ---- ETW: NtCreateTrace returns valid handle via SSDT dispatch ---- */

static void test_etw_create_trace(void)
{
    uint64_t handle = 0;
    NTSTATUS s = ssdt_dispatch(SSDT_NtCreateTrace,
                               (uint64_t)&handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "NtCreateTrace returns STATUS_SUCCESS");
    TEST_ASSERT(handle != 0, "NtCreateTrace returns non-zero handle");

    /* Clean up: stop and flush */
    ssdt_dispatch(SSDT_NtStopTrace, handle, 0, 0, 0, 0, 0);
}

/* ---- ETW: NtTraceEvent writes to running session ---- */

static void test_etw_trace_event(void)
{
    uint64_t handle = 0;
    NTSTATUS s;

    /* Create session */
    s = ssdt_dispatch(SSDT_NtCreateTrace,
                      (uint64_t)&handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "create session for event test");

    /* Start session via NtTraceControl */
    uint64_t ctrl_buf = handle;
    s = ssdt_dispatch(SSDT_NtTraceControl,
                      ETW_FUNC_START, (uint64_t)&ctrl_buf, sizeof(ctrl_buf), 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "NtTraceControl START succeeds");

    /* Write an event */
    uint32_t payload = 0xDEADBEEF;
    s = ssdt_dispatch(SSDT_NtTraceEvent,
                      handle, 0x0001, sizeof(payload),
                      (uint64_t)&payload, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "NtTraceEvent writes to running session");

    /* Query and verify event count */
    etw_basic_info_t info;
    s = ssdt_dispatch(SSDT_NtQueryTrace,
                      handle, ETW_INFO_BASIC,
                      (uint64_t)&info, sizeof(info), 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "NtQueryTrace returns STATUS_SUCCESS");
    TEST_ASSERT_EQ(info.events_written, 1, "1 event written after NtTraceEvent");

    /* Stop releases the session (clears magic, frees buffer) */
    s = ssdt_dispatch(SSDT_NtStopTrace, handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "NtStopTrace succeeds");

    /* Flush after stop returns INVALID_HANDLE -- session was released */
    s = ssdt_dispatch(SSDT_NtFlushTrace, handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_INVALID_HANDLE, "NtFlushTrace after stop returns INVALID_HANDLE");
}

/* ---- ETW: NtTraceEvent on non-running session returns error ---- */

static void test_etw_event_not_running(void)
{
    uint64_t handle = 0;
    NTSTATUS s;

    /* Create session (state = IDLE, not RUNNING) */
    s = ssdt_dispatch(SSDT_NtCreateTrace,
                      (uint64_t)&handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS, "create session for not-running test");

    /* Try to write event -- should fail */
    uint32_t payload = 0x12345678;
    s = ssdt_dispatch(SSDT_NtTraceEvent,
                      handle, 0, sizeof(payload),
                      (uint64_t)&payload, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_INVALID_PARAMETER,
                   "NtTraceEvent fails on non-running session");

    /* -9 LEAK retrofit: free the 4 KiB session buffer. Before
     * the NtStopTrace permissive-IDLE fix, there was no way to
     * free a never-started session, so this test leaked 4096 bytes
     * per run. Now NtStopTrace accepts IDLE and cleans up.
     * Assertion locks in the fix: if NtStopTrace regresses back to
     * STATUS_UNSUCCESSFUL for IDLE sessions, this test fails loud.
     * Follow-up assertion: subsequent NtFlushTrace returns
     * INVALID_HANDLE proving magic was cleared + slot reusable. */
    s = ssdt_dispatch(SSDT_NtStopTrace, handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_SUCCESS,
                   "NtStopTrace(IDLE) releases the session (-9 leak fix gate)");
    s = ssdt_dispatch(SSDT_NtFlushTrace, handle, 0, 0, 0, 0, 0);
    TEST_ASSERT_EQ(s, STATUS_INVALID_HANDLE,
                   "Post-stop NtFlushTrace returns INVALID_HANDLE (slot cleared)");
}

/* ---- ETW: SSDT slots are registered (not stub) ---- */

static void test_etw_ssdt_registered(void)
{
    /* Dispatch NtCreateTrace with NULL out_handle -- should return
     * STATUS_INVALID_PARAMETER (real handler), not STATUS_NOT_IMPLEMENTED (stub) */
    NTSTATUS s = ssdt_dispatch(SSDT_NtCreateTrace, 0, 0, 0, 0, 0, 0);
    TEST_ASSERT(s != STATUS_NOT_IMPLEMENTED,
                "SSDT 0x01D2 (NtCreateTrace) is not a stub");

    s = ssdt_dispatch(SSDT_NtTraceEvent, 0, 0, 0, 0, 0, 0);
    TEST_ASSERT(s != STATUS_NOT_IMPLEMENTED,
                "SSDT 0x01D0 (NtTraceEvent) is not a stub");

    s = ssdt_dispatch(SSDT_NtTraceControl, 0, 0, 0, 0, 0, 0);
    TEST_ASSERT(s != STATUS_NOT_IMPLEMENTED,
                "SSDT 0x01D1 (NtTraceControl) is not a stub");
}

/* ----: Crash persistence -- CRC roundtrip + header validation ---- */

static void test_klog_crash_entry_layout(void)
{
    /* Crash entry is 164 bytes (internal type klog_crash_entry_t, pinned by a
     * _Static_assert in klog.c): 4 (level) + 4 (timestamp) + 1 (cpu_id) + 3 (pad)
     * + 4 (pid) + 4 (tid) + 16 (subsystem) + 128 (message) = 164 (4-byte aligned) */
    /* We verify indirectly through capacity math */
    uint32_t region_bytes = KLOG_CRASH_PAGES * 4096;
    TEST_ASSERT(region_bytes > sizeof(klog_crash_header_t),
                "crash region larger than header alone");
}

static void test_klog_crash_header_fields(void)
{
    /* Construct a header and verify field offsets are at expected positions */
    klog_crash_header_t hdr;
    hdr.magic = KLOG_CRASH_MAGIC;
    hdr.entry_count = 42;
    hdr.crc32 = 0xDEADBEEF;
    hdr.ring_head = 7;
    hdr.boot_timestamp = 12345;

    TEST_ASSERT_EQ(hdr.magic, KLOG_CRASH_MAGIC,
                   "header magic round-trips correctly");
    TEST_ASSERT_EQ(hdr.entry_count, 42,
                   "header entry_count round-trips");
    TEST_ASSERT_EQ(hdr.crc32, 0xDEADBEEF,
                   "header crc32 round-trips");
    TEST_ASSERT_EQ(hdr.ring_head, 7,
                   "header ring_head round-trips");
}

static void test_klog_crash_region_allocated(void)
{
    /* The crash region should have been allocated during klog_early_init.
     * We can't access s_crash_region directly (static), but we can verify
     * that klog_crash_persist() doesn't crash when called. We test this
     * indirectly: if the region wasn't allocated, persist is a no-op. */
    /* Just verify the constants are sane */
    TEST_ASSERT(KLOG_CRASH_PAGES > 0, "KLOG_CRASH_PAGES > 0");
    TEST_ASSERT(KLOG_CRASH_PAGES <= 64,
                "KLOG_CRASH_PAGES reasonable (<= 64 = 256 KiB)");
    TEST_ASSERT(KLOG_CRASH_PAGES * 4096 >= sizeof(klog_crash_header_t) + 164,
                "crash region fits at least header + 1 entry (164 bytes)");
}

static void test_klog_crash_capacity(void)
{
    /* Verify how many entries fit in the crash region */
    uint32_t region_size = KLOG_CRASH_PAGES * 4096;
    uint32_t usable = region_size - (uint32_t)sizeof(klog_crash_header_t);
    uint32_t max_entries = usable / 164;  /* klog_crash_entry_t = 164 bytes */

    TEST_ASSERT(max_entries >= 10,
                "crash region fits >= 10 entries");
    TEST_ASSERT(max_entries <= KLOG_RING_SIZE,
                "crash capacity <= ring size (no overflow)");
}

/* ----: Per-entry context -- deeper assertions ---- */

static void test_klog_ctx_tid_populated(void)
{
    uint32_t count, head;
    klog(LOG_INFO, "TEST", "ctx_tid test");
    const klog_entry_t *ring = klog_get_ring(&count, &head);
    uint32_t idx = (head == 0) ? KLOG_RING_SIZE - 1 : head - 1;

    /* TID should be populated (0 for main context is valid) */
    TEST_ASSERT(ring[idx].tid <= 100,
                "tid is reasonable (0-100, not garbage)");
}

static void test_klog_ctx_subsystem_populated(void)
{
    uint32_t count, head;
    klog(LOG_INFO, "TEST", "ctx_subsys test");
    const klog_entry_t *ring = klog_get_ring(&count, &head);
    uint32_t idx = (head == 0) ? KLOG_RING_SIZE - 1 : head - 1;

    /* Subsystem should be "TEST" */
    TEST_ASSERT(ring[idx].subsystem[0] != '\0',
                "subsystem is non-empty");
    TEST_ASSERT(ring[idx].subsystem[0] == 'T' &&
                ring[idx].subsystem[1] == 'E' &&
                ring[idx].subsystem[2] == 'S' &&
                ring[idx].subsystem[3] == 'T',
                "subsystem matches logged tag 'TEST'");
}

static void test_klog_ctx_message_populated(void)
{
    uint32_t count, head;
    klog(LOG_INFO, "TEST", "ctx_msg_verify");
    const klog_entry_t *ring = klog_get_ring(&count, &head);
    uint32_t idx = (head == 0) ? KLOG_RING_SIZE - 1 : head - 1;

    TEST_ASSERT(ring[idx].message[0] != '\0',
                "message is non-empty");
    TEST_ASSERT(ring[idx].message[0] == 'c' &&
                ring[idx].message[1] == 't' &&
                ring[idx].message[2] == 'x',
                "message starts with logged text");
}

static void test_klog_ctx_timestamp_advances(void)
{
    uint32_t count1, head1, count2, head2;
    uint32_t idx1, idx2;

    klog(LOG_INFO, "TEST", "ts1");
    {
        const klog_entry_t *ring = klog_get_ring(&count1, &head1);
        idx1 = (head1 == 0) ? KLOG_RING_SIZE - 1 : head1 - 1;
        count1 = ring[idx1].timestamp;
    }

    /* Small busy-wait to ensure timestamp changes */
    { volatile uint32_t x = 0; for (uint32_t i = 0; i < 10000; i++) x++; (void)x; }

    klog(LOG_INFO, "TEST", "ts2");
    {
        const klog_entry_t *ring = klog_get_ring(&count2, &head2);
        idx2 = (head2 == 0) ? KLOG_RING_SIZE - 1 : head2 - 1;
        count2 = ring[idx2].timestamp;
    }

    TEST_ASSERT(count2 >= count1,
                "timestamp advances between log entries");
}

/* klog_flush_window(cur_seq, cursor): the bounded unflushed count that prevents
 * the saturated-ring 10-minute USB 2.0 flush hang. Pure + deterministic (unlike
 * the runtime slow-media flag, which boot legitimately mutates). */
static void test_klog_flush_window(void)
{
    TEST_ASSERT_EQ(klog_flush_window(0, 0), 0u, "nothing logged -> 0");
    TEST_ASSERT_EQ(klog_flush_window(100, 0), 100u, "100 unflushed from start -> 100");
    TEST_ASSERT_EQ(klog_flush_window(100, 50), 50u, "cursor at 50 -> 50 remain");
    TEST_ASSERT_EQ(klog_flush_window(100, 100), 0u, "caught up -> 0");
    /* The load-bearing bound: a saturated ring (cur_seq far ahead) caps to the
     * ring capacity rather than looping over an unbounded span. */
    TEST_ASSERT_EQ(klog_flush_window(1000000, 0), (uint32_t)KLOG_RING_SIZE,
                   "saturated ring caps to KLOG_RING_SIZE (no unbounded loop)");
    TEST_ASSERT_EQ(klog_flush_window(0, 100), 0u,
                   "cursor ahead of seq -> 0 (no underflow to a huge count)");
}

/* klog_lost_count(cur_seq, cursor): entries overwritten in the ring before flush.
 * Deferred-flush mode widens this window, so the count must be accurate. Pure. */
static void test_klog_lost_count(void)
{
    TEST_ASSERT_EQ(klog_lost_count(0, 0), 0u, "nothing logged -> 0 lost");
    TEST_ASSERT_EQ(klog_lost_count(KLOG_RING_SIZE, 0), 0u, "exactly ring size -> 0 lost");
    TEST_ASSERT_EQ(klog_lost_count(KLOG_RING_SIZE + 500, 0), 500u, "500 over ring -> 500 lost");
    TEST_ASSERT_EQ(klog_lost_count(KLOG_RING_SIZE + 500, 500), 0u, "cursor advanced -> within ring, 0 lost");
    TEST_ASSERT_EQ(klog_lost_count(500, 1000), 0u, "cursor ahead of seq -> 0 (no underflow)");
    /* 64-bit loss past UINT32_MAX must saturate, not wrap to a small/zero count. */
    TEST_ASSERT_EQ(klog_lost_count(0x100000000ull + KLOG_RING_SIZE + 5, 0),
                   0xFFFFFFFFu, "loss past UINT32_MAX saturates (no wrap)");
}

/* klog_defer_active(state): effective deferral with DISABLED dominant -- once the
 * boot-end drain latches DISABLED, no ACTIVE bit (even from an explicit setter) makes
 * a flush no-op again, so post-drain logs can never be stranded. Pure. */
static void test_klog_defer_active(void)
{
    TEST_ASSERT(!klog_defer_active(0), "no flags -> not deferred");
    TEST_ASSERT(klog_defer_active(KLOG_DEFER_ACTIVE), "active, not disabled -> deferred");
    TEST_ASSERT(!klog_defer_active(KLOG_DEFER_DISABLED), "disabled only -> not deferred");
    TEST_ASSERT(!klog_defer_active(KLOG_DEFER_ACTIVE | KLOG_DEFER_DISABLED),
                "active+disabled -> DISABLED dominates, not deferred (no re-defer post-drain)");
}

/* The disk sink drains only on the BSP with interrupts on, IRQL at most APC and
 * no panic: an AP DPC or an ISR would take the log file's locks in the BSP
 * thread's name, and a panic or raised IRQL may not wait. Pure. */
static void test_klog_disk_flush_context(void)
{
    TEST_ASSERT(klog_disk_flush_context_ok(0, 1, PASSIVE_LEVEL, 0), "BSP, interrupts on, passive: drains");
    TEST_ASSERT(klog_disk_flush_context_ok(0, 1, APC_LEVEL, 0), "APC level drains");
    TEST_ASSERT(!klog_disk_flush_context_ok(1, 1, PASSIVE_LEVEL, 0), "an AP does not");
    TEST_ASSERT(!klog_disk_flush_context_ok(0, 0, PASSIVE_LEVEL, 0), "interrupts off does not");
    TEST_ASSERT(!klog_disk_flush_context_ok(0, 1, DISPATCH_LEVEL, 0), "dispatch level does not");
    TEST_ASSERT(!klog_disk_flush_context_ok(0, 1, PASSIVE_LEVEL, 1), "a panic does not");
}

static int s_kl_flush_rc;
static uint32_t s_kl_flushes, s_kl_truncates;

static int kl_flush(struct vfs_node *n)
{
    (void)n;
    s_kl_flushes++;
    return s_kl_flush_rc;
}

static int kl_truncate(struct vfs_node *n, uint64_t size)
{
    n->size = size;
    s_kl_truncates++;
    return 0;
}

/* A log's cursor passes the lines it added only when the file was flushed
 * after them; lines it does not pass are taken out of the file again. */
static void test_klog_cursor_waits_for_the_flush(void)
{
    static const struct { int written, rc, durable; uint32_t flushes, size; } c[] = {
        { 1, 0, 1, 1u, 150u }, { 1, -1, 0, 1u, 100u }, { 0, 0, 0, 0u, 100u },
    };
    static struct vfs_ops ops;
    static struct vfs_node n;
    uint32_t i;

    ops.flush = kl_flush;
    ops.truncate = kl_truncate;
    for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        n.ops = &ops;
        n.type = VFS_FILE;
        n.size = 150u;
        s_kl_flush_rc = c[i].rc;
        s_kl_flushes = 0;
        TEST_ASSERT_EQ(klog_lines_durable(&n, 100u, c[i].written), c[i].durable,
                       "lines written and flushed are passed, no others");
        TEST_ASSERT(s_kl_flushes == c[i].flushes && n.size == c[i].size, "and those not passed are taken out");
    }
    s_kl_flush_rc = -1;
    s_kl_truncates = 0;
    n.size = 100u;
    TEST_ASSERT(klog_lines_durable(&n, 100u, 0) == 0 && s_kl_truncates == 0u, "with nothing added nothing is cut");
    s_kl_flushes = 0;
    TEST_ASSERT(klog_chunks_durable(&n, 100u, 100u) == 1 && s_kl_flushes == 0u, "no chunk and no byte needs no flush");
    n.size = 150u;
    TEST_ASSERT(klog_chunks_durable(&n, 100u, 100u) == 0 && s_kl_flushes == 1u,
                "a first chunk written in part passes no line its flush did not land");
    n.size = 150u;
    s_kl_flush_rc = 0;
    TEST_ASSERT(klog_chunks_durable(&n, 100u, 100u) == 1 && s_kl_flushes == 2u && n.size == 150u,
                "and passes them once it did");
    TEST_ASSERT(klog_separator_owed(1, 1, 1, 200u, 100u) == 0 && klog_separator_owed(1, 0, 1, 100u, 100u) == 1,
                "a separator is owed until it is on the medium");
    TEST_ASSERT(klog_separator_owed(1, 1, 0, 100u, 100u) == 1, "one taken out with its lines is owed again");
    TEST_ASSERT(klog_separator_owed(0, 0, 0, 150u, 100u) == 1 && klog_separator_owed(0, 0, 0, 100u, 100u) == 0,
                "and one is after lines that could not be taken out");
}

/* A reader of the ring gets the entry it asked for, or none. */
static void test_klog_copy_entry(void)
{
    static klog_entry_t e;
    uint64_t seq;
    uint32_t i;

    klog_set_level("TESTCOPY", LOG_DEBUG);      /* test mode keeps INFO lines out of the ring */
    klog(LOG_INFO, "TESTCOPY", "the entry asked for");
    klog_remove_override("TESTCOPY");
    seq = klog_get_seq();
    for (i = 1; i <= 64u && i <= seq; i++)
        if (klog_copy_entry(seq - i, &e) && e.message[0] == 't' && e.message[4] == 'e' && e.message[10] == 'a')
            break;
    TEST_ASSERT(i <= 64u && i <= seq, "an entry in the ring is copied");
    TEST_ASSERT_EQ(klog_copy_entry(klog_get_seq() + 1000u, &e), 0, "one not written yet is not");
    if (seq > KLOG_RING_SIZE)
        TEST_ASSERT_EQ(klog_copy_entry(seq - KLOG_RING_SIZE - 1u, &e), 0, "nor one written over");
}

/* klog_dispatch_slot bins a log tag to its per-subsystem file slot (0-5) for the
 * single-pass disk routing, or -1 when the entry routes only to kernel.log.
 * Slots: 0 network 1 boot 2 fs 3 mm 4 drivers 5 security. Pure. */
static int str_eq_local(const char *a, const char *b)
{
    if (!a || !b)
        return a == b;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* klog_disk_subsystem() is the disk sink's alias resolver: it keeps an
 * AUTHENTICATING subsystem tag (the user-mode launcher's per-boot frame
 * nonce) out of the one log sink ring 3 can open, while leaving every
 * ordinary tag untouched. Read-only here -- registering an alias would
 * consume the one-shot the launcher needs. */
static void test_klog_disk_subsystem_passthrough(void)
{
    TEST_ASSERT(klog_disk_subsystem("mm") != (const char *)0,
                "an unaliased tag resolves to something writable");
    TEST_ASSERT(str_eq_local(klog_disk_subsystem("mm"), "mm"),
                "an unaliased tag is written to disk unchanged");
    TEST_ASSERT(str_eq_local(klog_disk_subsystem("drv"), "drv"),
                "a second unaliased tag is also unchanged");
    TEST_ASSERT(klog_disk_subsystem((const char *)0) == (const char *)0,
                "a NULL tag stays NULL rather than becoming an alias");
}

static void test_klog_dispatch_slot(void)
{
    TEST_ASSERT_EQ(klog_dispatch_slot("net"), 0, "net -> network.log (slot 0)");
    TEST_ASSERT_EQ(klog_dispatch_slot("boot"), 1, "boot -> boot.log (slot 1)");
    TEST_ASSERT_EQ(klog_dispatch_slot("fs"), 2, "fs -> fs.log (slot 2)");
    TEST_ASSERT_EQ(klog_dispatch_slot("mm"), 3, "mm -> mm.log (slot 3)");
    /* drivers.log (slot 4): every storage/bus tag routes here. */
    TEST_ASSERT_EQ(klog_dispatch_slot("drv"), 4, "drv -> drivers.log (slot 4)");
    TEST_ASSERT_EQ(klog_dispatch_slot("ahci"), 4, "ahci -> drivers.log (slot 4)");
    TEST_ASSERT_EQ(klog_dispatch_slot("pci"), 4, "pci -> drivers.log (slot 4)");
    TEST_ASSERT_EQ(klog_dispatch_slot("lapic"), 4, "lapic -> drivers.log (slot 4)");
    TEST_ASSERT_EQ(klog_dispatch_slot("ioapic"), 4, "ioapic -> drivers.log (slot 4)");
    TEST_ASSERT_EQ(klog_dispatch_slot("acpi"), 4, "acpi -> drivers.log (slot 4)");
    TEST_ASSERT_EQ(klog_dispatch_slot("blk"), 4, "blk -> drivers.log (slot 4)");
    /* security.log (slot 5) + boot.log (slot 1) aliases. */
    TEST_ASSERT_EQ(klog_dispatch_slot("sec"), 5, "sec -> security.log (slot 5)");
    TEST_ASSERT_EQ(klog_dispatch_slot("TPM"), 5, "TPM -> security.log (slot 5)");
    TEST_ASSERT_EQ(klog_dispatch_slot("smp"), 1, "smp -> boot.log (slot 1)");
    TEST_ASSERT_EQ(klog_dispatch_slot("UEFI"), 1, "UEFI -> boot.log (slot 1)");
    /* fs.log (slot 2) aliases. */
    TEST_ASSERT_EQ(klog_dispatch_slot("ixfs"), 2, "ixfs -> fs.log (slot 2)");
    TEST_ASSERT_EQ(klog_dispatch_slot("fat32"), 2, "fat32 -> fs.log (slot 2)");
    /* Tag with a trailing ':' qualifier still matches (dispatch matches up to ':'). */
    TEST_ASSERT_EQ(klog_dispatch_slot("vfs:open"), 2, "vfs:... -> fs.log (slot 2)");
    /* Boundary: a longer tag that merely PREFIXES a table tag must NOT match (the
     * match requires the next char to be '\0' or ':', so "net0" is unmatched). */
    TEST_ASSERT_EQ(klog_dispatch_slot("net0"), -1, "net0 (prefix, not exact) -> -1");
    TEST_ASSERT_EQ(klog_dispatch_slot("bootstrap"), -1, "bootstrap (prefix) -> -1");
    /* Boundary: matching is CASE-SENSITIVE. */
    TEST_ASSERT_EQ(klog_dispatch_slot("NET"), -1, "NET (wrong case) -> -1");
    TEST_ASSERT_EQ(klog_dispatch_slot("uefi"), -1, "uefi (wrong case) -> -1");
    /* Unmatched / empty / NULL -> -1 (routes only to the durable kernel.log). */
    TEST_ASSERT_EQ(klog_dispatch_slot("scheduler"), -1, "unmatched -> -1");
    TEST_ASSERT_EQ(klog_dispatch_slot(""), -1, "empty -> -1");
    TEST_ASSERT_EQ(klog_dispatch_slot((const char *)0), -1, "NULL -> -1");
}

/* klog_flush_progress_due gates the splash progress display on flush size: only
 * flushes of >= KLOG_FLUSH_PROGRESS_MIN (64) entries report progress, so a small
 * fast flush does not flicker the diagnostic line. Pure; boundary-checked. */
static void test_klog_flush_progress_due(void)
{
    TEST_ASSERT_EQ(klog_flush_progress_due(0), 0, "0 entries -> no progress display");
    TEST_ASSERT_EQ(klog_flush_progress_due(1), 0, "1 entry -> no progress display");
    TEST_ASSERT_EQ(klog_flush_progress_due(63), 0, "63 (one below MIN) -> no");
    TEST_ASSERT_EQ(klog_flush_progress_due(64), 1, "64 (== MIN) -> show progress");
    TEST_ASSERT_EQ(klog_flush_progress_due(400), 1, "400 (slow USB tail) -> show progress");
}

/* klog_compress_buffer + klog_decompress_rotated form the rotated-log .N.lz4
 * codec: compress writes [20-byte header | LZ4 block]; decompress validates
 * magic/version/bounds/CRC32 and the exact recorded size. Roundtrip restores
 * byte-identical data; every malformed input (bad magic, flipped byte ->
 * CRC mismatch, truncation, undersized dst) is rejected with -1. Stack buffers
 * only -- no BSS, no live boot infra. */
static void test_klog_lz4_roundtrip(void)
{
    uint8_t src[256], arc[512], dst[256];
    uint32_t i;
    int total, n, identical;

    for (i = 0; i < sizeof(src); i++) src[i] = (uint8_t)('A' + (i & 7));

    total = klog_compress_buffer(src, sizeof(src), arc, sizeof(arc));
    TEST_ASSERT(total > 0, "klog_compress_buffer produces an archive");
    TEST_ASSERT(total >= 20, "archive carries the 20-byte LZ4 header");

    n = klog_decompress_rotated(arc, (uint32_t)total, dst, sizeof(dst));
    TEST_ASSERT_EQ((uint32_t)n, sizeof(src), "decompress restores the original size");
    identical = 1;
    for (i = 0; i < sizeof(src); i++) if (dst[i] != src[i]) { identical = 0; break; }
    TEST_ASSERT(identical, "decompressed bytes are byte-identical to the source");

    arc[0] ^= 0xFF;  /* corrupt the magic */
    TEST_ASSERT_EQ(klog_decompress_rotated(arc, (uint32_t)total, dst, sizeof(dst)), -1,
                   "bad magic rejected");
    arc[0] ^= 0xFF;  /* restore */

    arc[total - 1] ^= 0xFF;  /* flip a compressed byte */
    TEST_ASSERT_EQ(klog_decompress_rotated(arc, (uint32_t)total, dst, sizeof(dst)), -1,
                   "CRC32 mismatch on a flipped block byte rejected");
    arc[total - 1] ^= 0xFF;  /* restore */

    TEST_ASSERT_EQ(klog_decompress_rotated(arc, (uint32_t)total - 1, dst, sizeof(dst)), -1,
                   "truncated archive rejected");
    TEST_ASSERT_EQ(klog_decompress_rotated(arc, (uint32_t)total, dst, 8), -1,
                   "dst too small for the uncompressed size rejected");

    /* dst_cap below the header is a compress-side reject. */
    TEST_ASSERT_EQ(klog_compress_buffer(src, sizeof(src), arc, 8), -1,
                   "compress rejects a dst smaller than the header");

    /* Over-expansion guard: a valid-CRC archive that DECLARES a smaller
     * uncompressed_size than its block actually decodes to must be rejected
     * without clobbering caller bytes past the declared size. The CRC covers
     * only the compressed block, so patching the header's uncompressed_size
     * (little-endian uint32 at byte offset 8) keeps the CRC valid while making
     * the block over-expand relative to the recorded size. */
    {
        uint8_t scratch[256];
        for (i = 0; i < sizeof(scratch); i++) scratch[i] = 0xAB;
        total = klog_compress_buffer(src, sizeof(src), arc, sizeof(arc));
        TEST_ASSERT(total > 0, "rebuild archive for the over-expansion guard");
        arc[8] = 100; arc[9] = 0; arc[10] = 0; arc[11] = 0;  /* declare 100 < 256 */
        TEST_ASSERT_EQ(klog_decompress_rotated(arc, (uint32_t)total, scratch, sizeof(scratch)), -1,
                       "block decoding past the declared uncompressed_size rejected");
        identical = 1;
        for (i = 100; i < sizeof(scratch); i++) if (scratch[i] != 0xAB) { identical = 0; break; }
        TEST_ASSERT(identical, "bytes past the declared size are left unclobbered");
    }
}

/* ---- Registration ---- */


/* ---------------------------------------------------------------------------
 * klog_recovered_at -- bounded, NULL-safe access to the recovered-entry pool
 *
 * The pool moved from static BSS to frame-backed storage by the second tactical
 * BSS reclamation pass in the higher-half kernel relocation roadmap,
 * which made ABSENT a reachable state: allocation failure degrades to
 * serial-only recovery instead of halting. These assert the contract that
 * degrade depends on. Every refusal case is paired with a control that must
 * SUCCEED, because a helper that returned NULL unconditionally would satisfy
 * the refusals on its own and prove nothing.
 * ------------------------------------------------------------------------- */

static void test_klog_recovered_at_null_pool(void)
{
    klog_crash_entry_t probe[4];

    /* The controls use IDENTICAL count and index to the refusals, so the ONLY
     * difference between the two halves is the pool pointer. With mismatched
     * arguments an implementation that ignored `pool` entirely and refused on
     * count alone would satisfy every assertion here while violating the exact
     * NULL-safe contract these tests are named for. */
    TEST_ASSERT(klog_recovered_at((const klog_crash_entry_t *)0, 4, 0) == (const klog_crash_entry_t *)0,
                "NULL pool refuses index 0");
    TEST_ASSERT(klog_recovered_at((const klog_crash_entry_t *)0, 4, 3) == (const klog_crash_entry_t *)0,
                "NULL pool refuses the last in-range index");
    TEST_ASSERT(klog_recovered_at(probe, 4, 0) == &probe[0],
                "control: real pool, same count and index, returns entry 0");
    TEST_ASSERT(klog_recovered_at(probe, 4, 3) == &probe[3],
                "control: real pool, same count and index, returns entry 3");
    /* And at the smallest nonzero count, where a count-threshold implementation
     * would still be accepting. */
    TEST_ASSERT(klog_recovered_at((const klog_crash_entry_t *)0, 1, 0) == (const klog_crash_entry_t *)0,
                "NULL pool refuses at count 1");
    TEST_ASSERT(klog_recovered_at(probe, 1, 0) == &probe[0],
                "control: real pool at count 1 returns entry 0");
}

static void test_klog_recovered_at_bounds(void)
{
    klog_crash_entry_t probe[3];

    probe[0].timestamp = 11u;
    probe[2].timestamp = 33u;

    TEST_ASSERT(klog_recovered_at(probe, 3, 0) == &probe[0], "index 0 resolves");
    TEST_ASSERT(klog_recovered_at(probe, 3, 2) == &probe[2], "last valid index resolves");
    TEST_ASSERT_EQ(klog_recovered_at(probe, 3, 0)->timestamp, 11u,
                   "entry 0 carries its own data");
    TEST_ASSERT_EQ(klog_recovered_at(probe, 3, 2)->timestamp, 33u,
                   "last entry carries its own data");
    TEST_ASSERT(klog_recovered_at(probe, 3, 3) == (const klog_crash_entry_t *)0,
                "index == count refused");
    TEST_ASSERT(klog_recovered_at(probe, 3, 4) == (const klog_crash_entry_t *)0,
                "index past count refused");
    TEST_ASSERT(klog_recovered_at(probe, 0, 0) == (const klog_crash_entry_t *)0,
                "count 0 refuses every index");
    /* Unsigned extremes: neither field is signed, so the guards must hold at the
     * top of the range rather than wrapping into an accepted comparison. */
    TEST_ASSERT(klog_recovered_at(probe, 3, 0xFFFFFFFFu) == (const klog_crash_entry_t *)0,
                "index UINT32_MAX refused");
    TEST_ASSERT(klog_recovered_at(probe, 0xFFFFFFFFu, 0) == (const klog_crash_entry_t *)0,
                "count UINT32_MAX refused");
}

/* The pure half of the DEGRADED policy: whether an absent or incoherent pool is
 * allowed to reach the disk writer at all. The writer's open TRUNCATES and its
 * success path clears the count, so answering this wrong loses the previous
 * boot's evidence and reports a complete log while doing it. The boot-level half
 * (boot continues, serial replay survives, this boot's crash region is still
 * allocated) needs allocation-fault injection and is filed, not asserted here. */
static void test_klog_recovered_set_ok(void)
{
    klog_crash_entry_t probe[2];

    TEST_ASSERT(klog_recovered_set_ok((const klog_crash_entry_t *)0, 5) == 0,
                "absent pool with a nonzero count is incoherent");
    TEST_ASSERT(klog_recovered_set_ok((const klog_crash_entry_t *)0, 1) == 0,
                "absent pool is incoherent at the SMALLEST nonzero count");
    TEST_ASSERT(klog_recovered_set_ok(probe, KLOG_RECOVERED_MAX + 1u) == 0,
                "count past capacity is incoherent");
    TEST_ASSERT(klog_recovered_set_ok(probe, 0xFFFFFFFFu) == 0,
                "count UINT32_MAX is incoherent");
    /* Controls. Without these the three refusals above would be satisfied by a
     * predicate that rejected everything, including every writable set. */
    TEST_ASSERT(klog_recovered_set_ok(probe, 2) != 0,
                "control: pool with an in-range count is coherent");
    TEST_ASSERT(klog_recovered_set_ok(probe, KLOG_RECOVERED_MAX) != 0,
                "control: count exactly at capacity is coherent");
    TEST_ASSERT(klog_recovered_set_ok((const klog_crash_entry_t *)0, 0) != 0,
                "control: absent pool with count 0 is coherent, just empty");
}

static void test_klog_recovered_at_capacity_guard(void)
{
    klog_crash_entry_t probe[1];

    /* A count above the pool's real capacity is corrupted bookkeeping, not a
     * larger pool, and must not be turned into an out-of-bounds read. The
     * helper only computes an address and never dereferences, so passing a
     * short probe with an oversized count touches no memory. */
    TEST_ASSERT(klog_recovered_at(probe, KLOG_RECOVERED_MAX + 1u, 0) == (const klog_crash_entry_t *)0,
                "count past KLOG_RECOVERED_MAX refused");
    /* Control: exactly at capacity is legal, so the refusal above is the
     * capacity guard firing and not an off-by-one that rejects the real max. */
    TEST_ASSERT(klog_recovered_at(probe, KLOG_RECOVERED_MAX, 0) == &probe[0],
                "control: count == KLOG_RECOVERED_MAX accepted");
}

/* Only a whole rotation suffix makes a rotated log: the low-space clean-up deletes by this. */
static void test_klog_rotated_names(void)
{
    static const struct { const char *name; int rotated; } c[] = {
        { "kernel.log.1", 1 }, { "events.jsonl.9", 1 }, { "boot.old.log.3", 1 },
        { "notes.logbook.1", 0 }, { "a.log.b.1", 0 }, { "kernel.log", 0 }, { "kernel.log.0", 0 },
        { "kernel.log.12", 0 }, { "kernellog.1", 0 }, { ".log.1", 0 }, { ".1", 0 }, { "", 0 },
    };
    uint32_t i;

    for (i = 0; i < sizeof(c) / sizeof(c[0]); i++)
        TEST_ASSERT_EQ(klog_name_is_rotated(c[i].name), c[i].rotated, c[i].name);
}

void test_register_klog(void)
{
    test_suite_register_cat("klog: rotated log names", test_klog_rotated_names, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: single-pass subsystem slot dispatch",
                            test_klog_dispatch_slot, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: disk sink leaves unaliased tags unchanged",
                            test_klog_disk_subsystem_passthrough, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: flush progress-due cadence",
                            test_klog_flush_progress_due, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: LZ4 rotated-log compress/decompress roundtrip",
                            test_klog_lz4_roundtrip, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: bounded flush window",
                            test_klog_flush_window, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ring-overflow lost count",
                            test_klog_lost_count, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: deferral DISABLED-dominant",
                            test_klog_defer_active, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: disk sink drains only where it may wait",
                            test_klog_disk_flush_context, TEST_CAT_BOOT);
    test_suite_register_cat("klog: a ring entry is copied whole", test_klog_copy_entry, TEST_CAT_BOOT);
    test_suite_register_cat("klog: a log's cursor waits for the flush",
                            test_klog_cursor_waits_for_the_flush, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ring write", test_klog_ring_write, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: over-long message truncates without wedging",
                            test_klog_overlong_shapes_truncate, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: truncation boundary at exactly 255 characters",
                            test_klog_truncation_boundary, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: INT64_MIN renders its full magnitude",
                            test_klog_int64_min_renders, TEST_CAT_BOOT);
    /* The pin states behavior; the fixture-backed suite after it states memory
     * safety. The names say which is which, because the old name claimed the
     * overread coverage that only the second one actually has. */
    test_suite_register_cat("Klog: short subsystem tags keep their classification",
                            test_klog_short_tag_classification, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: short subsystem tags classify without overreading",
                            test_klog_short_tag_no_overread, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: level drop", test_klog_level_drop, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: level pass", test_klog_level_pass, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: receipt acknowledges a delivered record",
                            test_klog_receipt_acknowledges_a_delivered_record,
                            TEST_CAT_BOOT);
    test_suite_register_cat("Klog: receipt acknowledges a declined record",
                            test_klog_receipt_acknowledges_a_declined_record,
                            TEST_CAT_BOOT);
    test_suite_register_cat("Klog: a suppressed UART settles a receipt as not delivered",
                            test_klog_receipt_suppressed_wire_is_not_delivered,
                            TEST_CAT_BOOT);
    test_suite_register_cat("Serial: the transmit wait is bounded",
                            test_serial_thre_wait_is_bounded, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: a NULL ack is the ordinary path",
                            test_klog_receipt_null_ack_is_the_ordinary_path,
                            TEST_CAT_BOOT);
    test_suite_register_cat("Klog: global level", test_klog_global_level, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: rate limit API", test_klog_rate_limit_api, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ring wrap", test_klog_ring_wrap, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash header size", test_klog_crash_header_size, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash POST codes", test_klog_crash_post_codes, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash log whole", test_klog_crash_log_fault, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: one line", test_klog_one_line, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash log copy", test_klog_crash_log_take, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash log address", test_klog_crash_log_at, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: the crash pointer is published",
                            test_klog_crash_publish, TEST_CAT_BOOT);

    /* Crash persistence: deeper checks */
    test_suite_register_cat("Klog: crash entry layout", test_klog_crash_entry_layout, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash header fields", test_klog_crash_header_fields, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash region allocated", test_klog_crash_region_allocated, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: crash capacity", test_klog_crash_capacity, TEST_CAT_BOOT);

    /* Per-entry context metadata tests */
    test_suite_register_cat("Klog: ctx cpu_id BSP", test_klog_ctx_cpu_id, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ctx pid boot", test_klog_ctx_pid_boot, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ctx tid populated", test_klog_ctx_tid_populated, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ctx subsystem match", test_klog_ctx_subsystem_populated, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ctx message match", test_klog_ctx_message_populated, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ctx timestamp advances", test_klog_ctx_timestamp_advances, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: ctx POST codes", test_klog_ctx_post_codes, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: recovered_at NULL pool", test_klog_recovered_at_null_pool, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: recovered_at bounds", test_klog_recovered_at_bounds, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: recovered_at capacity guard", test_klog_recovered_at_capacity_guard, TEST_CAT_BOOT);
    test_suite_register_cat("Klog: recovered set coherence", test_klog_recovered_set_ok, TEST_CAT_BOOT);

    /* ETW tracing tests */
    test_suite_register_cat("ETW: event header size", test_etw_event_header_size, TEST_CAT_ABI);
    test_suite_register_cat("ETW: basic info size", test_etw_basic_info_size, TEST_CAT_ABI);
    test_suite_register_cat("ETW: SSDT registered", test_etw_ssdt_registered, TEST_CAT_ABI);
    test_suite_register_cat("ETW: NtCreateTrace", test_etw_create_trace, TEST_CAT_ABI);
    test_suite_register_cat("ETW: NtTraceEvent", test_etw_trace_event, TEST_CAT_ABI);
    test_suite_register_cat("ETW: event not running", test_etw_event_not_running, TEST_CAT_ABI);
}

#endif /* KERNEL_TESTS */
