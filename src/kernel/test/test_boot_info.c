/* ============================================================================
 * test_boot_info.c -- boot_info handoff validator unit tests (S16)
 *
 * Exercises boot_info_validate_addr(), boot_info_validate_header(), and
 * the combined boot_info_validate() from src/kernel/main/boot_info.c.
 *
 * All tests use pure synthetic buffers and never touch live boot
 * infrastructure -- no forbidden boot_progress/vpd/_init/boot_halt
 * calls.  A single 21952-byte static struct boot_info lives in BSS and
 * is memset() before each test that needs a valid-looking buffer.
 *
 * XREF: 01-boot-platform/TODO-03-bootloader-error-recovery.md
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/test/boot_info_fixture.h" /* TEST_BOOT_INFO: the shared fixture */
#include "kernel/test/klog_suppress.h"   /* silence boot_payload [FAIL] klog on negative tests */
#include "kernel/boot_info.h"
#include "boot/boot_policy.h"   /* BOOT_SELECTION_* for the Phase 0 decision tuple */
#include "kernel/boot_init.h"
#include "kernel/boot_version.h"
#include "kernel/drivers/rtc.h"
#include "kernel/drivers/serial_emergency.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "libc/string.h" /* snprintf for fuzz per-iter context messages */
#include "boot/boot_implicit_payload.h"
#include "boot/boot_recovery_helpers.h" /* the loader's OWN reservation + claim logic */
#include "boot/boot_handoff_seal.h"     /* the loader's OWN v26 CRC seal + SPCR layout check */

/* Production-shape buffer: real sizeof(struct boot_info) so the range
 * check exercises the same arithmetic boot_phase0() runs.  Aligned to
 * 16 bytes to guarantee the 8-byte alignment the validator requires. */

static void bi_zero(void)
{
    uint8_t *p = (uint8_t *)&TEST_BOOT_INFO;
    uint32_t i;
    for (i = 0; i < sizeof(TEST_BOOT_INFO); i++)
        p[i] = 0;
}

static void bi_fill_valid(void)
{
    bi_zero();
    TEST_BOOT_INFO.header.magic   = BOOT_INFO_MAGIC;
    TEST_BOOT_INFO.header.version = BOOT_INFO_VERSION;
    TEST_BOOT_INFO.header.size    = (uint16_t)sizeof(struct boot_info);
    TEST_BOOT_INFO.body_crc32c    = boot_info_compute_body_crc32c(&TEST_BOOT_INFO);
}

/* ---- boot_info_validate_addr() -------------------------------------- */

static void test_validate_addr_null(void)
{
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)0,
                                           sizeof(struct boot_info),
                                           (uintptr_t)-1),
                   BOOT_FATAL,
                   "NULL pointer rejected");
}

static void test_validate_addr_below_floor(void)
{
    /* 0x500 is above NULL but inside the BDA region -- rejected. */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)(uintptr_t)0x500,
                                           sizeof(struct boot_info),
                                           (uintptr_t)-1),
                   BOOT_FATAL,
                   "addr below 0x1000 floor rejected");
}

static void test_validate_addr_misaligned(void)
{
    /* 0x10001 is above floor but not 8-byte aligned. */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)(uintptr_t)0x10001,
                                           sizeof(struct boot_info),
                                           (uintptr_t)-1),
                   BOOT_FATAL,
                   "misaligned pointer rejected");
}

static void test_validate_addr_size_too_small(void)
{
    /* Caller passed a size smaller than the header -- impossible to
     * read magic/version/size from the buffer.  Rejected. */
    TEST_ASSERT_EQ(boot_info_validate_addr(&TEST_BOOT_INFO,
                                           sizeof(struct boot_info_header) - 1,
                                           (uintptr_t)-1),
                   BOOT_FATAL,
                   "size smaller than header rejected");
}

static void test_validate_addr_size_too_large(void)
{
    /* header.size is uint16_t so sizes above 65535 cannot round-trip. */
    TEST_ASSERT_EQ(boot_info_validate_addr(&TEST_BOOT_INFO,
                                           65536,
                                           (uintptr_t)-1),
                   BOOT_FATAL,
                   "size above uint16_t rejected");
}

static void test_validate_addr_wraparound(void)
{
    /* Near-top address with non-trivial size -- addr + size wraps. */
    uintptr_t near_top = (uintptr_t)-16;  /* 0xFFFFFFFFFFFFFFF0 */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)near_top,
                                           sizeof(struct boot_info),
                                           (uintptr_t)-1),
                   BOOT_FATAL,
                   "wraparound rejected");
}

static void test_validate_addr_over_max(void)
{
    /* 0x100000000 is exactly the 4 GiB bound used by boot_phase0().
     * addr + size > max rejects. */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)(uintptr_t)0x100000000ULL,
                                           sizeof(struct boot_info),
                                           BOOT_INFO_EARLY_MAP_END),
                   BOOT_FATAL,
                   "addr at max_addr rejected");
}

static void test_validate_addr_bound_straddle(void)
{
    /* Address below bound but [addr, addr+size) straddles the bound. */
    uintptr_t straddle = BOOT_INFO_EARLY_MAP_END - 16;  /* size > 16 */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)straddle,
                                           sizeof(struct boot_info),
                                           BOOT_INFO_EARLY_MAP_END),
                   BOOT_FATAL,
                   "range straddling max_addr rejected");
}

static void test_validate_addr_ok_early_map(void)
{
    /* The real handoff address with the early 4 GiB bound -- bound to the
     * macro so this stays the production case if the base ever moves. */
    bi_fill_valid();
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)(uintptr_t)BOOT_INFO_PHYS_ADDR,
                                           sizeof(struct boot_info),
                                           BOOT_INFO_EARLY_MAP_END),
                   BOOT_OK,
                   "valid handoff address accepted with early map bound");
}

static void test_validate_addr_ok_kernel_va(void)
{
    /* Static buffer lives at a kernel VA well above 4 GiB.  Must pass
     * when the caller uses the unbounded (uintptr_t)-1 max. */
    bi_fill_valid();
    TEST_ASSERT_EQ(boot_info_validate_addr(&TEST_BOOT_INFO,
                                           sizeof(struct boot_info),
                                           (uintptr_t)-1),
                   BOOT_OK,
                   "kernel VA static buffer accepted with UINTPTR_MAX bound");
}

static void test_validate_addr_min_addr_ok(void)
{
    /* Exact lower boundary: addr == BOOT_INFO_MIN_ADDR.  Bound to the macro,
     * not a copied literal, so the case keeps testing the floor if the floor
     * ever moves -- a hardcoded 0x1000 would silently become an interior
     * value and stop probing the boundary at all.
     * Catches regression of `<` to `<=` on the floor check. */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)(uintptr_t)BOOT_INFO_MIN_ADDR,
                                           sizeof(struct boot_info_header),
                                           BOOT_INFO_EARLY_MAP_END),
                   BOOT_OK,
                   "addr exactly at BOOT_INFO_MIN_ADDR floor accepted");
}

static void test_validate_addr_end_exactly_max_ok(void)
{
    /* Exact upper boundary: end == max_addr (inclusive range check).
     * Catches regression of `>` to `>=` on the bound check. */
    uintptr_t addr = (uintptr_t)(BOOT_INFO_EARLY_MAP_END - sizeof(struct boot_info));
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)addr,
                                           sizeof(struct boot_info),
                                           BOOT_INFO_EARLY_MAP_END),
                   BOOT_OK,
                   "range ending exactly at max_addr accepted");
}

static void test_validate_addr_size_uint16_max_ok(void)
{
    /* Exact uint16 upper boundary: size == 65535 (inclusive).  Pointer
     * is a 8-byte aligned literal -- the addr validator does not
     * dereference it, so an abstract address is fine. */
    TEST_ASSERT_EQ(boot_info_validate_addr((const void *)(uintptr_t)0x2000,
                                           65535,
                                           (uintptr_t)-1),
                   BOOT_OK,
                   "size exactly at 65535 accepted");
}

/* ---- boot_info_validate_header() ------------------------------------ */

static void test_validate_header_null(void)
{
    TEST_ASSERT_EQ(boot_info_validate_header((const struct boot_info_header *)0,
                                             sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "NULL header rejected");
}

static void test_validate_header_bad_magic(void)
{
    bi_fill_valid();
    TEST_BOOT_INFO.header.magic = 0xDEADBEEFu;
    TEST_ASSERT_EQ(boot_info_validate_header(&TEST_BOOT_INFO.header,
                                             sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "bad magic rejected");
}

static void test_validate_header_bad_version(void)
{
    bi_fill_valid();
    TEST_BOOT_INFO.header.version = (uint16_t)(BOOT_INFO_VERSION + 1);
    TEST_ASSERT_EQ(boot_info_validate_header(&TEST_BOOT_INFO.header,
                                             sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "wrong version rejected");
}

static void test_validate_header_bad_size(void)
{
    bi_fill_valid();
    TEST_BOOT_INFO.header.size = (uint16_t)(sizeof(struct boot_info) - 1);
    TEST_ASSERT_EQ(boot_info_validate_header(&TEST_BOOT_INFO.header,
                                             sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "wrong size rejected");
}

static void test_validate_header_ok(void)
{
    bi_fill_valid();
    TEST_ASSERT_EQ(boot_info_validate_header(&TEST_BOOT_INFO.header,
                                             sizeof(struct boot_info)),
                   BOOT_OK,
                   "fully valid header accepted");
}

/* ---- Combined boot_info_validate() ---------------------------------- */

static void test_validate_combined_null(void)
{
    TEST_ASSERT_EQ(boot_info_validate((const void *)0,
                                      sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "combined NULL rejected");
}

static void test_validate_combined_bad_magic(void)
{
    bi_fill_valid();
    TEST_BOOT_INFO.header.magic = 0u;
    TEST_ASSERT_EQ(boot_info_validate(&TEST_BOOT_INFO,
                                      sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "combined bad magic rejected");
}

static void test_validate_combined_ok(void)
{
    bi_fill_valid();
    TEST_ASSERT_EQ(boot_info_validate(&TEST_BOOT_INFO,
                                      sizeof(struct boot_info)),
                   BOOT_OK,
                   "combined valid buffer accepted");
}

static void test_validate_combined_misaligned_short_circuits(void)
{
    /* Misaligned synthetic pointer: combined validator MUST short-
     * circuit in the address phase and never read through the
     * (unmapped, un-allocated) pointer to touch header fields.  This
     * pins the contract that boot_info_validate() runs the address
     * phase first -- catches a refactor that reorders the phases. */
    TEST_ASSERT_EQ(boot_info_validate((const void *)(uintptr_t)0x10001,
                                      sizeof(struct boot_info)),
                   BOOT_FATAL,
                   "combined misaligned ptr rejected without header deref");
}

/* ============================================================================
 * parametric fuzz for boot_info_validate_addr.
 *
 * The discrete tests above pin every NAMED failure mode. This sweep
 * covers a pseudo-random space of (address, size) pairs and asserts
 * the invariants hold for every combination: rejected addresses stay
 * rejected, valid addresses stay accepted, and no combination
 * produces false-positive accept (important because the validator
 * feeds every downstream pointer consumer).
 *
 * Uses a simple xorshift RNG seeded from a compile-time constant so
 * the sweep is deterministic across runs but exercises variation a
 * one-shot test cannot. Budget: 256 iterations, O(N) per iteration,
 * well under one second on every platform.
 * ========================================================================= */

static uint64_t fuzz_rand_state = 0xC0FFEE1234567890ull;

static uint64_t fuzz_rand(void)
{
    uint64_t x = fuzz_rand_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    fuzz_rand_state = x;
    return x;
}

static void test_validate_addr_fuzz_sweep(void)
{
    /* Reset PRNG so re-runs are deterministic. */
    fuzz_rand_state = 0xC0FFEE1234567890ull;
    uint32_t rejected = 0;
    uint32_t accepted = 0;
    uint32_t iter;
    for (iter = 0u; iter < 256u; iter++) {
        uint64_t raw = fuzz_rand();
        /* Per-iteration class cycles through every documented reject
         * path plus a known-accept + a random case. class=2
         * (known-accept) is asserted as BOOT_OK per iteration so a
         * regression that rejects the valid space surfaces
         * immediately instead of blending into the aggregate
         * counter. */
        uintptr_t addr = (uintptr_t)(raw & 0xFFFFFFFFull);
        size_t sz = (size_t)((raw >> 32) & 0xFFFFull);
        uint32_t class_id = (uint32_t)(iter % 7u);
        /* Forced-reject flag: true if this class is known-rejected
         * (asserted below). Forced-accept flag: true if known-OK.
         * Non-forced class (6) is random; invariant check covers it. */
        int forced_reject = 0;
        int forced_accept = 0;
        switch (class_id) {
        case 0:
            /* Reject: NULL or below-floor. */
            addr = (iter & 0x4u) ? 0ull : 0x0800ull;
            sz   = sizeof(struct boot_info);
            forced_reject = 1;
            break;
        case 1:
            /* Reject: misaligned by 1 byte above the valid handoff base. */
            addr = BOOT_INFO_PHYS_ADDR + 1ull;
            sz   = sizeof(struct boot_info);
            forced_reject = 1;
            break;
        case 2:
            /* Accept: 8-byte aligned inside early map, size >=
             * sizeof(header), end within early-map ceiling. */
            addr = 0x20000ull + ((raw >> 48) & 0xFF0u);
            sz   = 16u + (size_t)((raw >> 56) & 0xFu) * 8u;
            if (sz < sizeof(struct boot_info_header))
                sz = sizeof(struct boot_info_header);
            forced_accept = 1;
            break;
        case 3:
            /* Reject: size > UINT16_MAX. boot_info_validate_addr
             * requires size fits uint16_t so the header-size field
             * can round-trip it. 65536 is the smallest overflow. */
            addr = 0x40000ull;
            sz   = 65536u + (size_t)((raw >> 48) & 0x3FFu);
            forced_reject = 1;
            break;
        case 4: {
            /* Reject: range wraparound. addr near UINT64_MAX with
             * size that makes start + size wrap past zero. */
            addr = (uintptr_t)((uint64_t)-8);
            sz   = 256u;
            forced_reject = 1;
            break;
        }
        case 5:
            /* Reject: addr beyond BOOT_INFO_EARLY_MAP_END. The caller
             * passes BOOT_INFO_EARLY_MAP_END as max_addr, so any
             * address at or above the 4 GiB ceiling must reject. */
            addr = (uintptr_t)(BOOT_INFO_EARLY_MAP_END +
                               ((raw >> 56) & 0xFF0u));
            sz   = sizeof(struct boot_info);
            forced_reject = 1;
            break;
        case 6:
            /* Random: let it land wherever, 8-byte aligned, size at
             * least sizeof(header). The invariant check below still
             * catches any floor/alignment/size violation the PRNG
             * produces. */
            addr &= ~(uintptr_t)7;
            if (sz < sizeof(struct boot_info_header))
                sz = sizeof(struct boot_info_header);
            break;
        }

        boot_result_t r = boot_info_validate_addr((const void *)addr, sz,
                                                   BOOT_INFO_EARLY_MAP_END);
        if (r == BOOT_OK)
            accepted++;
        else
            rejected++;

        /* Per-iteration assertion. forced_reject class MUST reject;
         * forced_accept class MUST accept; random class obeys the
         * documented invariants (floor / alignment / size). */
        if (forced_reject && r != BOOT_FATAL) {
            char fuzz_msg[160];
            snprintf(fuzz_msg, sizeof(fuzz_msg),
                     "fuzz[%u class=%u]: addr=0x%llx sz=%llu "
                     "returned %d (expected BOOT_FATAL)",
                     (unsigned int)iter, (unsigned int)class_id,
                     (unsigned long long)addr,
                     (unsigned long long)sz, (int)r);
            TEST_ASSERT_EQ((int)r, (int)BOOT_FATAL, fuzz_msg);
        }
        if (forced_accept && r != BOOT_OK) {
            char fuzz_msg[160];
            snprintf(fuzz_msg, sizeof(fuzz_msg),
                     "fuzz[%u class=2 known-good]: addr=0x%llx sz=%llu "
                     "returned %d (expected BOOT_OK)",
                     (unsigned int)iter,
                     (unsigned long long)addr,
                     (unsigned long long)sz, (int)r);
            TEST_ASSERT_EQ((int)r, (int)BOOT_OK, fuzz_msg);
        }
        if (!forced_reject && !forced_accept) {
            if ((addr < 0x1000ull ||
                 sz < sizeof(struct boot_info_header) ||
                 (addr & 7u) != 0u) && r != BOOT_FATAL) {
                char fuzz_msg[160];
                snprintf(fuzz_msg, sizeof(fuzz_msg),
                         "fuzz[%u random]: malformed addr=0x%llx sz=%llu "
                         "returned %d (expected BOOT_FATAL)",
                         (unsigned int)iter,
                         (unsigned long long)addr,
                         (unsigned long long)sz, (int)r);
                TEST_ASSERT_EQ((int)r, (int)BOOT_FATAL, fuzz_msg);
            }
        }
    }
    /* The sweep must exercise BOTH sides of the accept/reject line;
     * a bug that reject-all or accept-all would collapse one counter. */
    TEST_ASSERT_EQ((unsigned long)(accepted > 0u ? 1 : 0), (unsigned long)1,
                   "fuzz sweep exercised accept path");
    TEST_ASSERT_EQ((unsigned long)(rejected > 0u ? 1 : 0), (unsigned long)1,
                   "fuzz sweep exercised reject path");
}

/* Parametric fuzz for boot_info_validate_header: sweep every single-
 * byte perturbation of magic/version/size across a valid baseline.
 * 32 perturbations + 32 happy-paths prove the validator is sensitive
 * to each bit of the three header fields without being noisy on
 * otherwise-intact data. */
static void test_validate_header_fuzz_perturbations(void)
{
    struct boot_info_header good = {
        .magic   = BOOT_INFO_MAGIC,
        .version = BOOT_INFO_VERSION,
        .size    = (uint16_t)sizeof(struct boot_info),
    };
    /* Happy path is the baseline. */
    TEST_ASSERT_EQ(boot_info_validate_header(&good, sizeof(struct boot_info)),
                   BOOT_OK, "fuzz: unperturbed baseline accepts");

    /* Perturb each field in turn across a pseudo-random offset space.
     * Assert per iteration (not just the final count) so a false-accept
     * shows up with the exact perturbation in the log. */
    fuzz_rand_state = 0xDECAFBAD01020304ull;
    uint32_t iter;
    for (iter = 0u; iter < 32u; iter++) {
        struct boot_info_header bad = good;
        uint64_t r = fuzz_rand();
        const char *field_name;
        switch (iter & 0x3u) {
        case 0:
            bad.magic ^= (uint32_t)((r | 1u) & 0xFFFFFFFFu);  /* non-zero delta */
            field_name = "magic";
            break;
        case 1:
            bad.version = (uint16_t)(good.version + 1u + (uint16_t)(r & 0xFu));
            field_name = "version";
            break;
        case 2: {
            uint16_t delta = (uint16_t)((r & 0xFu) + 1u);
            bad.size = (uint16_t)(good.size + delta);
            field_name = "size";
            break;
        }
        case 3:
            bad.magic   = good.magic ^ (uint32_t)(1u << (r & 0x1Fu));
            bad.version = (uint16_t)(good.version + 1u);
            field_name = "magic+version";
            break;
        default:
            field_name = "?";
            break;
        }
        boot_result_t rv = boot_info_validate_header(&bad, sizeof(struct boot_info));
        if (rv != BOOT_FATAL) {
            char fuzz_msg[160];
            snprintf(fuzz_msg, sizeof(fuzz_msg),
                     "fuzz-hdr[%u] (%s perturbed): magic=0x%x version=%u "
                     "size=%u returned %d (expected BOOT_FATAL)",
                     (unsigned int)iter, field_name,
                     bad.magic, (unsigned int)bad.version,
                     (unsigned int)bad.size, (int)rv);
            TEST_ASSERT_EQ((int)rv, (int)BOOT_FATAL, fuzz_msg);
        }
    }
}

/* ============================================================================
 * -- Typed payload descriptor array validator
 *
 * Exercises boot_payload_validate() against the in-BSS TEST_BOOT_INFO with
 * synthetic descriptor layouts. All tests run on a zero-initialized
 * buffer (no fb, no rt_mmap, no USB DMA, no kernel-visible overlap)
 * except where a test explicitly populates one of those regions to
 * assert the overlap class. No live boot infrastructure touched.
 * ========================================================================= */

/* A payload region that is definitively outside every retained area the
 * validator inspects: above the 4 GiB early-map ceiling and far from
 * BOOT_INFO_PHYS_ADDR / framebuffer / USB DMA / any plausible rt_mmap.
 * Length fits inside a page so total recomputation is trivial. */
#define SAFE_PAYLOAD_START  0x1000000000ull  /* 64 GiB */
#define SAFE_PAYLOAD_LEN    0x1000ull        /* 4 KiB */

static void bi_payload_zero(void)
{
    /* Descriptor array + counts + total are within TEST_BOOT_INFO, already
     * cleared by bi_zero() / bi_fill_valid(). This helper documents the
     * intent at the test call site. */
    bi_fill_valid();
}

static void test_payload_empty_valid(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "empty payload array accepted");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK,
                   "empty payload array error=OK");
}

static void test_payload_count_out_of_range(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count = BOOT_PAYLOAD_MAX + 1;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "payload_count > BOOT_PAYLOAD_MAX rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_COUNT_OOR,
                   "err=COUNT_OOR");
}

static void test_payload_prefix_violated(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Occupied slot past payload_count (which is 0) */
    TEST_BOOT_INFO.payload_descriptors[3].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[3].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[3].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[3].length     = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "occupied slot past payload_count rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_PREFIX_VIOLATED,
                   "err=PREFIX_VIOLATED");
}

static void test_payload_range_wrap(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = (uint64_t)-0x100;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x200;  /* wraps past (uint64_t)-1 */

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "phys_start + length overflow rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_RANGE_WRAP,
                   "err=RANGE_WRAP");
}

static void test_payload_overlap_boot_info(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    /* Straddle the real handoff base, not a hand-copied literal: the case
     * must follow BOOT_INFO_PHYS_ADDR if it ever moves. */
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = BOOT_INFO_PHYS_ADDR + 0x10ull;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x100ull;
    TEST_BOOT_INFO.payload_total_bytes        = 0x100ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "overlap with boot_info rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERLAP_BOOT_INFO,
                   "err=OVERLAP_BOOT_INFO");
}

