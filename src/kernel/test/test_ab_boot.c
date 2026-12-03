/* ============================================================================
 * test_ab_boot.c -- unit tests for the A/B boot metadata wire ABI (TODO-21).
 *
 * Covers the sec 1 pure-logic surface in include/boot/ab_boot_metadata.h:
 *   - default record is valid; factory slot/priority values
 *   - validator rejects bad magic / version / reserved-nonzero /
 *     out-of-range active_slot / wrong CRC
 *   - CRC covers payload but excludes the trailing crc32 field
 *   - newest-valid-copy selection (sec 7 redundant-copy read)
 *
 * Pure freestanding logic; no UEFI RT, no disk I/O (that storage adapter
 * lands in sec 2). Host smoke test covers the on-disk round trip later.
 * ============================================================================ */

#include "kernel/test/test.h"
#include "boot/ab_boot_metadata.h"
#include "kernel/fs/gpt.h"   /* gpt_ixfs_slot + IXFS slot type GUIDs (TODO-21 sec 3) */
#include "kernel/fs/partition.h" /* ab_meta_partition_eligible, ab_mark_good_base */
#include "kernel/drivers/blkdev.h"
#include "kernel/test/scratch.h"

static void ab_make_valid(struct ab_boot_metadata *m, unsigned int gen)
{
    unsigned int i;
    for (i = 0u; i < AB_BOOT_META_SIZE; i++)
        ((unsigned char *)m)[i] = 0u;
    m->generation = gen;
    m->active_slot = AB_BOOT_SLOT_A;
    m->slot[AB_BOOT_SLOT_A].priority = 1u;
    ab_boot_meta_finalize(m);
}

static void test_ab_boot_default_is_valid(void)
{
    struct ab_boot_metadata m;
    ab_boot_meta_default(&m);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 1u, "default record validates");
    TEST_ASSERT_EQ((uint64_t)m.active_slot, (uint64_t)AB_BOOT_SLOT_A, "default active slot = A");
    TEST_ASSERT_EQ((uint64_t)m.slot[AB_BOOT_SLOT_A].priority, 1u, "default slot A priority = 1");
    TEST_ASSERT_EQ((uint64_t)m.slot[AB_BOOT_SLOT_A].tries, 0u, "default slot A tries = 0");
    TEST_ASSERT_EQ((uint64_t)m.slot[AB_BOOT_SLOT_A].successful, 0u, "default slot A not successful");
}

static void test_ab_boot_validate_rejects_bad_magic(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.magic = 0xDEADBEEFu;  /* tamper after finalize */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "bad magic rejected");
}

static void test_ab_boot_validate_rejects_bad_version(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.version = AB_BOOT_META_VERSION + 1u;
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "future version rejected");
}

static void test_ab_boot_validate_rejects_reserved_nonzero(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.reserved = 1u;  /* forward-sentinel violation, CRC now also wrong */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "reserved-nonzero rejected");
}

static void test_ab_boot_validate_rejects_bad_active_slot(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.active_slot = AB_BOOT_SLOT_COUNT;  /* out of range */
    ab_boot_meta_finalize(&m);           /* re-CRC so only the range check fires */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "out-of-range active_slot rejected");
}

static void test_ab_boot_validate_rejects_bad_crc(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.slot[AB_BOOT_SLOT_B].tries ^= 0x5u;  /* flip payload, leave stored crc stale */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "payload tamper fails CRC");
}

static void test_ab_boot_crc_excludes_crc_field(void)
{
    /* Mutating only the crc32 field must not change the COMPUTED crc (it is
     * outside the covered range); is_valid then fails because stored != computed. */
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    unsigned int computed = ab_boot_meta_compute_crc(&m, AB_BOOT_META_SIZE);
    m.crc32 = computed ^ 0xFFFFFFFFu;
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_compute_crc(&m, AB_BOOT_META_SIZE),
                   (uint64_t)computed, "crc excludes the crc32 field itself");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "mismatched stored crc rejected");
}

static void test_ab_boot_select_newest_higher_generation_wins(void)
{
    struct ab_boot_metadata a, b;
    const struct ab_boot_metadata *win = (const struct ab_boot_metadata *)0;
    ab_make_valid(&a, 3u);
    ab_make_valid(&b, 7u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_select_newest(&a, &b, &win), 1u, "both valid -> select");
    TEST_ASSERT_EQ((uint64_t)(win == &b), 1u, "higher generation copy wins");
}

static void test_ab_boot_select_newest_one_invalid(void)
{
    struct ab_boot_metadata a, b;
    const struct ab_boot_metadata *win = (const struct ab_boot_metadata *)0;
    ab_make_valid(&a, 3u);
    ab_make_valid(&b, 7u);
    b.magic = 0u;  /* corrupt the newer copy */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_select_newest(&a, &b, &win), 1u, "one valid -> select");
    TEST_ASSERT_EQ((uint64_t)(win == &a), 1u, "the valid (older) copy is chosen");
}

static void test_ab_boot_select_newest_both_invalid(void)
{
    struct ab_boot_metadata a, b;
    const struct ab_boot_metadata *win = (const struct ab_boot_metadata *)0;
    ab_make_valid(&a, 3u);
    ab_make_valid(&b, 7u);
    a.magic = 0u;
    b.magic = 0u;
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_select_newest(&a, &b, &win), 0u, "both invalid -> 0");
    /* An absent copy is an invalid copy: never dereferenced, never chosen. */
    ab_make_valid(&b, 7u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_select_newest((const struct ab_boot_metadata *)0, &b, &win), 1u,
                   "absent a, valid b -> 1");
    TEST_ASSERT(win == &b, "absent a -> b wins");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_select_newest((const struct ab_boot_metadata *)0,
                                                        (const struct ab_boot_metadata *)0, &win), 0u,
                   "both absent -> 0");
}

static void test_ab_boot_validate_rejects_oob_tries(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.slot[AB_BOOT_SLOT_B].tries = AB_BOOT_MAX_TRIES + 1u;
    ab_boot_meta_finalize(&m);  /* CRC valid; only the domain check fires */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "tries > MAX rejected");
}

static void test_ab_boot_validate_rejects_oob_successful(void)
{
    struct ab_boot_metadata m;
    ab_make_valid(&m, 1u);
    m.slot[AB_BOOT_SLOT_A].successful = 2u;  /* non-boolean */
    ab_boot_meta_finalize(&m);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_is_valid(&m), 0u, "successful > 1 rejected");
}

/* ---- Selection state model (sec 3 ab_boot_meta_choose_slot) ---- */

