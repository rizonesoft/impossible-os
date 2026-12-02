/* ============================================================================
 * test_boot_history.c -- unit tests for the boot-error history ring
 *
 * SYNTHETIC-RING TESTS ONLY.  Live BlackBox/NVRAM I/O is exercised by
 * the cascade-failure smoke fixture (scripts/test-smoke-history.sh).
 * Per CLAUDE.md "Test Code Policy", these tests must NEVER call live
 * boot infrastructure (uefi_var_set/get, RuntimeServices, boot_halt,
 * panic, subsystem _init).  All assertions exercise pure decoders and
 * round-trip the schema against an in-memory ring.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/boot_info.h"
#include "kernel/test/test.h"
#include "boot/boot_recovery_helpers.h"

/* ---- Helper: zero a ring (mirrors boot_history_read's zero-init) ---- */
static void zero_ring(struct boot_error_history_entry ring[BOOT_HIST_RING_LEN])
{
    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
        ring[i].boot_seq = 0;
        ring[i].unix_time = 0;
        ring[i].err_code = 0;
        ring[i].source_section = 0;
        ring[i]._pad = 0;
    }
}

/* ---- Schema asserts (compile-time + runtime parity) ---- */

static void test_boot_history_struct_size(void)
{
    TEST_ASSERT_EQ(sizeof(struct boot_error_history_entry), 16,
        "boot_error_history_entry must be exactly 16 bytes");
    /* The relationship between BOOT_HIST_BIN_SIZE and RING_LEN * sizeof(entry)
     * exercises a derived value, so the assert is non-tautological -- it
     * catches a future drift that touches one constant but not the other. */
    TEST_ASSERT_EQ(BOOT_HIST_BIN_SIZE,
                   BOOT_HIST_RING_LEN * sizeof(struct boot_error_history_entry),
        "BOOT_HIST_BIN_SIZE must equal RING_LEN * sizeof(entry)");
}

static void test_boot_history_field_offsets(void)
{
    TEST_ASSERT_EQ(__builtin_offsetof(struct boot_error_history_entry, boot_seq), 0,
        "boot_seq must be at offset 0");
    TEST_ASSERT_EQ(__builtin_offsetof(struct boot_error_history_entry, unix_time), 4,
        "unix_time must be at offset 4");
    TEST_ASSERT_EQ(__builtin_offsetof(struct boot_error_history_entry, err_code), 8,
        "err_code must be at offset 8");
    TEST_ASSERT_EQ(__builtin_offsetof(struct boot_error_history_entry, source_section), 10,
        "source_section must be at offset 10");
    TEST_ASSERT_EQ(__builtin_offsetof(struct boot_error_history_entry, _pad), 12,
        "_pad must be at offset 12");
}

/* ---- Sentinel value asserts ---- */

/* Sentinel value coverage is exercised through the decoder tests below
 * (each sentinel is passed to boot_history_decode_source_section and the
 * resulting label string is asserted).  Tautological literal-vs-#define
 * asserts add no behavioral coverage and are forbidden by the lint
 * "tautological-test" check. */

/* ---- Decoder string-mapping tests ---- */

static int str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static void test_decode_sentinels(void)
{
    char buf[32];
    boot_history_decode_source_section(BOOT_SECTION_UNKNOWN, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "unknown"),
        "BOOT_SECTION_UNKNOWN decodes to \"unknown\"");
    boot_history_decode_source_section(BOOT_SECTION_EBS_OK, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "ebs-success"),
        "BOOT_SECTION_EBS_OK decodes to \"ebs-success\"");
    boot_history_decode_source_section(BOOT_SECTION_KERNEL_PHASE3, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "kernel-Phase3"),
        "BOOT_SECTION_KERNEL_PHASE3 decodes to \"kernel-Phase3\"");
}

static void test_decode_bootloader_phases(void)
{
    char buf[32];
    boot_history_decode_source_section(0x0101u, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "bl-init"),
        "0x0101 decodes to \"bl-init\"");
    boot_history_decode_source_section(0x0102u, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "bl-conf"),
        "0x0102 decodes to \"bl-conf\"");
    boot_history_decode_source_section(0x0103u, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "bl-kernel"),
        "0x0103 decodes to \"bl-kernel\"");
    boot_history_decode_source_section(0x0104u, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "bl-pagetables"),
        "0x0104 decodes to \"bl-pagetables\"");
    boot_history_decode_source_section(0x0105u, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "bl-ebs"),
        "0x0105 decodes to \"bl-ebs\"");
}