static void test_payload_overlap_framebuffer(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Stage a framebuffer at a known-safe physical address far from
     * BOOT_INFO_PHYS_ADDR; then place a payload that straddles it. */
    TEST_BOOT_INFO.fb_available               = 1;
    TEST_BOOT_INFO.fb.addr                    = 0xFD000000ull;
    TEST_BOOT_INFO.fb.pitch                   = 4 * 1280;
    TEST_BOOT_INFO.fb.width                   = 1280;
    TEST_BOOT_INFO.fb.height                  = 720;
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = 0xFD000000ull + 0x1000ull;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x1000ull;
    TEST_BOOT_INFO.payload_total_bytes        = 0x1000ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "overlap with framebuffer rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERLAP_FB,
                   "err=OVERLAP_FB");
}

static void test_payload_overlap_rt_mmap(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Stage one runtime memory region at a known-safe physical address
     * and place a payload that lands inside it. 4 KiB entry (num_pages=1). */
    TEST_BOOT_INFO.rt_mmap_count      = 1;
    TEST_BOOT_INFO.rt_mmap[0].phys_addr  = 0x80000000ull;
    TEST_BOOT_INFO.rt_mmap[0].num_pages  = 1;
    TEST_BOOT_INFO.rt_mmap[0].type       = 0;
    TEST_BOOT_INFO.rt_mmap[0].attribute  = 0;

    TEST_BOOT_INFO.payload_count      = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_TPM_EVENT_LOG;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = 0x80000100ull;  /* inside the 4 KiB page */
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x100ull;
    TEST_BOOT_INFO.payload_total_bytes        = 0x100ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "overlap with rt_mmap rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERLAP_RT_MMAP,
                   "err=OVERLAP_RT_MMAP");
}

static void test_payload_overlap_usb_dma(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.usb_controller.dma_page_count = 1;
    TEST_BOOT_INFO.usb_controller.dma_pages[0]   = 0x40000000ull;

    TEST_BOOT_INFO.payload_count      = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_USB_HANDOVER;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = 0x40000800ull;  /* within the 4 KiB page */
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x100ull;
    TEST_BOOT_INFO.payload_total_bytes        = 0x100ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "overlap with USB DMA page rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERLAP_USB_DMA,
                   "err=OVERLAP_USB_DMA");
}

static void test_payload_descriptor_overlap_exact_duplicate(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count                     = 2;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[1].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = 2ull * SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "exact-duplicate phys range rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_DESCRIPTOR_OVERLAP,
                   "err=DESCRIPTOR_OVERLAP");
}

static void test_payload_descriptor_overlap_partial(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* MODULE@X..X+0x2000; INITRD@X+0x1000..X+0x3000 -- second straddles
     * the upper half of first by 0x1000 bytes. Neither hits a retained
     * boot region (SAFE_PAYLOAD_START is 64 GiB, far from any). */
    TEST_BOOT_INFO.payload_count                     = 2;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x2000ull;
    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START + 0x1000ull;
    TEST_BOOT_INFO.payload_descriptors[1].length     = 0x2000ull;
    TEST_BOOT_INFO.payload_total_bytes               = 0x4000ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "partial-overlap phys ranges rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_DESCRIPTOR_OVERLAP,
                   "err=DESCRIPTOR_OVERLAP partial");
}

/* Codex 2026-04-30 H2 regression: REQUIRED warm-update descriptor with
 * a known continuation bit (positions 8..13) must NOT trigger the
 * payload-validator unknown-flags fatal -- the validator's REQUIRED +
 * unknown-flags mask is type-aware and accepts
 * BOOT_WARM_UPDATE_CONT_MASK_KNOWN bits in addition to
 * BOOT_PAYLOAD_FLAG_MASK_KNOWN for type =
 * BOOT_PAYLOAD_WARM_UPDATE_STATE descriptors. */
static void test_payload_warm_update_required_with_cont_accepted(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_WARM_UPDATE_STATE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID
                                                 | BOOT_PAYLOAD_FLAG_RESERVED
                                                 | BOOT_PAYLOAD_FLAG_REQUIRED
                                                 | BOOT_WARM_UPDATE_CONT_PAGE_TABLES;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "REQUIRED warm-update + known cont bit accepted (type-aware mask)");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK, "err=OK");
}

static void test_payload_warm_update_required_with_unknown_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_WARM_UPDATE_STATE;
    /* Bit 14: outside both BOOT_PAYLOAD_FLAG_MASK_KNOWN and
     * BOOT_WARM_UPDATE_CONT_MASK_KNOWN; must still trip the
     * REQUIRED+unknown-flags check. */
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID
                                                 | BOOT_PAYLOAD_FLAG_RESERVED
                                                 | BOOT_PAYLOAD_FLAG_REQUIRED
                                                 | (1u << 14);
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "REQUIRED warm-update + truly unknown bit still rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_UNKNOWN_FLAGS, "err=UNKNOWN_FLAGS");
}

static void test_payload_missing_valid_flag(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Occupied descriptor (type != NONE) with flags=0 (no FLAG_VALID).
     * Validator MUST reject before any downstream consumer sees it,
     * regardless of whether the range/alignment/overlap fields are
     * sound. This protects the FLAG_VALID gate from becoming
     * informational. */
    TEST_BOOT_INFO.payload_count                     = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = 0u;  /* missing FLAG_VALID */
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "occupied slot without FLAG_VALID rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_MISSING_VALID_FLAG,
                   "err=MISSING_VALID_FLAG");
}

static void test_payload_warm_update_cold_fallback_accepted(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Warm-update descriptor with NO FLAG_VALID and NO FLAG_RESERVED:
     * the documented cold-fallback shape from the warm-kernel-update
     * handoff contract. Validator MUST accept (boot_warm_update_consume
     * handles the cold-fallback decision later); halting here would
     * turn a soft fallback into a fatal halt. */
    TEST_BOOT_INFO.payload_count                     = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_WARM_UPDATE_STATE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = 0u;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "warm-update cold-fallback shape (no flags) accepted");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK,
                   "err=OK warm-update cold-fallback");
}

static void test_payload_warm_update_reserved_only_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Warm-update descriptor with FLAG_RESERVED but NOT FLAG_VALID:
     * this would tell PMM to reserve a range while telling consumers
     * to cold-fallback. Memory leak on cold boot. Validator MUST
     * reject as malformed; the cold-fallback exemption is only for
     * the no-flags shape. */
    TEST_BOOT_INFO.payload_count                     = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_WARM_UPDATE_STATE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_RESERVED;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "warm-update RESERVED-without-VALID rejected as malformed");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_MISSING_VALID_FLAG,
                   "err=MISSING_VALID_FLAG malformed warm-update");
}

static void test_payload_warm_update_checksummed_only_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Warm-update descriptor with FLAG_CHECKSUMMED but NOT FLAG_VALID:
     * the exemption only covers d->flags == 0 exactly. Any non-zero
     * flag bit without FLAG_VALID is producer drift, not a documented
     * cold-fallback case. */
    TEST_BOOT_INFO.payload_count                     = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_WARM_UPDATE_STATE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_CHECKSUMMED;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes               = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "warm-update CHECKSUMMED-without-VALID rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_MISSING_VALID_FLAG,
                   "err=MISSING_VALID_FLAG nonzero-flags-without-VALID");
}

static void test_payload_descriptor_overlap_adjacent_ok(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Adjacent (touching) ranges MUST NOT overlap: ranges_overlap uses
     * half-open [start, start+len) semantics so X+len == Y is allowed. */
    TEST_BOOT_INFO.payload_count                     = 2;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x1000ull;
    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START + 0x1000ull;
    TEST_BOOT_INFO.payload_descriptors[1].length     = 0x1000ull;
    TEST_BOOT_INFO.payload_total_bytes               = 0x2000ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "adjacent non-overlapping ranges accepted");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK,
                   "err=OK adjacent");
}

static void test_payload_bad_alignment(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_descriptors[0].alignment  = 3;  /* not a power of 2 */
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "non-power-of-two alignment rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_ALIGNMENT,
                   "err=ALIGNMENT");
}

static void test_payload_unknown_type_required_fatal(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = 0xDEADBEEF;  /* unknown */
    TEST_BOOT_INFO.payload_descriptors[0].flags      =
        BOOT_PAYLOAD_FLAG_VALID | BOOT_PAYLOAD_FLAG_REQUIRED;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "unknown type + REQUIRED aborts boot");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_UNKNOWN_REQUIRED,
                   "err=UNKNOWN_REQUIRED");
}

static void test_payload_unknown_type_optional_accepted(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    /* Unknown type, no REQUIRED flag -> forward-compat skip. Generic
     * checks (range, overlap) still pass because the payload lies in
     * the known-safe region. */
    TEST_BOOT_INFO.payload_descriptors[0].type       = 0xDEADBEEF;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "unknown type without REQUIRED is forward-compat skipped");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK,
                   "err=OK (optional unknown)");
}

static void test_payload_unknown_flags_required_fatal(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;  /* known type */
    /* REQUIRED set + an unknown bit (0x100) -> unknown-flags fatal. */
    TEST_BOOT_INFO.payload_descriptors[0].flags      =
        BOOT_PAYLOAD_FLAG_VALID | BOOT_PAYLOAD_FLAG_REQUIRED | 0x100u;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "unknown flag bits + REQUIRED aborts boot");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_UNKNOWN_FLAGS,
                   "err=UNKNOWN_FLAGS");
}

static void test_payload_total_mismatch(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN + 1ull;  /* lies */

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "payload_total_bytes disagreement rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_TOTAL_MISMATCH,
                   "err=TOTAL_MISMATCH");
}

static void test_payload_two_descriptors_ok(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 2;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_descriptors[0].alignment  = 4096;  /* valid power of 2 */

    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_RANDOM_SEED;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START + 0x100000ull;
    TEST_BOOT_INFO.payload_descriptors[1].length     = 0x40ull;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN + 0x40ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "two disjoint known-type payloads accepted");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK,
                   "err=OK");
}

static void test_payload_empty_slot_in_prefix(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Slot 0 populated, slot 1 empty, payload_count = 2. Producer
     * reserved slot 1 but deferred the payload (length == 0). This is
     * allowed by the contract and payload_total_bytes should include
     * only the populated slot's length. */
    TEST_BOOT_INFO.payload_count              = 2;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    /* Slot 1 stays zero (type=NONE, length=0) */
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "empty slot within packed prefix accepted");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK,
                   "err=OK (empty slot in prefix)");
}

static void test_payload_none_with_length_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* ABI contract: type=BOOT_PAYLOAD_NONE means empty slot. A descriptor
     * with type=NONE but non-zero length is ABI drift -- the old code path
     * treated it as occupied and silently validated it, but type-keyed
     * consumers would skip it entirely. Reject at the validator. */
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_NONE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "type=NONE with non-zero length rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_NONE_NOT_EMPTY,
                   "err=NONE_NOT_EMPTY");
}

static void test_payload_none_with_flags_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* type=NONE + length=0 but flags != 0 -- must still be rejected.
     * A lenient validator that only checked 'length != 0' would let this
     * pass as an empty slot while the flags carry unchecked metadata. */
    TEST_BOOT_INFO.payload_count                  = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type    = BOOT_PAYLOAD_NONE;
    TEST_BOOT_INFO.payload_descriptors[0].flags   = BOOT_PAYLOAD_FLAG_REQUIRED;
    /* all other fields stay zero */

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "type=NONE + length=0 + flags!=0 rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_NONE_NOT_EMPTY,
                   "err=NONE_NOT_EMPTY (flags smuggling)");
}

static void test_payload_none_past_prefix_with_phys_start_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Slot 0 inside packed prefix, slot 1 past payload_count with
     * type=NONE, length=0, but non-zero phys_start. The old loop
     * treated this as 'unoccupied, skip' -- the new loop rejects any
     * NONE slot that is not fully zeroed, regardless of position. */
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    /* Slot 1 past prefix -- type NONE + length 0 but phys_start set */
    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_NONE;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = 0xDEADBEEFull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "type=NONE past prefix with phys_start!=0 rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_NONE_NOT_EMPTY,
                   "err=NONE_NOT_EMPTY (past-prefix smuggling)");
}

static void test_payload_find_returns_nth_of_type(void)
{
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Three payloads: MODULE, INITRD, MODULE. boot_payload_find should
     * return index 0 of MODULE as slot 0, index 1 of MODULE as slot 2,
     * index 0 of INITRD as slot 1, and index 2 of MODULE (only 2 exist)
     * as NULL. This is the contract section 5 relies on. */
    TEST_BOOT_INFO.payload_count                     = 3;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x1000ull;

    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START + 0x10000ull;
    TEST_BOOT_INFO.payload_descriptors[1].length     = 0x2000ull;

    TEST_BOOT_INFO.payload_descriptors[2].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[2].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[2].phys_start = SAFE_PAYLOAD_START + 0x20000ull;
    TEST_BOOT_INFO.payload_descriptors[2].length     = 0x4000ull;

    TEST_BOOT_INFO.payload_total_bytes = 0x1000ull + 0x2000ull + 0x4000ull;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "three-descriptor fixture passes validator");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK, "validator err=OK");

    const struct boot_payload_desc *d;
    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_MODULE, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)1,
                   "find MODULE [0] non-NULL");
    TEST_ASSERT_EQ((unsigned long)d->phys_start,
                   (unsigned long)SAFE_PAYLOAD_START,
                   "find MODULE [0] -> slot 0 phys_start");

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_MODULE, 1);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)1,
                   "find MODULE [1] non-NULL");
    TEST_ASSERT_EQ((unsigned long)d->phys_start,
                   (unsigned long)(SAFE_PAYLOAD_START + 0x20000ull),
                   "find MODULE [1] -> slot 2 phys_start");

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_INITRD, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)1,
                   "find INITRD [0] non-NULL");
    TEST_ASSERT_EQ((unsigned long)d->length,
                   (unsigned long)0x2000ull,
                   "find INITRD [0] -> slot 1 length");

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_MODULE, 2);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "find MODULE [2] NULL (only 2 exist)");

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_RECOVERY_IMAGE, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "find RECOVERY_IMAGE [0] NULL (none in fixture)");
}

static void test_payload_find_skips_retired_descriptors(void)
{
    const struct boot_payload_desc *d;

    bi_payload_zero();
    /* Two RANDOM_SEED descriptors. Retiring slot 0 (consumer clears
     * FLAG_VALID after wipe/free) must make it undiscoverable, and the
     * surviving descriptor must pop into occurrence 0 -- the contract
     * boot_seed_consume's find(type, 0) retire loop relies on. */
    TEST_BOOT_INFO.payload_count                     = 2;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_RANDOM_SEED;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x1000ull;
    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_RANDOM_SEED;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START + 0x10000ull;
    TEST_BOOT_INFO.payload_descriptors[1].length     = 0x1000ull;
    TEST_BOOT_INFO.payload_total_bytes               = 0x2000ull;

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_RANDOM_SEED, 1);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)1,
                   "both seed descriptors discoverable pre-retire");

    TEST_BOOT_INFO.payload_descriptors[0].flags &=
        ~(uint32_t)BOOT_PAYLOAD_FLAG_VALID;

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_RANDOM_SEED, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)1,
                   "survivor pops into occurrence 0");
    TEST_ASSERT_EQ((unsigned long)d->phys_start,
                   (unsigned long)(SAFE_PAYLOAD_START + 0x10000ull),
                   "occurrence 0 is the still-valid slot 1");

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_RANDOM_SEED, 1);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "retired descriptor is not rediscoverable");

    TEST_BOOT_INFO.payload_descriptors[1].flags &=
        ~(uint32_t)BOOT_PAYLOAD_FLAG_VALID;
    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_RANDOM_SEED, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "all retired -> find returns NULL (loop terminates)");
}

static void test_payload_find_rejects_null_info_and_none_type(void)
{
    const struct boot_payload_desc *d;

    d = boot_payload_find((const struct boot_info *)0, BOOT_PAYLOAD_MODULE, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "find(NULL, MODULE, 0) returns NULL");

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x1000ull;
    TEST_BOOT_INFO.payload_total_bytes        = 0x1000ull;

    /* NONE is the empty-slot sentinel -- looking it up is always NULL. */
    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_NONE, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "find(info, NONE, 0) returns NULL");
}

static void test_payload_find_rejects_out_of_range_count(void)
{
    const struct boot_payload_desc *d;

    bi_payload_zero();
    /* Synthesize a count past BOOT_PAYLOAD_MAX. A real bootloader could
     * not get past the validator with this, but boot_payload_find must
     * still defend against a caller that skipped validation. */
    TEST_BOOT_INFO.payload_count = BOOT_PAYLOAD_MAX + 1;
    /* slot 0 has a real descriptor; find() must refuse to walk anyway */
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = 0x1000ull;

    d = boot_payload_find(&TEST_BOOT_INFO, BOOT_PAYLOAD_MODULE, 0);
    TEST_ASSERT_EQ((unsigned long)(d != (void *)0 ? 1 : 0), (unsigned long)0,
                   "find rejects payload_count > BOOT_PAYLOAD_MAX");
}

static void test_payload_desc_size_pin(void)
{
    /* Guard against any accidental change to boot_payload_desc layout.
     * 48 bytes is the ABI-pinned size; the mirror + manifest + kernel
     * all depend on it. */
    TEST_ASSERT_EQ((unsigned long)sizeof(struct boot_payload_desc),
                   (unsigned long)48,
                   "boot_payload_desc is 48 bytes (ABI pin)");
}

static void test_payload_phys_unaligned_vs_required_alignment(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    /* alignment = 4096 is a valid power of 2, but phys_start is not
     * 4 KiB-aligned -- the descriptor lies about its alignment. */
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START + 1ull;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_descriptors[0].alignment  = 4096;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "power-of-two alignment with unaligned phys_start rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_ALIGNMENT,
                   "err=ALIGNMENT (phys_start not a multiple of alignment)");
}

static void test_payload_aggregate_total_wrap(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    TEST_BOOT_INFO.payload_count              = 2;

    /* Two individually-valid descriptors whose lengths sum past
     * UINT64_MAX. Each length passes the per-descriptor overflow
     * check; the aggregate would wrap if they were ever summed. Note:
     * after the pairwise descriptor-overlap check landed, two ranges
     * each spanning >= UINT64_MAX/2 bytes cannot avoid overlapping in
     * the 64-bit physical address space (it is mathematically
     * impossible to fit two disjoint ranges of that size in u64), so
     * the validator now rejects via DESCRIPTOR_OVERLAP before reaching
     * the aggregate-wrap accumulator. The accumulator check remains as
     * defense in depth for any future code path that bypasses the
     * pairwise loop, but the user-visible failure for this fixture
     * is the overlap rejection. */
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = ((uint64_t)-1) / 2ull;

    TEST_BOOT_INFO.payload_descriptors[1].type       = BOOT_PAYLOAD_INITRD;
    TEST_BOOT_INFO.payload_descriptors[1].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[1].phys_start = SAFE_PAYLOAD_START + 0x1000000000000ull;
    TEST_BOOT_INFO.payload_descriptors[1].length     = ((uint64_t)-1) / 2ull + 4ull;

    TEST_BOOT_INFO.payload_total_bytes        = 0;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "aggregate sum overflow rejected (now via pairwise overlap)");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_DESCRIPTOR_OVERLAP,
                   "err=DESCRIPTOR_OVERLAP (overlap fires before aggregate wrap)");
}

static void test_payload_retained_rt_mmap_wrap_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Stage a malformed rt_mmap entry whose end-address wraps past
     * UINT64_MAX. Without the range_end_overflows() guard the payload
     * would compare against a wrapped interval and could be
     * falsely-reported as disjoint. */
    TEST_BOOT_INFO.rt_mmap_count         = 1;
    TEST_BOOT_INFO.rt_mmap[0].phys_addr  = ((uint64_t)-1) - 0x1000ull;
    TEST_BOOT_INFO.rt_mmap[0].num_pages  = 16;  /* 64 KiB -- wraps */
    TEST_BOOT_INFO.rt_mmap[0].type       = 0;

    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "rt_mmap range whose end wraps UINT64_MAX rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERLAP_RT_MMAP,
                   "err=OVERLAP_RT_MMAP (retained-region wrap)");
}

static void test_payload_overflow_truncated_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Producer reports it had MORE payloads than fit: the prefix
     * (count=1, one valid descriptor, total matches) is internally
     * consistent, but payload_overflow=1 flags dropped payloads.'s
     * contract refuses the handoff so a consumer can never silently
     * treat a truncated set as complete. */
    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_overflow           = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "payload_overflow=1 rejects the entire handoff");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERFLOW_TRUNCATED,
                   "err=OVERFLOW_TRUNCATED");
}

/* ============================================================================
 * -- Implicit-publisher capacity (section 27)
 *
 * These call the LOADER'S OWN arbitration, not a re-implementation of it:
 * `include/boot/boot_implicit_payload.h` is the same header
 * `src/boot/uefi/bootx64.c` includes, and `BOOT_PAYLOAD_STAGE_MAX_FOR` is the
 * same macro that sizes its staging table. That is the whole point of testing
 * it from here. A test that only fed the validator a hand-built 32-descriptor
 * array would pass just as happily with the reservation still at
 * BOOT_PAYLOAD_MAX - 1, the yield still hardcoded, and the entropy seed still
 * being dropped at the boundary -- it would assert that a correct table is
 * correct, which was never in doubt.
 *
 * What is NOT reachable from here: the loader's call sites and its descriptor
 * copy, which live in bootx64.c and cannot be linked into the kernel test
 * binary. Those are covered by the build (the static assertions below have
 * bootloader-side twins) and by the boot smoke matrix.
 * ========================================================================= */

/* The reservation is arithmetic, so assert it as arithmetic. If a publisher is
 * added to the list without room for it, this fails at COMPILE time on the
 * kernel side as well as the loader side. */
_Static_assert(BOOT_PAYLOAD_STAGE_MAX_FOR(BOOT_PAYLOAD_MAX) + BOOT_IMPLICIT_PAYLOAD_COUNT
                   == BOOT_PAYLOAD_MAX,
               "staging bound plus implicit reservation must exactly fill the descriptor table");
_Static_assert(BOOT_PAYLOAD_STAGE_MAX_FOR(BOOT_PAYLOAD_MAX) > 0,
               "implicit reservation must leave room for at least one boot.conf payload");