/* Build a finalized record with explicit per-slot state. */
static void ab_make_record(struct ab_boot_metadata *m, unsigned int active,
                           unsigned int a_tries, unsigned int a_succ, unsigned int a_pri,
                           unsigned int b_tries, unsigned int b_succ, unsigned int b_pri)
{
    unsigned int i;
    for (i = 0u; i < AB_BOOT_META_SIZE; i++) ((unsigned char *)m)[i] = 0u;
    m->active_slot = active;
    m->slot[AB_BOOT_SLOT_A].tries = a_tries;
    m->slot[AB_BOOT_SLOT_A].successful = a_succ;
    m->slot[AB_BOOT_SLOT_A].priority = a_pri;
    m->slot[AB_BOOT_SLOT_B].tries = b_tries;
    m->slot[AB_BOOT_SLOT_B].successful = b_succ;
    m->slot[AB_BOOT_SLOT_B].priority = b_pri;
    ab_boot_meta_finalize(m);
}

static void test_ab_choose_fresh_prefers_a(void)
{
    struct ab_boot_metadata m;
    /* Factory shape: A pending priority 1, B blank. */
    ab_make_record(&m, AB_BOOT_SLOT_A, 0u, 0u, 1u, 0u, 0u, 0u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_A,
                   "fresh metadata boots Slot A");
}

static void test_ab_choose_rolls_back_exhausted_slot(void)
{
    struct ab_boot_metadata m;
    /* A exhausted (tries=MAX, never successful), B pending and viable.
     * Even though A has higher priority, A is unbootable -> choose B. */
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 0u, 5u, 0u, 0u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_B,
                   "exhausted active slot rolls back to the viable slot");
}

static void test_ab_choose_rolls_back_once_successful_exhausted(void)
{
    struct ab_boot_metadata m;
    /* A was marked successful but has since failed MAX times (tries=MAX),
     * B is viable. The exhausted slot must roll back EVEN THOUGH successful=1
     * and A has higher priority -- a once-good slot that later broke. */
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 1u, 9u, 0u, 0u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_B,
                   "exhausted once-successful slot still rolls back");
}

static void test_ab_choose_higher_priority_wins(void)
{
    struct ab_boot_metadata m;
    /* Both viable + successful; B has higher priority. */
    ab_make_record(&m, AB_BOOT_SLOT_A, 0u, 1u, 1u, 0u, 1u, 9u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_B,
                   "higher priority wins when both viable");
}

static void test_ab_choose_successful_breaks_priority_tie(void)
{
    struct ab_boot_metadata m;
    /* Equal priority; A successful, B only pending -> prefer successful A. */
    ab_make_record(&m, AB_BOOT_SLOT_B, 0u, 1u, 3u, 1u, 0u, 3u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_A,
                   "successful slot beats pending at equal priority");
}

static void test_ab_choose_lower_tries_breaks_tie(void)
{
    struct ab_boot_metadata m;
    /* Equal priority + both not-successful; A has more tries consumed. */
    ab_make_record(&m, AB_BOOT_SLOT_A, 2u, 0u, 1u, 0u, 0u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_B,
                   "lower-tries slot wins the final tie-break");
}

static void test_ab_choose_both_exhausted_falls_back_to_active(void)
{
    struct ab_boot_metadata m;
    /* Both unbootable -> fall back to the recorded active_slot (B here). */
    ab_make_record(&m, AB_BOOT_SLOT_B, AB_BOOT_MAX_TRIES, 0u, 1u,
                   AB_BOOT_MAX_TRIES, 0u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_choose_slot(&m), AB_BOOT_SLOT_B,
                   "both exhausted -> recorded active_slot");
}

/* ---- Selection decision + diagnostics (sec 4 ab_boot_meta_decide) ---- */

static void test_ab_all_exhausted_true_when_both_at_max(void)
{
    struct ab_boot_metadata m;
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 0u, 1u,
                   AB_BOOT_MAX_TRIES, 1u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_all_exhausted(&m), 1u,
                   "both slots at MAX tries -> all exhausted");
}

static void test_ab_all_exhausted_false_when_one_viable(void)
{
    struct ab_boot_metadata m;
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 0u, 1u, 0u, 0u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_all_exhausted(&m), 0u,
                   "one viable slot -> not all exhausted");
}

static void test_ab_least_bad_prefers_successful(void)
{
    struct ab_boot_metadata m;
    /* Both exhausted; B was once successful, A never -> least-bad is B. */
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 0u, 1u,
                   AB_BOOT_MAX_TRIES, 1u, 1u);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_least_bad_slot(&m), AB_BOOT_SLOT_B,
                   "least-bad prefers a previously-successful exhausted slot");
}

static void test_ab_decide_normal_reports_no_rollback(void)
{
    struct ab_boot_decision d;
    struct ab_boot_metadata m;
    /* Fresh: A viable + active -> NORMAL, slot A. */
    ab_make_record(&m, AB_BOOT_SLOT_A, 0u, 0u, 1u, 0u, 0u, 0u);
    d = ab_boot_meta_decide(&m);
    TEST_ASSERT_EQ((uint64_t)d.slot, AB_BOOT_SLOT_A, "decide normal -> slot A");
    TEST_ASSERT_EQ((uint64_t)d.reason, (uint64_t)AB_BOOT_SEL_NORMAL,
                   "viable active slot -> NORMAL reason");
}

static void test_ab_decide_classifies_rollback(void)
{
    struct ab_boot_decision d;
    struct ab_boot_metadata m;
    /* A active + exhausted, B viable -> ROLLBACK to B, from A at MAX tries. */
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 0u, 5u, 0u, 0u, 1u);
    d = ab_boot_meta_decide(&m);
    TEST_ASSERT_EQ((uint64_t)d.slot, AB_BOOT_SLOT_B, "decide rollback -> slot B");
    TEST_ASSERT_EQ((uint64_t)d.reason, (uint64_t)AB_BOOT_SEL_ROLLBACK,
                   "exhausted active slot -> ROLLBACK reason");
    TEST_ASSERT_EQ((uint64_t)d.from_slot, AB_BOOT_SLOT_A,
                   "rollback records the failed (active) slot");
    TEST_ASSERT_EQ((uint64_t)d.from_tries, (uint64_t)AB_BOOT_MAX_TRIES,
                   "rollback records the failed slot's try count");
}

static void test_ab_decide_priority_choice_is_not_rollback(void)
{
    struct ab_boot_decision d;
    struct ab_boot_metadata m;
    /* A active + viable, B higher priority + viable -> choose B but NORMAL,
     * since the active slot did not fail (priority policy, not a rollback). */
    ab_make_record(&m, AB_BOOT_SLOT_A, 0u, 1u, 1u, 0u, 1u, 9u);
    d = ab_boot_meta_decide(&m);
    TEST_ASSERT_EQ((uint64_t)d.slot, AB_BOOT_SLOT_B, "priority choice -> slot B");
    TEST_ASSERT_EQ((uint64_t)d.reason, (uint64_t)AB_BOOT_SEL_NORMAL,
                   "priority-driven choice of a viable active is NORMAL not ROLLBACK");
}