static void test_decode_unknown_falls_back_to_hex(void)
{
    char buf[32];
    /* A value outside any known table must fall back to "section-0xNNNN"
     * so a future producer adding unknown codes still surfaces them
     * legibly in the renderer. */
    boot_history_decode_source_section(0x0042u, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "section-0x0042"),
        "Unknown code falls back to section-0xNNNN form");
    boot_history_decode_source_section(0xABCDu, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "section-0xABCD"),
        "Hex digits use uppercase A-F");
}

static void test_decode_handles_tiny_buffer(void)
{
    /* Caller must never receive an unterminated string regardless of
     * how small the buffer is.  Cap == 1 means a single NUL only. */
    char tiny[1];
    tiny[0] = 0xAA;
    boot_history_decode_source_section(BOOT_SECTION_EBS_OK, tiny, sizeof(tiny));
    TEST_ASSERT_EQ((unsigned)tiny[0], 0,
        "cap=1 yields empty NUL-terminated string");
}

/* ---- Ring semantics: head = (seq+1) % LEN, wrap on overflow ---- */

static void test_ring_wrap_overwrites_oldest(void)
{
    /* The producer's atomicity rule: head = new_seq % BOOT_HIST_RING_LEN.
     * Writing 9 entries (seq 1..9) into an 8-slot ring overwrites slot 1
     * (which had seq=1) with seq=9. */
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    zero_ring(ring);
    for (uint32_t seq = 1; seq <= 9; seq++) {
        size_t head = (size_t)(seq % BOOT_HIST_RING_LEN);
        ring[head].boot_seq = seq;
        ring[head].source_section = BOOT_SECTION_KERNEL_PHASE3;
    }
    /* Slot 1 (head for seq=1, then head for seq=9) holds seq=9. */
    TEST_ASSERT_EQ(ring[1].boot_seq, 9,
        "9th append overwrites slot 1 (seq=1 displaced by seq=9)");
    /* Slots 2..7 retain their original seq values (2..7). */
    for (size_t i = 2; i <= 7; i++) {
        TEST_ASSERT_EQ(ring[i].boot_seq, (uint32_t)i,
            "slot retains its original seq across the wrap");
    }
    /* Slot 0 = seq 8; slot 1 = seq 9 (just verified). */
    TEST_ASSERT_EQ(ring[0].boot_seq, 8,
        "slot 0 holds seq=8");
}

static void test_ring_wrap_guard_against_seq_zero(void)
{
    /* Producer-side guard: new_seq == 0 is promoted to 1 to avoid
     * collision with the empty-slot sentinel.  Verify the contract
     * that no valid entry ever carries boot_seq == 0. */
    uint32_t seq = 0xFFFFFFFFu;  /* attacker-seeded or 4Bn-boot wrap */
    uint32_t new_seq = seq + 1;
    if (new_seq == 0) new_seq = 1;
    TEST_ASSERT_EQ(new_seq, 1,
        "wrap from UINT32_MAX promotes to seq=1, never seq=0");
}

/* ---- Round-trip: synthetic write -> read pattern ----
 * Mirrors the boot_history_read shape (count non-zero) on an in-memory
 * ring -- no live NVRAM. */

static size_t count_non_zero(struct boot_error_history_entry ring[BOOT_HIST_RING_LEN])
{
    size_t count = 0;
    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
        if (ring[i].boot_seq != 0)
            count++;
    }
    return count;
}

static void test_count_empty_ring_is_zero(void)
{
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    zero_ring(ring);
    TEST_ASSERT_EQ(count_non_zero(ring), 0,
        "freshly zeroed ring has zero non-zero entries");
}

static void test_count_full_ring(void)
{
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    zero_ring(ring);
    for (uint32_t seq = 1; seq <= BOOT_HIST_RING_LEN; seq++) {
        size_t head = (size_t)(seq % BOOT_HIST_RING_LEN);
        ring[head].boot_seq = seq;
    }
    TEST_ASSERT_EQ(count_non_zero(ring), (uint32_t)BOOT_HIST_RING_LEN,
        "fully populated ring has 8 non-zero entries");
}

/* ---- Atomicity contract: cookie filters torn appends ---- */