/* The shared list spells its payload types as literals because the kernel enum
 * and the UEFI mirror declare the same constants differently, and it asks each
 * includer to pin its own side. `bootx64.c` pins the mirror; these pin the
 * kernel. Without them `include/kernel/boot_info.h` could renumber either
 * enumerator and still build, leaving the loader publishing 7 and 10 while
 * kernel consumers searched for the drifted value. The generated ABI manifest
 * does not cover enum VALUES -- that is section 26's deferred surface -- so a
 * compile-time pin on each side is the guard that exists today. */
_Static_assert(BOOT_PAYLOAD_RANDOM_SEED == 7u,
               "implicit-payload list literal 7 must stay BOOT_PAYLOAD_RANDOM_SEED");
_Static_assert(BOOT_PAYLOAD_HEADLESS_AUTHZ == 10u,
               "implicit-payload list literal 10 must stay BOOT_PAYLOAD_HEADLESS_AUTHZ");

/* Table-driven so the whole matrix costs one loop rather than one call site and
 * one message string per case. The kernel test image sits within a page of the
 * user base, so a per-case assertion spelled out longhand is a real constraint
 * here, not a style preference. */
struct implicit_index_case { uint32_t type; int want; const char *what; };
struct implicit_claim_case { uint32_t type; unsigned int count; unsigned int max;
                             unsigned int mask_in; int want; const char *what; };

static void test_implicit_reservation_covers_every_publisher(void)
{
    static const struct implicit_index_case cases[] = {
        { BOOT_PAYLOAD_RANDOM_SEED,     0, "seed"    },
        { BOOT_PAYLOAD_HEADLESS_AUTHZ,  1, "authz"   },
        /* boot.conf payloads are bounded by staging, not by the reservation. */
        { BOOT_PAYLOAD_MODULE,         -1, "module"  },
        { BOOT_PAYLOAD_INITRD,         -1, "initrd"  },
        /* Named by the old reservation comment, but neither has a producer that
         * writes a descriptor, so reserving for them would cost live slots to
         * protect code that does not exist. */
        { BOOT_PAYLOAD_TPM_EVENT_LOG,  -1, "tpm"   },
        { BOOT_PAYLOAD_USB_HANDOVER,   -1, "usb"       },
    };
    unsigned int i;

    /* The defect this section closes, as arithmetic: the reservation was 1
     * while there were 2 implicit publishers, so one lost its slot at the
     * boundary. Reserving fewer slots than publishers IS the bug. */
    TEST_ASSERT_EQ((int)(BOOT_PAYLOAD_MAX - BOOT_PAYLOAD_STAGE_MAX_FOR(BOOT_PAYLOAD_MAX)),
                   (int)BOOT_IMPLICIT_PAYLOAD_COUNT, "reserved==pub");
    TEST_ASSERT_EQ((int)BOOT_IMPLICIT_PAYLOAD_COUNT, 2, "count 2");

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        TEST_ASSERT_EQ(boot_implicit_payload_index(cases[i].type), cases[i].want,
                       cases[i].what);
    }
    /* The refusal path prints both strings without a NULL check, including for a
     * type that is not in the list. Checked once each rather than inside the
     * loop above: these are inline comparison chains, and the kernel test image
     * sits within a page of the user base. */
    TEST_ASSERT(boot_implicit_payload_label(BOOT_PAYLOAD_RANDOM_SEED)[0] != '\0', "label");
    TEST_ASSERT(boot_implicit_payload_degradation(BOOT_PAYLOAD_MODULE)[0] != '\0', "degr");
}

static void test_implicit_claim_serves_both_in_either_order(void)
{
    unsigned int mask;
    unsigned int count;
    unsigned int order;
    static const uint32_t seq[2][2] = {
        { BOOT_PAYLOAD_HEADLESS_AUTHZ, BOOT_PAYLOAD_RANDOM_SEED },
        { BOOT_PAYLOAD_RANDOM_SEED, BOOT_PAYLOAD_HEADLESS_AUTHZ },
    };

    /* boot.conf has filled staging to its bound. Both publishers must still get
     * a slot -- exactly the case that used to drop one -- and the outcome must
     * not depend on which call site runs first, which is what it used to depend
     * on. The mask starts with an unrelated high bit set: a claim that ASSIGNED
     * instead of OR-ing would still return OK twice, so the bit checks below are
     * what make this ordering prove anything. */
    for (order = 0; order < 2; order++) {
        mask  = 0x80000000u;
        count = (unsigned int)BOOT_PAYLOAD_STAGE_MAX_FOR(BOOT_PAYLOAD_MAX);
        TEST_ASSERT_EQ((int)boot_implicit_payload_claim(seq[order][0], count,
                           BOOT_PAYLOAD_MAX, &mask), (int)BOOT_IMPLICIT_CLAIM_OK, "1st ok");
        count++;
        TEST_ASSERT_EQ((int)boot_implicit_payload_claim(seq[order][1], count,
                           BOOT_PAYLOAD_MAX, &mask), (int)BOOT_IMPLICIT_CLAIM_OK, "2nd ok");
        count++;
        TEST_ASSERT_EQ((int)count, (int)BOOT_PAYLOAD_MAX, "exact fill");
        TEST_ASSERT_EQ((int)(mask & 0x80000000u), (int)0x80000000u, "hi bit kept");
        TEST_ASSERT_EQ((int)(mask & 0x3u), 3, "bits accum");
        /* Re-offering either publisher must now be refused. An assigning claim
         * would have erased the first bit and admitted a duplicate descriptor. */
        TEST_ASSERT_EQ((int)boot_implicit_payload_claim(seq[order][0], count,
                           BOOT_PAYLOAD_MAX, &mask), (int)BOOT_IMPLICIT_CLAIM_DUPLICATE, "re1 dup");
        TEST_ASSERT_EQ((int)boot_implicit_payload_claim(seq[order][1], count,
                           BOOT_PAYLOAD_MAX, &mask), (int)BOOT_IMPLICIT_CLAIM_DUPLICATE, "re2 dup");
    }
}

static void test_implicit_claim_refusals(void)
{
    static const struct implicit_claim_case cases[] = {
        /* A publisher reached twice would eat its sibling's guaranteed slot. */
        { BOOT_PAYLOAD_RANDOM_SEED,    1u, BOOT_PAYLOAD_MAX, 0x1u,
          BOOT_IMPLICIT_CLAIM_DUPLICATE,     "dup" },
        /* The sibling is unaffected by that refusal. */
        { BOOT_PAYLOAD_HEADLESS_AUTHZ, 1u, BOOT_PAYLOAD_MAX, 0x1u,
          BOOT_IMPLICIT_CLAIM_OK,            "sib ok" },
        { BOOT_PAYLOAD_MODULE,         0u, BOOT_PAYLOAD_MAX, 0u,
          BOOT_IMPLICIT_CLAIM_NOT_IMPLICIT,  "explicit" },
        { BOOT_PAYLOAD_RANDOM_SEED,    BOOT_PAYLOAD_MAX, BOOT_PAYLOAD_MAX, 0u,
          BOOT_IMPLICIT_CLAIM_TABLE_FULL,    "full" },
        /* ABOVE the bound, not merely at it. The guard is `>=`; weakening it to
         * `==` passes the case above and then hands the commit a count it uses
         * directly as a descriptor index -- an out-of-bounds write at boot. */
        { BOOT_PAYLOAD_RANDOM_SEED,    BOOT_PAYLOAD_MAX + 1u, BOOT_PAYLOAD_MAX, 0u,
          BOOT_IMPLICIT_CLAIM_TABLE_FULL,    "over-full" },
        /* Zero capacity admits nothing, so a guard accidentally conditioned on a
         * nonzero payload_max is caught here. */
        { BOOT_PAYLOAD_RANDOM_SEED,    0u, 0u, 0u,
          BOOT_IMPLICIT_CLAIM_TABLE_FULL,    "zero cap" },
    };
    unsigned int i;
    unsigned int mask;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mask = cases[i].mask_in;
        TEST_ASSERT_EQ((int)boot_implicit_payload_claim(cases[i].type, cases[i].count,
                           cases[i].max, &mask), cases[i].want, cases[i].what);
        if (cases[i].want != (int)BOOT_IMPLICIT_CLAIM_OK) {
            TEST_ASSERT_EQ((int)mask, (int)cases[i].mask_in, "mask intact");
        }
    }

    mask = 0u;
    TEST_ASSERT_EQ((int)boot_implicit_payload_claim(BOOT_PAYLOAD_RANDOM_SEED, 0u,
                       BOOT_PAYLOAD_MAX, (unsigned int *)0),
                   (int)BOOT_IMPLICIT_CLAIM_NULL_STATE, "null mask");
}

static void test_payload_table_exactly_full_with_both_implicit(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;
    uint32_t i;
    uint32_t stage_max = (uint32_t)BOOT_PAYLOAD_STAGE_MAX_FOR(BOOT_PAYLOAD_MAX);
    uint64_t total = (uint64_t)BOOT_PAYLOAD_MAX * SAFE_PAYLOAD_LEN;
    struct boot_payload_desc d;
    static const uint32_t implicit_types[2] = {
        BOOT_PAYLOAD_HEADLESS_AUTHZ, BOOT_PAYLOAD_RANDOM_SEED
    };
    int saw[2] = { 0, 0 };

    bi_payload_zero();

    /* Staging filled to its bound. These stand in for load_staged_payloads,
     * which is not this section's surface. */
    for (i = 0; i < stage_max; i++) {
        TEST_BOOT_INFO.payload_descriptors[i].type       = BOOT_PAYLOAD_MODULE;
        TEST_BOOT_INFO.payload_descriptors[i].flags      = BOOT_PAYLOAD_FLAG_VALID;
        TEST_BOOT_INFO.payload_descriptors[i].phys_start = SAFE_PAYLOAD_START +
                                                       ((uint64_t)i * SAFE_PAYLOAD_LEN);
        TEST_BOOT_INFO.payload_descriptors[i].length     = SAFE_PAYLOAD_LEN;
    }
    TEST_BOOT_INFO.payload_count       = stage_max;
    TEST_BOOT_INFO.payload_total_bytes = (uint64_t)stage_max * SAFE_PAYLOAD_LEN;

    /* Both implicit publishers go in through the SAME macro bootx64.c commits
     * with, so a wrong index or a dropped counter update fails HERE rather than
     * only at boot. That is the difference between testing the production
     * transaction and hand-building a table that was already correct. */
    for (i = 0; i < 2; i++) {
        uint32_t at = stage_max + i;
        memset(&d, 0, sizeof(d));
        d.type       = implicit_types[i];
        d.flags      = BOOT_PAYLOAD_FLAG_VALID;
        d.phys_start = SAFE_PAYLOAD_START + ((uint64_t)at * SAFE_PAYLOAD_LEN);
        d.length     = SAFE_PAYLOAD_LEN;
        BOOT_IMPLICIT_PAYLOAD_COMMIT(&TEST_BOOT_INFO, &d);
        TEST_ASSERT_EQ((int)TEST_BOOT_INFO.payload_count, (int)(at + 1), "count+1");
        TEST_ASSERT_EQ((int)TEST_BOOT_INFO.payload_descriptors[at].type, (int)implicit_types[i],
                       "idx ok");
    }
    TEST_ASSERT_EQ((int)(TEST_BOOT_INFO.payload_total_bytes == total), 1,
                   "total ok");

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_OK,
                   "full table ok");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OK, "no payload error");

    for (i = 0; i < BOOT_PAYLOAD_MAX; i++) {
        if (TEST_BOOT_INFO.payload_descriptors[i].type == BOOT_PAYLOAD_HEADLESS_AUTHZ) { saw[0] = 1; }
        if (TEST_BOOT_INFO.payload_descriptors[i].type == BOOT_PAYLOAD_RANDOM_SEED)    { saw[1] = 1; }
    }
    TEST_ASSERT_EQ(saw[0], 1, "authz kept");
    TEST_ASSERT_EQ(saw[1], 1, "seed kept");
}

static void test_payload_retained_fb_wrap_rejected(void)
{
    TEST_KLOG_SUPPRESS("boot");
    enum boot_payload_error err = BOOT_PAYLOAD_ERR_OK;

    bi_payload_zero();
    /* Framebuffer whose declared size wraps past UINT64_MAX. The
     * pitch*height multiplication guard rejects insane dimensions; the
     * range_end_overflows() check rejects fb_addr near UINT64_MAX. */
    TEST_BOOT_INFO.fb_available               = 1;
    TEST_BOOT_INFO.fb.addr                    = ((uint64_t)-1) - 0x100ull;
    TEST_BOOT_INFO.fb.pitch                   = 4 * 1024;
    TEST_BOOT_INFO.fb.width                   = 1024;
    TEST_BOOT_INFO.fb.height                  = 16;

    TEST_BOOT_INFO.payload_count              = 1;
    TEST_BOOT_INFO.payload_descriptors[0].type       = BOOT_PAYLOAD_MODULE;
    TEST_BOOT_INFO.payload_descriptors[0].flags      = BOOT_PAYLOAD_FLAG_VALID;
    TEST_BOOT_INFO.payload_descriptors[0].phys_start = SAFE_PAYLOAD_START;
    TEST_BOOT_INFO.payload_descriptors[0].length     = SAFE_PAYLOAD_LEN;
    TEST_BOOT_INFO.payload_total_bytes        = SAFE_PAYLOAD_LEN;

    TEST_ASSERT_EQ(boot_payload_validate(&TEST_BOOT_INFO, &err), BOOT_FATAL,
                   "framebuffer range whose end wraps UINT64_MAX rejected");
    TEST_ASSERT_EQ((int)err, (int)BOOT_PAYLOAD_ERR_OVERLAP_FB,
                   "err=OVERLAP_FB (fb retained-region wrap)");
}

/* ---- Bootloader build identity (boot_loader_identity) -------------- */

/* Layout pin: struct boot_loader_identity must be exactly 64 bytes
 * with offsets 0/20/28/52 (packed). The header carries _Static_assert
 * for these but a runtime test catches malformed builds where the
 * static assert was somehow bypassed (e.g., a future packed-attribute
 * regression that the compiler accepts). */
static void test_boot_loader_identity_layout_pinned(void)
{
    TEST_ASSERT_EQ((unsigned long)sizeof(struct boot_loader_identity),
                   64UL, "boot_loader_identity sizeof == 64");
    TEST_ASSERT_EQ((unsigned long)__builtin_offsetof(
                       struct boot_loader_identity, git_sha),
                   0UL, "git_sha at offset 0");
    TEST_ASSERT_EQ((unsigned long)__builtin_offsetof(
                       struct boot_loader_identity, build_unix_time),
                   20UL, "build_unix_time at offset 20");
    TEST_ASSERT_EQ((unsigned long)__builtin_offsetof(
                       struct boot_loader_identity, build_label),
                   28UL, "build_label at offset 28");
    TEST_ASSERT_EQ((unsigned long)__builtin_offsetof(
                       struct boot_loader_identity, _pad),
                   52UL, "_pad at offset 52");
}

/* Tail-field pin: the LAST appended field group must end at
 * sizeof(struct boot_info) -- inserting a field in the middle would
 * shift all subsequent offsets and silently break ABI back-compat.
 * v16 (local boot device path detail) is the current tail; v15
 * (extended boot-variable capability surface) was the prior tail;
 * v14 (UKI signed-payload addresses) before that; before v14,
 * loader_identity was. When the next ABI bump appends new fields,
 * update both the offset and the field name here so the tail-pin
 * test continues to enforce the end-of-struct invariant. */
static void test_boot_info_v20_tail(void)
{
    /* _audit_pad is the last field in the v20 tail block. v20 appended
     * the policy audit surface (audit_degraded + sticky_present +
     * sticky_recovery_trigger + sticky_watchdog_rollback_request +
     * sticky_last_outcome + sticky_audit_degraded_last_boot +
     * sticky_last_event_code + sticky_last_boot_seq +
     * sticky_consumed_trigger_seq + _audit_pad) after the v19 boot
     * policy selection ABI. The compiler adds up to 7 bytes of
     * trailing padding to round the struct to an 8-byte alignment
     * boundary. The tail invariant is therefore end-of-_audit_pad +
     * <=7-byte tail-pad == struct size. The pinned struct size
     * catches accidental drift in either direction.
     *
     * History: v22 pinned 28528 with _ab_meta_pad as tail; v19 pinned
     * 28488 with rejected_entry_overflow as tail; v18 pinned 24056 with
     * degraded_trust_flags as tail; v17 pinned an earlier size with
     * boot_media_role* as tail. v23 pinned 28664 with _gop_handle_pad
     * as tail (multi-GPU GOP handle array). v24 appended the
     * loader-owned kernel boot stack (kstack_base + kstack_size +
     * kstack_guard_size). v25 appended the previous boot's crash log.
     * v26 appended body_crc32c and _body_crc_pad at the tail. */
    uint64_t off = (uint64_t)__builtin_offsetof(
        struct boot_info, _body_crc_pad);
    uint64_t end = off + (uint64_t)sizeof(
        ((struct boot_info *)0)->_body_crc_pad);
    TEST_ASSERT_EQ((uint64_t)(sizeof(struct boot_info) == end), 1u,
                   "_body_crc_pad must be the v26 tail field with zero unnamed padding");
    TEST_ASSERT_EQ((uint64_t)sizeof(struct boot_info), (uint64_t)28704u,
                   "v26 struct size pinned at 28704 bytes "
                   "(body_crc32c + _body_crc_pad appended to the v25 tail)");
}

/* loader_identity is no longer the tail (v14 appended UKI payload
 * fields after it), but its offset must remain stable: it sits
 * exactly between the v13 ESP integrity fields and the v14 tail
 * block. Stale-bootloader detection still hinges on the all-zero
 * git_sha[] sentinel at this offset. */
static void test_boot_info_loader_identity_offset_stable(void)
{
    uint64_t off = (uint64_t)__builtin_offsetof(
        struct boot_info, loader_identity);
    TEST_ASSERT_EQ(off, (uint64_t)23760,
                   "loader_identity must stay at offset 23760 "
                   "(v13 layout pinned; v14 fields append after it)");
}

/* Zero-default sentinel: a brand-new struct boot_info (or one
 * populated by a stale bootloader) must have all-zero git_sha[],
 * which is the "loader did not populate" signal consumers check.
 * A real SHA-1 cannot be all-zero (collision-resistant; even
 * git's empty-tree hash 4b825... is nonzero), so zero is a safe
 * sentinel. */
/* sec6 producer-valid gate: the kernel VPD must render detailed A/B status
 * ONLY when the bootloader published the snapshot. The dangerous case is an
 * older same-version (v22) bootloader that sets ab_meta_lba but leaves
 * ab_status_valid zero -- rendering that as a healthy zero-state would mask a
 * real rollback. ab_boot_status_published() is the gate. */
static void test_ab_status_published_gate(void)
{
    TEST_ASSERT_EQ((uint64_t)ab_boot_status_published(0), 0UL,
                   "no marker (non-A/B disk, or an older loader that left it "
                   "zero) -> not published (no synthesized healthy zero-state)");
    TEST_ASSERT_EQ((uint64_t)ab_boot_status_published(0x01), 0UL,
                   "wrong marker value -> not published");
    TEST_ASSERT_EQ((uint64_t)ab_boot_status_published(AB_STATUS_VALID_MAGIC),
                   1UL, "marker set -> published, with or without a writable "
                   "extent (an uncounted Slot B rollback still renders)");
}

static void test_boot_loader_identity_zero_default(void)
{
    struct boot_info bi;
    uint32_t i;
    for (i = 0; i < sizeof(bi); i++)
        ((uint8_t *)&bi)[i] = 0;
    int sha_zero = 1;
    for (i = 0; i < 20; i++) {
        if (bi.loader_identity.git_sha[i] != 0) {
            sha_zero = 0;
            break;
        }
    }
    TEST_ASSERT_EQ((unsigned long)sha_zero, 1UL,
                   "zero-init boot_info has all-zero git_sha "
                   "(loader-did-not-populate sentinel)");
    TEST_ASSERT_EQ((uint64_t)bi.loader_identity.build_unix_time,
                   (uint64_t)0,
                   "zero-init build_unix_time == 0");
    TEST_ASSERT_EQ((uint64_t)bi.loader_identity.build_label[0],
                   (uint64_t)0,
                   "zero-init build_label[0] == NUL");
}

/* ---- Post-EBS dwell deadline & load_kernel reason-code tests ---- */

struct mock_dwell_env {
    unsigned long long tsc;
    unsigned long long step_ticks;
    unsigned long long tsc_per_sec;         /* 0 = frozen RTC (constant second) */
    unsigned long long subsec_offset_ticks; /* initial fractional-second offset */
    unsigned long long base_sec;
    int fail_after_calls;                   /* 0 = never fail */
    int gettime_calls;
};

static unsigned long long mock_dwell_rdtsc(void *ctx)
{
    struct mock_dwell_env *e = (struct mock_dwell_env *)ctx;
    return e->tsc;
}

static void mock_dwell_pause(void *ctx)
{
    struct mock_dwell_env *e = (struct mock_dwell_env *)ctx;
    e->tsc += e->step_ticks;
}

static int mock_dwell_gettime(void *ctx, unsigned long long *out_sec)
{
    struct mock_dwell_env *e = (struct mock_dwell_env *)ctx;
    e->gettime_calls++;
    if (e->fail_after_calls > 0 && e->gettime_calls >= e->fail_after_calls)
        return -1;
    if (e->tsc_per_sec == 0ULL) {
        *out_sec = e->base_sec;
    } else {
        *out_sec = e->base_sec + ((e->tsc + e->subsec_offset_ticks) / e->tsc_per_sec);
    }
    return 0;
}

/* The CMOS decoder: the 12-hour PM flag is taken before the hour is decoded,
 * so 12 AM is 00, 12 PM is 12 and 1 PM is 13 in both BCD and binary; a
 * 24-hour reading passes through; an out-of-range 12-hour value is refused. */
/* The SPCR UART clock (revision 3+, offset 88) drives the divisor; an older
 * or short table, or a 0 clock, means the standard 1.8432 MHz. */
/* A UART whose THRE stays clear for `busy` LSR reads. */
static unsigned int uart_fake_read(void *ctx, unsigned int reg)
{
    struct uart_fake { unsigned long busy; unsigned int msr; } *f = ctx;
    (void)reg;
    if (f->busy) {
        f->busy--;
        return 0u;
    }
    return 0x60u;
}