static void test_ab_decide_classifies_both_exhausted(void)
{
    struct ab_boot_decision d;
    struct ab_boot_metadata m;
    /* Both exhausted; B once successful -> BOTH_EXHAUSTED, least-bad slot B. */
    ab_make_record(&m, AB_BOOT_SLOT_A, AB_BOOT_MAX_TRIES, 0u, 1u,
                   AB_BOOT_MAX_TRIES, 1u, 1u);
    d = ab_boot_meta_decide(&m);
    TEST_ASSERT_EQ((uint64_t)d.reason, (uint64_t)AB_BOOT_SEL_BOTH_EXHAUSTED,
                   "no viable slot -> BOTH_EXHAUSTED reason");
    TEST_ASSERT_EQ((uint64_t)d.slot, AB_BOOT_SLOT_B,
                   "both-exhausted stopgap boots the least-bad (once-successful) slot");
}

/* ---- GPT primary/backup reconciliation (sec 3 ab_boot_meta_reconcile_gpt) ---- */

static void test_ab_reconcile_primary_has_md(void)
{
    /* primary valid + has MD -> use primary regardless of backup. */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(1, 1, 1, 1),
                   (uint64_t)AB_GPT_USE_PRIMARY, "primary valid+MD -> USE_PRIMARY");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(1, 1, 0, 0),
                   (uint64_t)AB_GPT_USE_PRIMARY, "primary valid+MD, backup invalid -> USE_PRIMARY");
}

static void test_ab_reconcile_backup_recovers(void)
{
    /* primary invalid + backup valid+MD -> recover from backup. */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(0, 0, 1, 1),
                   (uint64_t)AB_GPT_USE_BACKUP, "primary invalid, backup valid+MD -> USE_BACKUP");
}

static void test_ab_reconcile_both_valid_no_md(void)
{
    /* both valid + both no MD -> legitimate non-A/B disk. */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(1, 0, 1, 0),
                   (uint64_t)AB_GPT_NO_AB, "both valid, both no-MD -> NO_AB");
}

static void test_ab_reconcile_corrupt_states_fail_closed(void)
{
    /* Every state that is not cleanly authoritative/recoverable/agreeing is
     * FATAL -- the rollback-safety fail-closed contract. */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(0, 0, 0, 0),
                   (uint64_t)AB_GPT_FATAL, "both invalid -> FATAL");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(1, 0, 1, 1),
                   (uint64_t)AB_GPT_FATAL, "primary no-MD, backup has-MD (split-brain) -> FATAL");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(1, 1, 1, 0),
                   (uint64_t)AB_GPT_FATAL, "primary has-MD, backup valid no-MD (split-brain) -> FATAL");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(1, 0, 0, 0),
                   (uint64_t)AB_GPT_FATAL, "primary valid no-MD, backup invalid -> FATAL");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_reconcile_gpt(0, 0, 1, 0),
                   (uint64_t)AB_GPT_FATAL, "primary invalid, backup valid no-MD -> FATAL");
}

/* ---- Slot identity from GPT type GUID (sec 3 gpt_ixfs_slot) ---- */

static void test_ab_gpt_ixfs_slot_a(void)
{
    TEST_ASSERT_EQ((uint64_t)(int64_t)gpt_ixfs_slot(&GPT_GUID_IXFS), 0u,
                   "Slot A IXFS GUID -> slot 0");
}

static void test_ab_gpt_ixfs_slot_b(void)
{
    TEST_ASSERT_EQ((uint64_t)(int64_t)gpt_ixfs_slot(&GPT_GUID_IXFS_B), 1u,
                   "Slot B IXFS GUID -> slot 1");
}

static void test_ab_gpt_ixfs_slot_non_ixfs(void)
{
    /* A non-IXFS-family GUID returns -1 (not a slot). */
    TEST_ASSERT_EQ((uint64_t)(int64_t)gpt_ixfs_slot(&GPT_GUID_EFI_SYSTEM),
                   (uint64_t)(int64_t)-1, "EFI System GUID -> not a slot (-1)");
}

/* ---- Power-fail-atomic write target + generation (sec 7) ---- */

static void test_ab_write_target_overwrites_invalid_first(void)
{
    /* An invalid copy is safe to overwrite (carries no good state). */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_write_target(0, 0u, 1, 5u), 0u,
                   "copy0 invalid -> overwrite copy0");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_write_target(1, 5u, 0, 0u), 1u,
                   "copy1 invalid -> overwrite copy1");
}

static void test_ab_write_target_overwrites_older_when_both_valid(void)
{
    /* Both valid: overwrite the LOWER-generation copy so the newer survives. */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_write_target(1, 3u, 1, 7u), 0u,
                   "copy0 older (gen 3 < 7) -> overwrite copy0");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_write_target(1, 9u, 1, 4u), 1u,
                   "copy1 older (gen 4 < 9) -> overwrite copy1");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_write_target(1, 6u, 1, 6u), 0u,
                   "generation tie -> deterministic copy0");
}

static void test_ab_next_generation_strictly_greater(void)
{
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_next_generation(0, 0u, 0, 0u), 1u,
                   "no valid copy (blank/corrupt) -> generation 1");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_next_generation(1, 4u, 0, 0u), 5u,
                   "one valid gen 4 -> 5");
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_next_generation(1, 4u, 1, 9u), 10u,
                   "max(4,9)+1 = 10");
}

static void test_ab_next_generation_ceiling(void)
{
    /* hi == 0xFFFFFFFE is still writable: +1 = 0xFFFFFFFF, strictly greater. */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_next_generation(1, 0xFFFFFFFEu, 0, 0u),
                   0xFFFFFFFFu, "gen 0xFFFFFFFE -> 0xFFFFFFFF (still writable)");
    /* hi == 0xFFFFFFFF is exhausted: no strictly-greater value -> refuse (0). */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_next_generation(1, 0xFFFFFFFFu, 0, 0u),
                   0u, "gen 0xFFFFFFFF exhausted -> refuse sentinel 0");
    /* An INVALID copy at 0xFFFFFFFF is ignored (only valid copies bound hi). */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_next_generation(0, 0xFFFFFFFFu, 1, 3u),
                   4u, "invalid copy ignored -> max(valid)=3 -> 4");
}