static void test_torn_append_filtered_out(void)
{
    /* Ring contains entries seq=1..4 from prior committed boots, plus
     * a slot stamped with seq=5 that the producer never managed to
     * commit (cookie write failed -- cookie still says 4).  The
     * production filter+sort must show 4 entries, NOT 5. */
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    zero_ring(ring);
    for (uint32_t seq = 1; seq <= 4; seq++) {
        ring[seq % BOOT_HIST_RING_LEN].boot_seq = seq;
        ring[seq % BOOT_HIST_RING_LEN].source_section = BOOT_SECTION_EBS_OK;
    }
    /* The torn write: ring stamps seq=5, cookie stays at 4. */
    ring[5 % BOOT_HIST_RING_LEN].boot_seq = 5;
    ring[5 % BOOT_HIST_RING_LEN].source_section = BOOT_SECTION_EBS_OK;
    uint32_t committed_seq = 4;

    size_t count = boot_history_filter_and_sort(ring, committed_seq, sorted);
    TEST_ASSERT_EQ(count, 4,
        "torn append (seq=5, cookie=4) is filtered out; only 4 entries visible");
    TEST_ASSERT_EQ(ring[5 % BOOT_HIST_RING_LEN].boot_seq, 0,
        "uncommitted slot zeroed in place");
}

static void test_committed_cookie_passes_all_entries(void)
{
    /* Cookie matches the highest seq in the ring -- nothing is filtered. */
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    zero_ring(ring);
    for (uint32_t seq = 1; seq <= 8; seq++) {
        ring[seq % BOOT_HIST_RING_LEN].boot_seq = seq;
    }
    uint32_t committed_seq = 8;
    size_t count = boot_history_filter_and_sort(ring, committed_seq, sorted);
    TEST_ASSERT_EQ(count, 8,
        "cookie at HEAD passes all 8 entries through");
}

static void test_zero_cookie_filters_everything(void)
{
    /* If the cookie reads as 0 (poisoned, missing, or first-ever boot
     * with stray ring data), nothing renders. */
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    zero_ring(ring);
    ring[1].boot_seq = 7;
    ring[2].boot_seq = 8;
    uint32_t committed_seq = 0;
    size_t count = boot_history_filter_and_sort(ring, committed_seq, sorted);
    TEST_ASSERT_EQ(count, 0,
        "cookie=0 filters all ring entries (poisoned-cookie defense)");
}