static void test_spcr_uart_clock_divisor(void)
{
    unsigned char t[96];
    memset(t, 0, sizeof t);
    t[8] = 3u;                                       /* revision 3 */
    t[76] = 0x00; t[77] = 0x1B; t[78] = 0xB7; t[79] = 0x00;  /* 0x00B71B00 = 12,000,000 Hz */
    TEST_ASSERT_EQ((uint64_t)boot_spcr_uart_clock(t, 80u), 12000000u,
                   "an 80-byte revision 3 table reports its UART clock at offset 76");
    TEST_ASSERT_EQ((uint64_t)boot_spcr_uart_clock(t, 79u), (uint64_t)BOOT_SPCR_UART_CLOCK_UNKNOWN,
                   "a table too short for the clock field gives no clock");
    TEST_ASSERT_EQ((uint64_t)boot_spcr_uart_clock((const unsigned char *)0, 0u),
                   (uint64_t)BOOT_SPCR_STD_UART_CLOCK, "a probed UART with no table uses the standard clock");
    t[8] = 4u;
    t[88] = 'N'; t[89] = 'S'; t[90] = '0'; t[91] = 0;  /* revision 4 namespace text */
    TEST_ASSERT_EQ((uint64_t)boot_spcr_uart_clock(t, 96u), 12000000u,
                   "revision 4: the clock is still offset 76, never the namespace bytes at 88");
    t[8] = 2u;
    TEST_ASSERT_EQ((uint64_t)boot_spcr_uart_clock(t, 96u), (uint64_t)BOOT_SPCR_UART_CLOCK_UNKNOWN,
                   "revision 2 has no clock field, so its UART clock is unknown");
    TEST_ASSERT_EQ((uint64_t)boot_spcr_precise_baud(t, 96u), 0u, "revision 2 has no precise baud rate");
    t[8] = 3u; t[76] = t[77] = t[78] = t[79] = 0u;
    TEST_ASSERT_EQ((uint64_t)boot_spcr_uart_clock(t, 96u), (uint64_t)BOOT_SPCR_UART_CLOCK_UNKNOWN,
                   "a 0 clock in a revision 3 table is indeterminate");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(BOOT_SPCR_UART_CLOCK_UNKNOWN, 115200u), 0u,
                   "an indeterminate clock keeps the firmware divisor, even with a baud given");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(BOOT_SPCR_STD_UART_CLOCK, 115200u), 1u,
                   "1.8432 MHz at 115200 is divisor 1");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(BOOT_SPCR_STD_UART_CLOCK, 9600u), 12u,
                   "1.8432 MHz at 9600 is divisor 12");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(48000000u, 115200u), 26u, "48 MHz at 115200 is divisor 26");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(20000000u, 115200u), 11u,
                   "20 MHz at 115200 is divisor 11 (1.4% slow), not the truncated 10 (8.5% fast)");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(48000000u, 0u), 0u, "baud 0 keeps the firmware divisor");
    TEST_ASSERT_EQ((uint64_t)boot_uart_divisor(1000u, 115200u), 1u, "a divisor below 1 clamps to 1");

    /* An unknown clock keeps a divisor the firmware programmed (8: a 14.7456
     * MHz UART at 115200), and programs the standard clock's only when the
     * latch is unprogrammed. */
    TEST_ASSERT_EQ((uint64_t)boot_uart_pick_divisor(BOOT_SPCR_UART_CLOCK_UNKNOWN, 115200u, 8u), 0u,
                   "an unknown clock keeps the firmware's divisor");
    TEST_ASSERT_EQ((uint64_t)boot_uart_pick_divisor(BOOT_SPCR_UART_CLOCK_UNKNOWN, 115200u, 0u), 1u,
                   "an unknown clock over an unprogrammed latch uses the standard clock");
    TEST_ASSERT_EQ((uint64_t)boot_uart_pick_divisor(48000000u, 115200u, 8u), 26u,
                   "a known clock programs its own divisor");
    TEST_ASSERT_EQ((uint64_t)boot_uart_pick_divisor(48000000u, 0u, 8u), 0u, "baud 0 keeps the divisor");

    /* Revision 4: the precise baud rate at offset 80. */
    memset(t, 0, sizeof t);
    t[8] = 4u;
    t[76] = 0x00; t[77] = 0x1B; t[78] = 0xB7; t[79] = 0x00;  /* 12 MHz */
    t[80] = 0x60; t[81] = 0xE3; t[82] = 0x16; t[83] = 0x00;  /* 0x0016E360 = 1,500,000 baud */
    TEST_ASSERT_EQ((uint64_t)boot_spcr_precise_baud(t, 84u), 1500000u, "revision 4 gives its precise baud rate");
    TEST_ASSERT_EQ((uint64_t)boot_spcr_precise_baud(t, 83u), 0u, "a table too short for it gives none");
    t[8] = 3u;
    TEST_ASSERT_EQ((uint64_t)boot_spcr_precise_baud(t, 84u), 0u, "revision 3 has no precise baud rate");

    t[8] = 4u; t[80] = 25u; t[81] = t[82] = t[83] = 0u;      /* 25 baud: 1.8432 MHz / 16 / 4608 */
    TEST_ASSERT_EQ((uint64_t)boot_spcr_precise_baud(t, 84u), 25u, "a slow precise rate is kept exactly");

    /* The transmit gate: a UART busy for longer than one budget is believed
     * dead, gets one look a byte, and is used again once it drains. */
    {
        struct uart_fake { unsigned long busy; unsigned int msr; } f = { 150000ul, 0x10u };
        unsigned char dead = 0u;
        TEST_ASSERT_EQ(boot_uart_tx_gate(uart_fake_read, &f, 100000ul, &dead), 0,
                       "a transmitter busy past the budget is not written");
        TEST_ASSERT_EQ((uint64_t)dead, 1u, "and is believed dead");
        TEST_ASSERT_EQ((uint64_t)f.busy, 50000u, "after exactly one budget of looks");
        TEST_ASSERT_EQ(boot_uart_tx_gate(uart_fake_read, &f, 100000ul, &dead), 0,
                       "a dead transmitter gets one look");
        TEST_ASSERT_EQ((uint64_t)f.busy, 49999u, "only one");
        f.busy = 0ul;
        TEST_ASSERT_EQ(boot_uart_tx_gate(uart_fake_read, &f, 100000ul, &dead), 1,
                       "a transmitter that drained is used again");
        TEST_ASSERT_EQ((uint64_t)dead, 0u, "and is alive");
        /* The trampoline gets the port after the last loader wait expired:
         * the timeout is transient, and the trampoline waits on its own. */
        TEST_ASSERT_EQ((uint64_t)boot_handoff_serial_port(1, 1, 0x3F8u),
                       (uint64_t)(0x3F8u | BOOT_HANDOFF_PORT_STALLED),
                       "a timed-out UART still reaches the trampoline, marked stalled");
        TEST_ASSERT_EQ((uint64_t)boot_handoff_serial_port(1, 0, 0x2F8u), 0x2F8u,
                       "a ready UART reaches the trampoline");
        TEST_ASSERT_EQ((uint64_t)boot_handoff_serial_port(0, 0, 0x3F8u), 0u,
                       "an unconfigured UART is 0");
    }

    /* The write sequence: DLAB is cleared before IER, so a firmware that left
     * DLAB set never has its divisor high byte overwritten by the IER write. */
    {
        unsigned char off[8], val[8];
        unsigned int n = boot_uart_init_writes(0u, off, val), k, dlab = 1u, touched = 0u;
        TEST_ASSERT_EQ((uint64_t)off[0], 3u, "the first write is LCR");
        TEST_ASSERT_EQ((uint64_t)(val[0] & BOOT_UART_LCR_DLAB), 0u, "and it clears DLAB");
        for (k = 0; k < n; k++) {
            if (off[k] == 3u)
                dlab = (val[k] & BOOT_UART_LCR_DLAB) ? 1u : 0u;
            else if (dlab && (off[k] == 0u || off[k] == 1u))
                touched++;
        }
        TEST_ASSERT_EQ((uint64_t)touched, 0u, "divisor 0: the latch is never written");
        n = boot_uart_init_writes(26u, off, val);
        TEST_ASSERT_EQ((uint64_t)n, 8u, "a divisor adds the DLAB window");
        TEST_ASSERT_EQ((uint64_t)off[1], 1u, "IER is written second, with DLAB clear");
        TEST_ASSERT_EQ((uint64_t)val[3], 26u, "the low byte is the divisor's");
        TEST_ASSERT_EQ((uint64_t)off[5], 3u, "and DLAB is cleared after the latch");
    }
}

/* A scripted CMOS: each full register pass (started by the seconds read)
 * returns the next raw snapshot from `passes`; status A returns `uip`. */
struct rtc_script {
    const struct rtc_raw *passes;
    unsigned int npasses;
    unsigned int pass;      /* index of the pass being read */
    int started;
    uint8_t uip;
};

static uint8_t rtc_script_read(void *ctx, uint8_t reg)
{
    struct rtc_script *sc = (struct rtc_script *)ctx;
    const struct rtc_raw *r;
    if (reg == 0x0A)
        return sc->uip;
    if (reg == 0x00) {
        if (sc->started)
            sc->pass++;
        sc->started = 1;
    }
    r = &sc->passes[sc->pass < sc->npasses ? sc->pass : sc->npasses - 1u];
    switch (reg) {
    case 0x00: return r->second;
    case 0x02: return r->minute;
    case 0x04: return r->hour;
    case 0x06: return r->weekday;
    case 0x07: return r->day;
    case 0x08: return r->month;
    case 0x09: return r->year;
    case 0x0B: return r->status_b;
    case 0x32: return r->century;
    default:   return 0xFF;
    }
}

/* A rollover between register reads is retried and the stable pair wins; a
 * stuck update flag and pairs that never agree both fail the read. */
static void test_rtc_snapshot_coherent(void)
{
    /* 24-hour BCD. Pass 0 straddles midnight (old seconds/minutes, new hour
     * and date); passes 1 and 2 are the settled 2026-12-02 00:00:00. */
    const struct rtc_raw roll[3] = {
        { .second = 0x59, .minute = 0x59, .hour = 0x00, .weekday = 4, .day = 0x02, .month = 0x12,
          .year = 0x26, .century = 0x20, .status_b = 0x02 },
        { .second = 0x00, .minute = 0x00, .hour = 0x00, .weekday = 4, .day = 0x02, .month = 0x12,
          .year = 0x26, .century = 0x20, .status_b = 0x02 },
        { .second = 0x00, .minute = 0x00, .hour = 0x00, .weekday = 4, .day = 0x02, .month = 0x12,
          .year = 0x26, .century = 0x20, .status_b = 0x02 },
    };
    struct rtc_script sc = { roll, 3u, 0u, 0, 0x00 };
    struct rtc_raw out = { 0 };
    struct rtc_time t;
    TEST_ASSERT_EQ(rtc_snapshot(rtc_script_read, &sc, 0x32, &out), 1,
                   "a rollover pair is retried, then the stable pair is accepted");
    TEST_ASSERT_EQ(rtc_decode_raw(&out, 1, &t), 1, "the accepted snapshot decodes");
    TEST_ASSERT_EQ((uint64_t)t.minute, 0u, "the accepted time is the settled 00:00, not 00:59");
    TEST_ASSERT_EQ((uint64_t)t.day, 2u, "on the new date");

    struct rtc_script stuck = { roll + 1, 2u, 0u, 0, 0x80 };
    TEST_ASSERT_EQ(rtc_snapshot(rtc_script_read, &stuck, 0x32, &out), 0,
                   "an update flag that never clears fails the read");
    TEST_ASSERT_EQ(stuck.started, 0, "and no time register is read under it");

    struct rtc_raw drift[9];
    for (unsigned int k = 0; k < 9u; k++) {
        drift[k] = roll[1];
        drift[k].second = (uint8_t)k;   /* every pass differs */
    }
    struct rtc_script never = { drift, 9u, 0u, 0, 0x00 };
    TEST_ASSERT_EQ(rtc_snapshot(rtc_script_read, &never, 0x32, &out), 0,
                   "pairs that never agree fail the read after the bounded tries");
}

static void test_rtc_decode_twelve_hour(void)
{
    struct rtc_time t;
    /* BCD (status B bit 2 clear), 12-hour (bit 1 clear). 2026-12-02. */
    struct rtc_raw r = { .second = 0x30, .minute = 0x15, .hour = 0x12, .weekday = 4,
                         .day = 0x02, .month = 0x12, .year = 0x26, .century = 0x20, .status_b = 0x00 };
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 1, "BCD 12 AM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 0u, "BCD 12 AM is hour 0");
    r.hour = 0x92;   /* 12 PM */
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 1, "BCD 12 PM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 12u, "BCD 12 PM is hour 12");
    r.hour = 0x81;   /* 1 PM */
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 1, "BCD 1 PM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 13u, "BCD 1 PM is hour 13, the PM bit survives the BCD mask");
    TEST_ASSERT_EQ((uint64_t)t.year, 2026u, "the century register gives 2026");
    r.hour = 0x89;   /* 9 PM */
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 1, "BCD 9 PM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 21u, "BCD 9 PM is hour 21");
    r.hour = 0x13;   /* 13 is not a 12-hour value */
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 0, "an out-of-range 12-hour value is refused");

    /* Binary (bit 2 set), 12-hour. */
    struct rtc_raw b = { .second = 30, .minute = 15, .hour = 12, .weekday = 4,
                         .day = 2, .month = 12, .year = 26, .century = 20, .status_b = 0x04 };
    TEST_ASSERT_EQ(rtc_decode_raw(&b, 1, &t), 1, "binary 12 AM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 0u, "binary 12 AM is hour 0");
    b.hour = 0x80 | 12;
    TEST_ASSERT_EQ(rtc_decode_raw(&b, 1, &t), 1, "binary 12 PM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 12u, "binary 12 PM is hour 12, not 0");
    b.hour = 0x80 | 1;
    TEST_ASSERT_EQ(rtc_decode_raw(&b, 1, &t), 1, "binary 1 PM decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 13u, "binary 1 PM is hour 13");

    /* 24-hour BCD passes through. */
    r.status_b = 0x02;
    r.hour = 0x23;
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 1, "BCD 24-hour decodes");
    TEST_ASSERT_EQ((uint64_t)t.hour, 23u, "BCD 24-hour 23 is hour 23");
    /* Malformed registers are refused, not decoded into a plausible date. */
    r.hour = 0x80;
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 0, "24-hour mode: a set hour bit 7 is invalid, not midnight");
    r.hour = 0x10;
    r.month = 0x0A;
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 0, "BCD month 0x0A is not October");
    r.month = 0x12;
    r.minute = 0x1A;
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 0, "BCD minute 0x1A is not 20");
    r.minute = 0x15;
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 1, "the repaired snapshot decodes");
    r.status_b = 0x82;
    TEST_ASSERT_EQ(rtc_decode_raw(&r, 1, &t), 0, "status B SET (updates inhibited) is a frozen clock, refused");
}

/* The loader's post-EBS dwell reads no firmware clock and takes the
 * calibrated rate as measured: an accurate rate gives the full nominal dwell,
 * and a 4x Stall overrun (2 GHz CPU, 8 GHz estimate) only lengthens it to a
 * finite deadline. */
static void test_post_ebs_dwell_tsc_only_stall_rate(void)
{
    struct mock_dwell_env env;
    int rc;

    /* An accurate Stall sample on a real 2 GHz TSC: the dwell lasts its full
     * nominal 10 s plus the 2 s slack, never less. */
    __builtin_memset(&env, 0, sizeof(env));
    env.step_ticks = 200000000ULL;  /* 100 ms per pause on a real 2 GHz TSC */
    rc = boot_post_ebs_dwell_run((boot_dwell_gettime_fn)0, mock_dwell_rdtsc, mock_dwell_pause,
                                 &env, 2000000000ULL, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_FALLBACK_DONE, "the TSC-only dwell ends on its deadline");
    TEST_ASSERT_EQ(env.gettime_calls, 0, "no firmware clock is read");
    TEST_ASSERT(env.tsc >= 2000000000ULL * 10ULL && env.tsc < 2000000000ULL * 10ULL + 400000000ULL,
                "an accurate rate gives 10 s on the real clock, no RTC slack without an RTC");

    /* A 4x Stall overrun (8 GHz estimate on the same CPU): longer, still finite. */
    __builtin_memset(&env, 0, sizeof(env));
    env.step_ticks = 200000000ULL;
    rc = boot_post_ebs_dwell_run((boot_dwell_gettime_fn)0, mock_dwell_rdtsc, mock_dwell_pause,
                                 &env, 8000000000ULL, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_FALLBACK_DONE, "an inflated rate still ends on its deadline");
    TEST_ASSERT(env.tsc >= 8000000000ULL * 10ULL && env.tsc < 8000000000ULL * 10ULL + 400000000ULL,
                "a 4x overrun bounds the dwell at 40 s on the real clock");

    /* A low but valid 100 MHz rate keeps its own deadline, not the fallback. */
    TEST_ASSERT_EQ(boot_post_ebs_dwell_deadline_ticks(100000000ULL, 10ULL), 100000000ULL * 12ULL,
                   "a 100 MHz rate gives a 12 s deadline, not the 60e9-tick fallback");
}

static void test_post_ebs_dwell_constant_gettime_and_healthy_clock(void)
{
    const unsigned long long freq_3ghz = 3000000000ULL;
    struct mock_dwell_env env;
    int rc;

    /* Case 1: frozen RTC (constant, successful GetTime) at 3 GHz must still
     * exit via BOOT_DWELL_TSC_DEADLINE at 12s (36B ticks) and reach reset. */
    env.tsc = 0ULL;
    env.step_ticks = 300000000ULL; /* 100 ms per pause */
    env.tsc_per_sec = 0ULL;        /* constant second */
    env.subsec_offset_ticks = 0ULL;
    env.base_sec = 1000ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, freq_3ghz, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_TSC_DEADLINE,
                   "constant GetTime exits via independent TSC deadline");
    TEST_ASSERT(env.tsc >= freq_3ghz * 12ULL,
                "constant GetTime reaches 12s calibrated TSC deadline");
    TEST_ASSERT(env.gettime_calls > 1,
                "dwell polled GetTime before deadline expired");

    /* Case 2: healthy 3 GHz clock advancing 1s per 3B ticks must complete the
     * full 10s wall-clock dwell via BOOT_DWELL_WALL_OK (never cut short). */
    env.tsc = 0ULL;
    env.step_ticks = 300000000ULL;
    env.tsc_per_sec = freq_3ghz;
    env.subsec_offset_ticks = 0ULL;
    env.base_sec = 1000ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, freq_3ghz, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_WALL_OK,
                   "healthy 3 GHz clock completes full 10s wall-clock dwell");
    TEST_ASSERT_EQ(env.tsc, freq_3ghz * 10ULL,
                   "healthy 3 GHz clock exits at 10s, not prematurely");

    /* Case 3: healthy 3 GHz clock starting at 12:00:00.95 (just before an RTC
     * second boundary). At 9.1s GetTime already reads s0 + 10, so the dwell
     * must wait until calibrated min_ticks (10.0s) also elapses. */
    env.tsc = 0ULL;
    env.step_ticks = 300000000ULL;         /* 100 ms per pause */
    env.tsc_per_sec = freq_3ghz;
    env.subsec_offset_ticks = 2850000000ULL; /* +0.95 s */
    env.base_sec = 43200ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, freq_3ghz, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_WALL_OK,
                   "subsecond-offset 3 GHz clock exits via WALL_OK");
    TEST_ASSERT(env.tsc >= freq_3ghz * 10ULL,
                "subsecond-offset 3 GHz clock does not exit early at 9.1s");

    /* Case 4: uncalibrated tsc_freq=0 with frozen RTC uses conservative 60B
     * tick fallback and still exits cleanly. */
    env.tsc = 0ULL;
    env.step_ticks = 300000000ULL;
    env.tsc_per_sec = 0ULL;
    env.subsec_offset_ticks = 0ULL;
    env.base_sec = 1000ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, 0ULL, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_TSC_DEADLINE,
                   "uncalibrated frozen RTC exits via fallback TSC deadline");
    TEST_ASSERT(env.tsc >= BOOT_POST_EBS_FALLBACK_DEADLINE,
                "uncalibrated fallback reaches 60B ticks");

    /* Case 5: uncalibrated tsc_freq=0 with healthy offset RTC starting at
     * 12:00:00.95 must require one extra whole-second transition (sn >= s0+11)
     * so it does not exit early at 9.1s. */
    env.tsc = 0ULL;
    env.step_ticks = 300000000ULL;           /* 100 ms per pause at 3 GHz */
    env.tsc_per_sec = freq_3ghz;
    env.subsec_offset_ticks = 2850000000ULL; /* +0.95 s */
    env.base_sec = 43200ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, 0ULL, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_WALL_OK,
                   "uncalibrated offset 3 GHz clock exits via WALL_OK");
    TEST_ASSERT(env.tsc >= freq_3ghz * 10ULL,
                "uncalibrated offset 3 GHz clock does not exit early at 9.1s");

    /* Case 6: GetTime error mid-dwell finishes only the remaining TSC budget
     * instead of adding a second full spin on top. */
    env.tsc = 0ULL;
    env.step_ticks = 300000000ULL;
    env.tsc_per_sec = freq_3ghz;
    env.subsec_offset_ticks = 0ULL;
    env.base_sec = 1000ULL;
    env.fail_after_calls = 5;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, freq_3ghz, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_FALLBACK_DONE,
                   "mid-dwell GetTime error completes via remaining TSC budget");
    TEST_ASSERT_EQ(env.tsc, freq_3ghz * 12ULL,
                   "fallback does not exceed total 12s deadline");

    /* Case 7: an inflated calibration. UEFI Stall guarantees only a minimum
     * delay, so an overrunning Stall(1000) sample can report 8 GHz on a 2 GHz
     * CPU. A healthy RTC must still end the dwell on wall time: before the
     * wall_secs + 1 exit it waited for 80B ticks of min_ticks, 40 real
     * seconds. */
    env.tsc = 0ULL;
    env.step_ticks = 200000000ULL;  /* 100 ms per pause at the real 2 GHz */
    env.tsc_per_sec = 2000000000ULL;
    env.subsec_offset_ticks = 0ULL;
    env.base_sec = 1000ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, 8000000000ULL, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_WALL_OK,
                   "an inflated calibration still ends on the healthy RTC");
    TEST_ASSERT(env.tsc >= 2000000000ULL * 10ULL,
                "an inflated calibration never ends the dwell before 10 real seconds");
    TEST_ASSERT(env.tsc <= 2000000000ULL * 12ULL,
                "an inflated calibration ends the dwell within 12 real seconds, not 40");

    /* Case 6: a TSC that stops, with GetTime working: the dwell returns so
     * the caller still reaches ResetSystem, rather than spinning forever. */
    env.tsc = 5000ULL;
    env.step_ticks = 0ULL;
    env.tsc_per_sec = 0ULL;
    env.subsec_offset_ticks = 0ULL;
    env.base_sec = 1000ULL;
    env.fail_after_calls = 0;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, freq_3ghz, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_TSC_STALLED, "a stopped TSC with working GetTime ends the dwell");

    /* Case 7: a stopped TSC and a failing GetTime: the remaining-budget spin
     * ends the same way. */
    env.tsc = 5000ULL;
    env.fail_after_calls = 1;
    env.gettime_calls = 0;
    rc = boot_post_ebs_dwell_run(mock_dwell_gettime, mock_dwell_rdtsc,
                                 mock_dwell_pause, &env, freq_3ghz, 10ULL);
    TEST_ASSERT_EQ(rc, (int)BOOT_DWELL_TSC_STALLED, "a stopped TSC with failed GetTime ends the dwell");
}