static void test_ab_write_compose_at_ceiling_wins(void)
{
    /* Interaction: copy0 valid gen 0xFFFFFFFE, copy1 invalid. write_target picks
     * copy1; next_generation = 0xFFFFFFFF. select_newest must then pick the
     * just-written copy1 (0xFFFFFFFF > 0xFFFFFFFE), not the preserved copy0. */
    struct ab_boot_metadata c0, c1;
    const struct ab_boot_metadata *win = (const struct ab_boot_metadata *)0;
    ab_make_valid(&c0, 0xFFFFFFFEu);     /* valid, gen 0xFFFFFFFE */
    for (unsigned int i = 0u; i < AB_BOOT_META_SIZE; i++)
        ((unsigned char *)&c1)[i] = 0u;  /* copy1 invalid (magic 0) */
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_write_target(1, 0xFFFFFFFEu, 0, 0u), 1u,
                   "ceiling: overwrite the invalid copy1");
    unsigned int ng = ab_boot_meta_next_generation(1, 0xFFFFFFFEu, 0, 0u);
    TEST_ASSERT_EQ((uint64_t)ng, 0xFFFFFFFFu, "ceiling: new gen 0xFFFFFFFF");
    /* Simulate the write landing in copy1 at the new generation. */
    ab_make_valid(&c1, ng);
    TEST_ASSERT_EQ((uint64_t)ab_boot_meta_select_newest(&c0, &c1, &win), 1u,
                   "both valid after ceiling write");
    TEST_ASSERT_EQ((uint64_t)(win == &c1), 1u,
                   "just-written copy1 (0xFFFFFFFF) wins over preserved copy0");
}

/* A metadata range may only be written inside a usable interval that excludes
 * the header and its own entry array (a CRC-valid but overlapping GPT would
 * otherwise route the attempt charge into the entry array). */
static void test_ab_gpt_usable_layout(void)
{
    /* Standard primary (header 1, entries 2..33) and backup (entries
     * 966..997, header 999) on a 1000-block disk, usable 34..965. */
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 34, 965, 999), 1u,
                   "standard primary layout accepted");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(999, 966, 32, 34, 965, 999), 1u,
                   "standard backup layout accepted");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 20, 965, 999), 0u,
                   "usable interval over the entry array refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(999, 966, 32, 34, 970, 999), 0u,
                   "usable interval over the backup entry array refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 1, 965, 999), 0u,
                   "usable interval over the primary header refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 34, 999, 999), 0u,
                   "usable interval reaching the alternate header refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 34, 980, 999), 0u,
                   "primary alone may not claim the backup array's blocks");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(999, 966, 32, 10, 965, 999), 0u,
                   "backup alone may not claim the primary array's blocks");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 34, 966, 999), 1u,
                   "interval ending right before the mirror array accepted");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 900, 100, 999), 0u,
                   "inverted usable interval refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 0, 34, 965, 999), 0u,
                   "empty entry array refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(999, 3, 32, 40, 965, 999), 0u,
                   "backup array before the usable interval refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 970, 32, 34, 965, 999), 0u,
                   "primary array after the usable interval refused");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_usable_layout_ok(1, 2, 32, 34, ~0ull, 999), 0u,
                   "UINT64_MAX last usable LBA refused without wrap");
}

/* Writes need both copies' array extents on record and must miss them. */
static void test_ab_meta_write_ok(void)
{
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(100, 16, 999, 1, 2, 32, 1, 966, 32), 1u,
                   "extent clear of both known arrays accepted");
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(100, 16, 999, 1, 2, 32, 0, 0, 0), 0u,
                   "unknown backup layout: no write");
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(100, 16, 999, 0, 0, 0, 1, 966, 32), 0u,
                   "unknown primary layout: no write");
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(500, 16, 999, 1, 2, 32, 1, 510, 32), 0u,
                   "extent over a displaced backup array refused");
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(980, 19, 999, 1, 2, 32, 1, 966, 8), 1u,
                   "extent ending right before the backup header accepted");
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(980, 20, 999, 1, 2, 32, 1, 966, 8), 0u,
                   "extent reaching the backup header refused");
    TEST_ASSERT_EQ((uint64_t)ab_meta_write_ok(1, 4, 999, 1, 40, 8, 1, 966, 8), 0u,
                   "extent over the primary header refused");
}

/* Mark-good writes only the metadata-type partition at the published range on
 * the mounted root's disk; an unknown disk never matches. */
static void test_ab_meta_partition_eligible(void)
{
    struct partition_info pi;

    __builtin_memset(&pi, 0, sizeof(pi));
    pi.disk_index = 1;
    pi.is_ab_meta = 1;
    pi.start_lba = 2048;
    pi.sector_count = 16;
    TEST_ASSERT_EQ((uint64_t)ab_meta_partition_eligible(&pi, 1, 2048, 16), 1u,
                   "metadata partition on the mounted disk at the published range");
    TEST_ASSERT_EQ((uint64_t)ab_meta_partition_eligible(&pi, 0, 2048, 16), 0u,
                   "same range on another disk refused");
    TEST_ASSERT_EQ((uint64_t)ab_meta_partition_eligible(&pi, -1, 2048, 16), 0u,
                   "unknown mounted disk refused");
    TEST_ASSERT_EQ((uint64_t)ab_meta_partition_eligible(&pi, 1, 2048, 32), 0u,
                   "different published extent refused");
    TEST_ASSERT_EQ((uint64_t)ab_meta_partition_eligible(&pi, 1, 4096, 16), 0u,
                   "different published LBA refused");
    pi.is_ab_meta = 0;
    TEST_ASSERT_EQ((uint64_t)ab_meta_partition_eligible(&pi, 1, 2048, 16), 0u,
                   "a data partition at the same LBA refused");
    TEST_ASSERT_EQ((uint64_t)gpt_is_ab_meta(&GPT_GUID_AB_META), 1u,
                   "ABMeta type GUID recognised");
    TEST_ASSERT_EQ((uint64_t)gpt_is_ab_meta(&GPT_GUID_IXFS), 0u,
                   "IXFS type GUID is not ABMeta");
}

/* Mark-good builds only on a valid record; two invalid copies are refused,
 * never replaced by defaults. */