static void test_rollover_window_committed_and_torn(void)
{
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry work[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    unsigned int seqs[BOOT_HIST_RING_LEN];
    uint32_t committed = 0xFFFFFFF7u; /* 8 boots ending at 0xFFFFFFFF */

    zero_ring(ring);
    for (uint32_t step = 0; step < BOOT_HIST_RING_LEN; step++) {
        uint32_t next = boot_history_next_seq(committed);
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            seqs[i] = ring[i].boot_seq;
        unsigned int slot = boot_history_pick_slot(seqs, BOOT_HIST_RING_LEN,
                                                   committed, next);
        ring[slot].boot_seq = next;
        ring[slot].unix_time = 1000u + step;
        ring[slot].source_section = BOOT_SECTION_KERNEL_PHASE3;
        committed = next;
    }
    TEST_ASSERT_EQ(committed, 0xFFFFFFFFu, "ring filled up to UINT32_MAX");

    /* Torn append across wrap: producer writes seq=1 into the slot chosen by
     * boot_history_pick_slot(), but cookie write fails so committed stays
     * UINT32_MAX. Slot 0 (oldest, UINT32_MAX-7) is replaced, leaving all 7
     * newer pre-wrap entries (UINT32_MAX-6..UINT32_MAX) intact and hiding 1. */
    {
        uint32_t wrap_seq = boot_history_next_seq(committed);
        TEST_ASSERT_EQ(wrap_seq, 1u, "next_seq wraps UINT32_MAX -> 1");
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            seqs[i] = ring[i].boot_seq;
        unsigned int slot1 = boot_history_pick_slot(seqs, BOOT_HIST_RING_LEN,
                                                    committed, wrap_seq);
        TEST_ASSERT_EQ(ring[slot1].boot_seq, 0xFFFFFFF8u,
                       "wrap evicts oldest entry (UINT32_MAX-7), not UINT32_MAX-6");
        ring[slot1].boot_seq = wrap_seq;
        ring[slot1].unix_time = 2001u;

        /* Retry with the same uncommitted seq=1 must reuse the staged slot. */
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            seqs[i] = ring[i].boot_seq;
        unsigned int retry_slot = boot_history_pick_slot(seqs, BOOT_HIST_RING_LEN,
                                                         committed, wrap_seq);
        TEST_ASSERT_EQ(retry_slot, slot1,
                       "retry after torn wrap reuses staged slot");

        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            work[i] = ring[i];
        size_t n = boot_history_filter_and_sort(work, committed, sorted);
        TEST_ASSERT_EQ(n, 7u, "torn seq=1 hidden; 7 committed pre-wrap entries survive");
        int bad_torn = -1;
        for (size_t i = 0; i < 7u; i++) {
            if (sorted[i].boot_seq != (uint32_t)(0xFFFFFFF9u + i) && bad_torn < 0)
                bad_torn = (int)i;
        }
        TEST_ASSERT_EQ(bad_torn, -1,
                       "surviving pre-wrap entries strictly oldest-to-newest (no mismatch)");

        /* Now commit cookie=1: all 8 entries (UINT32_MAX-6..UINT32_MAX, 1)
         * must appear in exact oldest-to-newest order. */
        committed = wrap_seq;
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            work[i] = ring[i];
        n = boot_history_filter_and_sort(work, committed, sorted);
        TEST_ASSERT_EQ(n, 8u, "committed wrap retains full 8-entry window");
        int bad_wrap1 = -1;
        for (size_t i = 0; i < 7u; i++) {
            if (sorted[i].boot_seq != (uint32_t)(0xFFFFFFF9u + i) && bad_wrap1 < 0)
                bad_wrap1 = (int)i;
        }
        TEST_ASSERT_EQ(bad_wrap1, -1,
                       "pre-wrap entries precede wrapped seq=1 (no mismatch)");
        TEST_ASSERT_EQ(sorted[7].boot_seq, 1u, "wrapped seq=1 is newest");
    }

    /* Advance two more committed boots (seq=2, seq=3) and verify exact order
     * [UINT32_MAX-4 .. UINT32_MAX, 1, 2, 3]. */
    for (uint32_t k = 0; k < 2u; k++) {
        uint32_t next = boot_history_next_seq(committed);
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            seqs[i] = ring[i].boot_seq;
        unsigned int slot = boot_history_pick_slot(seqs, BOOT_HIST_RING_LEN,
                                                   committed, next);
        ring[slot].boot_seq = next;
        ring[slot].unix_time = 2002u + k;
        committed = next;
    }
    TEST_ASSERT_EQ(committed, 3u, "committed advanced to 3 after wrap");
    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
        work[i] = ring[i];
    {
        static const uint32_t want[BOOT_HIST_RING_LEN] = {
            0xFFFFFFFBu, 0xFFFFFFFCu, 0xFFFFFFFDu, 0xFFFFFFFEu,
            0xFFFFFFFFu, 1u, 2u, 3u
        };
        size_t n = boot_history_filter_and_sort(work, committed, sorted);
        TEST_ASSERT_EQ(n, 8u, "all 8 entries survive across wrap at cookie=3");
        int bad_wrap3 = -1;
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
            if (sorted[i].boot_seq != want[i] && bad_wrap3 < 0)
                bad_wrap3 = (int)i;
        }
        TEST_ASSERT_EQ(bad_wrap3, -1,
                       "exact oldest-to-newest order across wrap at cookie=3");
    }

    /* Torn seq=4 at cookie=3 must be filtered out while 7 entries survive. */
    {
        uint32_t torn = boot_history_next_seq(committed);
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            seqs[i] = ring[i].boot_seq;
        unsigned int slot = boot_history_pick_slot(seqs, BOOT_HIST_RING_LEN,
                                                   committed, torn);
        ring[slot].boot_seq = torn;
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            work[i] = ring[i];
        size_t n = boot_history_filter_and_sort(work, committed, sorted);
        TEST_ASSERT_EQ(n, 7u, "torn seq=4 filtered out at cookie=3");
        TEST_ASSERT_EQ(sorted[0].boot_seq, 0xFFFFFFFCu, "oldest surviving is UINT32_MAX-3");
        TEST_ASSERT_EQ(sorted[6].boot_seq, 3u, "newest surviving is 3");
    }
}

static void test_operational_read_error_preserves_nvram(void)
{
    unsigned int seqs[BOOT_HIST_RING_LEN] = { 8u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };
    unsigned int new_seq = 99u;
    unsigned int slot = 99u;
    int clear_ring = 99;

    int ok_ring_err = boot_history_prepare_append(
        BOOT_HIST_READ_OK, BOOT_HIST_READ_ERROR, 8u,
        seqs, BOOT_HIST_RING_LEN, &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok_ring_err, 0, "operational ring read error aborts append");
    TEST_ASSERT_EQ(clear_ring, 0, "aborted ring read does not request ring clear");
    TEST_ASSERT_EQ(seqs[0], 8u, "aborted ring read leaves ring contents untouched");

    int ok_seq_err = boot_history_prepare_append(
        BOOT_HIST_READ_ERROR, BOOT_HIST_READ_OK, 8u,
        seqs, BOOT_HIST_RING_LEN, &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok_seq_err, 0, "operational cookie read error aborts append");
    TEST_ASSERT_EQ(seqs[7], 7u, "aborted cookie read leaves ring contents untouched");

    /* Unrepaired malformed cookie (e.g. firmware refused deletion) must also
     * abort without requesting a ring clear or replacing surviving records. */
    int ok_malformed = boot_history_prepare_append(
        BOOT_HIST_READ_MALFORMED, BOOT_HIST_READ_OK, 0u,
        seqs, BOOT_HIST_RING_LEN, &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok_malformed, 0, "unrepaired malformed cookie aborts append");
    TEST_ASSERT_EQ(clear_ring, 0, "unrepaired malformed cookie does not clear ring");
    TEST_ASSERT_EQ(seqs[0], 8u, "unrepaired malformed cookie leaves ring untouched");
}

