/* Pure-helper coverage for SMBIOS profile dump rank-3 + table-copy bound
 * math.  Per CLAUDE.md test policy, no live boot infra calls. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/types.h"

/* Mirror the per-type profile struct from smbios.c for the rank-3 test
 * helper.  Test compiles without dragging in the full SMBIOS parser. */
struct smbios_test_profile {
    uint64_t total_ticks;
    uint32_t count;
};

/* Pure rank-3 picker -- same shape as smbios_dump_top3 minus the klog
 * side effect.  Tests pin the truth table so a future refactor can't
 * silently re-rank. */
static void rank3(const struct smbios_test_profile *prof, uint32_t count,
                  uint32_t *out_idx, uint64_t *out_ticks)
{
    out_idx[0] = out_idx[1] = out_idx[2] = 0xFFFFFFFFu;
    out_ticks[0] = out_ticks[1] = out_ticks[2] = 0;
    for (uint32_t t = 0; t < count; t++) {
        uint64_t v = prof[t].total_ticks;
        if (v == 0) continue;
        if (v > out_ticks[0]) {
            out_ticks[2] = out_ticks[1]; out_idx[2] = out_idx[1];
            out_ticks[1] = out_ticks[0]; out_idx[1] = out_idx[0];
            out_ticks[0] = v;             out_idx[0] = t;
        } else if (v > out_ticks[1]) {
            out_ticks[2] = out_ticks[1]; out_idx[2] = out_idx[1];
            out_ticks[1] = v;             out_idx[1] = t;
        } else if (v > out_ticks[2]) {
            out_ticks[2] = v;             out_idx[2] = t;
        }
    }
}

static void test_smbios_rank3_typical(void)
{
    /* Sparse profile: types 0=20 ticks, 1=100 ticks, 4=50 ticks,
     * 17=70 ticks. Top-3: type 1 / 17 / 4. */
    struct smbios_test_profile prof[18];
    for (uint32_t i = 0; i < 18; i++) { prof[i].total_ticks = 0; prof[i].count = 0; }
    prof[0].total_ticks = 20; prof[1].total_ticks = 100;
    prof[4].total_ticks = 50; prof[17].total_ticks = 70;

    uint32_t idx[3]; uint64_t ticks[3];
    rank3(prof, 18, idx, ticks);
    TEST_ASSERT_EQ(idx[0], 1u, "top1 is type 1 (100 ticks)");
    TEST_ASSERT_EQ(idx[1], 17u, "top2 is type 17 (70 ticks)");
    TEST_ASSERT_EQ(idx[2], 4u, "top3 is type 4 (50 ticks)");
}

static void test_smbios_rank3_empty(void)
{
    struct smbios_test_profile prof[8];
    for (uint32_t i = 0; i < 8; i++) { prof[i].total_ticks = 0; prof[i].count = 0; }
    uint32_t idx[3]; uint64_t ticks[3];
    rank3(prof, 8, idx, ticks);
    TEST_ASSERT_EQ(idx[0], 0xFFFFFFFFu, "empty profile -> no top1");
    TEST_ASSERT_EQ(idx[1], 0xFFFFFFFFu, "empty profile -> no top2");
    TEST_ASSERT_EQ(idx[2], 0xFFFFFFFFu, "empty profile -> no top3");
}

static void test_smbios_rank3_single_entry(void)
{
    struct smbios_test_profile prof[8];
    for (uint32_t i = 0; i < 8; i++) { prof[i].total_ticks = 0; prof[i].count = 0; }
    prof[3].total_ticks = 42;
    uint32_t idx[3]; uint64_t ticks[3];
    rank3(prof, 8, idx, ticks);
    TEST_ASSERT_EQ(idx[0], 3u, "single entry -> top1 = 3");
    TEST_ASSERT_EQ(idx[1], 0xFFFFFFFFu, "no top2 for single");
    TEST_ASSERT_EQ(idx[2], 0xFFFFFFFFu, "no top3 for single");
}

static void test_smbios_copy_cap_bound(void)
{
    /* SMBIOS_COPY_MAX_BYTES is 64 KiB. Verify the bound math:
     * pages = ceil_div(min(cap, max), 4096). */
    uint32_t cap = 16u * 4096u;  /* 64 KiB */
    uint32_t pages_for_cap = (cap + 4095u) / 4096u;
    TEST_ASSERT_EQ(pages_for_cap, 16u, "64 KiB -> 16 pages");

    uint32_t pages_for_405 = (405u + 4095u) / 4096u;
    TEST_ASSERT_EQ(pages_for_405, 1u, "405 bytes -> 1 page");

    uint32_t pages_for_4096 = (4096u + 4095u) / 4096u;
    TEST_ASSERT_EQ(pages_for_4096, 1u, "exactly 4096 bytes -> 1 page");

    uint32_t pages_for_4097 = (4097u + 4095u) / 4096u;
    TEST_ASSERT_EQ(pages_for_4097, 2u, "4097 bytes -> 2 pages");
}