/* Child-record fixture for boot_parent_resolve: rec[i] is the child record i
 * names (or -1 for an unreadable record), counting the queries. */
static long s_parent_rec[8];
static unsigned long s_parent_calls;
static int test_parent_has(void *ctx, unsigned long i, const void *child)
{
    (void)ctx;
    s_parent_calls++;
    if (s_parent_rec[i] < 0)
        return -1;
    return (const void *)(uintptr_t)(unsigned long)s_parent_rec[i] == child ? 1 : 0;
}

static void test_boot_parent_resolve(void)
{
    static const void *const parents[4] = {
        (const void *)0x100, (const void *)0x200, (const void *)0x300, (const void *)0x400
    };
    const void *child = (const void *)0x77;
    unsigned long idx = 99;

    s_parent_rec[0] = 0; s_parent_rec[1] = 0x77; s_parent_rec[2] = 0; s_parent_rec[3] = 0;
    s_parent_calls = 0;
    TEST_ASSERT_EQ(boot_parent_resolve(4, parents, test_parent_has, (void *)0, child, &idx),
                   BOOT_PARENT_FOUND, "one record names the child");
    TEST_ASSERT_EQ((uint64_t)idx, 1ULL, "and that record's handle is the parent");
    TEST_ASSERT_EQ((uint64_t)s_parent_calls, 4ULL, "each record is asked once");
    s_parent_rec[3] = 0x77;
    TEST_ASSERT_EQ(boot_parent_resolve(4, parents, test_parent_has, (void *)0, child, &idx),
                   BOOT_PARENT_AMBIGUOUS, "two parents are ambiguous");
    s_parent_rec[3] = -1;
    TEST_ASSERT_EQ(boot_parent_resolve(4, parents, test_parent_has, (void *)0, child, &idx),
                   BOOT_PARENT_UNKNOWN, "an unreadable record beside a match leaves it unproven");
    s_parent_rec[1] = 0; s_parent_rec[3] = 0;
    TEST_ASSERT_EQ(boot_parent_resolve(4, parents, test_parent_has, (void *)0, child, &idx),
                   BOOT_PARENT_NONE, "no record names it");
    s_parent_calls = 0;
    TEST_ASSERT_EQ(boot_parent_resolve(4, parents, test_parent_has, (void *)0, parents[2], &idx),
                   BOOT_PARENT_NONE, "a handle is never its own parent");
    TEST_ASSERT_EQ((uint64_t)s_parent_calls, 3ULL, "and its own record is not asked");
}

/* GetMemoryMap sizing and result check (the loader's get_memory_map). */
static void test_mmap_fetch_sizing_and_result(void)
{
    /* Sizing uses the probe's byte count alone: a probe that left the
     * descriptor stride unwritten still gets a buffer. */
    TEST_ASSERT_EQ(boot_mmap_capacity(4800ULL), 4800ULL + BOOT_MMAP_FETCH_SLACK,
                   "a size-only probe still sizes the buffer");
    TEST_ASSERT_EQ(boot_mmap_capacity(0ULL), 0ULL, "a zero-byte probe is refused");
    /* The headroom holds at the largest stride: a 1024-byte stride whose map
     * gains the loader's 80 split descriptors keeps eight spare for the
     * ExitBootServices retry (a 4096-byte slack left four and halted). */
    TEST_ASSERT_EQ(boot_mmap_headroom_ok(1024ULL, 100ULL * 1024ULL + 80ULL * 1024ULL,
                                         boot_mmap_capacity(100ULL * 1024ULL)), 1,
                   "a 1024-byte stride keeps eight spare after the loader's splits");
    TEST_ASSERT_EQ(boot_mmap_headroom_ok(4096ULL, 10ULL * 4096ULL + 80ULL * 4096ULL,
                                         boot_mmap_capacity(10ULL * 4096ULL)), 1,
                   "and so does the largest stride accepted");
    TEST_ASSERT_EQ(boot_mmap_capacity(~0ULL), 0ULL, "headroom that would overflow is refused");

    TEST_ASSERT_EQ(boot_mmap_fetch_ok(48ULL, 48ULL * 100ULL, 48ULL * 100ULL + 1024ULL), 1,
                   "a whole number of 48-byte descriptors inside the buffer passes");
    TEST_ASSERT_EQ(boot_mmap_fetch_ok(48ULL, 48ULL * 130ULL, 48ULL * 100ULL + 1024ULL), 0,
                   "a stride-aligned size past the allocation is refused");
    TEST_ASSERT_EQ(boot_mmap_fetch_ok(48ULL, 48ULL * 100ULL + 8ULL, 8000ULL), 0,
                   "a partial trailing descriptor is refused");
    TEST_ASSERT_EQ(boot_mmap_fetch_ok(0ULL, 4800ULL, 8000ULL), 0, "an unwritten stride is refused");
    TEST_ASSERT_EQ(boot_mmap_fetch_ok(32ULL, 3200ULL, 8000ULL), 0,
                   "a stride below sizeof(EFI_MEMORY_DESCRIPTOR) is refused");
    TEST_ASSERT_EQ(boot_mmap_fetch_ok(8192ULL, 8192ULL, 9000ULL), 0, "a stride above a page is refused");
    TEST_ASSERT_EQ(boot_mmap_fetch_ok(48ULL, 0ULL, 8000ULL), 0, "an empty map is refused");

    /* Before ExitBootServices the map must leave room for 8 more descriptors. */
    TEST_ASSERT_EQ(boot_mmap_headroom_ok(48ULL, 4800ULL, 4800ULL + 8ULL * 48ULL), 1,
                   "eight spare descriptors are enough headroom");
    TEST_ASSERT_EQ(boot_mmap_headroom_ok(48ULL, 4800ULL, 4800ULL + 7ULL * 48ULL + 47ULL), 0,
                   "a just-full buffer (under eight spare) is grown before the first attempt");
    TEST_ASSERT_EQ(boot_mmap_headroom_ok(0ULL, 4800ULL, 9000ULL), 0, "an unwritten stride has no headroom");
    TEST_ASSERT_EQ(boot_mmap_headroom_ok(48ULL, 9000ULL, 4800ULL), 0, "a map past its buffer has no headroom");

}

/* A PM timer and TSC the calibration reads in turn: the TSC advances
 * `tsc_step` per read, the PM counter follows the true rate, and one read can
 * be delayed (an SMI) or the counter stopped. */
struct mock_pm_env {
    unsigned long long tsc;
    unsigned long long tsc_step;
    unsigned long long true_hz;
    unsigned int pm_base;
    int stopped;
    unsigned int reads;
    unsigned int delay_at_read;            /* 0 = none */
    unsigned long long delay_ticks;
    unsigned int still_from, still_to;     /* reads between which the TSC stands still, time not */
    unsigned long long lost;
    unsigned int pm_still_from, pm_still_to;   /* the same for the PM timer */
    unsigned long long pm_lost;
};

static unsigned long long mock_pm_tsc(void *ctx)
{
    struct mock_pm_env *e = (struct mock_pm_env *)ctx;
    e->reads++;
    if (e->delay_at_read != 0u && e->reads == e->delay_at_read)
        e->tsc += e->delay_ticks;
    e->tsc += e->tsc_step;
    if (e->reads >= e->still_from && e->reads < e->still_to)
        e->lost += e->tsc_step;
    if (e->reads >= e->pm_still_from && e->reads < e->pm_still_to)
        e->pm_lost += e->tsc_step;
    return e->tsc - e->lost;
}

static unsigned int mock_pm_read(void *ctx)
{
    struct mock_pm_env *e = (struct mock_pm_env *)ctx;
    if (e->stopped)
        return e->pm_base;
    return e->pm_base + (unsigned int)((e->tsc - e->pm_lost) * BOOT_PM_TIMER_HZ / e->true_hz);
}

static void mock_pm_init(struct mock_pm_env *e)
{
    e->tsc = 1000ULL;
    e->tsc_step = 2000ULL;                 /* about 1 us per read at 2 GHz */
    e->true_hz = 2000000000ULL;
    e->pm_base = 0x00FFF000u;              /* wraps the 24-bit counter mid-sample */
    e->stopped = 0;
    e->reads = 0u;
    e->delay_at_read = 0u;
    e->delay_ticks = 0ULL;
    e->still_from = e->still_to = 0u;
    e->lost = 0ULL;
    e->pm_still_from = e->pm_still_to = 0u;
    e->pm_lost = 0ULL;
}

/* The PM timer the loader calibrates the TSC against. */
static void test_tsc_pm_timer_calibration(void)
{
    unsigned char fadt[244];
    unsigned int port = 0u, bits = 0;
    unsigned long long hz;
    struct mock_pm_env env;
    unsigned int i;

    for (i = 0; i < sizeof(fadt); i++)
        fadt[i] = 0;
    /* Legacy PM_TMR_BLK at port 0x608, PM_TMR_LEN 4, 24-bit counter. */
    fadt[BOOT_FADT_OFF_PM_TMR_BLK] = 0x08;
    fadt[BOOT_FADT_OFF_PM_TMR_BLK + 1] = 0x06;
    fadt[BOOT_FADT_OFF_PM_TMR_LEN] = 4;
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 1, "the legacy block is found");
    TEST_ASSERT_EQ(port, 0x608u, "legacy port 0x608");
    TEST_ASSERT_EQ(bits, 24u, "24-bit counter without TMR_VAL_EXT");

    /* X_PM_TMR_BLK in system I/O space supersedes the legacy port, and
     * TMR_VAL_EXT makes the counter 32-bit. */
    fadt[BOOT_FADT_OFF_FLAGS + 1] = 0x01;  /* bit 8 */
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK] = BOOT_ACPI_GAS_SYSTEM_IO;
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 4] = 0x08;
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 5] = 0xB0;
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 1, "the extended block is found");
    TEST_ASSERT_EQ(port, 0xB008u, "the extended port supersedes the legacy one");
    TEST_ASSERT_EQ(bits, 32u, "32-bit counter with TMR_VAL_EXT");

    /* A memory-mapped extended register is never read: the legacy port is
     * taken beside it, and with no port there is no PM timer at all. */
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK] = 0u;  /* system memory */
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 4] = 0x08;
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 5] = 0x40;
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 7] = 0xFE;
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 1,
                   "a memory register beside a legacy port is passed over");
    TEST_ASSERT_EQ(port, 0x608u, "the legacy port is taken");
    fadt[BOOT_FADT_OFF_PM_TMR_BLK] = 0;
    fadt[BOOT_FADT_OFF_PM_TMR_BLK + 1] = 0;
    fadt[BOOT_FADT_OFF_PM_TMR_LEN] = 0;
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 0,
                   "a memory register alone is no PM timer");
    /* An extended port above 0xFFFF is not a port. */
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK] = BOOT_ACPI_GAS_SYSTEM_IO;
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 6] = 0x01;
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 0,
                   "an extended port above 0xFFFF is refused");
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 6] = 0;
    fadt[BOOT_FADT_OFF_X_PM_TMR_BLK + 7] = 0;

    /* Hardware-reduced ACPI has no PM timer; nor does a short table. */
    fadt[BOOT_FADT_OFF_FLAGS + 2] = 0x10;  /* bit 20 */
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 0, "hardware-reduced ACPI has none");
    fadt[BOOT_FADT_OFF_FLAGS + 2] = 0;
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, sizeof(fadt), &port, &bits), 1, "the extended port again");
    TEST_ASSERT_EQ(boot_fadt_pm_timer(fadt, 100ULL, &port, &bits), 0, "a table too short for the flags has none");

    TEST_ASSERT_EQ(boot_pm_ticks(0xFFFFF0u, 0x000010u, 24u), 0x20ULL, "a 24-bit counter wraps");
    TEST_ASSERT_EQ(boot_pm_ticks(0xFFFFFFF0u, 0x10u, 32u), 0x20ULL, "a 32-bit counter wraps");
    TEST_ASSERT_EQ(boot_tsc_hz_from_pm(0ULL, 7159ULL), 0ULL, "no TSC ticks is no rate");
    TEST_ASSERT_EQ(boot_tsc_hz_from_pm(4000000ULL, 0ULL), 0ULL, "no PM ticks is no rate");

    /* A 2 GHz TSC measures as 2 GHz, whatever Stall did, across a 24-bit wrap. */
    mock_pm_init(&env);
    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
    TEST_ASSERT_EQ(hz / 10000000ULL, 200ULL, "the PM timer measures a 2 GHz TSC as 2.0 GHz");

    /* A 2 ms SMI between the final PM read and its TSC read would double the
     * rate; the sample is refused and the next one is taken. */
    mock_pm_init(&env);
    env.delay_at_read = 0u;
    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
    {
        /* One interruption in a measurement, at every eighth of a window and of several lengths, a
         * short one at every half of its own, so that two windows share it too: the TSC stands
         * still, the PM timer does, or the CPU is away while both run. */
        unsigned int window = env.reads / BOOT_RATE_AGREE, kind, at, k, wrong, unknown;
        const unsigned int lengths[] = { window / 40u, window / 4u, window, 3u * window };

        for (kind = 0u; kind < 3u; kind++) {
            wrong = unknown = 0u;
            for (k = 0u; k < 4u; k++) {
                for (at = 1u; at <= BOOT_RATE_AGREE * window; at += k == 0u ? window / 80u : window / 8u) {
                    mock_pm_init(&env);
                    if (kind == 0u) {
                        env.still_from = at;
                        env.still_to = at + lengths[k];
                    } else if (kind == 1u) {
                        env.pm_still_from = at;
                        env.pm_still_to = at + lengths[k];
                    } else {
                        env.delay_at_read = at;
                        env.delay_ticks = lengths[k] * env.tsc_step;
                    }
                    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
                    if (hz == 0ULL)
                        unknown++;
                    else if (hz < 1995000000ULL || hz > 2005000000ULL)
                        wrong++;
                }
            }
            TEST_ASSERT_EQ(wrong, 0u, "one interruption anywhere, of any length, moves no rate");
            TEST_ASSERT_EQ(unknown, 0u, "nor hides one");
        }
    }

    /* A read of 10 us, as a hypervisor on a busy host takes: 2 ms are too short to be sure of the
     * ends, so the windows go on until they are long enough. Every KVM boot used to refuse them
     * all and take the rate from Stall, up to 3.3 percent high. */
    mock_pm_init(&env);
    env.tsc_step = 20000ULL;
    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
    TEST_ASSERT(hz >= 1995000000ULL && hz <= 2005000000ULL, "a slow PM timer still measures the rate");

    /* A stopped timer is abandoned on the TSC budget, not after millions of reads. */
    mock_pm_init(&env);
    env.stopped = 1;
    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
    TEST_ASSERT_EQ(hz, 0ULL, "a stopped timer gives no rate");
    TEST_ASSERT(env.tsc <= 1000ULL + BOOT_TSC_PM_BUDGET_TICKS + 3ULL * env.tsc_step,
                "a stopped timer is given up within the TSC budget");

    /* Both clocks stopped: the poll ceiling ends it. */
    mock_pm_init(&env);
    env.stopped = 1;
    env.tsc_step = 0ULL;
    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
    TEST_ASSERT_EQ(hz, 0ULL, "stopped clocks give no rate");
    TEST_ASSERT(env.reads <= 2u * BOOT_TSC_PM_MAX_POLLS + 2u, "stopped clocks are given up at the poll ceiling");

    /* A 7 s pause between two polls of the first sample spans a full wrap of
     * the 24-bit counter and leaves 8,279,599 ticks showing, which read as
     * about 6.05 GHz; the sample is over the budget and another is taken. */
    mock_pm_init(&env);
    env.delay_at_read = 9u;                /* the TSC read before a poll's PM read */
    env.delay_ticks = 14000000000ULL;      /* 7 s at 2 GHz */
    hz = boot_tsc_calibrate_pm_run(mock_pm_read, mock_pm_tsc, &env, 24u);
    TEST_ASSERT_EQ(hz / 10000000ULL, 200ULL, "a pause that hides a wrap is refused, not read as 6 GHz");
}

/* A sparse mock of physical memory holding page-table entries: each entry is
 * (physical address, value); an address not listed reads as 0 (not present). */
struct mock_pt_entry {
    unsigned long long phys;
    unsigned long long val;
};

struct mock_pt_mem {
    const struct mock_pt_entry *e;
    unsigned int n;
};

static unsigned long long mock_pt_read(unsigned long long phys, void *ctx)
{
    const struct mock_pt_mem *m = (const struct mock_pt_mem *)ctx;
    unsigned int i;

    for (i = 0; i < m->n; i++) {
        if (m->e[i].phys == phys)
            return m->e[i].val;
    }
    return 0ULL;
}

/* boot_pt_range_present: a firmware pointer is read only when every byte of
 * its range is mapped present under the live page tables. */
static void test_pt_range_present(void)
{
    /* PML4 at 0x1000, PDPT at 0x2000, PD at 0x3000, PT at 0x4000, PML5 at 0x5000.
     * PT maps the 4 KiB pages at 0 and 0x1000; PD[1] is a 2 MiB leaf at 2 MiB;
     * PDPT[1] is a 1 GiB leaf at 1 GiB; PT[2], PD[2] and PDPT[2] are absent. */
    static const struct mock_pt_entry tbl[] = {
        { 0x1000ULL, 0x2000ULL | BOOT_PT_PRESENT },
        { 0x2000ULL, 0x3000ULL | BOOT_PT_PRESENT },
        { 0x2008ULL, 0x40000000ULL | BOOT_PT_PRESENT | BOOT_PT_PS },
        { 0x3000ULL, 0x4000ULL | BOOT_PT_PRESENT },
        { 0x3008ULL, 0x200000ULL | BOOT_PT_PRESENT | BOOT_PT_PS },
        { 0x4000ULL, 0x0ULL | BOOT_PT_PRESENT },
        { 0x4008ULL, 0x1000ULL | BOOT_PT_PRESENT },
        { 0x5000ULL, 0x1000ULL | BOOT_PT_PRESENT },
    };
    struct mock_pt_mem m = { tbl, (unsigned int)(sizeof(tbl) / sizeof(tbl[0])) };

    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x10ULL, 16ULL, mock_pt_read, &m), 1,
                   "a range inside a mapped 4 KiB page");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0xFF0ULL, 32ULL, mock_pt_read, &m), 1,
                   "a range across two mapped pages");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x1FF0ULL, 32ULL, mock_pt_read, &m), 0,
                   "a body that runs into an unmapped page is refused");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x200005ULL, 100ULL, mock_pt_read, &m), 1,
                   "a range inside a 2 MiB leaf");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x3FFFF0ULL, 32ULL, mock_pt_read, &m), 0,
                   "a range past the 2 MiB leaf into an absent one is refused");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x4000000CULL, 4096ULL, mock_pt_read, &m), 1,
                   "a range inside a 1 GiB leaf");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x80000000ULL, 4ULL, mock_pt_read, &m), 0,
                   "a stale pointer into an absent PDPT entry is refused");
    TEST_ASSERT_EQ(boot_pt_range_present(0x5000ULL, 5u, 0x10ULL, 16ULL, mock_pt_read, &m), 1,
                   "five-level paging walks from the PML5");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x0000800000000000ULL, 4ULL, mock_pt_read, &m), 0,
                   "an address above the lower canonical half is refused");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x10ULL, 0ULL, mock_pt_read, &m), 0, "an empty range");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, ~0ULL - 1ULL, 4ULL, mock_pt_read, &m), 0, "a wrapping range");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x10ULL, BOOT_PT_CHECK_MAX_BYTES + 1ULL,
                                         mock_pt_read, &m), 0, "a range over the cap");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 3u, 0x10ULL, 16ULL, mock_pt_read, &m), 0,
                   "only four or five levels are walked");
    TEST_ASSERT_EQ(boot_pt_range_present(0x1000ULL, 4u, 0x10ULL, 16ULL, (boot_pt_read_fn)0, &m), 0,
                   "no reader is no answer");

    /* The readable prefix: how far a bounded parser may walk. */
    TEST_ASSERT_EQ(boot_pt_readable_prefix(0x1000ULL, 4u, 0x100ULL, 0x3000ULL, mock_pt_read, &m),
                   0x1F00ULL, "a bound past the mapped pages stops at the first unmapped one");
    TEST_ASSERT_EQ(boot_pt_readable_prefix(0x1000ULL, 4u, 0x100ULL, 0x200ULL, mock_pt_read, &m),
                   0x200ULL, "a wholly mapped range is all readable");
    TEST_ASSERT_EQ(boot_pt_readable_prefix(0x1000ULL, 4u, 0x2000ULL, 0x10ULL, mock_pt_read, &m),
                   0ULL, "an unmapped first page has no readable prefix");
    TEST_ASSERT_EQ(boot_pt_readable_prefix(0x1000ULL, 4u, 0x3FF000ULL, 0x2000ULL, mock_pt_read, &m),
                   0x1000ULL, "the prefix ends where the 2 MiB leaf does");
}

static void rsdp_fix_sum(unsigned char *r, unsigned int sum_at, unsigned int len)
{
    unsigned int i;
    unsigned char s = 0;

    r[sum_at] = 0;
    for (i = 0; i < len; i++)
        s = (unsigned char)(s + r[i]);
    r[sum_at] = (unsigned char)(0u - s);
}

/* boot_acpi_rsdp_usable_version: the version handed to the kernel is the one
 * the loader proved, never the GUID's. */