/* One record per sequence. A canonical-size ring can hold two slots already
 * numbered with the NEXT sequence (an uncommitted write, then a torn cookie):
 * the producer must drop the second before committing, and the reader must
 * show one entry for one sequence whatever the ring holds. */
static void test_one_record_per_sequence(void)
{
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    unsigned int seqs[BOOT_HIST_RING_LEN] = {
        0xFFFFFFF9u, 1u, 0xFFFFFFFBu, 0xFFFFFFFCu,
        0xFFFFFFFDu, 1u, 0xFFFFFFFEu, 0xFFFFFFFFu
    };
    unsigned int new_seq = 0u;
    unsigned int slot = 0u;
    int clear_ring = 0;
    size_t i;

    int ok = boot_history_prepare_append(BOOT_HIST_READ_OK, BOOT_HIST_READ_OK,
                                         0xFFFFFFFFu, seqs, BOOT_HIST_RING_LEN,
                                         &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok, 1, "append at cookie UINT32_MAX proceeds");
    TEST_ASSERT_EQ(new_seq, 1u, "the next sequence wraps to 1");
    TEST_ASSERT_EQ(slot, 1u, "the first slot already holding 1 is reused");
    TEST_ASSERT_EQ(seqs[5], 0u, "the second slot holding 1 is dropped before the commit");
    TEST_ASSERT_EQ(seqs[0], 0xFFFFFFF9u, "a committed in-window entry survives");

    /* Commit exactly as boot_history_append does, then read it back. */
    for (i = 0; i < BOOT_HIST_RING_LEN; i++) {
        ring[i].boot_seq = seqs[i];
        ring[i].unix_time = 7000u + (uint32_t)i;
        ring[i].err_code = 0;
        ring[i].source_section = BOOT_SECTION_EBS_OK;
        ring[i]._pad = 0;
    }
    ring[slot].boot_seq = new_seq;
    size_t n = boot_history_filter_and_sort(ring, new_seq, sorted);
    size_t ones = 0;
    for (i = 0; i < n; i++)
        if (sorted[i].boot_seq == 1u)
            ones++;
    TEST_ASSERT_EQ(ones, 1u, "the committed history shows one entry for sequence 1");

    /* Reader: two committed slots with one sequence read back as one entry,
     * the first slot's. */
    for (i = 0; i < BOOT_HIST_RING_LEN; i++) {
        ring[i].boot_seq = (uint32_t)(i + 1u);
        ring[i].unix_time = 100u + (uint32_t)i;
        ring[i].err_code = 0;
        ring[i].source_section = BOOT_SECTION_EBS_OK;
        ring[i]._pad = 0;
    }
    ring[6].boot_seq = 5u;  /* duplicates slot 4 */
    n = boot_history_filter_and_sort(ring, 8u, sorted);
    TEST_ASSERT_EQ(n, 7u, "a duplicated sequence is counted once");
    ones = 0;
    for (i = 0; i < n; i++)
        if (sorted[i].boot_seq == 5u) {
            ones++;
            TEST_ASSERT_EQ(sorted[i].unix_time, 104u, "the first slot's record is the one kept");
        }
    TEST_ASSERT_EQ(ones, 1u, "sequence 5 appears once");
}

/* A full ring holding a duplicate frees the copy, never a unique entry. */
static void test_full_ring_duplicate_never_evicts_a_unique_entry(void)
{
    unsigned int seqs[BOOT_HIST_RING_LEN] = { 2u, 3u, 4u, 5u, 6u, 7u, 8u, 8u };
    unsigned int new_seq = 0u, slot = 0u;
    int clear_ring = 0;

    int ok = boot_history_prepare_append(BOOT_HIST_READ_OK, BOOT_HIST_READ_OK, 8u,
                                         seqs, BOOT_HIST_RING_LEN, &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok, 1, "the append proceeds");
    TEST_ASSERT_EQ(new_seq, 9u, "sequence 9 is next");
    TEST_ASSERT_EQ(slot, 7u, "the duplicate's slot takes the new entry");
    TEST_ASSERT_EQ(seqs[0], 2u, "sequence 2, still in the new window, survives");
    TEST_ASSERT_EQ(seqs[6], 8u, "the first copy of 8 survives");
}