static void test_ab_mark_good_base(void)
{
    struct ab_boot_metadata c0, c1, out;

    ab_make_valid(&c0, 5u);
    ab_make_valid(&c1, 7u);
    TEST_ASSERT_EQ((uint64_t)ab_mark_good_base(&c0, 1, &c1, 1, &out), 0u,
                   "two valid copies: base found");
    TEST_ASSERT_EQ((uint64_t)out.generation, 7u, "base is the newest copy");
    TEST_ASSERT_EQ((uint64_t)ab_mark_good_base(&c0, 1, &c1, 0, &out), 0u,
                   "one valid copy: base found");
    TEST_ASSERT_EQ((uint64_t)out.generation, 5u, "base is the valid copy");
    __builtin_memset(&out, 0xA5, sizeof(out));
    TEST_ASSERT_EQ((uint64_t)(ab_mark_good_base(&c0, 0, &c1, 0, &out) == -1), 1u,
                   "two invalid copies refused");
    TEST_ASSERT_EQ((uint64_t)out.magic, 0xA5A5A5A5u, "refusal leaves the output untouched");
}


/* ---- GPT fixture: a RAM disk the kernel reader parses, so the kernel and
 * the loader can be held to the same acceptance rules. ---- */

struct gpt_fx {
    uint8_t *img;
    uint32_t ss;
    uint64_t sectors;
    uint32_t writes;
    uint32_t esize;      /* GPT entry size; 0 means 128 */
    uint64_t fail_lba;   /* a read touching this LBA fails ... */
    uint32_t fail_left;  /* ... this many times */
};

static int gpt_fx_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    struct gpt_fx *fx = (struct gpt_fx *)data;

    if (lba >= fx->sectors || count > fx->sectors - lba)
        return -1;
    if (fx->fail_left && fx->fail_lba >= lba && fx->fail_lba < lba + count) {
        fx->fail_left--;
        return -1;
    }
    __builtin_memcpy(buf, fx->img + lba * fx->ss, (size_t)count * fx->ss);
    return 0;
}

static int gpt_fx_write(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    struct gpt_fx *fx = (struct gpt_fx *)data;

    if (lba >= fx->sectors || count > fx->sectors - lba)
        return -1;
    __builtin_memcpy(fx->img + lba * fx->ss, buf, (size_t)count * fx->ss);
    fx->writes++;
    return 0;
}

static void fx_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void fx_le64(uint8_t *p, uint64_t v)
{
    fx_le32(p, (uint32_t)v);
    fx_le32(p + 4, (uint32_t)(v >> 32));
}

/* One GPT copy: header at hdr_lba naming an array of n entries at arr_lba,
 * whose entry 0 is an ABMeta partition at LBA fu .. fu + 15. */
static void gpt_fx_copy(struct gpt_fx *fx, uint64_t hdr_lba, uint64_t alt_lba,
                        uint64_t arr_lba, uint32_t n, uint32_t hsize,
                        uint64_t fu, uint64_t lu)
{
    uint8_t *arr = fx->img + arr_lba * fx->ss;
    uint8_t *h = fx->img + hdr_lba * fx->ss;
    const struct gpt_guid *t = &GPT_GUID_AB_META;
    uint32_t es = fx->esize ? fx->esize : 128u;

    __builtin_memset(arr, 0, (size_t)n * es);
    fx_le32(arr, t->data1);
    arr[4] = (uint8_t)t->data2; arr[5] = (uint8_t)(t->data2 >> 8);
    arr[6] = (uint8_t)t->data3; arr[7] = (uint8_t)(t->data3 >> 8);
    __builtin_memcpy(arr + 8, t->data4, 8);
    arr[16] = 0x11;                       /* unique GUID: any non-zero value */
    fx_le64(arr + 32, fu);
    fx_le64(arr + 40, fu + 15u);

    __builtin_memset(h, 0, fx->ss);
    fx_le64(h, GPT_SIGNATURE);
    fx_le32(h + 8, 0x00010000u);
    fx_le32(h + 12, hsize);
    fx_le64(h + 24, hdr_lba);
    fx_le64(h + 32, alt_lba);
    fx_le64(h + 40, fu);
    fx_le64(h + 48, lu);
    fx_le64(h + 72, arr_lba);
    fx_le32(h + 80, n);
    fx_le32(h + 84, es);
    fx_le32(h + 88, gpt_crc32(arr, n * es));
    fx_le32(h + 16, gpt_crc32(h, hsize));
}

/* A whole disk: protective MBR, both copies with n entries each. */
static void gpt_fx_disk(struct gpt_fx *fx, uint32_t n, uint32_t hsize)
{
    uint64_t last = fx->sectors - 1u;
    uint64_t blocks = ((uint64_t)n * (fx->esize ? fx->esize : 128u) + fx->ss - 1u) / fx->ss;
    uint8_t *mbr = fx->img;

    __builtin_memset(fx->img, 0, (size_t)(fx->sectors * fx->ss));
    mbr[446 + 4] = 0xEE;
    fx_le32(mbr + 446 + 8, 1u);
    fx_le32(mbr + 446 + 12, (uint32_t)last);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    gpt_fx_copy(fx, 1u, last, 2u, n, hsize, 2u + blocks, last - 1u - blocks);
    gpt_fx_copy(fx, last, 1u, last - blocks, n, hsize, 2u + blocks, last - 1u - blocks);
}

static struct blkdev gpt_fx_dev(struct gpt_fx *fx)
{
    struct blkdev d;

    __builtin_memset(&d, 0, sizeof(d));
    d.name[0] = 'g'; d.name[1] = 'f'; d.name[2] = 'x';
    d.sector_size = fx->ss;
    d.sector_count = fx->sectors;
    d.read = gpt_fx_read;
    d.write = gpt_fx_write;
    d.driver_data = fx;
    d.active = 1;
    return d;
}

/* The kernel reader validates the whole declared array (256 entries, past
 * the 128 it retains) and finds the ABMeta entry the loader would. */
static void test_ab_gpt_kernel_full_array(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 256u, 92u);
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "256-entry GPT accepted");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "one used entry");
    TEST_ASSERT_EQ((uint64_t)gpt_is_ab_meta(&t.parts[0].type_guid), 1u, "ABMeta entry found");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "a healthy disk is not written");
}

/* A torn primary array with an intact primary header falls back to the
 * backup, as the loader does, and the primary is rebuilt from it. */
static void test_ab_gpt_kernel_torn_primary_array(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 128u, 92u);
    fx.img[2u * 512u + 100u] ^= 0x5A;            /* primary entry 0, name bytes */
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "backup used after a primary array CRC failure");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "the backup's entry is found");
    TEST_ASSERT_EQ((uint64_t)(fx.img[2u * 512u + 100u] == 0), 1u, "primary array rebuilt");
}

/* On a 4 KiB disk a header longer than 512 bytes is checksummed over its
 * declared length, from the sector itself. */
static void test_ab_gpt_kernel_long_header_4k(void)
{
    TEST_SCRATCH_KBUF(img, 512u * 4096u);
    struct gpt_fx fx = { (uint8_t *)img, 4096u, 512u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 128u, 600u);
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "600-byte header on 4 KiB sectors accepted");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "its entry is found");
}