static void test_rsdp_usable_version(void)
{
    unsigned char r[36];
    unsigned int i;
    const char *sig = "RSD PTR ";

    for (i = 0; i < sizeof(r); i++)
        r[i] = 0;
    for (i = 0; i < 8u; i++)
        r[i] = (unsigned char)sig[i];
    r[15] = 2u;
    r[16] = 0x00u; r[17] = 0x10u;            /* rsdt 0x1000 */
    r[20] = 36u;
    r[24] = 0x00u; r[25] = 0x20u;            /* xsdt 0x2000 */
    rsdp_fix_sum(r, 8u, 20u);
    rsdp_fix_sum(r, 32u, 36u);

    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 2u, "a whole valid 2.0 RSDP is version 2");
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 20ULL), 1u,
                   "a valid prefix with an unreadable extension is version 1, the RSDT");
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 19ULL), 0u, "less than the 1.0 part readable is no RSDP");
    r[33] ^= 0x5Au;
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 1u, "a bad extended checksum falls back to the RSDT");
    r[33] ^= 0x5Au;
    r[20] = 40u;
    rsdp_fix_sum(r, 32u, 36u);
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 1u, "a length other than 36 is not trusted as 2.0");
    r[20] = 36u;
    r[25] = 0u;
    rsdp_fix_sum(r, 32u, 36u);
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 1u, "a 2.0 RSDP without an XSDT uses the RSDT");
    r[15] = 0u;
    rsdp_fix_sum(r, 8u, 20u);
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 1u, "revision 0 is ACPI 1.0");
    r[9] ^= 0x01u;
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 0u, "a bad 1.0 checksum is no RSDP");
    r[0] = 'X';
    TEST_ASSERT_EQ(boot_acpi_rsdp_usable_version(r, 36ULL), 0u, "a wrong signature is no RSDP");
}

static void fbpt_put_rec(unsigned char *t, unsigned int off, unsigned int type, unsigned int len)
{
    t[off] = (unsigned char)type;
    t[off + 1u] = (unsigned char)(type >> 8);
    t[off + 2u] = (unsigned char)len;
    t[off + 3u] = 2u;
}

/* boot_fbpt_find_basic: the basic boot record is found by walking the FBPT's
 * records after its 8-byte header, never at a fixed offset. */
static void test_fbpt_find_basic(void)
{
    unsigned char t[128];
    unsigned int i;

    for (i = 0; i < sizeof(t); i++)
        t[i] = 0;
    t[0] = 'F'; t[1] = 'B'; t[2] = 'P'; t[3] = 'T';
    t[4] = 56u;                              /* header + one 48-byte record */
    fbpt_put_rec(t, 8u, 2u, 48u);
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, sizeof(t)), 8u,
                   "a minimal FBPT has its basic boot record right after the 8-byte header");
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, 50u), 0u, "a table longer than what is readable is refused");

    t[4] = 72u;                              /* a 16-byte other record first */
    fbpt_put_rec(t, 8u, 0x1000u, 16u);
    fbpt_put_rec(t, 24u, 2u, 48u);
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, sizeof(t)), 24u, "the walk steps over a record of another type");

    fbpt_put_rec(t, 8u, 0x1000u, 2u);
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, sizeof(t)), 0u, "a record shorter than its header stops the walk");

    fbpt_put_rec(t, 8u, 0x1000u, 16u);
    fbpt_put_rec(t, 24u, 2u, 60u);
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, sizeof(t)), 0u, "a record running past the table is refused");

    fbpt_put_rec(t, 24u, 2u, 40u);
    t[4] = 64u;
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, sizeof(t)), 0u, "a basic record too short for its timestamps is skipped");

    t[0] = 'X';
    TEST_ASSERT_EQ(boot_fbpt_find_basic(t, sizeof(t)), 0u, "a table without the FBPT signature is refused");

    /* The snapshot reads the record as it is NOW: a record whose EBS fields
     * are filled after a first read yields them on the second. */
    {
        unsigned char rec[48];
        unsigned long long v[BOOT_FBPT_BASIC_FIELDS];
        unsigned int k;

        for (k = 0; k < sizeof(rec); k++)
            rec[k] = 0;
        fbpt_put_rec(rec, 0u, 2u, 48u);
        for (k = 0; k < 3u; k++)
            rec[8u + k * 8u] = (unsigned char)(0x11u * (k + 1u));
        rec[8u + 1u] = 0x01u;   /* reset_end = 0x0111 */
        boot_fbpt_basic_read(rec, v);
        TEST_ASSERT_EQ(v[0], 0x0111ULL, "the first field is read little-endian at offset 8");
        TEST_ASSERT_EQ(v[3], 0ULL, "before ExitBootServices its entry time is still zero");
        rec[8u + 3u * 8u] = 0x44u;
        rec[8u + 4u * 8u + 7u] = 0x01u;
        boot_fbpt_basic_read(rec, v);
        TEST_ASSERT_EQ(v[3], 0x44ULL, "after ExitBootServices the snapshot sees its entry time");
        TEST_ASSERT_EQ(v[4], 0x0100000000000000ULL, "and its exit time, every byte of it");
        TEST_ASSERT_EQ(v[2], 0x33ULL, "the earlier stages are unchanged");
    }
}

struct mock_stall_env {
    unsigned long long tsc;
    unsigned long long step;     /* TSC ticks one Stall takes */
    unsigned long long extra;    /* added to the step of the call numbered extra_at */
    unsigned int extra_at;
    unsigned long long still_at; /* the TSC stands still from here, */
    unsigned long long still;    /* for this long */
    unsigned long long odd;      /* added to every other step, from the first */
    unsigned int calls;
    unsigned int fail_at;        /* 1-based Stall call that fails; 0 = never */
};

static unsigned long long mock_stall_tsc(void *ctx)
{
    struct mock_stall_env *e = (struct mock_stall_env *)ctx;
    unsigned long long into = e->tsc > e->still_at ? e->tsc - e->still_at : 0ULL;

    return e->tsc - (into < e->still ? into : e->still);
}

static int mock_stall(void *ctx, unsigned int usec)
{
    struct mock_stall_env *e = (struct mock_stall_env *)ctx;

    (void)usec;
    e->calls++;
    if (e->fail_at != 0u && e->calls == e->fail_at)
        return -1;
    e->tsc += e->step + (e->calls == e->extra_at ? e->extra : 0ULL);
    e->tsc += (e->calls & 1u) ? e->odd : 0ULL;
    return 0;
}

/* boot_tsc_calibrate_stall_run: the Stall fallback, and no fallback at all. */
static void test_tsc_stall_calibration(void)
{
    struct mock_stall_env e;
    unsigned int at, k, wrong = 0u;
    static const unsigned long long lengths[] = { 50000ULL, 500000ULL, 2000000ULL, 6000000ULL };

    e.still_at = e.still = 0ULL; e.odd = 0ULL;
    e.tsc = 1000ULL; e.step = 2000000ULL; e.extra = 0ULL; e.extra_at = 0u; e.calls = 0u; e.fail_at = 0u;
    TEST_ASSERT_EQ(boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e), 2000000000ULL,
                   "2 million ticks per 1 ms Stall is 2 GHz");
    TEST_ASSERT_EQ(e.calls, BOOT_RATE_AGREE, "as soon as enough samples agree");

    /* One interruption, at every eightieth of a window and of several lengths: the TSC stands
     * still, or one Stall overruns. */
    for (k = 0u; k < 4u; k++) {
        for (at = 0u; at <= 80u * BOOT_RATE_AGREE; at++) {
            e.tsc = 1000ULL; e.calls = 0u; e.still_at = 1000ULL + at * 25000ULL; e.still = lengths[k];
            wrong += boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e) != 2000000000ULL;
        }
        e.still = 0ULL;
        for (at = 1u; at <= BOOT_RATE_AGREE; at++) {
            e.tsc = 1000ULL; e.calls = 0u; e.extra = lengths[k]; e.extra_at = at;
            wrong += boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e) != 2000000000ULL;
        }
        e.extra = 0ULL;
    }
    TEST_ASSERT_EQ(wrong, 0u, "one interruption anywhere, of any length, moves no rate");

    /* Stall(1 ms) that takes 1.5 ms every other time: neither length is known to be the true one. */
    e.tsc = 1000ULL; e.calls = 0u; e.odd = 1000000ULL;
    TEST_ASSERT_EQ(boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e), 0ULL,
                   "samples that disagree give no rate, not 3 GHz");
    e.odd = 0ULL;

    /* One true sample among four that overran unevenly. */
    {
        struct boot_rate_run run = { { 0ULL } };
        static const unsigned long long uneven[] = { 2000000u, 2800000u, 2900000u, 3000000u, 3100000u };
        static const unsigned long long spoiled[] = { 2001000u, 1950000u, 0u, 1949000u, 2000000u };

        for (at = 0u; at < 5u; at++)
            TEST_ASSERT_EQ(boot_rate_add(&run, uneven[at] * 1000ULL), 0ULL, "uneven overruns agree on no rate");
        for (at = 0u; at < 5u; at++)
            TEST_ASSERT_EQ(boot_rate_add(&run, spoiled[at] * 1000ULL), 0ULL, "four windows are too few");
        TEST_ASSERT_EQ(boot_rate_add(&run, 2002000000ULL), 2000000000ULL, "two spoiled a little move it no way");
    }

    e.calls = 0u;
    TEST_ASSERT_EQ(boot_tsc_calibrate_stall_run((boot_stall_fn)0, mock_stall_tsc, &e), 0ULL,
                   "no Stall service is an unknown rate, not a call through NULL");
    TEST_ASSERT_EQ(e.calls, 0u, "nothing was called");

    e.tsc = 1000ULL; e.calls = 0u; e.extra = 0ULL; e.extra_at = 0u; e.fail_at = 3u;
    TEST_ASSERT_EQ(boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e), 0ULL,
                   "a failing Stall is an unknown rate");

    e.tsc = 1000ULL; e.calls = 0u; e.fail_at = 0u; e.step = 0ULL;
    TEST_ASSERT_EQ(boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e), 0ULL,
                   "a TSC that does not advance is an unknown rate");

    e.tsc = 1000ULL; e.calls = 0u; e.step = 50000ULL;
    TEST_ASSERT_EQ(boot_tsc_calibrate_stall_run(mock_stall, mock_stall_tsc, &e), 0ULL,
                   "50 MHz is outside the plausible range");
}

static void test_load_kernel_reason_classification(void)
{
    const unsigned long long efi_device_error = BOOT_REC_EFI_ERR_BIT | 7ULL;

    TEST_ASSERT_EQ(boot_load_err_from_open_status(BOOT_REC_EFI_NOT_FOUND),
                   BOOT_REC_ERR_KERNEL_NOT_FOUND,
                   "EFI_NOT_FOUND maps to BOOT_ERR_KERNEL_NOT_FOUND");
    TEST_ASSERT_EQ(boot_load_err_from_open_status(BOOT_REC_EFI_SECURITY_VIOLATION),
                   BOOT_REC_ERR_KERNEL_ACCESS,
                   "EFI_SECURITY_VIOLATION maps to BOOT_ERR_KERNEL_ACCESS");
    TEST_ASSERT_EQ(boot_load_err_from_open_status(BOOT_REC_EFI_ACCESS_DENIED),
                   BOOT_REC_ERR_KERNEL_ACCESS,
                   "EFI_ACCESS_DENIED maps to BOOT_ERR_KERNEL_ACCESS");
    TEST_ASSERT_EQ(boot_load_err_from_open_status(BOOT_REC_EFI_OUT_OF_RESOURCES),
                   BOOT_REC_ERR_ALLOC_FAIL,
                   "EFI_OUT_OF_RESOURCES maps to BOOT_ERR_ALLOC_FAIL");
    TEST_ASSERT_EQ(boot_load_err_from_open_status(efi_device_error),
                   BOOT_REC_ERR_KERNEL_ACCESS,
                   "EFI_DEVICE_ERROR maps to BOOT_ERR_KERNEL_ACCESS, not NOT_FOUND");

    /* Firmware file I/O errors vs short/truncated reads. */
    TEST_ASSERT_EQ(boot_load_err_from_io_status(efi_device_error, 0),
                   BOOT_REC_ERR_KERNEL_ACCESS,
                   "firmware GetInfo/Read EFI_DEVICE_ERROR maps to KERNEL_ACCESS");
    TEST_ASSERT_EQ(boot_load_err_from_io_status(BOOT_REC_EFI_OUT_OF_RESOURCES, 0),
                   BOOT_REC_ERR_ALLOC_FAIL,
                   "firmware I/O EFI_OUT_OF_RESOURCES maps to ALLOC_FAIL");
    TEST_ASSERT_EQ(boot_load_err_from_io_status(0ULL, 1),
                   BOOT_REC_ERR_ELF_CORRUPT,
                   "short read on successful firmware call maps to ELF_CORRUPT");

    /* Fallback volume search retains a single winning EFI_STATUS so returned
     * status and derived BOOT_ERR_* always describe the same failure. */
    unsigned long long search_status = BOOT_REC_EFI_NOT_FOUND;
    search_status = boot_load_status_merge_search(search_status, efi_device_error);
    search_status = boot_load_status_merge_search(search_status, BOOT_REC_EFI_NOT_FOUND);
    TEST_ASSERT_EQ(search_status, efi_device_error,
                   "media error on skipped volume is not downgraded to NOT_FOUND");
    TEST_ASSERT_EQ(boot_load_err_from_open_status(search_status),
                   BOOT_REC_ERR_KERNEL_ACCESS,
                   "derived code for retained media error is KERNEL_ACCESS");
    search_status = boot_load_status_merge_search(search_status, BOOT_REC_EFI_OUT_OF_RESOURCES);
    TEST_ASSERT_EQ(search_status, BOOT_REC_EFI_OUT_OF_RESOURCES,
                   "two-volume failure promotes status to OUT_OF_RESOURCES");
    TEST_ASSERT_EQ(boot_load_err_from_open_status(search_status),
                   BOOT_REC_ERR_ALLOC_FAIL,
                   "derived code for promoted OUT_OF_RESOURCES is ALLOC_FAIL");

    TEST_ASSERT(boot_load_err_detail(BOOT_REC_ERR_KERNEL_NOT_FOUND)[0] != '\0',
                "KERNEL_NOT_FOUND has non-empty detail");
    TEST_ASSERT(boot_load_err_detail(BOOT_REC_ERR_ELF_CORRUPT)[0] != '\0',
                "ELF_CORRUPT has non-empty detail");
    TEST_ASSERT(boot_load_err_detail(BOOT_REC_ERR_ALLOC_FAIL)[0] != '\0',
                "ALLOC_FAIL has non-empty detail");
    TEST_ASSERT(boot_load_err_detail(BOOT_REC_ERR_MMAP_GETMAP_FAIL)[0] != '\0',
                "MMAP_GETMAP_FAIL has non-empty detail");
    TEST_ASSERT(boot_load_err_detail(BOOT_REC_ERR_MMAP_GEOMETRY)[0] != '\0',
                "MMAP_GEOMETRY has non-empty detail");
    TEST_ASSERT(boot_load_err_detail(BOOT_REC_ERR_KERNEL_ACCESS)[0] != '\0',
                "KERNEL_ACCESS has non-empty detail");
}

/* ---- Registration --------------------------------------------------- */

/* ---- Body CRC-32C integrity coverage (v26) ---------------------------- */

static void test_validate_base_exact_match(void)
{
    TEST_ASSERT_EQ(boot_info_validate_base((const void *)(uintptr_t)BOOT_INFO_PHYS_ADDR),
                   BOOT_OK,
                   "compiled BOOT_INFO_PHYS_ADDR accepted");
    /* Page-aligned, in-map wrong base must be refused before any snapshot read. */
    TEST_ASSERT_EQ(boot_info_validate_base((const void *)(uintptr_t)0x20000ULL),
                   BOOT_FATAL,
                   "aligned in-map wrong base rejected before dereference");
    TEST_ASSERT_EQ(boot_info_validate_base((const void *)0),
                   BOOT_FATAL,
                   "NULL base rejected");
}

static void test_validate_body_ok(void)
{
    uint32_t obs = 0u, exp = 0u;
    bi_fill_valid();
    TEST_BOOT_INFO.serial_port   = 0x3F8u;
    TEST_BOOT_INFO.serial_source = BOOT_SERIAL_SOURCE_SPCR;
    TEST_BOOT_INFO.body_crc32c   = boot_info_compute_body_crc32c(&TEST_BOOT_INFO);

    TEST_ASSERT_EQ(boot_info_validate_body(&TEST_BOOT_INFO,
                                           sizeof(struct boot_info),
                                           &obs, &exp),
                   BOOT_OK,
                   "unmodified sealed handoff passes body CRC-32C check");
    TEST_ASSERT_EQ((uint64_t)obs, (uint64_t)exp,
                   "observed and expected body CRC-32C match on valid handoff");
}

static void test_validate_body_single_byte_flip_rejected(void)
{
    static const size_t offsets[] = {
        0u,                                                     /* header */
        __builtin_offsetof(struct boot_info, serial_port),      /* scalar body */
        __builtin_offsetof(struct boot_info, timing.kernel_jump), /* late timestamp */
        __builtin_offsetof(struct boot_info, crash_log_base),   /* v25 tail */
        __builtin_offsetof(struct boot_info, _body_crc_pad),    /* trailing pad */
        __builtin_offsetof(struct boot_info, body_crc32c),      /* digest itself */
    };
    size_t k;

    for (k = 0u; k < sizeof(offsets) / sizeof(offsets[0]); k++) {
        uint8_t *raw = (uint8_t *)&TEST_BOOT_INFO;
        uint32_t obs = 0u, exp = 0u;
        bi_fill_valid();
        TEST_BOOT_INFO.serial_port = 0x3000u;
        TEST_BOOT_INFO.body_crc32c = boot_info_compute_body_crc32c(&TEST_BOOT_INFO);

        /* Flip a single bit at the chosen offset. */
        raw[offsets[k]] ^= 0x01u;

        TEST_ASSERT_EQ(boot_info_validate_body(&TEST_BOOT_INFO,
                                               sizeof(struct boot_info),
                                               &obs, &exp),
                       BOOT_FATAL,
                       "single-bit flip in handoff must fail body CRC-32C");
        TEST_ASSERT(obs != exp,
                    "flipped handoff must report observed != expected CRC-32C");
        if (offsets[k] >= sizeof(struct boot_info_header)) {
            /* Header stayed valid; combined validator must still reject on body. */
            TEST_ASSERT_EQ(boot_info_validate_header(&TEST_BOOT_INFO.header,
                                                     sizeof(struct boot_info)),
                           BOOT_OK,
                           "body flip leaves header valid");
            TEST_ASSERT_EQ(boot_info_validate(&TEST_BOOT_INFO,
                                              sizeof(struct boot_info)),
                           BOOT_FATAL,
                           "combined validator rejects valid header with flipped body");
        }
    }
}

static void test_validate_body_null_and_size_rejected(void)
{
    uint32_t obs = 1u, exp = 2u;
    TEST_ASSERT_EQ(boot_info_validate_body((const struct boot_info *)0,
                                           sizeof(struct boot_info),
                                           &obs, &exp),
                   BOOT_FATAL, "NULL info rejected by body validator");
    TEST_ASSERT_EQ((uint64_t)obs, 0u, "NULL rejection zeroes out_observed");
    TEST_ASSERT_EQ((uint64_t)exp, 0u, "NULL rejection zeroes out_expected");

    bi_fill_valid();
    TEST_ASSERT_EQ(boot_info_validate_body(&TEST_BOOT_INFO,
                                           sizeof(struct boot_info) - 8u,
                                           &obs, &exp),
                   BOOT_FATAL, "wrong kernel_struct_size rejected");

    TEST_BOOT_INFO.header.size = (uint16_t)(sizeof(struct boot_info) - 8u);
    TEST_ASSERT_EQ(boot_info_validate_body(&TEST_BOOT_INFO,
                                           sizeof(struct boot_info),
                                           &obs, &exp),
                   BOOT_FATAL, "mismatched header.size rejected");
}

static void test_validate_body_matches_production_loader_seal(void)
{
    /* Independent RFC 3720 / iSCSI Castagnoli known-answer vector. */
    static const unsigned char kat[] = "123456789";
    uint32_t kat_crc = (uint32_t)boot_handoff_crc32c_bitwise(kat, 9u);
    TEST_ASSERT_EQ((uint64_t)kat_crc, 0xE3069283ULL,
                   "production loader CRC-32C matches RFC 3720 KAT 0xE3069283");

    /* Feed a fixture through the EXACT production loader sealing helper
     * (boot_handoff_seal_bytes) and verify the kernel validator accepts it. */
    bi_zero();
    TEST_BOOT_INFO.header.magic       = BOOT_INFO_MAGIC;
    TEST_BOOT_INFO.header.version     = BOOT_INFO_VERSION;
    TEST_BOOT_INFO.header.size        = (uint16_t)sizeof(struct boot_info);
    TEST_BOOT_INFO.serial_port        = 0x3000u;
    TEST_BOOT_INFO.serial_source      = BOOT_SERIAL_SOURCE_SPCR;
    TEST_BOOT_INFO.timing.kernel_jump = 0x123456789ABCDEF0ULL;
    TEST_BOOT_INFO.body_crc32c        = 0xDEADBEEFu;
    TEST_BOOT_INFO._body_crc_pad      = 0xCAFEBABEu;

    uint32_t sealed = (uint32_t)boot_handoff_seal_bytes(
        (unsigned char *)&TEST_BOOT_INFO,
        (unsigned long)sizeof(struct boot_info),
        (unsigned long)__builtin_offsetof(struct boot_info, body_crc32c),
        (unsigned long)__builtin_offsetof(struct boot_info, _body_crc_pad));
    uint32_t obs = 0u, exp = 0u;
    TEST_ASSERT_EQ((uint64_t)TEST_BOOT_INFO._body_crc_pad, 0u,
                   "production loader seal zeroes _body_crc_pad");
    TEST_ASSERT_EQ((uint64_t)TEST_BOOT_INFO.body_crc32c, (uint64_t)sealed,
                   "production loader seal stores computed digest in body_crc32c");
    TEST_ASSERT_EQ(boot_info_validate_body(&TEST_BOOT_INFO,
                                           sizeof(struct boot_info),
                                           &obs, &exp),
                   BOOT_OK,
                   "kernel validator accepts bytes sealed by production loader helper");
    TEST_ASSERT_EQ((uint64_t)obs, (uint64_t)exp,
                   "observed and expected CRCs match");
}