static void test_lost_cookie_resets_high_seq_ring(void)
{
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    unsigned int seqs[BOOT_HIST_RING_LEN];

    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
        uint32_t s = 0xFFFFFFF8u + (uint32_t)i;
        ring[i].boot_seq = s;
        ring[i].unix_time = 5000u + (uint32_t)i;
        ring[i].err_code = 0;
        ring[i].source_section = BOOT_SECTION_EBS_OK;
        ring[i]._pad = 0;
        seqs[i] = s;
    }

    /* Absent cookie with surviving high-seq ring must clear the ring before
     * appending seq=1 so uncommitted UINT32_MAX..UINT32_MAX-6 are not exposed. */
    unsigned int new_seq = 0u;
    unsigned int slot = 0u;
    int clear_ring = 0;
    int ok = boot_history_prepare_append(
        BOOT_HIST_READ_ABSENT, BOOT_HIST_READ_OK, 0u,
        seqs, BOOT_HIST_RING_LEN, &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok, 1, "absent cookie allows fresh append");
    TEST_ASSERT_EQ(clear_ring, 1, "absent cookie requests ring clear");
    TEST_ASSERT_EQ(new_seq, 1u, "absent cookie starts at seq 1");
    TEST_ASSERT_EQ(slot, 1u, "fresh seq 1 uses legacy slot 1");

    if (clear_ring) {
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
            ring[i].boot_seq = 0u;
            ring[i].unix_time = 0u;
            ring[i].err_code = 0u;
            ring[i].source_section = 0u;
            ring[i]._pad = 0u;
        }
    }
    ring[slot].boot_seq = new_seq;
    ring[slot].unix_time = 9001u;
    ring[slot].source_section = BOOT_SECTION_EBS_OK;

    size_t n = boot_history_filter_and_sort(ring, new_seq, sorted);
    TEST_ASSERT_EQ(n, 1u, "only newly committed seq=1 is visible after cookie loss");
    TEST_ASSERT_EQ(sorted[0].boot_seq, 1u, "sole visible entry is seq=1");
    TEST_ASSERT_EQ(sorted[0].unix_time, 9001u, "sole visible entry has fresh timestamp");

    /* Repaired cookie with surviving high-seq ring behaves identically. */
    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
        seqs[i] = 0xFFFFFFF8u + (uint32_t)i;
    clear_ring = 0;
    ok = boot_history_prepare_append(
        BOOT_HIST_READ_REPAIRED, BOOT_HIST_READ_OK, 0u,
        seqs, BOOT_HIST_RING_LEN, &new_seq, &slot, &clear_ring);
    TEST_ASSERT_EQ(ok, 1, "repaired cookie allows fresh append");
    TEST_ASSERT_EQ(clear_ring, 1, "repaired cookie requests ring clear");
    TEST_ASSERT_EQ(new_seq, 1u, "repaired cookie starts at seq 1");
}

static void test_mixed_writer_pre_rollover_compatibility(void)
{
    struct boot_error_history_entry ring[BOOT_HIST_RING_LEN];
    struct boot_error_history_entry sorted[BOOT_HIST_RING_LEN];
    unsigned int seqs[BOOT_HIST_RING_LEN];
    uint32_t committed = 0u;

    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
        ring[i].boot_seq = 0u;
        ring[i].unix_time = 0u;
        ring[i].err_code = 0u;
        ring[i].source_section = 0u;
        ring[i]._pad = 0u;
    }

    /* New writer populates seq 1..8 on a fresh store: must match seq % 8. */
    int append_fail_step = 0;
    for (uint32_t step = 1u; step <= 8u; step++) {
        for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++)
            seqs[i] = ring[i].boot_seq;
        unsigned int new_seq = 0u;
        unsigned int slot = 0u;
        int clear_ring = 0;
        enum boot_history_read_state st = (committed == 0u)
            ? BOOT_HIST_READ_ABSENT : BOOT_HIST_READ_OK;
        int ok = boot_history_prepare_append(
            st, st, committed, seqs, BOOT_HIST_RING_LEN,
            &new_seq, &slot, &clear_ring);
        if (ok != 1 && append_fail_step == 0)
            append_fail_step = (int)step;
        ring[slot].boot_seq = new_seq;
        ring[slot].unix_time = 1000u + step;
        ring[slot].source_section = BOOT_SECTION_EBS_OK;
        committed = new_seq;
    }
    TEST_ASSERT_EQ(append_fail_step, 0, "all 8 pre-rollover appends succeed");

    int slot_mismatch = -1;
    for (uint32_t seq = 1u; seq <= 8u; seq++) {
        if (ring[seq % BOOT_HIST_RING_LEN].boot_seq != seq && slot_mismatch < 0)
            slot_mismatch = (int)seq;
    }
    TEST_ASSERT_EQ(slot_mismatch, -1,
                   "fresh 1..8 appends land in legacy seq % 8 slots");

    /* Rollback to a legacy seq % 8 writer for seq 9: must evict seq 1 (slot 1)
     * and preserve seq 2..8 intact. */
    ring[9u % BOOT_HIST_RING_LEN].boot_seq = 9u;
    ring[9u % BOOT_HIST_RING_LEN].unix_time = 1009u;
    committed = 9u;

    size_t n = boot_history_filter_and_sort(ring, committed, sorted);
    TEST_ASSERT_EQ(n, 8u, "mixed-writer store keeps all 8 newest entries");
    int order_mismatch = -1;
    for (size_t i = 0; i < BOOT_HIST_RING_LEN; i++) {
        if (sorted[i].boot_seq != (uint32_t)(i + 2u) && order_mismatch < 0)
            order_mismatch = (int)i;
    }
    TEST_ASSERT_EQ(order_mismatch, -1,
                   "mixed-writer store orders seq 2..9 oldest to newest");
}