/* A primary whose read fails is retried once; when it still fails the
 * backup serves discovery read-only and the primary is never rewritten: it
 * may hold a newer map than the backup. */
static void test_ab_gpt_kernel_io_error_no_repair(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 128u, 92u);
    fx.fail_lba = 2u;
    fx.fail_left = 1u;
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "a transient primary error is retried");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 0u, "the retried primary is writable");

    fx.fail_left = 2u;
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "backup used after a lasting primary read error");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "the backup's entry is found");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 1u, "a possibly stale backup map is read-only");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "an unreadable primary is not rewritten");
}

/* Entry k of the copy whose header is at hdr_lba becomes a used partition
 * first..last (any non-zero type); both CRCs are recomputed. */
static void gpt_fx_add_entry(struct gpt_fx *fx, uint64_t hdr_lba, uint32_t k,
                             uint64_t first, uint64_t last)
{
    uint8_t *h = fx->img + hdr_lba * fx->ss;
    uint64_t arr_lba = (uint64_t)h[72] | ((uint64_t)h[73] << 8) | ((uint64_t)h[74] << 16) |
                       ((uint64_t)h[75] << 24);
    uint32_t n = (uint32_t)h[80] | ((uint32_t)h[81] << 8) | ((uint32_t)h[82] << 16);
    uint32_t es = fx->esize ? fx->esize : 128u;
    uint32_t hsize = (uint32_t)h[12] | ((uint32_t)h[13] << 8);
    uint8_t *e = fx->img + arr_lba * fx->ss + (uint64_t)k * es;

    __builtin_memset(e, 0, es);
    e[0] = 0xA5;                                  /* a non-empty type GUID */
    e[16] = (uint8_t)(0x20u + k);
    fx_le64(e + 32, first);
    fx_le64(e + 40, last);
    fx_le32(h + 88, gpt_crc32(fx->img + arr_lba * fx->ss, n * es));
    fx_le32(h + 16, 0u);
    fx_le32(h + 16, gpt_crc32(h, hsize));
}

/* A primary past the parser's limits (2048 entries) is unknown, not
 * corrupt: the backup serves discovery read-only and nothing is rebuilt. */
static void test_ab_gpt_kernel_unsupported_no_repair(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    uint8_t *h = (uint8_t *)img + 512u;

    gpt_fx_disk(&fx, 128u, 92u);
    fx_le32(h + 80, 2048u);
    fx_le32(h + 16, 0u);
    fx_le32(h + 16, gpt_crc32(h, 92u));
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "backup used beside an over-limit primary");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 1u, "published read-only");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "an over-limit primary is never rebuilt");
}

/* Two used entries sharing blocks make the copy invalid; the backup, which
 * has no overlap, is used. */
static void test_ab_gpt_kernel_partition_overlap(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 128u, 92u);
    gpt_fx_add_entry(&fx, 1u, 1u, 40u, 100u);    /* overlaps ABMeta 34..49 */
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "the non-overlapping backup is used");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "only the backup's single entry is published");
}

/* More used entries than the kernel registers (33 > GPT_MAX_RESULTS) are
 * unsupported, so a boot root past the limit is never silently dropped. */
static void test_ab_gpt_kernel_too_many_used(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    uint32_t k;

    gpt_fx_disk(&fx, 128u, 92u);
    for (k = 1; k <= GPT_MAX_RESULTS; k++)
        gpt_fx_add_entry(&fx, 1u, k, 100u + k * 10u, 100u + k * 10u + 9u);
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.read_only, 1u, "33 used entries: primary unsupported, backup read-only");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "the backup's one entry is published");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "nothing is rebuilt over the larger table");
}

/* A primary whose header is checksum-valid but declares a different layout
 * than the backup is not rebuilt from it, even when its array is torn: the
 * backup's array would land on space the primary gave to a partition. */
static void test_ab_gpt_kernel_rebuild_layout_mismatch(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 128u, 92u);
    /* the backup: 256 entries, usable from LBA 66 */
    gpt_fx_copy(&fx, 2047u, 1u, 2047u - 64u, 256u, 92u, 66u, 2047u - 65u);
    fx.img[2u * 512u + 100u] ^= 0x5A;            /* tear the primary array */
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "the backup serves discovery");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 1u, "read-only, as the primary's map is unknown");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "no rebuild over the primary's usable space");
}

/* A newer primary map with the backup's geometry: entry 0 resized, so the
 * primary header expects a different array CRC. With that array torn, the
 * backup's older map must not be written over it. */
static void test_ab_gpt_kernel_rebuild_newer_map(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    uint8_t *e = (uint8_t *)img + 2u * 512u;

    gpt_fx_disk(&fx, 128u, 92u);
    gpt_fx_add_entry(&fx, 1u, 0u, 34u, 99u);     /* the newer map: entry 0 grown */
    e[0] = 0xA5;                                  /* keep entry 0 a used entry */
    e[100] ^= 0x5A;                               /* then the array is torn */
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "the backup serves discovery");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 1u, "read-only beside a newer primary map");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "the newer primary is not overwritten");
}

/* A checksum-valid header at LBA 1 that names another location belongs to
 * an unknown map: the backup serves read-only and nothing is written. */
static void test_ab_gpt_kernel_misplaced_header(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    uint8_t *h = (uint8_t *)img + 512u;

    gpt_fx_disk(&fx, 128u, 92u);
    fx_le64(h + 24, 7u);                          /* MyLBA names LBA 7 */
    fx_le32(h + 16, 0u);
    fx_le32(h + 16, gpt_crc32(h, 92u));           /* and stays checksum-valid */
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "the backup serves discovery");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 1u, "read-only beside a header of unknown map");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "LBA 1 and the primary array are not rewritten");
}

/* A GPT name with a non-ASCII unit decodes to '?', never to a cut-short
 * name: "BlackBox" followed by U+00E9 must not read as "BlackBox". */
static void test_ab_gpt_name_non_ascii(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    static const char nm[] = "BlackBox";
    uint64_t hl[2] = { 1u, 2047u };
    uint32_t c, k;

    gpt_fx_disk(&fx, 128u, 92u);
    for (c = 0; c < 2u; c++) {
        uint8_t *h = fx.img + hl[c] * 512u;
        uint64_t arr = (uint64_t)h[72] | ((uint64_t)h[73] << 8) | ((uint64_t)h[74] << 16);
        uint8_t *e = fx.img + arr * 512u;

        for (k = 0; k < 8u; k++) {
            e[56 + k * 2u] = (uint8_t)nm[k];
            e[57 + k * 2u] = 0u;
        }
        e[56 + 16] = 0xE9;                         /* U+00E9 */
        e[57 + 16] = 0x00;
        fx_le32(h + 88, gpt_crc32(e, 128u * 128u));
        fx_le32(h + 16, 0u);
        fx_le32(h + 16, gpt_crc32(h, 92u));
    }
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "the table parses");
    TEST_ASSERT(t.count >= 1 && t.parts[0].name[8] == '?' && t.parts[0].name[9] == '\0',
                "the non-ASCII unit decodes to '?', keeping the name longer than BlackBox");
}