static int test_buffer_all_byte(const void *buf, size_t len, uint8_t sentinel)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t i;
    for (i = 0u; i < len; i++) {
        if (p[i] != sentinel)
            return 0;
    }
    return 1;
}

static void test_boot_info_ingest_into_publishes_and_refuses_cleanly(void)
{
    uintptr_t phys = 0u;
    uint64_t pages = 0u;
    struct boot_info *dst = (struct boot_info *)pmm_alloc_pages_hhdm(
        sizeof(struct boot_info), &phys, &pages);
    TEST_ASSERT(dst != (struct boot_info *)0, "pmm_alloc_pages_hhdm for ingest dst");
    if (!dst)
        return;

    /* 1. Valid-header, corrupt-body fixture -> BAD_BODY, every byte of dst
     * stays at the 0xA5 sentinel (neither cleared nor partially overwritten). */
    memset(dst, 0xA5, sizeof(struct boot_info));
    bi_zero();
    TEST_BOOT_INFO.header.magic   = BOOT_INFO_MAGIC;
    TEST_BOOT_INFO.header.version = BOOT_INFO_VERSION;
    TEST_BOOT_INFO.header.size    = (uint16_t)sizeof(struct boot_info);
    TEST_BOOT_INFO.serial_port    = 0x3000u;
    (void)boot_handoff_seal_bytes(
        (unsigned char *)&TEST_BOOT_INFO,
        (unsigned long)sizeof(struct boot_info),
        (unsigned long)__builtin_offsetof(struct boot_info, body_crc32c),
        (unsigned long)__builtin_offsetof(struct boot_info, _body_crc_pad));
    TEST_BOOT_INFO.serial_port ^= 0x0001u; /* flip one body bit, header untouched */

    struct boot_version_fault fault;
    uint32_t obs = 0u, exp = 0u;
    enum boot_info_ingest_result r = boot_info_ingest_into(
        &TEST_BOOT_INFO, dst, &fault, &obs, &exp);
    TEST_ASSERT_EQ((uint64_t)r, (uint64_t)BOOT_INFO_INGEST_BAD_BODY,
                   "corrupt body with valid header returns BAD_BODY (not BAD_HEADER)");
    TEST_ASSERT(obs != exp, "BAD_BODY reports mismatched observed vs expected CRC");
    TEST_ASSERT_EQ(test_buffer_all_byte(dst, sizeof(struct boot_info), 0x00u), 1,
                   "every byte of destination is zero-scrubbed on BAD_BODY");

    /* 2. Bad-header fixture -> BAD_HEADER, every byte of dst zero-scrubbed. */
    memset(dst, 0xA5, sizeof(struct boot_info));
    TEST_BOOT_INFO.header.magic = 0xBAD00000u;
    r = boot_info_ingest_into(&TEST_BOOT_INFO, dst, &fault, &obs, &exp);
    TEST_ASSERT_EQ((uint64_t)r, (uint64_t)BOOT_INFO_INGEST_BAD_HEADER,
                   "bad magic returns BAD_HEADER");
    TEST_ASSERT_EQ((uint64_t)fault.fault_class, (uint64_t)BOOT_VERSION_FAULT_BAD_MAGIC,
                   "BAD_HEADER populates fault_class=BAD_MAGIC");
    TEST_ASSERT_EQ(test_buffer_all_byte(dst, sizeof(struct boot_info), 0x00u), 1,
                   "every byte of destination is zero-scrubbed on BAD_HEADER");

    /* 2a. A stale producer's object that ends right after its header, at a
     * guard page: the refusal reads only the header, so it neither faults
     * nor depends on bytes the producer never wrote. */
    {
        uintptr_t gp = pmm_alloc_contiguous(2u);
        uintptr_t gb = (uintptr_t)mm_phys_to_hhdm(gp);
        if (gp != 0u) {
            int g = vmm_install_stack_guard(gb + 4096u, gp + 4096u, "TEST: stale handoff guard");
            if (g == VMM_GUARD_OK) {
                struct boot_info_header *sh = (struct boot_info_header *)
                    (gb + 4096u - sizeof(struct boot_info_header));
                *sh = TEST_BOOT_INFO.header;
                sh->magic = BOOT_INFO_MAGIC;
                sh->version = (uint16_t)(BOOT_INFO_VERSION - 1u);
                memset(dst, 0xA5, sizeof(struct boot_info));
                r = boot_info_ingest_into(sh, dst, &fault, &obs, &exp);
                TEST_ASSERT_EQ((uint64_t)r, (uint64_t)BOOT_INFO_INGEST_BAD_HEADER,
                               "a stale header ending at a guard page is refused without reading on");
                TEST_ASSERT_EQ((uint64_t)fault.fault_class, (uint64_t)BOOT_VERSION_FAULT_BAD_VERSION,
                               "and classified as a version fault");
                TEST_ASSERT_EQ(test_buffer_all_byte(dst, sizeof(struct boot_info), 0x00u), 1,
                               "and the destination is zero-scrubbed");
                if (vmm_uninstall_stack_guard(gb + 4096u, gp + 4096u) == 0)
                    pmm_free_contiguous(gp, 2u);
            } else if (g == VMM_GUARD_UNAVAILABLE) {
                pmm_free_contiguous(gp, 2u);
            }
        }
    }

    /* 2b. NULL source with sentinel-filled dst -> BAD_HEADER + full zero-scrub. */
    memset(dst, 0xA5, sizeof(struct boot_info));
    memset(&fault, 0, sizeof(fault));
    r = boot_info_ingest_into((const void *)0, dst, &fault, &obs, &exp);
    TEST_ASSERT_EQ((uint64_t)r, (uint64_t)BOOT_INFO_INGEST_BAD_HEADER,
                   "NULL source returns BAD_HEADER");
    TEST_ASSERT_EQ((uint64_t)fault.fault_class, (uint64_t)BOOT_VERSION_FAULT_NULL_HDR,
                   "NULL source populates fault_class=NULL_HDR");
    TEST_ASSERT_EQ(test_buffer_all_byte(dst, sizeof(struct boot_info), 0x00u), 1,
                   "every byte of destination is zero-scrubbed on NULL source");

    /* 3. Sealed valid fixture -> OK, dst is byte-identical to source, and
     * the documented minimum decision tuple passes boot_decision_validate(). */
    TEST_BOOT_INFO.header.magic    = BOOT_INFO_MAGIC;
    TEST_BOOT_INFO.boot_path       = BOOT_PATH_NORMAL;
    TEST_BOOT_INFO.boot_reason     = BOOT_REASON_NORMAL;
    TEST_BOOT_INFO.boot_media_role = BOOT_MEDIA_ROLE_NORMAL;
    /* Rules 9 and 10: a live loader names the entry it chose and why. */
    TEST_BOOT_INFO.selection_reason = BOOT_SELECTION_STORE_DEFAULT;
    TEST_BOOT_INFO.selected_entry_id[0] = 'd';
    TEST_BOOT_INFO.selected_entry_id[1] = 'e';
    TEST_BOOT_INFO.selected_entry_id[2] = 'f';
    TEST_BOOT_INFO.selected_entry_id[3] = 0;
    (void)boot_handoff_seal_bytes(
        (unsigned char *)&TEST_BOOT_INFO,
        (unsigned long)sizeof(struct boot_info),
        (unsigned long)__builtin_offsetof(struct boot_info, body_crc32c),
        (unsigned long)__builtin_offsetof(struct boot_info, _body_crc_pad));
    r = boot_info_ingest_into(&TEST_BOOT_INFO, dst, &fault, &obs, &exp);
    TEST_ASSERT_EQ((uint64_t)r, (uint64_t)BOOT_INFO_INGEST_OK,
                   "sealed valid fixture returns BOOT_INFO_INGEST_OK");
    TEST_ASSERT_EQ((uint64_t)memcmp(dst, &TEST_BOOT_INFO, sizeof(struct boot_info)), 0u,
                   "published destination is byte-identical to sealed source");
    TEST_ASSERT_EQ(boot_decision_validate(dst, (enum boot_decision_error *)0), BOOT_OK,
                   "documented minimum decision tuple (NORMAL/NORMAL/NORMAL, store default \"def\") passes Phase 0");
    dst->selection_reason = BOOT_SELECTION_FALLBACK_STORE_INVALID;
    dst->selected_entry_id[0] = 0;
    TEST_ASSERT_EQ(boot_decision_validate(dst, (enum boot_decision_error *)0), BOOT_OK,
                   "documented no-store minimum (FALLBACK_STORE_INVALID, empty id) passes Phase 0");
    {
        enum boot_decision_error derr = BOOT_DECISION_ERR_OK;
        dst->selected_entry_id[0] = 'x';
        dst->selected_entry_id[1] = 0;
        TEST_KLOG_EXPECT("boot", "FALLBACK_STORE_INVALID with a non-empty selected_entry_id");
        TEST_ASSERT_EQ(boot_decision_validate(dst, &derr), BOOT_FATAL,
                       "FALLBACK_STORE_INVALID naming an entry contradicts itself and halts Phase 0");
        TEST_ASSERT_EQ((uint64_t)derr, (uint64_t)BOOT_DECISION_ERR_BAD_SELECTED_ID,
                       "as a bad selected id");
        dst->selected_entry_id[0] = 0;
    }
    dst->selection_reason = BOOT_SELECTION_UNSET;
    TEST_KLOG_EXPECT("boot", "selection_reason is UNSET");
    TEST_ASSERT_EQ(boot_decision_validate(dst, (enum boot_decision_error *)0), BOOT_FATAL,
                   "an UNSET selection_reason, the old documented minimum, halts Phase 0");

    pmm_free_contiguous(phys, pages);
}

struct test_spcr_probe_log {
    unsigned short probed[4];
    unsigned int   count;
    unsigned short accept_port;
};

/* Readable-prefix fixture for the ACPI lookup: s_sdt_readable bytes of any
 * table read, the rest fault. */
static unsigned long s_sdt_readable;
static unsigned long test_sdt_readable(void *ctx, const void *p, unsigned long len)
{
    (void)ctx;
    (void)p;
    return len < s_sdt_readable ? len : s_sdt_readable;
}

/* The same fixture, counting its calls (two per candidate the walk checksums). */
static unsigned long s_sdt_calls;
static unsigned long test_sdt_readable_counted(void *ctx, const void *p, unsigned long len)
{
    s_sdt_calls++;
    return test_sdt_readable(ctx, p, len);
}

static void sdt_put_entry(unsigned char *e, const void *table)
{
    unsigned long long a = (unsigned long long)(uintptr_t)table;
    unsigned int b;
    for (b = 0; b < 8u; b++)
        e[b] = (unsigned char)(a >> (b * 8u));
}

static int test_spcr_probe_rec(void *ctx, unsigned short port)
{
    struct test_spcr_probe_log *log = (struct test_spcr_probe_log *)ctx;
    if (log->count < 4u)
        log->probed[log->count] = port;
    log->count++;
    return (port == log->accept_port) ? 1 : 0;
}

static void test_spcr_fallback_skips_rejected_com1(void)
{
    struct test_spcr_probe_log log;
    unsigned long long spcr_base = 0ULL;
    unsigned short selected;

    /* 1. Entry acceptance: the three 16550-family types on a byte I/O layout,
     * nothing wider and nothing else. */
    TEST_ASSERT_EQ(boot_spcr_entry_ok(0u, 1u, 8u, 0u, 1u, 0x03F8ULL), 1, "16550 at COM1, byte access: accepted");
    TEST_ASSERT_EQ(boot_spcr_entry_ok(0x12u, 1u, 8u, 0u, 1u, 0x03F8ULL), 1,
                   "16550-with-GAS (0x12) at COM1, byte access: accepted");
    TEST_ASSERT_EQ(boot_spcr_entry_ok(0x12u, 1u, 32u, 0u, 3u, 0x03F8ULL), 0,
                   "16550-with-GAS on a DWord layout: refused");
    TEST_ASSERT_EQ(boot_spcr_entry_ok(0u, 1u, 8u, 0u, 3u, 0x03F8ULL), 0, "DWord access_size=3 COM1: refused");
    TEST_ASSERT_EQ(boot_spcr_entry_ok(3u, 1u, 8u, 0u, 1u, 0x03F8ULL), 0, "PL011 (3): refused");

    /* 2. A refused I/O console blocks every legacy probe, wherever it sits. */
    memset(&log, 0, sizeof(log));
    log.accept_port = 0x02F8u;
    selected = boot_serial_select_fallback_port(BOOT_SPCR_BLOCKS_LEGACY, test_spcr_probe_rec, &log);
    TEST_ASSERT_EQ((uint64_t)selected, 0ULL, "an unusable I/O SPCR console selects no legacy port");
    TEST_ASSERT_EQ((uint64_t)log.count, 0u, "and probes neither COM1 nor COM2");
    /* A damaged SPCR (signature present, length or checksum bad) blocks the
     * same way; only a firmware with no SPCR header falls back to probing. */
    /* The lookup's per-entry decision: a signature readable at the end of a
     * mapped page with the rest of the header unmapped is the damaged table. */
    TEST_ASSERT_EQ(boot_sdt_entry_verdict(4u, 1, 0), BOOT_SDT_ENTRY_DAMAGED,
                   "signature readable, header tail unmapped: damaged, not absent");
    TEST_ASSERT_EQ(boot_sdt_entry_verdict(3u, 0, 0), BOOT_SDT_ENTRY_SKIP,
                   "fewer than four readable bytes cannot name the table");
    TEST_ASSERT_EQ(boot_sdt_entry_verdict(36u, 0, 0), BOOT_SDT_ENTRY_SKIP, "another signature is skipped");
    TEST_ASSERT_EQ(boot_sdt_entry_verdict(36u, 1, 0), BOOT_SDT_ENTRY_DAMAGED, "a bad body is damaged");
    TEST_ASSERT_EQ(boot_sdt_entry_verdict(36u, 1, 1), BOOT_SDT_ENTRY_MATCH, "a whole table matches");
    TEST_ASSERT_EQ(boot_sdt_entry_verdict(35u, 1, 1), BOOT_SDT_ENTRY_DAMAGED,
                   "a header one byte short is damaged whatever else reads");
    TEST_ASSERT_EQ(boot_spcr_lookup_verdict(1), BOOT_SPCR_BLOCKS_LEGACY, "a damaged SPCR blocks legacy probing");
    TEST_ASSERT_EQ(boot_spcr_lookup_verdict(0), BOOT_SPCR_ABSENT, "no SPCR header leaves probing on");
    /* The lookup itself: a fixture SPCR whose four signature bytes are the
     * last readable ones (the page-boundary case) classifies as damaged,
     * and the damage it reports is what blocks the probes. */
    {
        static unsigned char spcr[80];
        int damaged;
        unsigned int i;
        unsigned char sum = 0;

        memset(spcr, 0, sizeof(spcr));
        spcr[0] = 'S'; spcr[1] = 'P'; spcr[2] = 'C'; spcr[3] = 'R';
        spcr[4] = (unsigned char)sizeof(spcr);
        s_sdt_readable = 4u;
        damaged = boot_sdt_entry_classify(spcr, "SPCR", test_sdt_readable, (void *)0)
                  == BOOT_SDT_ENTRY_DAMAGED;
        TEST_ASSERT_EQ(damaged, 1, "the lookup finds a signature-only SPCR damaged");
        TEST_ASSERT_EQ(boot_sdt_entry_classify(spcr, "FACP", test_sdt_readable, (void *)0),
                       BOOT_SDT_ENTRY_SKIP, "and skips it for another signature");
        s_sdt_readable = sizeof(spcr);
        for (i = 0; i < sizeof(spcr); i++)
            sum = (unsigned char)(sum + spcr[i]);
        spcr[9] = (unsigned char)(0u - sum);
        TEST_ASSERT_EQ(boot_sdt_entry_classify(spcr, "SPCR", test_sdt_readable, (void *)0),
                       BOOT_SDT_ENTRY_MATCH, "the same table wholly readable matches");
        spcr[10] ^= 1u;
        TEST_ASSERT_EQ(boot_sdt_entry_classify(spcr, "SPCR", test_sdt_readable, (void *)0),
                       BOOT_SDT_ENTRY_DAMAGED, "a bad checksum is damaged");

        /* The root walk: a root naming that damaged table 64 times before a
         * good one checksums at most BOOT_SDT_DAMAGED_MAX candidates and
         * reports the damage; two damaged references still reach the good. */
        {
            static unsigned char good[80];
            static unsigned char xsdt[65u * 8u];
            const unsigned char *found;
            int dmg = 0;
            unsigned int k;
            unsigned char gs = 0;

            memcpy(good, spcr, sizeof(good));
            good[10] ^= 1u;                       /* undo the damage */
            for (k = 0; k < sizeof(good); k++)
                gs = (unsigned char)(gs + good[k]);
            TEST_ASSERT_EQ((uint64_t)gs, 0u, "the good copy sums to zero");
            for (k = 0; k < 64u; k++)
                sdt_put_entry(&xsdt[k * 8u], spcr);
            sdt_put_entry(&xsdt[64u * 8u], good);
            s_sdt_calls = 0;
            found = boot_sdt_find(xsdt, 65u, 8u, "SPCR", test_sdt_readable_counted, (void *)0, &dmg);
            TEST_ASSERT(found == (const unsigned char *)0, "a root of repeated damage gives up");
            TEST_ASSERT_EQ(dmg, 1, "and reports the damage, so legacy probing stays off");
            TEST_ASSERT_EQ((uint64_t)s_sdt_calls, 2ULL * BOOT_SDT_DAMAGED_MAX,
                           "after exactly BOOT_SDT_DAMAGED_MAX checksummed candidates");
            dmg = 0;
            sdt_put_entry(&xsdt[2u * 8u], good);
            found = boot_sdt_find(xsdt, 65u, 8u, "SPCR", test_sdt_readable_counted, (void *)0, &dmg);
            TEST_ASSERT(found == good, "a good table after two damaged ones is found");
            TEST_ASSERT_EQ(dmg, 1, "with the damage before it reported");
        }

        memset(&log, 0, sizeof(log));
        log.accept_port = 0x03F8u;
        selected = boot_serial_select_fallback_port(boot_spcr_lookup_verdict(damaged),
                                                    test_spcr_probe_rec, &log);
    }
    TEST_ASSERT_EQ((uint64_t)selected, 0ULL, "a damaged SPCR selects no legacy port");
    TEST_ASSERT_EQ((uint64_t)log.count, 0u, "and probes neither COM1 nor COM2");

    /* 3. No SPCR, or a console outside System I/O: COM1, then COM2. */
    memset(&log, 0, sizeof(log));
    log.accept_port = 0x02F8u;
    selected = boot_serial_select_fallback_port(BOOT_SPCR_ABSENT, test_spcr_probe_rec, &log);
    TEST_ASSERT_EQ((uint64_t)selected, 0x02F8ULL, "no SPCR: COM2 after COM1 does not answer");
    TEST_ASSERT_EQ((uint64_t)log.count, 2u, "COM1 then COM2 probed");
    TEST_ASSERT_EQ((uint64_t)log.probed[0], 0x03F8ULL, "COM1 first");
    memset(&log, 0, sizeof(log));
    log.accept_port = 0x03F8u;
    selected = boot_serial_select_fallback_port(BOOT_SPCR_NOT_IO, test_spcr_probe_rec, &log);
    TEST_ASSERT_EQ((uint64_t)selected, 0x03F8ULL, "an MMIO SPCR console leaves COM1 probing alone");

    /* 4. Raw-table boundaries, guard-backed so any read past table_length faults. */
    unsigned char raw_spcr[60];
    memset(raw_spcr, 0, sizeof(raw_spcr));
    raw_spcr[36] = 0u;     /* interface_type = 16550 */
    raw_spcr[40] = 1u;     /* addr_space = System I/O */
    raw_spcr[41] = 8u;     /* bit_width = 8 */
    raw_spcr[42] = 0u;     /* bit_offset = 0 */
    raw_spcr[43] = 1u;     /* access_size = Byte */
    raw_spcr[44] = 0xF8u;  /* base_addr = 0x03F8 (LE) */
    raw_spcr[45] = 0x03u;

    uintptr_t guard_phys = pmm_alloc_contiguous(2u);
    if (guard_phys == 0u) {
        TEST_SKIP("no contiguous pages available for short-SPCR guard fixture");
        return;
    }
    uintptr_t guard_base = (uintptr_t)mm_phys_to_hhdm(guard_phys);
    int grc = vmm_install_stack_guard(guard_base + 4096u, guard_phys + 4096u, "TEST: spcr short table guard");
    if (grc != VMM_GUARD_OK) {
        if (grc == VMM_GUARD_UNAVAILABLE)
            pmm_free_contiguous(guard_phys, 2u);
        TEST_SKIP("no guard slot available for short-SPCR boundary fixture");
        return;
    }

    static const unsigned int short_lens[5] = { 36u, 40u, 41u, 51u, 59u };
    for (unsigned int k = 0; k < 5u; k++) {
        uint8_t *pt = (uint8_t *)(guard_base + 4096u) - short_lens[k];
        memcpy(pt, raw_spcr, short_lens[k]);
        TEST_ASSERT_EQ(boot_spcr_check_table(pt, short_lens[k], &spcr_base), BOOT_SPCR_BLOCKS_LEGACY,
                       "a truncated I/O (or unknown-space) SPCR blocks legacy probing (guard-backed)");
    }
    raw_spcr[40] = 0u;     /* addr_space = System Memory */
    uint8_t *p41 = (uint8_t *)(guard_base + 4096u) - 41u;
    memcpy(p41, raw_spcr, 41u);
    TEST_ASSERT_EQ(boot_spcr_check_table(p41, 41u, &spcr_base), BOOT_SPCR_NOT_IO,
                   "a 41-byte table that proves an MMIO console does not block legacy probing");
    uint8_t *p60m = (uint8_t *)(guard_base + 4096u) - 60u;
    memcpy(p60m, raw_spcr, 60u);
    p60m[44] = 0x00u; p60m[45] = 0x10u; p60m[46] = 0xE0u; p60m[47] = 0xFEu;  /* MMIO 0xFEE01000 */
    TEST_ASSERT_EQ(boot_spcr_check_table(p60m, 60u, &spcr_base), BOOT_SPCR_NOT_IO,
                   "a complete MMIO SPCR is NOT_IO");
    TEST_ASSERT_EQ((uint64_t)spcr_base, 0xFEE01000ULL,
                   "and still reports its firmware address for the diagnostic");
    raw_spcr[40] = 1u;

    uint8_t *p60 = (uint8_t *)(guard_base + 4096u) - 60u;
    memcpy(p60, raw_spcr, 60u);
    TEST_ASSERT_EQ(boot_spcr_check_table(p60, 60u, &spcr_base), BOOT_SPCR_USABLE,
                   "a complete 16550 COM1 table is usable");
    TEST_ASSERT_EQ((uint64_t)spcr_base, 0x03F8ULL, "and names COM1");
    p60[36] = 0x12u;
    TEST_ASSERT_EQ(boot_spcr_check_table(p60, 60u, &spcr_base), BOOT_SPCR_USABLE,
                   "a complete 16550-with-GAS COM1 table is usable");
    p60[36] = 3u;
    TEST_ASSERT_EQ(boot_spcr_check_table(p60, 60u, &spcr_base), BOOT_SPCR_BLOCKS_LEGACY,
                   "a complete PL011 I/O table blocks legacy probing");
    TEST_ASSERT_EQ(boot_spcr_check_table((const unsigned char *)0, 60u, &spcr_base), BOOT_SPCR_ABSENT,
                   "no table is absent");

    int urc = vmm_uninstall_stack_guard(guard_base + 4096u, guard_phys + 4096u);
    TEST_ASSERT_EQ(urc, 0, "SPCR short-table guard page removed cleanly");
    if (urc == 0)
        pmm_free_contiguous(guard_phys, 2u);
}