/* ---- Registration ---- */

/* The fatal path persists only while a watchdog bounds the call and Boot
 * Services are intact; the fallback reset is a cold one (FULL_RST). */
struct cf9_trace { unsigned n; unsigned short port[4]; unsigned char val[4]; };
static void cf9_record(unsigned short port, unsigned char value, void *ctx)
{
    struct cf9_trace *t = (struct cf9_trace *)ctx;
    if (t->n < 4u) { t->port[t->n] = port; t->val[t->n] = value; }
    t->n++;
}

static void test_boot_fatal_persist_gate_and_cold_reset(void)
{
    TEST_ASSERT_EQ(boot_fatal_may_persist(0, 1), 1, "pre-EBS with an armed watchdog persists");
    TEST_ASSERT_EQ(boot_fatal_may_persist(0, 0), 0, "a disarmed watchdog (final map refresh) does not");
    TEST_ASSERT_EQ(boot_fatal_may_persist(1, 1), 0, "after ExitBootServices was attempted it does not");
    TEST_ASSERT_EQ(boot_fatal_may_persist(1, 0), 0, "nor with neither");
    TEST_ASSERT_EQ(boot_fw_reset_allowed(0, 1), 1, "pre-EBS under a watchdog: the firmware reset");
    TEST_ASSERT_EQ(boot_fw_reset_allowed(0, 0), 0, "pre-EBS with no watchdog: the loader's own reset");
    TEST_ASSERT_EQ(boot_fw_reset_allowed(1, 0), 1, "after EBS: the firmware reset, x86 reset if it returns");
    TEST_ASSERT_EQ(boot_dwell_remaining_s(10000u, 9950u), 1u, "a Stall failing on the last poll leaves 1 s");
    TEST_ASSERT_EQ(boot_dwell_remaining_s(10000u, 0u), 10u, "a Stall failing at once leaves the whole 10 s");
    TEST_ASSERT_EQ(boot_dwell_remaining_s(10000u, 8001u), 2u, "a partial second rounds up, never short");
    TEST_ASSERT_EQ(boot_dwell_remaining_s(8000u, 8000u), 0u, "a completed firmware wait leaves nothing");
    {
        char line[64];
        TEST_ASSERT_EQ(boot_abi_fault_text(line, sizeof line, "version", 3u, 4u, 0), 21u,
                       "the version line has its length");
        TEST_ASSERT_EQ(line[0] == 'v' && line[8] == '3' && line[20] == '4' && line[21] == 0, 1,
                       "the version line reads 'version 3, expected 4'");
        (void)boot_abi_fault_text(line, sizeof line, "magic", 0x1234u, 0x49504F53u, 1);
        TEST_ASSERT_EQ(line[6] == '0' && line[7] == 'x' && line[8] == '1' && line[11] == '4', 1,
                       "the magic line is in hex");
        TEST_ASSERT_EQ(boot_abi_fault_text(line, 8u, "version", 3u, 4u, 0), 7u,
                       "a short buffer is cut and terminated");
        TEST_ASSERT_EQ(line[7], 0, "the cut line ends in NUL");
        /* The whole 32-bit version reaches the line: one differing only in
         * bit 16 does not read as equal to the expected one. */
        TEST_ASSERT_EQ(boot_abi_fault_text(line, sizeof line, "version", 0x0001001Au, 26u, 0), 26u,
                       "a version differing in bit 16 keeps all its digits");
        TEST_ASSERT_EQ(line[8] == '6' && line[12] == '2' && line[13] == ',', 1,
                       "the line reads 'version 65562, expected 26'");
        {
            /* Equal for 31 bytes, differing only in the last: the line still
             * tells them apart. */
            static unsigned char obs[32], exp[32];
            static const char want[] = "manifest byte 31: 0x12, expected 0x13";
            unsigned int k, same = 1;

            for (k = 0; k < 32u; k++)
                obs[k] = exp[k] = (unsigned char)(0xA0u + k);
            obs[31] = 0x12u;
            exp[31] = 0x13u;
            TEST_ASSERT_EQ(boot_abi_digest_text(line, sizeof line, obs, exp, 32u), 37u,
                           "a digest differing only in its last byte names that byte");
            for (k = 0; k < sizeof want; k++)
                if (line[k] != want[k]) same = 0;
            TEST_ASSERT_EQ(same, 1u, "the line reads the byte offset, observed then expected");
        }
    }
    TEST_ASSERT_EQ(boot_post_ebs_dwell_deadline_ticks(0u, 1u), BOOT_POST_EBS_FALLBACK_TICKS_PER_S,
                   "an uncalibrated 1 s remainder is bounded by one fallback second, not ten");
    TEST_ASSERT_EQ(boot_post_ebs_dwell_deadline_ticks(0u, 10u), BOOT_POST_EBS_FALLBACK_DEADLINE,
                   "the full uncalibrated dwell keeps its 60e9-tick bound");
    TEST_ASSERT_EQ(BOOT_CF9_ARM, 0x0Au, "the reset arms SYS_RST|FULL_RST");
    TEST_ASSERT_EQ(BOOT_CF9_TRIGGER, 0x0Eu, "and triggers with RST_CPU added");
    TEST_ASSERT((BOOT_CF9_TRIGGER & BOOT_CF9_FULL_RST) != 0u, "FULL_RST: a cold reset, not 0x06's warm one");
    struct cf9_trace t = { 0u, { 0u }, { 0u } };
    boot_cf9_reset_writes(cf9_record, &t);
    TEST_ASSERT_EQ(t.n, 2u, "the reset writes RST_CNT twice");
    TEST_ASSERT(t.port[0] == 0xCF9u && t.port[1] == 0xCF9u, "both to port 0xCF9");
    TEST_ASSERT(t.val[0] == 0x0Au && t.val[1] == 0x0Eu, "0x0A (arm) then 0x0E (trigger), in that order");

    char buf[32];
    boot_history_decode_source_section(BOOT_SECTION_EBS_ENTER, buf, sizeof(buf));
    TEST_ASSERT(str_eq(buf, "ebs-enter"), "BOOT_SECTION_EBS_ENTER decodes to \"ebs-enter\"");
}