/* The Basic Data read-only attribute (bit 60) makes a partition read-only;
 * the same bit on another type means nothing. */
static void test_ab_gpt_entry_read_only(void)
{
    struct gpt_entry e;

    __builtin_memset(&e, 0, sizeof(e));
    e.type_guid = GPT_GUID_MS_BASIC_DATA;
    TEST_ASSERT_EQ(gpt_entry_read_only(&e), 0, "a plain Basic Data entry is writable");
    e.attributes = GPT_BASIC_DATA_ATTR_READ_ONLY;
    TEST_ASSERT_EQ(gpt_entry_read_only(&e), 1, "bit 60 on Basic Data is read-only");
    e.type_guid = GPT_GUID_AB_META;
    TEST_ASSERT_EQ(gpt_entry_read_only(&e), 0, "bit 60 on another type is that type's own bit");
}

/* X: is the BlackBox on the boot disk only. */
static void test_ab_boot_blackbox_disk(void)
{
    struct partition_info pi;

    __builtin_memset(&pi, 0, sizeof(pi));
    pi.fs_type = PART_FS_FAT32;
    pi.disk_index = 1;
    __builtin_memcpy(pi.gpt_name, "blackbox", 9);
    TEST_ASSERT_EQ(partition_is_boot_blackbox(&pi, 1), 1, "the boot disk's BlackBox, any case");
    TEST_ASSERT_EQ(partition_is_boot_blackbox(&pi, 0), 0, "a BlackBox on another disk is not X:");
    TEST_ASSERT_EQ(partition_is_boot_blackbox(&pi, -1), 0, "nor any BlackBox when the boot disk is unknown");
    pi.fs_type = 0;
    TEST_ASSERT_EQ(partition_is_boot_blackbox(&pi, 1), 1,
                   "a failed probe still counts, so a duplicate stays ambiguous");
    TEST_ASSERT_EQ(partition_blackbox_usable(1, PART_FS_FAT32, 1), 1, "one FAT32 BlackBox, all disks scanned");
    TEST_ASSERT_EQ(partition_blackbox_usable(2, PART_FS_FAT32, 1), 0, "two named BlackBox: ambiguous");
    TEST_ASSERT_EQ(partition_blackbox_usable(1, 0, 1), 0, "a failed probe: not mounted");
    TEST_ASSERT_EQ(partition_blackbox_usable(1, PART_FS_FAT32, 0), 0, "an unscanned disk: the boot disk is unsure");
    __builtin_memcpy(pi.gpt_name, "BlackBox?", 10);
    TEST_ASSERT_EQ(partition_is_boot_blackbox(&pi, 1), 0, "a longer name is not BlackBox");
}

/* A torn primary array that reads as more than 32 used entries is corrupt,
 * not unsupported: its header still names the backup's map, so it is
 * rebuilt and the partitions stay writable. */
static void test_ab_gpt_kernel_torn_over_limit(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    uint8_t *e = (uint8_t *)img + 2u * 512u;
    uint32_t k;

    gpt_fx_disk(&fx, 128u, 92u);
    for (k = 1; k <= GPT_MAX_RESULTS + 2u; k++) {   /* garbage, CRC not updated */
        uint8_t *x = e + (uint64_t)k * 128u;
        x[0] = 0x77;
        fx_le64(x + 32, 100u + k * 10u);
        fx_le64(x + 40, 100u + k * 10u + 9u);
    }
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "the backup is used");
    TEST_ASSERT_EQ((uint64_t)t.read_only, 0u, "a torn array is corrupt, so not read-only");
    TEST_ASSERT(fx.writes > 0u, "the primary is rebuilt from the matching backup");
    TEST_ASSERT_EQ((uint64_t)e[128u], 0u, "the garbage entry is gone");
}

/* The used-entry rule shared with the loader. */
static void test_ab_gpt_extents_rule(void)
{
    unsigned long long ok[4] = { 34u, 49u, 50u, 100u };
    unsigned long long ov[4] = { 34u, 49u, 49u, 100u };
    unsigned long long out[2] = { 34u, 3000u };

    TEST_ASSERT_EQ((uint64_t)ab_gpt_extents_ok(ok, 2u, 34u, 2014u), 1u, "adjacent extents pass");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_extents_ok(ov, 2u, 34u, 2014u), 0u, "a shared block fails");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_extents_ok(out, 1u, 34u, 2014u), 0u, "past last usable fails");
    TEST_ASSERT_EQ((uint64_t)ab_gpt_extents_ok(ok, 0u, 34u, 2014u), 1u, "no used entries pass");
}

/* 1024-byte entries on 512-byte sectors, as the loader accepts. */
static void test_ab_gpt_kernel_large_entries(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 1024u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 32u, 92u);
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "1024-byte entries accepted");
    TEST_ASSERT_EQ((uint64_t)t.count, 1u, "the entry is decoded");
    TEST_ASSERT_EQ((uint64_t)gpt_is_ab_meta(&t.parts[0].type_guid), 1u, "its type is read");
}

/* An entry outside the usable interval makes its copy invalid, and the
 * other copy, intact, is used. */
static void test_ab_gpt_kernel_entry_range(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;
    uint8_t *h = (uint8_t *)img + 512u;
    uint8_t *e = (uint8_t *)img + 2u * 512u;

    gpt_fx_disk(&fx, 128u, 92u);
    fx_le64(e + 32, 1u);                          /* start over the primary header */
    fx_le32(h + 88, gpt_crc32(e, 128u * 128u));
    fx_le32(h + 16, 0u);
    fx_le32(h + 16, gpt_crc32(h, 92u));
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 1u, "backup used when a primary entry leaves the usable LBAs");
    TEST_ASSERT_EQ((uint64_t)t.parts[0].start_lba, 34u, "the backup's in-range entry is published");
}

/* A backup-only disk whose usable interval covers the primary array's
 * blocks is refused before any rebuild writes. */