static void test_boot_halt_select_surface_high_vram(void)
{
    uint32_t fake_backbuf[16];
    static uint32_t fake_vram[4];   /* only its address is used */
    volatile uint32_t *surface = (volatile uint32_t *)0;
    uint32_t w = 0u, h = 0u, pitch_px = 0u;
    int need_swap = 0;

    /* 1. Post-fb_init halt: must use backbuf + fb_swap, never video memory. */
    TEST_ASSERT_EQ(boot_halt_select_surface(1, 0, fake_backbuf, 1280u, 720u,
                                            1280u, 1, fake_vram, 32u,
                                            1280u, 720u, 1280u * 4u,
                                            &surface, &w, &h, &pitch_px,
                                            &need_swap), 1,
                   "post-fb_init selects the driver's backbuffer");
    TEST_ASSERT_EQ((uintptr_t)surface, (uintptr_t)fake_backbuf,
                   "post-fb_init surface is backbuf, not video memory");
    TEST_ASSERT_EQ(need_swap, 1, "post-fb_init surface requests fb_swap");
    TEST_ASSERT_EQ(w, 1280u, "post-fb_init width preserved");
    TEST_ASSERT_EQ(pitch_px, 1280u, "post-fb_init stride preserved");

    /* 2. Pre-fb_init halt with video memory nothing maps: must refuse. */
    TEST_ASSERT_EQ(boot_halt_select_surface(0, 0, (uint32_t *)0, 0u, 0u, 0u,
                                            1, (volatile uint32_t *)0, 32u,
                                            1280u, 720u, 1280u * 4u,
                                            &surface, &w, &h, &pitch_px,
                                            &need_swap), 0,
                   "pre-fb_init unmapped VRAM is refused");
    TEST_ASSERT_EQ((uintptr_t)surface, 0u, "refused surface is NULL");

    /* 3. Pre-fb_init halt with mapped video memory: accepted. */
    TEST_ASSERT_EQ(boot_halt_select_surface(0, 0, (uint32_t *)0, 0u, 0u, 0u,
                                            1, fake_vram, 32u,
                                            1280u, 720u, 1280u * 4u,
                                            &surface, &w, &h, &pitch_px,
                                            &need_swap), 1,
                   "pre-fb_init mapped VRAM is accepted");
    TEST_ASSERT_EQ((uintptr_t)surface, (uintptr_t)fake_vram,
                   "pre-fb_init surface is the mapped video memory");
    TEST_ASSERT_EQ(need_swap, 0, "pre-fb_init direct surface does not swap");

    /* 4. Refused framebuffer is always suppressed even when fb_ready=1. */
    TEST_ASSERT_EQ(boot_halt_select_surface(1, 1, fake_backbuf, 1280u, 720u,
                                            1280u, 1, fake_vram, 32u,
                                            1280u, 720u, 1280u * 4u,
                                            &surface, &w, &h, &pitch_px,
                                            &need_swap), 0,
                   "refused framebuffer is never drawn to on boot_halt");
}

struct test_refusal_trace {
    uint32_t seq;
    uint32_t post_order;
    uint32_t suppress_order;
    uint32_t emerg_order;
    uint32_t halt_order;
    uint16_t post_code;
    uint32_t obs_crc;
    uint32_t exp_crc;
};

static void test_refusal_post16(void *ctx, uint16_t code)
{
    struct test_refusal_trace *t = (struct test_refusal_trace *)ctx;
    t->post_order = ++t->seq;
    t->post_code  = code;
}

static void test_refusal_suppress(void *ctx)
{
    struct test_refusal_trace *t = (struct test_refusal_trace *)ctx;
    t->suppress_order = ++t->seq;
}

static void test_refusal_emerg(void *ctx)
{
    struct test_refusal_trace *t = (struct test_refusal_trace *)ctx;
    t->emerg_order = ++t->seq;
}

static void test_refusal_halt_body(void *ctx, uint32_t obs_crc, uint32_t exp_crc)
{
    struct test_refusal_trace *t = (struct test_refusal_trace *)ctx;
    t->halt_order = ++t->seq;
    t->obs_crc    = obs_crc;
    t->exp_crc    = exp_crc;
}

static void test_boot_phase0_crc_refusal_post_and_uart_suppression(void)
{
    /* 1. Distinct physical port 0x80 bytes for failure vs success. */
    uint8_t fail_byte = boot_post_port80_byte(POST16_BOOT_FAILED);
    uint8_t ok_byte   = boot_post_port80_byte(POST16_BOOT_OK);
    TEST_ASSERT_EQ((uint64_t)fail_byte, (uint64_t)POSTCODE_BOOT_FAILED,
                   "POST16_BOOT_FAILED maps to POSTCODE_BOOT_FAILED (0xFE) on port 0x80");
    TEST_ASSERT_EQ((uint64_t)ok_byte, (uint64_t)POSTCODE_BOOT_OK,
                   "POST16_BOOT_OK maps to POSTCODE_BOOT_OK (0xFF) on port 0x80");
    TEST_ASSERT(fail_byte != ok_byte,
                "port 0x80 failure byte is distinct from success byte");

    /* 2. CRC-corrupted handoff through Phase 0 ingestion refusal ops:
     * emits POST16_BOOT_FAILED (0xFE on port 0x80), suppresses UART BEFORE
     * emergency/halt, and zero-scrubs dst. */
    size_t pages = (sizeof(struct boot_info) + 4095u) / 4096u;
    uint64_t phys = pmm_alloc_contiguous(pages);
    TEST_ASSERT(phys != 0u, "allocated destination pages for refusal trace");
    if (phys == 0u)
        return;

    struct boot_info *dst = (struct boot_info *)mm_phys_to_hhdm((uintptr_t)phys);
    memset(dst, 0xA5, sizeof(struct boot_info));

    bi_fill_valid();
    TEST_BOOT_INFO.serial_source = BOOT_SERIAL_SOURCE_EXCLUDED;
    TEST_BOOT_INFO.serial_port   = 0u;
    (void)boot_handoff_seal_bytes(
        (unsigned char *)&TEST_BOOT_INFO,
        (unsigned long)sizeof(struct boot_info),
        (unsigned long)__builtin_offsetof(struct boot_info, body_crc32c),
        (unsigned long)__builtin_offsetof(struct boot_info, _body_crc_pad));
    /* Corrupt one unrelated body byte after sealing. */
    TEST_BOOT_INFO.fb.width ^= 1u;

    struct test_refusal_trace trace;
    memset(&trace, 0, sizeof(trace));
    struct boot_phase0_refusal_ops ops = {
        .ctx                 = &trace,
        .post16              = test_refusal_post16,
        .suppress_uart       = test_refusal_suppress,
        .enter_emergency     = test_refusal_emerg,
        .render_header_fault = (void (*)(void *, const struct boot_version_fault *))0,
        .halt_body_crc       = test_refusal_halt_body,
    };

    enum boot_info_ingest_result r =
        boot_phase0_ingest_with_ops(&TEST_BOOT_INFO, dst, &ops);
    TEST_ASSERT_EQ((uint64_t)r, (uint64_t)BOOT_INFO_INGEST_BAD_BODY,
                   "corrupt handoff returns BOOT_INFO_INGEST_BAD_BODY");
    TEST_ASSERT_EQ((uint64_t)trace.post_code, (uint64_t)POST16_HANDOFF_BAD_BODY,
                   "CRC refusal emits POST16_HANDOFF_BAD_BODY");
    TEST_ASSERT_EQ((uint64_t)boot_post_port80_byte(trace.post_code), 0xF4ULL,
                   "CRC refusal emits 0xF4 on port 0x80, not the generic 0xFE");
    TEST_ASSERT_EQ((uint64_t)trace.post_order, 1u,
                   "the refusal code is emitted first");

    /* Each header fault class keeps its own port-0x80 byte, so an operator
     * with a suppressed UART still learns which recovery to perform. */
    {
        struct boot_version_fault f;
        static const uint32_t cls[4] = { BOOT_VERSION_FAULT_NULL_HDR, BOOT_VERSION_FAULT_BAD_MAGIC,
                                         BOOT_VERSION_FAULT_BAD_VERSION, BOOT_VERSION_FAULT_BAD_SIZE };
        static const uint8_t want[4] = { 0xF0u, 0xF1u, 0xF2u, 0xF3u };
        memset(&f, 0, sizeof(f));
        for (unsigned int k = 0; k < 4u; k++) {
            f.fault_class = cls[k];
            uint16_t c = boot_handoff_refusal_post16(BOOT_INFO_INGEST_BAD_HEADER, &f);
            TEST_ASSERT_EQ((uint64_t)boot_post_port80_byte(c), (uint64_t)want[k],
                           "a header fault class maps to its own port 0x80 byte");
            TEST_ASSERT_EQ(boot_post16_is_handoff_refusal(c), 1,
                           "and boot_halt keeps it rather than writing 0xFE over it");
        }
        f.fault_class = BOOT_VERSION_FAULT_BAD_SHA;
        TEST_ASSERT_EQ((uint64_t)boot_handoff_refusal_post16(BOOT_INFO_INGEST_BAD_HEADER, &f),
                       (uint64_t)POST16_BOOT_FAILED, "a class with no refusal code stays generic");
        TEST_ASSERT_EQ(boot_post16_is_handoff_refusal(POST16_BOOT_FAILED), 0,
                       "the generic failure is not a handoff refusal");
    }
    TEST_ASSERT_EQ((uint64_t)trace.suppress_order, 2u,
                   "UART suppression runs immediately after POST16");
    TEST_ASSERT_EQ((uint64_t)trace.emerg_order, 3u,
                   "emergency mode arms only after UART suppression");
    TEST_ASSERT_EQ((uint64_t)trace.halt_order, 4u,
                   "halt callback runs after suppression and emergency arm");
    TEST_ASSERT(trace.obs_crc != trace.exp_crc,
                "halt callback receives mismatched observed vs expected CRC");
    TEST_ASSERT_EQ(test_buffer_all_byte(dst, sizeof(struct boot_info), 0x00u), 1,
                   "destination is zero-scrubbed before refusal callbacks run");

    /* 3. Excluded-UART readiness predicate: (EXCLUDED, 0) suppresses UART and
     * leaves SUBSYS_SERIAL unready; (NONE, 0) preserves Gate 8 fallback. */
    TEST_ASSERT_EQ(serial_handoff_is_excluded(BOOT_SERIAL_SOURCE_EXCLUDED, 0u), 1,
                   "(EXCLUDED, 0) marks serial excluded/unready");
    TEST_ASSERT_EQ(serial_handoff_is_excluded(BOOT_SERIAL_SOURCE_NONE, 0u), 0,
                   "(NONE, 0) preserves Gate 8 fallback readiness");
    TEST_ASSERT_EQ(serial_handoff_is_excluded(BOOT_SERIAL_SOURCE_SPCR, 0x3F8u), 0,
                   "(SPCR, 0x3F8) is ready");
    TEST_ASSERT_EQ(serial_handoff_is_excluded(BOOT_SERIAL_SOURCE_PROBE, 0x2F8u), 0,
                   "(PROBE, 0x2F8) is ready");
    TEST_ASSERT_EQ(serial_handoff_is_excluded(BOOT_SERIAL_SOURCE_EXCLUDED, 0x2F8u), 0,
                   "incoherent (EXCLUDED, non-zero port) does not suppress");

    pmm_free_contiguous(phys, pages);
}

static void test_spcr_io_layout_check(void)
{
    /* Valid canonical COM1..COM4 and aligned PCI/SuperIO bases with byte GAS. */
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0x03F8ULL), 1,
                   "COM1 with 8-bit byte access accepted");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 0u, 0x02E8ULL), 1,
                   "COM4 with legacy undefined access_size=0 accepted");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0x3000ULL), 1,
                   "aligned PCI UART base 0x3000 with byte access accepted");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0xFFF8ULL), 1,
                   "aligned ceiling 0xFFF8 with byte access accepted");

    /* Incompatible GAS access layout on an otherwise-valid aligned base. */
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 3u, 0x3000ULL), 0,
                   "DWord access_size=3 rejected on aligned PCI base");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 32u, 0u, 1u, 0x3000ULL), 0,
                   "32-bit bit_width rejected on aligned PCI base");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 8u, 1u, 0x3000ULL), 0,
                   "non-zero bit_offset rejected on aligned PCI base");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(0u, 8u, 0u, 1u, 0x3000ULL), 0,
                   "MMIO addr_space=0 rejected");

    /* Fixed legacy devices below 0x1000 and unaligned/wrapping bases rejected. */
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0x01F0ULL), 0,
                   "primary ATA 0x1F0 rejected before probe");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0x0CF8ULL), 0,
                   "PCI CONFIG_ADDRESS 0x0CF8 rejected before probe");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0x1001ULL), 0,
                   "unaligned PCI base 0x1001 rejected");
    TEST_ASSERT_EQ(boot_spcr_io_layout_ok(1u, 8u, 0u, 1u, 0xFFF9ULL), 0,
                   "wrapping base 0xFFF9 rejected");
}

void test_register_boot_info(void)
{
    test_suite_register_cat("boot_info: addr NULL",            test_validate_addr_null,           TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr below floor",     test_validate_addr_below_floor,    TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr misaligned",      test_validate_addr_misaligned,     TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr size too small",  test_validate_addr_size_too_small, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr size too large",  test_validate_addr_size_too_large, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr wraparound",      test_validate_addr_wraparound,     TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr over max",        test_validate_addr_over_max,       TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr bound straddle",  test_validate_addr_bound_straddle, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr OK early map",    test_validate_addr_ok_early_map,   TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr OK kernel VA",    test_validate_addr_ok_kernel_va,   TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr min boundary",    test_validate_addr_min_addr_ok,    TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr end == max",      test_validate_addr_end_exactly_max_ok, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: addr size uint16 max", test_validate_addr_size_uint16_max_ok, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: header NULL",          test_validate_header_null,         TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: header bad magic",     test_validate_header_bad_magic,    TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: header bad version",   test_validate_header_bad_version,  TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: header bad size",      test_validate_header_bad_size,     TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: header OK",            test_validate_header_ok,           TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: combined NULL",        test_validate_combined_null,       TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: combined bad magic",   test_validate_combined_bad_magic,  TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: combined OK",          test_validate_combined_ok,         TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: fuzz addr sweep",
                            test_validate_addr_fuzz_sweep, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: fuzz header perturbations",
                            test_validate_header_fuzz_perturbations, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: combined misalign",
                            test_validate_combined_misaligned_short_circuits, TEST_CAT_BOOT);

    /* Typed payload descriptor array: wire each validator path */
    test_suite_register_cat("boot_payload: empty valid",
                            test_payload_empty_valid, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: count OOR",
                            test_payload_count_out_of_range, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: prefix violated",
                            test_payload_prefix_violated, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: range wrap",
                            test_payload_range_wrap, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: overlap boot_info",
                            test_payload_overlap_boot_info, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: overlap framebuffer",
                            test_payload_overlap_framebuffer, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: overlap rt_mmap",
                            test_payload_overlap_rt_mmap, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: overlap usb_dma",
                            test_payload_overlap_usb_dma, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: descriptor overlap exact",
                            test_payload_descriptor_overlap_exact_duplicate, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: descriptor overlap partial",
                            test_payload_descriptor_overlap_partial, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: descriptor adjacent ok",
                            test_payload_descriptor_overlap_adjacent_ok, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: REQUIRED warm-update + known cont bit accepted",
                            test_payload_warm_update_required_with_cont_accepted, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: REQUIRED warm-update + truly unknown bit rejected",
                            test_payload_warm_update_required_with_unknown_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: missing FLAG_VALID",
                            test_payload_missing_valid_flag, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: warm-update cold-fallback shape",
                            test_payload_warm_update_cold_fallback_accepted, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: warm-update RESERVED-only rejected",
                            test_payload_warm_update_reserved_only_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: warm-update CHECKSUMMED-only rejected",
                            test_payload_warm_update_checksummed_only_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: bad alignment",
                            test_payload_bad_alignment, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: unknown type required",
                            test_payload_unknown_type_required_fatal, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: unknown type optional",
                            test_payload_unknown_type_optional_accepted, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: unknown flags req",
                            test_payload_unknown_flags_required_fatal, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: total mismatch",
                            test_payload_total_mismatch, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: two descriptors",
                            test_payload_two_descriptors_ok, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: empty slot in prefix",
                            test_payload_empty_slot_in_prefix, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: NONE with length rejected",
                            test_payload_none_with_length_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: NONE with flags rejected",
                            test_payload_none_with_flags_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: NONE past prefix with phys_start rejected",
                            test_payload_none_past_prefix_with_phys_start_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: find nth of type",
                            test_payload_find_returns_nth_of_type, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: find skips retired",
        test_payload_find_skips_retired_descriptors, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: find rejects NULL + NONE",
                            test_payload_find_rejects_null_info_and_none_type, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: find rejects count > MAX",
                            test_payload_find_rejects_out_of_range_count, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: desc size pin",
                            test_payload_desc_size_pin, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: phys not aligned",
                            test_payload_phys_unaligned_vs_required_alignment, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: total wrap",
                            test_payload_aggregate_total_wrap, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: rt_mmap wrap",
                            test_payload_retained_rt_mmap_wrap_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: fb wrap",
                            test_payload_retained_fb_wrap_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: overflow truncated",
                            test_payload_overflow_truncated_rejected, TEST_CAT_BOOT);

    /* Bootloader build identity. */
    test_suite_register_cat("boot_loader_identity: layout pinned (64B, packed)",
                            test_boot_loader_identity_layout_pinned, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: v20 tail field pin (_audit_pad)",
                            test_boot_info_v20_tail, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: loader_identity offset stable (v13 layout)",
                            test_boot_info_loader_identity_offset_stable, TEST_CAT_BOOT);
    test_suite_register_cat("boot_loader_identity: zero is loader-did-not-populate",
                            test_boot_loader_identity_zero_default, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: A/B status-published gate (sec6 skew)",
                            test_ab_status_published_gate, TEST_CAT_BOOT);

    /* Implicit-publisher capacity (section 27). */
    test_suite_register_cat("boot_payload: reservation covers every implicit publisher",
                            test_implicit_reservation_covers_every_publisher, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: both implicit publishers served, either order",
                            test_implicit_claim_serves_both_in_either_order, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: implicit claim refusals",
                            test_implicit_claim_refusals, TEST_CAT_BOOT);
    test_suite_register_cat("boot_payload: table exactly full with both implicit publishers",
                            test_payload_table_exactly_full_with_both_implicit, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: post-EBS dwell deadline + healthy clock",
                            test_post_ebs_dwell_constant_gettime_and_healthy_clock, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: post-EBS dwell TSC-only, Stall rate trusted at half",
                            test_post_ebs_dwell_tsc_only_stall_rate, TEST_CAT_BOOT);
    test_suite_register_cat("spcr: the UART clock drives the divisor",
                            test_spcr_uart_clock_divisor, TEST_CAT_BOOT);
    test_suite_register_cat("rtc: a coherent snapshot survives rollover, fails a stuck update",
                            test_rtc_snapshot_coherent, TEST_CAT_BOOT);
    test_suite_register_cat("rtc: the 12-hour PM flag survives decoding (BCD and binary)",
                            test_rtc_decode_twelve_hour, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: partition parent from child records",
                            test_boot_parent_resolve, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: memory map sizing and result check",
                            test_mmap_fetch_sizing_and_result, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: TSC calibration against the PM timer",
                            test_tsc_pm_timer_calibration, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: a firmware range is read only when mapped",
                            test_pt_range_present, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: the FBPT basic boot record is walked to",
                            test_fbpt_find_basic, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: the RSDP version handed off is the proven one",
                            test_rsdp_usable_version, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: TSC calibrated against Stall, or unknown",
                            test_tsc_stall_calibration, TEST_CAT_BOOT);
    test_suite_register_cat("boot_recovery: load_kernel reason classification",
                            test_load_kernel_reason_classification, TEST_CAT_BOOT);

    /* Body CRC-32C integrity coverage (v26). */
    test_suite_register_cat("boot_info: validate_base exact match",
                            test_validate_base_exact_match, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: body CRC-32C valid handoff",
                            test_validate_body_ok, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: body CRC-32C single-bit flip rejected",
                            test_validate_body_single_byte_flip_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: body CRC-32C NULL and size rejected",
                            test_validate_body_null_and_size_rejected, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: body CRC-32C matches production loader seal",
                            test_validate_body_matches_production_loader_seal, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: ingest_into publishes and refuses cleanly",
                            test_boot_info_ingest_into_publishes_and_refuses_cleanly, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: SPCR I/O GAS layout check",
                            test_spcr_io_layout_check, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: SPCR fallback skips rejected COM1",
                            test_spcr_fallback_skips_rejected_com1, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: boot_halt surface selection for high VRAM",
                            test_boot_halt_select_surface_high_vram, TEST_CAT_BOOT);
    test_suite_register_cat("boot_info: Phase 0 CRC refusal POST byte and UART suppression",
                            test_boot_phase0_crc_refusal_post_and_uart_suppression,
                            TEST_CAT_BOOT);
}

#endif /* KERNEL_TESTS */