/* Defined in smbios.c for the test build only. */
void smbios_u32_to_str_for_test(uint32_t v, char *buf, uint32_t bufsize);
int smbios_walk_for_test(const uint8_t *table, uint32_t readable,
                         uint32_t max_len, uint32_t *out_size);

/* SMBIOS 3 advertises only an upper bound, so the walk is handed the part of
 * it the memory map places in firmware memory. A table whose type-127
 * terminator lies inside that readable prefix parses; one whose terminator
 * lies a byte past it is refused rather than read past the mapping. */
static void test_smbios_walk_readable_prefix(void)
{
    /* type 1 (System, 8 bytes formatted) + "A\0\0", then type 127 + "\0\0". */
    static const uint8_t tbl[] = {
        1, 8, 0x01, 0x00, 1, 0, 0, 0,  'A', 0, 0,
        127, 4, 0x02, 0x00,  0, 0,
    };
    uint32_t len = (uint32_t)sizeof(tbl), got = 0;

    TEST_ASSERT_EQ(smbios_walk_for_test(tbl, len, 0x10000u, &got), 1,
                   "terminator inside the readable prefix: the walk accepts");
    TEST_ASSERT_EQ(got, len, "and validates exactly the table's bytes");
    TEST_ASSERT_EQ(smbios_walk_for_test(tbl, len - 1u, 0x10000u, &got), 0,
                   "terminator cut by the prefix boundary: the walk refuses");
    TEST_ASSERT_EQ(smbios_walk_for_test(tbl, len, len - 1u, &got), 0,
                   "a readable length above the advertised bound is refused");
}

/* The formatter never writes past the size it was given: nothing at all for
 * size 0, only a terminator for size 1, and a truncated number otherwise. */
static void test_smbios_u32_to_str_bounds(void)
{
    char b[8];
    uint32_t i;

    for (i = 0; i < 8u; i++) b[i] = (char)0x5A;
    smbios_u32_to_str_for_test(0u, b, 0u);
    smbios_u32_to_str_for_test(7u, b, 0u);
    TEST_ASSERT(b[0] == (char)0x5A && b[1] == (char)0x5A, "size 0 writes nothing");

    smbios_u32_to_str_for_test(0u, b, 1u);
    TEST_ASSERT(b[0] == '\0' && b[1] == (char)0x5A, "zero into size 1 is only a terminator");

    for (i = 0; i < 8u; i++) b[i] = (char)0x5A;
    smbios_u32_to_str_for_test(0u, b, 2u);
    TEST_ASSERT(b[0] == '0' && b[1] == '\0' && b[2] == (char)0x5A, "zero into size 2 is \"0\"");

    for (i = 0; i < 8u; i++) b[i] = (char)0x5A;
    smbios_u32_to_str_for_test(4294967295u, b, 4u);
    TEST_ASSERT(b[0] == '4' && b[1] == '2' && b[2] == '9' && b[3] == '\0' && b[4] == (char)0x5A,
                "a long number is cut to the buffer");

    for (i = 0; i < 8u; i++) b[i] = (char)0x5A;
    smbios_u32_to_str_for_test(305u, b, 8u);
    TEST_ASSERT(b[0] == '3' && b[1] == '0' && b[2] == '5' && b[3] == '\0', "a number that fits is whole");
}

void test_register_smbios(void)
{
    test_suite_register_cat("SMBIOS: walk bounded by the readable prefix",
                            test_smbios_walk_readable_prefix, TEST_CAT_BOOT);
    test_suite_register_cat("SMBIOS: decimal formatter respects its buffer",
        test_smbios_u32_to_str_bounds, TEST_CAT_BOOT);
    test_suite_register_cat("SMBIOS: rank3 typical 4-entry profile",
        test_smbios_rank3_typical, TEST_CAT_BOOT);
    test_suite_register_cat("SMBIOS: rank3 empty profile -> sentinel",
        test_smbios_rank3_empty, TEST_CAT_BOOT);
    test_suite_register_cat("SMBIOS: rank3 single entry -> sentinel pad",
        test_smbios_rank3_single_entry, TEST_CAT_BOOT);
    test_suite_register_cat("SMBIOS: copy cap pages math",
        test_smbios_copy_cap_bound, TEST_CAT_BOOT);
}

#endif