static void test_ab_gpt_kernel_overlap_refused(void)
{
    TEST_SCRATCH_KBUF(img, 2048u * 512u);
    struct gpt_fx fx = { (uint8_t *)img, 512u, 2048u, 0u, 0u, 0u, 0u };
    struct blkdev d;
    struct gpt_table t;

    gpt_fx_disk(&fx, 128u, 92u);
    gpt_fx_copy(&fx, 2047u, 1u, 2047u - 32u, 128u, 92u, 2u, 2047u - 33u);
    fx.img[512u] = 0;                             /* primary header unreadable */
    d = gpt_fx_dev(&fx);
    t = gpt_parse(&d, fx.img);
    TEST_ASSERT_EQ((uint64_t)t.valid, 0u, "overlapping usable interval refused");
    TEST_ASSERT_EQ((uint64_t)fx.writes, 0u, "nothing is written");
}

void test_register_ab_boot(void)
{
    test_suite_register_cat("ab_boot: kernel GPT over-limit primary not rebuilt",
                            test_ab_gpt_kernel_unsupported_no_repair, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT refuses overlapping partitions",
                            test_ab_gpt_kernel_partition_overlap, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT more used entries than registered",
                            test_ab_gpt_kernel_too_many_used, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT no rebuild over a different layout",
                            test_ab_gpt_kernel_rebuild_layout_mismatch, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT keeps a newer primary map",
                            test_ab_gpt_kernel_rebuild_newer_map, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT misplaced valid header keeps backup read-only",
                            test_ab_gpt_kernel_misplaced_header, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: GPT name non-ASCII unit is not a terminator", test_ab_gpt_name_non_ascii,
                            TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: GPT Basic Data read-only attribute", test_ab_gpt_entry_read_only,
                            TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: BlackBox X: only on the boot disk", test_ab_boot_blackbox_disk,
                            TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT torn over-limit array is corrupt",
                            test_ab_gpt_kernel_torn_over_limit, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: shared GPT used-entry rule",
                            test_ab_gpt_extents_rule, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT checks the whole array",
                            test_ab_gpt_kernel_full_array, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT falls back on a torn primary array",
                            test_ab_gpt_kernel_torn_primary_array, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT long header on 4 KiB sectors",
                            test_ab_gpt_kernel_long_header_4k, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT refuses an overlapping layout",
                            test_ab_gpt_kernel_overlap_refused, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT never rewrites an unreadable primary",
                            test_ab_gpt_kernel_io_error_no_repair, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT decodes 1024-byte entries",
                            test_ab_gpt_kernel_large_entries, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: kernel GPT checks entry ranges",
                            test_ab_gpt_kernel_entry_range, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: A/B write needs both GPT layouts known",
                            test_ab_meta_write_ok, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: default record is valid",
                            test_ab_boot_default_is_valid, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects bad magic",
                            test_ab_boot_validate_rejects_bad_magic, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects bad version",
                            test_ab_boot_validate_rejects_bad_version, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects reserved-nonzero",
                            test_ab_boot_validate_rejects_reserved_nonzero, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects out-of-range active_slot",
                            test_ab_boot_validate_rejects_bad_active_slot, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects payload tamper (CRC)",
                            test_ab_boot_validate_rejects_bad_crc, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects out-of-domain tries",
                            test_ab_boot_validate_rejects_oob_tries, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: validator rejects non-boolean successful",
                            test_ab_boot_validate_rejects_oob_successful, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: CRC excludes the crc32 field",
                            test_ab_boot_crc_excludes_crc_field, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: select newest -- higher generation wins",
                            test_ab_boot_select_newest_higher_generation_wins, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: select newest -- one invalid copy",
                            test_ab_boot_select_newest_one_invalid, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: select newest -- both invalid",
                            test_ab_boot_select_newest_both_invalid, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- fresh prefers A",
                            test_ab_choose_fresh_prefers_a, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- rolls back exhausted slot",
                            test_ab_choose_rolls_back_exhausted_slot, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- rolls back once-successful exhausted slot",
                            test_ab_choose_rolls_back_once_successful_exhausted, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- higher priority wins",
                            test_ab_choose_higher_priority_wins, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- successful breaks priority tie",
                            test_ab_choose_successful_breaks_priority_tie, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- lower tries breaks tie",
                            test_ab_choose_lower_tries_breaks_tie, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: choose slot -- both exhausted falls back to active",
                            test_ab_choose_both_exhausted_falls_back_to_active, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: all exhausted -- true when both at MAX",
                            test_ab_all_exhausted_true_when_both_at_max, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: all exhausted -- false when one viable",
                            test_ab_all_exhausted_false_when_one_viable, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: least-bad -- prefers once-successful slot",
                            test_ab_least_bad_prefers_successful, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: decide -- normal reports no rollback",
                            test_ab_decide_normal_reports_no_rollback, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: decide -- classifies rollback + failed slot",
                            test_ab_decide_classifies_rollback, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: decide -- priority choice is not a rollback",
                            test_ab_decide_priority_choice_is_not_rollback, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: decide -- classifies both-exhausted stopgap",
                            test_ab_decide_classifies_both_exhausted, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: reconcile GPT -- primary has metadata",
                            test_ab_reconcile_primary_has_md, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: reconcile GPT -- backup recovers primary",
                            test_ab_reconcile_backup_recovers, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: reconcile GPT -- both valid no metadata",
                            test_ab_reconcile_both_valid_no_md, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: reconcile GPT -- corrupt states fail closed",
                            test_ab_reconcile_corrupt_states_fail_closed, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: gpt_ixfs_slot -- Slot A GUID",
                            test_ab_gpt_ixfs_slot_a, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: gpt_ixfs_slot -- Slot B GUID",
                            test_ab_gpt_ixfs_slot_b, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: gpt_ixfs_slot -- non-IXFS GUID rejected",
                            test_ab_gpt_ixfs_slot_non_ixfs, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: write target -- overwrites invalid copy first",
                            test_ab_write_target_overwrites_invalid_first, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: write target -- overwrites older copy when both valid",
                            test_ab_write_target_overwrites_older_when_both_valid, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: next generation -- strictly greater than valid copies",
                            test_ab_next_generation_strictly_greater, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: next generation -- ceiling (0xFFFFFFFE writable, 0xFFFFFFFF refused)",
                            test_ab_next_generation_ceiling, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: write compose -- just-written copy wins at ceiling",
                            test_ab_write_compose_at_ceiling_wins, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: GPT usable interval excludes header and entry array",
                            test_ab_gpt_usable_layout, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: mark-good targets the mounted disk's metadata partition",
                            test_ab_meta_partition_eligible, TEST_CAT_BOOT);
    test_suite_register_cat("ab_boot: mark-good refuses two invalid copies",
                            test_ab_mark_good_base, TEST_CAT_BOOT);
}