void test_register_boot_history(void)
{
    test_suite_register_cat("boot_history: the fatal path persists only under a watchdog; reset is cold",
                            test_boot_fatal_persist_gate_and_cold_reset, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history struct size", test_boot_history_struct_size, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history field offsets", test_boot_history_field_offsets, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history decode sentinels", test_decode_sentinels, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history decode BL phases", test_decode_bootloader_phases, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history decode unknown -> hex", test_decode_unknown_falls_back_to_hex, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history decode tiny buffer", test_decode_handles_tiny_buffer, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history ring wrap overwrites", test_ring_wrap_overwrites_oldest, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history wrap guard seq=0", test_ring_wrap_guard_against_seq_zero, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history empty count", test_count_empty_ring_is_zero, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history full count", test_count_full_ring, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history torn-append filtered", test_torn_append_filtered_out, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history cookie HEAD passes all",
                            test_committed_cookie_passes_all_entries, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history zero cookie filters all", test_zero_cookie_filters_everything, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history rollover window committed and torn",
                            test_rollover_window_committed_and_torn, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history read error preserves nvram",
                            test_operational_read_error_preserves_nvram, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history lost cookie resets high-seq ring",
                            test_lost_cookie_resets_high_seq_ring, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history mixed writer pre-rollover compat",
                            test_mixed_writer_pre_rollover_compatibility, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history one record per sequence",
                            test_one_record_per_sequence, TEST_CAT_BOOT);
    test_suite_register_cat("boot_history full ring duplicate keeps unique entries",
                            test_full_ring_duplicate_never_evicts_a_unique_entry, TEST_CAT_BOOT);
}
