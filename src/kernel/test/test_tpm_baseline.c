/* ============================================================================
 * test_tpm_baseline.c -- measured-boot baseline pure-core tests
 *
 * Format / validate / compare / generation logic (MMIO-free, no live TPM). The
 * live snapshot / enroll / verify wrappers are validated against QEMU swtpm.
 * ============================================================================ */

#include "kernel/test/test.h"
#include "kernel/tpm.h"
#include "kernel/klog.h"   /* klog_entry_t.message cap -- the guidance lines must fit */
#include "kernel/tpm_baseline.h"
#include "kernel/tpm_replay.h"        /* TPM_REPLAY_* verdicts */
#include "kernel/tpm_nv.h"          /* TPM_NV_INDEX_BASELINE */
#include "kernel/tpm_pcr_alloc.h"   /* tpm_pcr_baseline_pcrs (canonical set) */
#include "kernel/tpm_transport.h"
#include "kernel/tpm_headless_authz.h"
#include "kernel/tpm_enroll_gate.h"   /* tpm_t_test_install/restore (no-transport path) */
#include "kernel/mm/pmm.h"            /* pmm_alloc_fail_next (save-level allocation failure) */
#include "kernel/boot_proto_descriptor.h"
#include "kernel/tpm_authz.h"          /* tpm_authz_test_clear_authority */
#include "kernel/smbios.h"             /* golden fw-hash from its primary source */
#include "kernel/crypto/sha256.h"
#include "kernel/test/tpm_fake_tis.h"  /* shared fake-TIS: NV + PCR content */
#include "libc/string.h"

/* The measured PCR set the baseline canonically pins (matches tpm_baseline.c). */
static const uint8_t k_baseline_pcrs[TPM_BASELINE_MAX_PCRS] =
    { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 11u };

/* Build a CANONICAL well-formed golden baseline: the full measured PCR set in
 * the expected index order, all present, plus SB state + firmware hash. */
static void make_golden(struct tpm_baseline *b)
{
    uint32_t i;
    memset(b, 0, sizeof(*b));
    b->alg = TPM_ALG_SHA256;
    b->generation = 1u;
    b->pcr_count = TPM_BASELINE_MAX_PCRS;
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++) {
        b->pcrs[i].index = k_baseline_pcrs[i];
        b->pcrs[i].present = 1u;
        memset(b->pcrs[i].digest, (int)(0xA0u + i), TPM_BASELINE_DIGEST);
    }
    b->secure_boot = 1u;
    b->secure_boot_valid = 1u;
    b->fw_hash_present = 1u;
    memset(b->fw_hash, 0xCC, TPM_BASELINE_DIGEST);
    tpm_baseline_finalize(b);
}

static void test_baseline_finalize_validate(void)
{
    struct tpm_baseline b;
    struct tpm_baseline out;

    make_golden(&b);
    TEST_ASSERT_EQ(tpm_baseline_finalize(&b), (uint32_t)sizeof(struct tpm_baseline),
                   "finalize returns blob size");
    TEST_ASSERT_EQ(b.magic, TPM_BASELINE_MAGIC, "finalize stamps magic");
    TEST_ASSERT_EQ((uint32_t)b.version, (uint32_t)TPM_BASELINE_VERSION, "finalize stamps version");
    TEST_ASSERT_EQ((uint32_t)b.size, (uint32_t)sizeof(struct tpm_baseline), "finalize stamps size");

    TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&b, sizeof(b), &out), 1,
                   "well-formed canonical baseline validates");
    TEST_ASSERT_EQ((uint32_t)out.generation, 1u, "validate copies fields into the aligned out");

    /* NULL out / truncated blob -> reject. */
    TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&b, sizeof(b), 0), 0,
                   "NULL out rejected");
    TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&b, sizeof(b) - 1u, &out), 0,
                   "truncated blob rejected");
    /* Corrupt magic -> reject. */
    {
        struct tpm_baseline c = b;
        c.magic ^= 0xFFu;
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "bad magic rejected");
    }
    /* Wrong version -> reject. */
    {
        struct tpm_baseline c = b;
        c.version = (uint16_t)(TPM_BASELINE_VERSION + 1u);
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "bad version rejected");
    }
    /* Tampered body without recomputing crc -> reject (crc covers the body). */
    {
        struct tpm_baseline c = b;
        c.pcrs[0].digest[0] ^= 0xFFu;
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "body tamper without crc fixup rejected");
    }
    /* CANONICAL-STRUCTURE attacks (CRC-valid but hollow) -- all rejected: */
    /* pcr_count != full measured set. */
    {
        struct tpm_baseline c = b;
        c.pcr_count = 2u;
        tpm_baseline_finalize(&c);
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "non-full pcr_count rejected");
    }
    /* Every PCR present=0 -> pins nothing -> reject (F-B1). */
    {
        struct tpm_baseline c = b;
        uint32_t i;
        for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++) c.pcrs[i].present = 0u;
        tpm_baseline_finalize(&c);
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "all-absent PCR set rejected (pins nothing)");
    }
    /* PARTIAL present-set (8 of 9) -> reject: a verifiable baseline must pin the
     * FULL measured set, else the unpinned PCR's changes go unverified (F-RV3). */
    {
        struct tpm_baseline c = b;
        c.pcrs[4].present = 0u;
        tpm_baseline_finalize(&c);
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "partial present-set rejected (must pin all measured PCRs)");
    }
    /* Wrong PCR index order -> reject. */
    {
        struct tpm_baseline c = b;
        c.pcrs[0].index = 9u;
        tpm_baseline_finalize(&c);
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "wrong PCR index order rejected");
    }
    /* Out-of-range boolean flag -> reject. */
    {
        struct tpm_baseline c = b;
        c.secure_boot = 2u;
        tpm_baseline_finalize(&c);
        TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&c, sizeof(c), &out), 0,
                       "non-boolean flag rejected");
    }
}

static void test_baseline_compare(void)
{
    struct tpm_baseline g, c;
    make_golden(&g);

    /* Identical current snapshot -> MATCH. */
    c = g;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MATCH,
                   "identical snapshot matches");

    /* A changed PCR digest -> MISMATCH. */
    c = g; c.pcrs[0].digest[5] ^= 0xFFu;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "changed PCR digest -> mismatch");

    /* A golden PCR no longer present in current -> MISMATCH. */
    c = g; c.pcrs[1].present = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "golden PCR absent in current -> mismatch");

    /* Secure Boot state change -> MISMATCH. */
    c = g; c.secure_boot = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "SB state change -> mismatch");
    /* SB readability change (valid->unknown) -> MISMATCH (never a silent match). */
    c = g; c.secure_boot_valid = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "SB readability change -> mismatch");

    /* Firmware-version hash change -> MISMATCH. */
    c = g; c.fw_hash[0] ^= 0xFFu;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "firmware-version hash change -> mismatch");

    /* Different hash bank -> MISMATCH. */
    c = g; c.alg = TPM_ALG_SHA384;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "different bank -> mismatch");

    /* NULL args -> CMP_BADARG. */
    TEST_ASSERT_EQ((int)tpm_baseline_compare(0, &c), (int)TPM_BASELINE_CMP_BADARG,
                   "NULL golden -> badarg");
}

static void test_baseline_rotation(void)
{
    TEST_ASSERT_EQ(tpm_baseline_rotation_ok(1u, 2u), 1, "higher generation accepted");
    TEST_ASSERT_EQ(tpm_baseline_rotation_ok(2u, 2u), 0, "equal generation rejected (no rollback)");
    TEST_ASSERT_EQ(tpm_baseline_rotation_ok(5u, 3u), 0, "lower generation rejected (rollback)");
}

/* The build-time ABI-manifest digest accessor. Pure: it reads only the const
 * `.bootproto` descriptor linked into this same kernel, so it is safe to call
 * from a test (no live boot infrastructure, no MMIO, no init). */
static void test_abi_manifest_digest(void)
{
    uint8_t d[BOOT_PROTO_ABI_DIGEST_LEN];
    uint8_t z[BOOT_PROTO_ABI_DIGEST_LEN];
    uint32_t i, nonzero = 0u;

    memset(z, 0, sizeof(z));
    memset(d, 0xEE, sizeof(d));

    TEST_ASSERT_EQ(boot_proto_abi_digest(d), 1, "digest available in a built kernel");
    for (i = 0; i < (uint32_t)BOOT_PROTO_ABI_DIGEST_LEN; i++)
        nonzero |= d[i];
    TEST_ASSERT_EQ((int)(nonzero != 0u), 1, "digest is not all-zero");
    TEST_ASSERT_EQ(memcmp(d, kernel_boot_proto.sha256, BOOT_PROTO_ABI_DIGEST_LEN), 0,
                   "digest equals the .bootproto descriptor sha256");
    /* Control: the comparison above would also pass if BOTH sides were zeroed,
     * which is exactly the corruption shape the accessor must refuse. */
    TEST_ASSERT_EQ((int)(memcmp(d, z, BOOT_PROTO_ABI_DIGEST_LEN) != 0), 1,
                   "control: the compared digest is genuinely non-zero");

    /* Two calls agree -- the descriptor is immutable, so the value is stable. */
    memset(z, 0, sizeof(z));
    TEST_ASSERT_EQ(boot_proto_abi_digest(z), 1, "second call succeeds");
    TEST_ASSERT_EQ(memcmp(d, z, BOOT_PROTO_ABI_DIGEST_LEN), 0, "digest is stable across calls");

    TEST_ASSERT_EQ(boot_proto_abi_digest(0), 0, "NULL out -> 0, no fault");
}

/* The fail-closed branches, driven through the pure seam. kernel_boot_proto is
 * const and linked into the image, so these are the ONLY way to prove that a
 * corrupt descriptor returns 0 AND leaves no stale bytes behind -- which is the
 * safety property the whole ABI binding rests on. */
static void test_abi_manifest_digest_corruption(void)
{
    struct boot_proto_descriptor d;
    uint8_t out[BOOT_PROTO_ABI_DIGEST_LEN];
    uint8_t zero[BOOT_PROTO_ABI_DIGEST_LEN];
    uint32_t i;

    memset(zero, 0, sizeof(zero));

    /* Control: a well-formed synthetic descriptor succeeds, so the failures
     * below are attributable to the corruption and not to the fixture. */
    memset(&d, 0, sizeof(d));
    d.magic = BOOT_PROTO_DESCRIPTOR_MAGIC;
    for (i = 0; i < (uint32_t)BOOT_PROTO_ABI_DIGEST_LEN; i++)
        d.sha256[i] = (uint8_t)(i + 1u);
    memset(out, 0xEE, sizeof(out));
    TEST_ASSERT_EQ(boot_proto_abi_digest_from(&d, out), 1, "control: well-formed descriptor -> 1");
    TEST_ASSERT_EQ(memcmp(out, d.sha256, BOOT_PROTO_ABI_DIGEST_LEN), 0,
                   "control: digest copied verbatim");

    /* Bad magic -> 0, and the prefilled sentinel must be wiped. */
    d.magic = BOOT_PROTO_DESCRIPTOR_MAGIC ^ 0xFFu;
    memset(out, 0xEE, sizeof(out));
    TEST_ASSERT_EQ(boot_proto_abi_digest_from(&d, out), 0, "bad magic -> 0");
    TEST_ASSERT_EQ(memcmp(out, zero, BOOT_PROTO_ABI_DIGEST_LEN), 0,
                   "bad magic zeroes the output (no stale bytes)");

    /* Valid magic but an all-zero digest -> 0, output still wiped. */
    d.magic = BOOT_PROTO_DESCRIPTOR_MAGIC;
    memset(d.sha256, 0, sizeof(d.sha256));
    memset(out, 0xEE, sizeof(out));
    TEST_ASSERT_EQ(boot_proto_abi_digest_from(&d, out), 0, "all-zero digest -> 0");
    TEST_ASSERT_EQ(memcmp(out, zero, BOOT_PROTO_ABI_DIGEST_LEN), 0,
                   "all-zero digest zeroes the output");

    /* A single non-zero byte anywhere is enough -- the scan must cover the
     * whole field, not just its head. */
    memset(out, 0xEE, sizeof(out));
    d.sha256[BOOT_PROTO_ABI_DIGEST_LEN - 1] = 0x01u;
    TEST_ASSERT_EQ(boot_proto_abi_digest_from(&d, out), 1,
                   "non-zero in the LAST byte is still a digest");

    /* NULL descriptor -> 0, output wiped. */
    memset(out, 0xEE, sizeof(out));
    TEST_ASSERT_EQ(boot_proto_abi_digest_from(0, out), 0, "NULL descriptor -> 0");
    TEST_ASSERT_EQ(memcmp(out, zero, BOOT_PROTO_ABI_DIGEST_LEN), 0,
                   "NULL descriptor zeroes the output");

    /* The live accessor is the seam applied to the linked descriptor. */
    {
        uint8_t live[BOOT_PROTO_ABI_DIGEST_LEN];
        uint8_t via[BOOT_PROTO_ABI_DIGEST_LEN];
        TEST_ASSERT_EQ(boot_proto_abi_digest(live), 1, "live accessor succeeds");
        TEST_ASSERT_EQ(boot_proto_abi_digest_from(&kernel_boot_proto, via), 1,
                       "seam over the linked descriptor succeeds");
        TEST_ASSERT_EQ(memcmp(live, via, BOOT_PROTO_ABI_DIGEST_LEN), 0,
                       "live accessor equals the seam over kernel_boot_proto");
    }
}

/* Presence semantics for the ABI-manifest digest. This is the distinction the
 * section exists to make: the manifest binds the kernel ABI identity into the
 * baseline, and a presence disagreement in EITHER direction must be a mismatch
 * (unlike the fw-hash, which is legitimately optional). */
static void test_baseline_abi_manifest_compare(void)
{
    struct tpm_baseline g, c;

    make_golden(&g);
    g.abi_manifest_present = 1u;
    memset(g.abi_manifest, 0x5A, TPM_BASELINE_DIGEST);
    tpm_baseline_finalize(&g);

    /* Control: two populated, EQUAL manifests still match. Without this the
     * mismatch assertions below would all pass against a compare that simply
     * rejected everything. */
    c = g;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MATCH,
                   "control: equal populated manifests match");

    /* A changed manifest digest -> MISMATCH (a different kernel ABI ran). */
    c = g; c.abi_manifest[3] ^= 0xFFu;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "changed ABI manifest -> mismatch");

    /* Golden bound, current absent -> MISMATCH (the binding cannot be dropped). */
    c = g; c.abi_manifest_present = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "golden bound + current absent -> mismatch");

    /* Golden UNBOUND, current bound -> MISMATCH. This is the asymmetric case a
     * one-way gate would silently pass: a pre-binding baseline would keep
     * reporting VERIFIED forever while attesting nothing about the ABI. */
    {
        struct tpm_baseline legacy;
        make_golden(&legacy);   /* leaves abi_manifest_present = 0 */
        TEST_ASSERT_EQ((int)legacy.abi_manifest_present, 0,
                       "control: the legacy fixture really is unbound");
        TEST_ASSERT_EQ((int)tpm_baseline_compare(&legacy, &g), (int)TPM_BASELINE_MISMATCH,
                       "legacy unbound golden + bound current -> mismatch");
    }

    /* The fw-hash gate stays ONE-WAY on purpose: SMBIOS can be genuinely
     * absent, so a golden without a firmware hash is a legitimate state. */
    c = g; g.fw_hash_present = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MATCH,
                   "fw-hash stays one-way: golden absent + current present matches");
}

/* A stored blob claiming a manifest it does not carry is a shape no honest
 * enroll can produce, so validate must refuse it rather than canonicalize it. */
static void test_baseline_validate_manifest_shape(void)
{
    struct tpm_baseline b, out;

    /* Control: present=1 WITH a real digest validates. */
    make_golden(&b);
    b.abi_manifest_present = 1u;
    memset(b.abi_manifest, 0x77, TPM_BASELINE_DIGEST);
    tpm_baseline_finalize(&b);
    TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&b, (uint32_t)sizeof(b), &out), 1,
                   "control: present manifest with a real digest validates");

    /* present=1 with an all-zero digest -> rejected, even with a valid CRC. */
    memset(b.abi_manifest, 0, TPM_BASELINE_DIGEST);
    tpm_baseline_finalize(&b);
    TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&b, (uint32_t)sizeof(b), &out), 0,
                   "CRC-valid blob claiming a present but all-zero manifest is rejected");

    /* present=0 with a zero digest is the legacy shape and still validates --
     * it must stay parseable so compare can report it as a mismatch rather
     * than the blob being read as corrupt. */
    b.abi_manifest_present = 0u;
    tpm_baseline_finalize(&b);
    TEST_ASSERT_EQ(tpm_baseline_validate((const uint8_t *)&b, (uint32_t)sizeof(b), &out), 1,
                   "legacy unbound blob still validates (compare reports it, not validate)");
}

/* Per-PCR comparison detail. tpm_baseline_compare answers "does this boot
 * match" and stops at the first difference, so it cannot say WHICH PCR moved --
 * and on a scalar difference it never looks at a PCR at all. These assert that
 * compare_pcrs answers that question independently of the scalars. */
static void test_baseline_compare_pcrs(void)
{
    struct tpm_baseline g, c;
    uint8_t st[TPM_BASELINE_MAX_PCRS];
    uint8_t i, n;

    /* Control: an identical snapshot verifies every slot. Without this a
     * detector that returned VERIFIED unconditionally would pass the
     * attribution cases below. */
    make_golden(&g);
    make_golden(&c);
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    TEST_ASSERT_EQ(n, (uint8_t)TPM_BASELINE_MAX_PCRS,
                   "one status per golden PCR slot");
    for (i = 0; i < n; i++)
        TEST_ASSERT_EQ(st[i], (uint8_t)BOOT_INTEGRITY_VERIFIED,
                       "identical snapshot verifies every PCR");

    /* PCR 4 alone moved: slot 4 is MISMATCH and NOTHING else is. This is the
     * attribution the report needs -- the overall verdict already said
     * MISMATCH, the per-PCR detail is what names the culprit. */
    make_golden(&c);
    memset(c.pcrs[4].digest, 0x5A, TPM_BASELINE_DIGEST);
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    TEST_ASSERT_EQ(n, (uint8_t)TPM_BASELINE_MAX_PCRS, "count unchanged");
    for (i = 0; i < n; i++)
        TEST_ASSERT_EQ(st[i],
                       (i == 4u) ? (uint8_t)BOOT_INTEGRITY_MISMATCH
                                 : (uint8_t)BOOT_INTEGRITY_VERIFIED,
                       "only the PCR that differs is reported as mismatched");
    /* Attribution must follow the PCR INDEX, not the array position. Asserting
     * the fixture's own `g.pcrs[4].index == 4` proved nothing: every snapshot
     * shares make_golden's ordering, so a positional `pcrs[i]` comparison would
     * pass the whole suite. PERMUTING the current entries while preserving each
     * index/digest pair is what distinguishes the two. */
    make_golden(&c);
    {
        struct tpm_baseline_pcr tmp = c.pcrs[1];
        c.pcrs[1] = c.pcrs[7];
        c.pcrs[7] = tmp;
    }
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    for (i = 0; i < n; i++)
        TEST_ASSERT_EQ(st[i], (uint8_t)BOOT_INTEGRITY_VERIFIED,
                       "matching by index, a permuted current snapshot verifies");

    /* And when an index genuinely disappears from the current snapshot, ONLY
     * the golden PCR that lost its match is blamed. */
    make_golden(&c);
    c.pcrs[3].index = 20u;      /* PCR 3 no longer present; PCR 20 appears */
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    for (i = 0; i < n; i++)
        TEST_ASSERT_EQ(st[i],
                       (i == 3u) ? (uint8_t)BOOT_INTEGRITY_MISMATCH
                                 : (uint8_t)BOOT_INTEGRITY_VERIFIED,
                       "a golden index absent from the current snapshot is the "
                       "only one blamed");

    /* A golden PCR that the current boot can no longer produce is a mismatch,
     * not a pass -- the measured state changed even though no digest differs. */
    make_golden(&c);
    c.pcrs[6].present = 0u;
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    TEST_ASSERT_EQ(st[6], (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "golden PCR now unreadable is a mismatch");
    TEST_ASSERT_EQ(st[5], (uint8_t)BOOT_INTEGRITY_VERIFIED,
                   "its neighbours are untouched");

    /* A golden that pins nothing for a slot leaves that PCR UNVERIFIED, never
     * mismatched -- reporting a mismatch there would invent a culprit. */
    make_golden(&g);
    g.pcrs[2].present = 0u;
    make_golden(&c);
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    TEST_ASSERT_EQ(st[2], (uint8_t)BOOT_INTEGRITY_NO_BASELINE,
                   "unpinned golden slot reports no-baseline, not mismatch");

    /* THE SCALAR CASE, which is why this function exists. A Secure Boot change
     * makes tpm_baseline_compare return MISMATCH before it inspects a single
     * PCR; the per-PCR detail must still show the PCRs as they actually
     * compared, so the report cannot read as PCR tampering. */
    make_golden(&g);
    make_golden(&c);
    c.secure_boot = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c), (int)TPM_BASELINE_MISMATCH,
                   "control: a Secure Boot change is an overall mismatch");
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    TEST_ASSERT_EQ(n, (uint8_t)TPM_BASELINE_MAX_PCRS,
                   "per-PCR detail is produced even on a scalar mismatch");
    for (i = 0; i < n; i++)
        TEST_ASSERT_EQ(st[i], (uint8_t)BOOT_INTEGRITY_VERIFIED,
                       "a scalar-caused mismatch does not blame any PCR");

    /* Different banks make no digest comparable, so nothing may look verified. */
    make_golden(&c);
    c.alg = TPM_ALG_SHA1;
    n = tpm_baseline_compare_pcrs(&g, &c, st, TPM_BASELINE_MAX_PCRS);
    for (i = 0; i < n; i++)
        TEST_ASSERT_EQ(st[i], (uint8_t)BOOT_INTEGRITY_MISMATCH,
                       "a bank disagreement leaves no PCR verified");

    /* Bad arguments write nothing and report 0 -- which the caller must read as
     * NOT EVALUATED, never as a clean pass. Asserted with a canary rather than
     * by return value alone, so "returns 0 but scribbled anyway" still fails. */
    make_golden(&c);
    memset(st, 0xEE, sizeof(st));
    TEST_ASSERT_EQ(tpm_baseline_compare_pcrs((const struct tpm_baseline *)0, &c,
                                             st, TPM_BASELINE_MAX_PCRS), 0u,
                   "NULL golden reports nothing evaluated");
    TEST_ASSERT_EQ(st[0], 0xEEu, "NULL golden writes no status");
    TEST_ASSERT_EQ(tpm_baseline_compare_pcrs(&g, (const struct tpm_baseline *)0,
                                             st, TPM_BASELINE_MAX_PCRS), 0u,
                   "NULL current reports nothing evaluated");
    TEST_ASSERT_EQ(st[0], 0xEEu, "NULL current writes no status");
    TEST_ASSERT_EQ(tpm_baseline_compare_pcrs(&g, &c, (uint8_t *)0,
                                             TPM_BASELINE_MAX_PCRS), 0u,
                   "NULL out buffer writes no status");
    TEST_ASSERT_EQ(tpm_baseline_compare_pcrs(&g, &c, st, 0u), 0u,
                   "zero capacity evaluates nothing");
    TEST_ASSERT_EQ(st[0], 0xEEu, "zero capacity writes no status");

    /* An oversized pcr_count is rejected rather than walked. */
    {
        struct tpm_baseline bad;
        make_golden(&bad);
        bad.pcr_count = (uint8_t)(TPM_BASELINE_MAX_PCRS + 1u);
        TEST_ASSERT_EQ(tpm_baseline_compare_pcrs(&bad, &c, st,
                                                 TPM_BASELINE_MAX_PCRS), 0u,
                       "oversized golden pcr_count is refused");
        TEST_ASSERT_EQ(st[0], 0xEEu, "oversized golden writes no status");
        make_golden(&bad);
        bad.pcr_count = (uint8_t)(TPM_BASELINE_MAX_PCRS + 1u);
        TEST_ASSERT_EQ(tpm_baseline_compare_pcrs(&g, &bad, st,
                                                 TPM_BASELINE_MAX_PCRS), 0u,
                       "oversized current pcr_count is refused");
    }

    /* A short buffer is honoured rather than overrun. The count alone cannot
     * show this -- an implementation that wrote all 9 entries and returned 3
     * would pass -- so the assertion is on GUARD BYTES past the stated
     * capacity, which must survive untouched. */
    {
        uint8_t guarded[TPM_BASELINE_MAX_PCRS];
        uint8_t k;
        memset(guarded, 0xEE, sizeof(guarded));
        TEST_ASSERT_EQ(tpm_baseline_compare_pcrs(&g, &c, guarded, 3u), 3u,
                       "count is clamped to the caller's capacity");
        for (k = 3u; k < TPM_BASELINE_MAX_PCRS; k++)
            TEST_ASSERT_EQ(guarded[k], 0xEEu,
                           "nothing is written past the stated capacity");
        TEST_ASSERT(guarded[0] != 0xEEu, "control: the in-capacity slots WERE written");
    }
}

/* The verify WRAPPER's per-PCR out-params, on the path this suite can reach
 * without a full NV-blob fake: with no transport installed the NV read fails,
 * verify returns NO_TPM, and the contract is that it publishes NO verdict and
 * reports NOTHING evaluated. The sentinel must be zeroed by verify itself, so
 * the buffers are POISONED first -- a wrapper that simply never touched them
 * would otherwise pass. */
static void test_baseline_verify_no_transport(void)
{
    struct tpm_t_test_state prev;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;

    memset(pcr_status, 0xEE, sizeof(pcr_status));
    prev = tpm_t_test_install((const struct tpm_t_io *)0, TPM_T_IFACE_NONE, 0);

    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status, (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "no transport verifies to NO_TPM");
    TEST_ASSERT_EQ(pcr_n, 0u,
                   "a path that never compared reports nothing evaluated");
    TEST_ASSERT_EQ(pcr_status[0], 0xEEu,
                   "a non-comparing path writes no per-PCR status");
    TEST_ASSERT_EQ(overall, 0xEEu,
                   "a non-verdict return leaves the overall status untouched");

    /* NULL out-params on the same path must not fault. Declining the detail is
     * always legal; it is only an UNDERSIZED buffer that is refused. */
    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                             (uint8_t *)0, (uint8_t *)0, 0u, (uint8_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "NULL out-params are accepted on the no-transport path");

    /* The out-params are INDEPENDENTLY optional, per the header. A status buffer
     * WITHOUT a count pointer is legal and must not be refused for that reason;
     * the capacity rule still applies to it. */
    memset(pcr_status, 0xEE, sizeof(pcr_status));
    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status, (uint8_t)TPM_BASELINE_MAX_PCRS,
                             (uint8_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "a status buffer without a count pointer is accepted");
    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status, 1u, (uint8_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_BADARG,
                   "the capacity rule still applies without a count pointer");
    /* And a count pointer WITHOUT a status buffer is legal, reporting 0. */
    pcr_n = 0xEEu;
    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             (uint8_t *)0, 0u, &pcr_n);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "a count pointer without a status buffer is accepted");
    TEST_ASSERT_EQ(pcr_n, 0u, "the count is zeroed even with no status buffer");

    /* An UNDERSIZED detail buffer is BADARG, refused as an argument error
     * before any TPM work -- never a verdict beside a truncated detail array.
     * It is checked ahead of the transport, so it outranks NO_TPM here, which
     * is what proves it happens before the NV read rather than after it.
     *
     * The OTHER half of that ordering -- that the kernel self-identity check
     * still outranks this BADARG -- cannot be asserted from a unit test: the
     * real `boot_proto_abi_digest()` reads the linked-in read-only `.bootproto`
     * descriptor, and the only corruption seam is the pure
     * `boot_proto_abi_digest_from(&d, out)` variant that takes a caller's
     * descriptor. Adding a seam to force the live self-check to fail would let
     * any caller spoof the fail-closed identity gate, which is a worse trade
     * than the missing assertion. The precedence is held by statement order in
     * tpm_baseline_verify and documented at the site. */
    overall = 0xEEu;
    pcr_n = 0xEEu;
    memset(pcr_status, 0xEE, sizeof(pcr_status));
    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status,
                             (uint8_t)(TPM_BASELINE_MAX_PCRS - 1u), &pcr_n);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_BADARG,
                   "a detail buffer smaller than the measured set is refused");
    TEST_ASSERT_EQ(pcr_n, 0u, "a refused call reports nothing evaluated");
    TEST_ASSERT_EQ(overall, 0xEEu, "a refused call publishes no verdict");
    TEST_ASSERT_EQ(pcr_status[0], 0xEEu, "a refused call writes no detail");

    /* Control: the SAME call with an exactly-sized buffer gets past the
     * argument check and reaches the transport. Without this the assertion
     * above would also pass against a function that refused everything. */
    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status, (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "control: an exactly-sized buffer is accepted");

    tpm_t_test_restore(prev);
}

/* Publication: the report is an immutable snapshot swapped in whole, so a
 * reader's copy can never be mutated underneath it and the overall verdict can
 * never be published apart from its per-PCR detail. */
static void test_integrity_publication(void)
{
    struct boot_integrity_report saved, a, b;
    uint8_t st[BOOT_INTEGRITY_MAX_PCRS];
    uint8_t i;

    /* Save the boot's real verdict; every path below restores it. */
    tpm_integrity_report_copy(&saved);

    /* Seed a fixture with the full measured set, then publish VERIFIED with
     * per-PCR detail to match. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = (uint8_t)BOOT_INTEGRITY_MAX_PCRS;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++) {
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
        a.pcrs[i].status = (uint8_t)BOOT_INTEGRITY_NO_CRYPTO;
    }
    tpm_integrity_test_republish(&a);

    /* PCR 11 has a SLOT at all -- the report was sized 8 and could not carry
     * it. The claim under test is the SIZING, so it is asserted against the
     * canonical measured set rather than against the fixture's own injected
     * value (which would only prove memcpy works): the report must hold every
     * PCR that tpm_pcr_baseline_pcrs() enumerates, and 11 must be among them. */
    {
        uint8_t set[TPM_BASELINE_MAX_PCRS];
        uint8_t n = tpm_pcr_baseline_pcrs(set, (uint8_t)TPM_BASELINE_MAX_PCRS);
        uint8_t k, found11 = 0;
        /* EXACT equality, matching the guard tpm_integrity_build_report ships.
         * `<=` would still pass if the canonical set LOST a PCR, which is one
         * of the two drift directions the guard exists to refuse. */
        TEST_ASSERT_EQ(n, (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                       "the report is sized to exactly the measured-boot set");
        for (k = 0; k < n; k++)
            if (set[k] == 11u)
                found11 = 1u;
        TEST_ASSERT_EQ(found11, 1u, "PCR 11 is in the measured-boot set");
    }

    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_VERIFIED,
                   "verified verdict published");
    for (i = 0; i < b.pcr_count; i++)
        TEST_ASSERT(b.pcrs[i].status != (uint8_t)BOOT_INTEGRITY_NO_CRYPTO,
                    "no slot still reads NO_CRYPTO behind a VERIFIED verdict");

    /* A path that never compared publishes NOT-EVALUATED per-PCR rather than
     * leaving the stale VERIFIED detail standing beside a NO_BASELINE verdict. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_NO_BASELINE, (const uint8_t *)0, 0u,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_NO_BASELINE,
                   "no-baseline verdict published");
    for (i = 0; i < b.pcr_count; i++)
        TEST_ASSERT_EQ(b.pcrs[i].status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                       "a path that never compared reports not-evaluated");

    /* A reader's copy is a SNAPSHOT: publishing again cannot mutate it. That is
     * the property a naked pointer into the live slot could not provide, and it
     * is what makes acquisition safe rather than merely well-timed. */
    tpm_integrity_report_copy(&a);
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_MISMATCH;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    TEST_ASSERT_EQ(a.overall_status, (uint8_t)BOOT_INTEGRITY_NO_BASELINE,
                   "an earlier copy is unaffected by a later publication");
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "a fresh copy sees the new snapshot");

    /* Many publications in a row: the slots are recycled, and a copy taken
     * after each one is complete and self-consistent -- it never spins and
     * never observes a half-written mixture. A seqlock reader could stall here
     * on a writer stuck mid-update; the copy-out cannot. */
    for (i = 0; i < 8u; i++) {
        uint8_t want = (uint8_t)((i & 1u) ? BOOT_INTEGRITY_VERIFIED
                                          : BOOT_INTEGRITY_MISMATCH);
        uint8_t j;
        for (j = 0; j < BOOT_INTEGRITY_MAX_PCRS; j++)
            st[j] = want;
        tpm_integrity_publish_baseline(want, st, (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
        tpm_integrity_report_copy(&b);
        TEST_ASSERT_EQ(b.overall_status, want,
                       "each publication is observed whole");
        for (j = 0; j < b.pcr_count; j++)
            TEST_ASSERT_EQ(b.pcrs[j].status, want,
                           "per-PCR detail matches the verdict it shipped with");
    }

    /* TAMPER pins MISMATCH: a later baseline VERIFIED must NOT downgrade it,
     * and the per-PCR detail is still refreshed. A pinned verdict is a
     * statement about the verdict, not a licence to report stale PCR values. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = (uint8_t)BOOT_INTEGRITY_MAX_PCRS;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++) {
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
        a.pcrs[i].status = (uint8_t)BOOT_INTEGRITY_NO_CRYPTO;
    }
    a.replay_verdict = 1u;                       /* TPM_REPLAY_TAMPER */
    a.overall_status = (uint8_t)BOOT_INTEGRITY_MISMATCH;
    tpm_integrity_test_republish(&a);
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "a baseline VERIFIED never overwrites a replay TAMPER");
    for (i = 0; i < b.pcr_count; i++)
        TEST_ASSERT_EQ(b.pcrs[i].status, (uint8_t)BOOT_INTEGRITY_VERIFIED,
                       "per-PCR detail is refreshed even while the verdict is pinned");

    /* An oversized count must be clamped by the INDEPENDENT
     * BOOT_INTEGRITY_MAX_PCRS write bound, not merely by pcr_count. The earlier
     * shape could not test that: it seeded pcr_count=9, so n=255 executed only
     * nine iterations through the pcr_count bound and removing the clamp
     * changed nothing. Seeding an OVERSIZED pcr_count is what challenges the
     * real bound, and the canary is event_count -- the field that actually
     * follows pcrs[] in the struct (replay_verdict is last, several fields
     * further on, so it was the wrong canary). */
    memset(&a, 0, sizeof(a));
    a.pcr_count = 255u;                    /* deliberately impossible */
    a.event_count = 0xA5A5A5A5u;           /* overrun canary, sits after pcrs[] */
    a.tpm_version = 2u;
    a.secure_boot = 1u;
    a.secure_boot_valid = 1u;
    a.tpm_rng_available = 1u;
    a.replay_verdict = 0u;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
    tpm_integrity_test_republish(&a);

    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_NO_TPM;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, st, 255u,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    /* pcr_count is NORMALIZED at publication, so no reader can be handed a
     * count larger than pcrs[] holds -- a reader's natural
     * `for (i = 0; i < r.pcr_count; i++)` over its own copy would otherwise
     * over-read its stack struct by 246 entries. */
    TEST_ASSERT_EQ(b.pcr_count, (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                   "an oversized pcr_count is clamped at publication");
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        TEST_ASSERT_EQ(b.pcrs[i].status, (uint8_t)BOOT_INTEGRITY_NO_TPM,
                       "an oversized count writes every real slot");
    TEST_ASSERT_EQ(b.event_count, 0xA5A5A5A5u,
                   "the field immediately after pcrs[] survives the overrun");
    TEST_ASSERT_EQ(b.tpm_version, 2u, "later fields survive the overrun");
    TEST_ASSERT_EQ(b.secure_boot_valid, 1u, "later fields survive the overrun");
    TEST_ASSERT_EQ(b.tpm_rng_available, 1u, "later fields survive the overrun");

    /* BOTH real writer orderings, through the REAL setters. The fixture above
     * pre-set replay_verdict via the restore seam, which cannot catch a broken
     * tpm_integrity_set_replay_verdict or a lost update between the two. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = (uint8_t)BOOT_INTEGRITY_MAX_PCRS;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++) {
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
        a.pcrs[i].status = (uint8_t)BOOT_INTEGRITY_NO_CRYPTO;
    }
    tpm_integrity_test_republish(&a);

    /* Order 1: TAMPER lands FIRST, then a baseline VERIFIED arrives. */
    tpm_integrity_set_replay_verdict(1u);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "the replay setter escalates to MISMATCH by itself");
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "tamper-then-verified: the tamper verdict stands");

    /* Order 2: baseline VERIFIED lands FIRST, then TAMPER arrives. The verdict
     * must END at MISMATCH -- a report that settled on VERIFIED because the
     * tamper signal was late is the failure this ordering exists to catch. */
    tpm_integrity_test_republish(&a);
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_VERIFIED,
                   "control: with no tamper the baseline verdict is published");
    tpm_integrity_set_replay_verdict(1u);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "verified-then-tamper: the tamper verdict wins");
    /* And a later baseline verdict still cannot undo it. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "the pin holds against a repeat baseline publication");

    /* NULL-safety on the reader and the restore seam: neither may fault, and
     * neither may disturb the published snapshot. */
    tpm_integrity_report_copy((struct boot_integrity_report *)0);
    tpm_integrity_test_republish((const struct boot_integrity_report *)0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "NULL arguments leave the published report untouched");

    /* A NULL status array with a nonzero count must not be dereferenced; the
     * detail falls back to NOT-EVALUATED. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH,
                                   (const uint8_t *)0,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    for (i = 0; i < b.pcr_count; i++)
        TEST_ASSERT_EQ(b.pcrs[i].status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                       "a NULL status array with a nonzero count is not read");

    /* A PARTIAL count fills what it covers and marks the rest not-evaluated,
     * rather than leaving stale values in the uncovered tail. */
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, st, 4u,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    for (i = 0; i < b.pcr_count; i++)
        TEST_ASSERT_EQ(b.pcrs[i].status,
                       (i < 4u) ? (uint8_t)BOOT_INTEGRITY_VERIFIED
                                : (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                       "a partial count covers its prefix and blanks the tail");
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_MISMATCH,
                   "a non-VERIFIED verdict is unaffected by partial detail");

    /* COHERENCE: a partial detail array may NOT carry a VERIFIED verdict. The
     * earlier version of this test asserted only the prefix/tail split and so
     * legitimized publishing VERIFIED beside five UNKNOWN slots -- the very
     * verdict-vs-detail contradiction the section exists to remove.
     *
     * Reset to an UNPINNED base first: earlier blocks raised a replay TAMPER,
     * which pins MISMATCH and would mask the coherence guard entirely -- every
     * assertion below would pass for the wrong reason. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = (uint8_t)BOOT_INTEGRITY_MAX_PCRS;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
    tpm_integrity_test_republish(&a);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.replay_verdict, 0u,
                   "control: the coherence checks run on an unpinned report");

    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st, 4u,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "VERIFIED is refused when the detail does not cover every PCR");
    /* A NULL detail array cannot back a VERIFIED verdict either. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, (const uint8_t *)0, 0u,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "VERIFIED is refused when no detail was evaluated at all");
    /* Control: FULL coverage still publishes VERIFIED, so the guard rejects
     * incoherence rather than rejecting the verdict outright. */
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_VERIFIED,
                   "control: full VERIFIED detail publishes a VERIFIED verdict");
    /* And a single non-VERIFIED slot is enough to withhold the claim. */
    st[6] = (uint8_t)BOOT_INTEGRITY_MISMATCH;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "one non-verified PCR withholds the VERIFIED verdict");

    /* A ZERO-SLOT report cannot carry VERIFIED either. A guard bounded only by
     * pcr_count passes VACUOUSLY here -- it finds no offending slot precisely
     * BECAUSE there is no detail at all, which is the strongest case for
     * withholding the claim, not the weakest. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = 0u;
    tpm_integrity_test_republish(&a);
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.pcr_count, 0u, "control: the base really carries no slots");
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "a zero-slot report cannot claim VERIFIED");

    /* A TRUNCATED count is equally unacceptable, and a non-zero test would miss
     * it: 4 slots all marked VERIFIED says nothing about the other five
     * measured PCRs, so the claim must still be withheld. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = 4u;
    for (i = 0; i < 4u; i++) {
        a.pcrs[i].pcr_index = i;
        a.pcrs[i].status = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    }
    tpm_integrity_test_republish(&a);
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st, 4u,
                                   (uint8_t)TPM_BASELINE_OK, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.pcr_count, 4u, "control: the base really is truncated");
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "a truncated report cannot claim VERIFIED even if all its "
                   "slots verified");

    /* An OVERSIZED producer count must not be laundered into a valid-looking
     * VERIFIED by the publication-boundary clamp: the slot contents surviving
     * truncation is no reason to trust the claim attached to them. */
    memset(&a, 0, sizeof(a));
    a.pcr_count = 255u;
    a.overall_status = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++) {
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
        a.pcrs[i].status = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    }
    tpm_integrity_test_republish(&a);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.pcr_count, (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                   "the out-of-range count is clamped");
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "a clamped count invalidates the VERIFIED claim it carried");

    /* Control: the SAME slot contents with an in-range count DO verify, so the
     * rule above rejects the corrupt count rather than the contents. */
    a.pcr_count = (uint8_t)BOOT_INTEGRITY_MAX_PCRS;
    a.overall_status = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_test_republish(&a);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_VERIFIED,
                   "control: an in-range count with the same slots verifies");

    tpm_integrity_test_republish(&saved);
}

/* The PURE initial-report builder. tpm_integrity_init() itself is boot
 * infrastructure a test may not call, so the construction RULES live here where
 * they can be exercised directly: no-TPM handling, PCR enumeration and PCR 11
 * placement, NO_CRYPTO seeding, Secure Boot normalization, and measured-set
 * drift in BOTH directions. */
static void test_integrity_build_report(void)
{
    struct boot_integrity_report r;
    uint8_t set[BOOT_INTEGRITY_MAX_PCRS];
    uint8_t canonical[BOOT_INTEGRITY_MAX_PCRS];
    uint8_t n, i;

    n = tpm_pcr_baseline_pcrs(canonical, (uint8_t)BOOT_INTEGRITY_MAX_PCRS);
    TEST_ASSERT_EQ(n, (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                   "control: the canonical set fits the report exactly");

    /* No TPM, in the PRODUCTION input shape: tpm_integrity_init only enumerates
     * the measured set when a TPM is present, so its no-TPM call reaches the
     * builder with set == NULL and n == 0. Passing a populated set here would
     * have hidden a regression that moved the exact-set guard ahead of the
     * no-TPM branch -- production would report UNKNOWN while the test stayed
     * green on inputs the real caller never supplies. */
    TEST_ASSERT_EQ(tpm_integrity_build_report(&r, 0, 0u, 42u, 1, 1,
                                              (const uint8_t *)0, 0u),
                   1, "no-TPM is a well-formed report on the production inputs");
    TEST_ASSERT_EQ(r.overall_status, (uint8_t)BOOT_INTEGRITY_NO_TPM, "status NO_TPM");
    TEST_ASSERT_EQ(r.pcr_count, 0u, "no-TPM reports no PCRs");
    TEST_ASSERT_EQ(r.event_count, 42u, "event count is carried through");
    /* Phase 0 runs before the replay and the baseline verify. Zero is
     * TPM_REPLAY_VERIFIED and TPM_BASELINE_OK, so a memset-only report would
     * claim both had run and passed. */
    TEST_ASSERT_EQ(r.replay_verdict, (uint8_t)TPM_REPLAY_UNVERIFIABLE,
                   "no replay has run: the log is unverified, not verified");
    TEST_ASSERT_EQ(r.baseline_status, (uint8_t)BOOT_INTEGRITY_BS_UNPUBLISHED,
                   "no baseline verdict has been published yet");
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&r), (uint8_t)BOOT_INTEGRITY_CLASS_NONE,
                   "a non-MISMATCH report carries no failure class");

    /* A stray set with no TPM is still NO_TPM, never a PCR report. */
    TEST_ASSERT_EQ(tpm_integrity_build_report(&r, 0, 0u, 0u, 1, 1, canonical, n),
                   1, "no-TPM ignores a supplied set");
    TEST_ASSERT_EQ(r.overall_status, (uint8_t)BOOT_INTEGRITY_NO_TPM,
                   "no-TPM outranks a valid measured set");
    TEST_ASSERT_EQ(r.pcr_count, 0u, "no-TPM still reports no PCRs");

    /* TPM present with the canonical set: every measured PCR gets a slot, in
     * order, seeded NO_CRYPTO -- and PCR 11 is the one that used not to fit. */
    TEST_ASSERT_EQ(tpm_integrity_build_report(&r, 1, 2u, 7u, 1, 1, canonical, n),
                   1, "the canonical set builds a full report");
    TEST_ASSERT_EQ(r.overall_status, (uint8_t)BOOT_INTEGRITY_NO_CRYPTO,
                   "Phase 0 cannot verify anything yet");
    TEST_ASSERT_EQ(r.pcr_count, n, "every measured PCR is reported");
    TEST_ASSERT_EQ(r.tpm_version, 2u, "TPM version is carried through");
    for (i = 0; i < n; i++) {
        TEST_ASSERT_EQ(r.pcrs[i].pcr_index, canonical[i],
                       "slots follow the canonical measured set");
        TEST_ASSERT_EQ(r.pcrs[i].status, (uint8_t)BOOT_INTEGRITY_NO_CRYPTO,
                       "each slot starts NO_CRYPTO");
    }
    TEST_ASSERT_EQ(r.pcrs[n - 1u].pcr_index, 11u, "PCR 11 has a slot");

    /* Secure Boot normalization: an UNREADABLE state never collapses to "off". */
    tpm_integrity_build_report(&r, 1, 2u, 0u, 0, 1, canonical, n);
    TEST_ASSERT_EQ(r.secure_boot_valid, 0u, "unreadable SB state is not valid");
    TEST_ASSERT_EQ(r.secure_boot, 0u, "unreadable SB never reports as enabled");
    tpm_integrity_build_report(&r, 1, 2u, 0u, 1, 0, canonical, n);
    TEST_ASSERT_EQ(r.secure_boot_valid, 1u, "readable SB state is valid");
    TEST_ASSERT_EQ(r.secure_boot, 0u, "readable-and-off reports off");
    tpm_integrity_build_report(&r, 1, 2u, 0u, 1, 1, canonical, n);
    TEST_ASSERT_EQ(r.secure_boot, 1u, "readable-and-on reports on");

    /* Measured-set DRIFT, both directions, each failing closed. */
    memcpy(set, canonical, sizeof(set));
    TEST_ASSERT_EQ(tpm_integrity_build_report(&r, 1, 2u, 0u, 1, 1, set,
                                              (uint8_t)(n - 1u)), 0,
                   "an undersized measured set is refused");
    TEST_ASSERT_EQ(r.pcr_count, 0u, "undersized drift reports no PCRs");
    TEST_ASSERT_EQ(r.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "undersized drift never reads as verified");
    TEST_ASSERT_EQ(tpm_integrity_build_report(&r, 1, 2u, 0u, 1, 1, set,
                                              (uint8_t)(n + 1u)), 0,
                   "an oversized measured set is refused");
    TEST_ASSERT_EQ(r.pcr_count, 0u, "oversized drift reports no PCRs");
    TEST_ASSERT_EQ(r.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "oversized drift never reads as verified");
    TEST_ASSERT_EQ(tpm_integrity_build_report(&r, 1, 2u, 0u, 1, 1,
                                              (const uint8_t *)0, n), 0,
                   "a NULL set with a TPM present is refused");
    TEST_ASSERT_EQ(r.overall_status, (uint8_t)BOOT_INTEGRITY_UNKNOWN,
                   "a NULL set fails closed too");

    /* NULL out is rejected without faulting. */
    TEST_ASSERT_EQ(tpm_integrity_build_report((struct boot_integrity_report *)0,
                                              1, 2u, 0u, 1, 1, canonical, n), 0,
                   "NULL out is refused");
}

/* FIRST-MISMATCH ATTRIBUTION: every MISMATCH branch of the comparison must name
 * a DIFFERENT field, because the whole point is that an operator can tell a
 * firmware update from a Secure Boot toggle from a genuine tamper. A test that
 * only checked "some cause was set" would pass with every branch reporting the
 * same one, which is the state this section exists to fix. */
static void test_baseline_compare_cause(void)
{
    struct tpm_baseline g, c;
    struct tpm_baseline_mismatch m;

    /* Control FIRST: a matching pair must report MATCH and NO cause. Without
     * this, an implementation that reported a cause unconditionally would pass
     * every assertion below. */
    make_golden(&g);
    make_golden(&c);
    memset(&m, 0xEE, sizeof(m));
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MATCH,
                   "control: identical baselines match");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "a MATCH clears the cause rather than leaving the poison");
    TEST_ASSERT_EQ((uint32_t)m.pcr_valid, 0u, "a MATCH marks no PCR index valid");
    TEST_ASSERT_EQ((uint32_t)m.pcr_index, 0u, "a MATCH leaves no PCR index behind");

    /* Bank: checked before everything else, since no digest is comparable. */
    make_golden(&c);
    c.alg = TPM_ALG_SHA1;
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a different hash bank mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_BANK,
                   "a bank difference is attributed to the bank");

    /* Secure Boot readability and Secure Boot state are DISTINCT causes: a
     * platform that stopped reporting the state and one that turned it off
     * need different operator actions. */
    make_golden(&c);
    c.secure_boot_valid = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "Secure Boot becoming unreadable mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_SB_VALIDITY,
                   "unreadable Secure Boot is attributed to readability");

    make_golden(&c);
    c.secure_boot = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "Secure Boot turning off mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_SB_STATE,
                   "a Secure Boot state change is attributed to the state");

    /* Firmware hash: absent and differing are separate causes. */
    make_golden(&c);
    c.fw_hash_present = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a vanished firmware hash mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_FW_HASH_ABSENT,
                   "an absent firmware hash is named as absent, not as differing");

    make_golden(&c);
    memset(c.fw_hash, 0xDD, TPM_BASELINE_DIGEST);
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a changed firmware hash mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_FW_HASH,
                   "a firmware update is attributed to the firmware hash");

    /* ABI manifest: presence disagreement, then content. */
    make_golden(&c);
    c.abi_manifest_present = 1u;
    memset(c.abi_manifest, 0x11, TPM_BASELINE_DIGEST);
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "an ABI-manifest presence disagreement mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_ABI_PRESENCE,
                   "presence disagreement is attributed to presence");

    make_golden(&g);
    g.abi_manifest_present = 1u;
    memset(g.abi_manifest, 0x11, TPM_BASELINE_DIGEST);
    make_golden(&c);
    c.abi_manifest_present = 1u;
    memset(c.abi_manifest, 0x22, TPM_BASELINE_DIGEST);
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a differing ABI manifest mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_ABI_CONTENT,
                   "a differing ABI manifest is attributed to its content");

    /* A golden pinning no PCR at all. */
    make_golden(&g);
    make_golden(&c);
    {
        uint32_t i;
        for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
            g.pcrs[i].present = 0u;
    }
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a golden pinning no PCR cannot match");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_NO_PCR_PINNED,
                   "an unpinned golden is named as such, not as a PCR difference");
    TEST_ASSERT_EQ((uint32_t)m.pcr_valid, 0u,
                   "no-PCR-pinned carries no PCR index (there is no culprit slot)");

    /* A PCR whose digest moved: the index is part of the attribution. Slot 2
     * holds PCR 2 in the canonical set, so the reported index proves the
     * culprit slot is identified rather than defaulted. */
    make_golden(&g);
    make_golden(&c);
    memset(c.pcrs[2].digest, 0x5A, TPM_BASELINE_DIGEST);
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a changed PCR digest mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_PCR_DIGEST,
                   "a changed digest is attributed to the PCR digest");
    TEST_ASSERT_EQ((uint32_t)m.pcr_valid, 1u, "a PCR cause marks its index valid");
    TEST_ASSERT_EQ((uint32_t)m.pcr_index, (uint32_t)k_baseline_pcrs[2],
                   "the reported PCR index is the culprit slot, not slot 0");

    /* A pinned PCR that is no longer readable. Slot 4 -> PCR 4. */
    make_golden(&c);
    c.pcrs[4].present = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m), (int)TPM_BASELINE_MISMATCH,
                   "a pinned PCR that vanished mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_PCR_ABSENT,
                   "a vanished PCR is named absent, not as a digest difference");
    TEST_ASSERT_EQ((uint32_t)m.pcr_index, (uint32_t)k_baseline_pcrs[4],
                   "the absent PCR reports its own index");

    /* Precedence: when a scalar AND a PCR both moved, the scalar wins, because
     * it is compared first. This is the documented first-mismatch contract, and
     * asserting it is what stops a later reorder changing the reported cause
     * silently. */
    make_golden(&c);
    c.secure_boot = 0u;
    memset(c.pcrs[2].digest, 0x5A, TPM_BASELINE_DIGEST);
    TEST_ASSERT_EQ((uint32_t)tpm_baseline_compare_detail(&g, &c, &m),
                   (uint32_t)TPM_BASELINE_MISMATCH,
                   "a simultaneous scalar+PCR change mismatches");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_SB_STATE,
                   "the earlier scalar cause wins over a later PCR difference");

    /* BADARG is attributed too, so a caller cannot read NONE beside a
     * non-verdict return. */
    memset(&m, 0xEE, sizeof(m));
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail((const struct tpm_baseline *)0, &c, &m),
                   (int)TPM_BASELINE_CMP_BADARG, "NULL golden is BADARG");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_BADARG,
                   "BADARG is attributed rather than left as poison");

    /* An oversized pcr_count is the other BADARG route. */
    make_golden(&c);
    c.pcr_count = (uint8_t)(TPM_BASELINE_MAX_PCRS + 1u);
    TEST_ASSERT_EQ((int)tpm_baseline_compare_detail(&g, &c, &m),
                   (int)TPM_BASELINE_CMP_BADARG, "an oversized pcr_count is BADARG");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_BADARG,
                   "the oversized-count BADARG is attributed too");

    /* Declining the detail is legal and must not fault, and the wrapper must
     * agree with the detail function on the verdict. */
    make_golden(&c);
    c.secure_boot = 0u;
    TEST_ASSERT_EQ((int)tpm_baseline_compare(&g, &c),
                   (int)tpm_baseline_compare_detail(&g, &c,
                                                    (struct tpm_baseline_mismatch *)0),
                   "the wrapper and the detail function return the same verdict");
}

/* Every cause renders a DISTINCT name, and an out-of-range value renders
 * "unknown" rather than reading past a table. Distinctness is the property that
 * matters: identical strings would make the attribution useless while every
 * per-branch test above still passed. */
static void test_baseline_cause_label(void)
{
    const char *names[12];
    uint32_t i, j;

    for (i = 0; i < 12u; i++) {
        names[i] = tpm_baseline_cause_label((uint8_t)i);
        TEST_ASSERT(names[i] != (const char *)0, "every in-range cause has a name");
    }
    for (i = 0; i < 12u; i++) {
        for (j = i + 1u; j < 12u; j++) {
            TEST_ASSERT(strcmp(names[i], names[j]) != 0,
                        "no two causes share a name");
        }
    }
    TEST_ASSERT(strcmp(tpm_baseline_cause_label((uint8_t)TPM_BASELINE_CAUSE_NONE),
                       "none") == 0, "the no-cause value renders none");
    TEST_ASSERT(strcmp(tpm_baseline_cause_label((uint8_t)TPM_BASELINE_CAUSE_SB_STATE),
                       "secure-boot-state") == 0, "the Secure Boot state name is stable");
    TEST_ASSERT(strcmp(tpm_baseline_cause_label(12u), "unknown") == 0,
                "the first out-of-range value renders unknown");
    TEST_ASSERT(strcmp(tpm_baseline_cause_label(255u), "unknown") == 0,
                "a far out-of-range value renders unknown");
}

/* The verify WRAPPER's fail-closed attribution contract, on the path this suite
 * can reach without a full NV-blob fake. No transport means no comparison ever
 * runs, so a caller reusing its struct across boots must read NONE and not the
 * previous call's cause -- which is why the struct is POISONED first. A wrapper
 * that simply never touched the out-param would otherwise pass. */
static void test_baseline_verify_detail_no_transport(void)
{
    struct tpm_t_test_state prev;
    struct tpm_baseline_mismatch m;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    /* POISONED with a real direction, not with zero. Zero is
     * TPM_PAIRING_CURRENT -- a healthy committed anchor -- so a test that left
     * this zeroed would read a deleted sentinel-write as a pass. TORN is the
     * value whose survival would be actively dangerous: it routes an operator
     * to destructive recovery. */
    tpm_pairing_t pairing = TPM_PAIRING_TORN;
    tpm_baseline_status_t st;

    memset(pcr_status, 0xEE, sizeof(pcr_status));
    memset(&m, 0xEE, sizeof(m));
    prev = tpm_t_test_install((const struct tpm_t_io *)0, TPM_T_IFACE_NONE, 0);

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                                    pcr_status, (uint8_t)TPM_BASELINE_MAX_PCRS,
                                    &pcr_n, &m, &pairing);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "no transport still verifies to NO_TPM through the detail wrapper");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "a path that never compared reports NO cause, not stale poison");
    TEST_ASSERT_EQ((uint32_t)m.pcr_valid, 0u,
                   "a path that never compared marks no PCR index valid");
    TEST_ASSERT_EQ((uint32_t)m.pcr_index, 0u,
                   "a path that never compared leaves no PCR index behind");
    TEST_ASSERT_EQ(pcr_n, 0u,
                   "the detail wrapper keeps the not-evaluated per-PCR contract");
    TEST_ASSERT_EQ(overall, 0xEEu,
                   "the detail wrapper still publishes no verdict on a non-verdict return");
    TEST_ASSERT_EQ((int)pairing, (int)TPM_PAIRING_BADARG,
                   "a path that consulted no bind record claims NO pairing direction");

    /* A NULL cause pointer is "no detail wanted" and must not fault. */
    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    (uint8_t *)0, (uint8_t *)0, 0u, (uint8_t *)0,
                                    (struct tpm_baseline_mismatch *)0, (tpm_pairing_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "a NULL cause pointer is accepted on the no-transport path");

    /* The UNDERSIZED-buffer refusal is a SECOND, earlier return, and it is the
     * one that would go quiet: it sits BELOW the cause reset today, so moving
     * the reset under it would let a reused struct carry a previous call's PCR
     * cause beside BADARG while every other assertion here stayed green. Poison
     * everything and prove the whole out-param set is either written or left
     * alone, as each one's contract says. */
    memset(&m, 0xEE, sizeof(m));
    memset(pcr_status, 0xEE, sizeof(pcr_status));
    overall = 0xEEu;
    pcr_n = 0xEEu;
    pairing = TPM_PAIRING_TORN;
    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                                    pcr_status,
                                    (uint8_t)(TPM_BASELINE_MAX_PCRS - 1u), &pcr_n, &m, &pairing);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_BADARG,
                   "a buffer too small for the measured set is refused outright");
    TEST_ASSERT_EQ((uint32_t)m.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "the undersized refusal still clears the cause");
    TEST_ASSERT_EQ((uint32_t)m.pcr_valid, 0u,
                   "the undersized refusal marks no PCR index valid");
    TEST_ASSERT_EQ((uint32_t)m.pcr_index, 0u,
                   "the undersized refusal leaves no PCR index behind");
    TEST_ASSERT_EQ((uint32_t)m.pad, 0u,
                   "the undersized refusal zeroes the padding byte too");
    TEST_ASSERT_EQ(pcr_n, 0u,
                   "the undersized refusal reports nothing evaluated");
    TEST_ASSERT_EQ(overall, 0xEEu,
                   "a BADARG return publishes no verdict");
    TEST_ASSERT_EQ((int)pairing, (int)TPM_PAIRING_BADARG,
                   "and the undersized refusal clears the pairing direction too");
    TEST_ASSERT_EQ(pcr_status[0], 0xEEu,
                   "a refused call writes no per-PCR status");

    tpm_t_test_restore(prev);
}

/* The shared status-to-guidance helper. Two properties matter and neither is
 * the wording: EVERY failure status that can publish MISMATCH must have a line
 * (a status without one reaches the operator as a bare number, which is what
 * the enrollment path used to do), and the CORRUPT and SELF_CORRUPT lines must
 * stay DISTINCT, because they route to opposite recovery paths -- bad stored
 * bytes against an untrustworthy kernel -- even though enrollment refuses both
 * today. */
static void test_baseline_status_repair(void)
{
    /* RECORD is in this table, not beside it: it is a publishing failure like
     * the other six, and the whole point of splitting it out of IDENTITY was
     * that their guidance must differ. The all-pairs distinctness loop below is
     * what enforces that, so adding it here is the assertion. */
    static const tpm_baseline_status_t failures[7] = {
        TPM_BASELINE_TORN, TPM_BASELINE_RELABELED, TPM_BASELINE_UNBOUND,
        TPM_BASELINE_IDENTITY, TPM_BASELINE_CORRUPT, TPM_BASELINE_SELF_CORRUPT,
        TPM_BASELINE_RECORD
    };
    const char *texts[7];
    uint32_t i, j;

    for (i = 0; i < 7u; i++) {
        texts[i] = tpm_baseline_status_repair((uint8_t)failures[i]);
        TEST_ASSERT(texts[i] != (const char *)0,
                    "every MISMATCH-publishing failure status has guidance");
        TEST_ASSERT(tpm_baseline_status_is_failure(failures[i]) != 0,
                    "control: each of these really is a failure status");
    }
    for (i = 0; i < 7u; i++)
        for (j = i + 1u; j < 7u; j++)
            TEST_ASSERT(strcmp(texts[i], texts[j]) != 0,
                        "no two failure statuses share guidance");

    /* The two that must not converge. SELF_CORRUPT must warn the operator off
     * looking for a way past the refusal; CORRUPT must not promise that
     * re-enrolling repairs it, because the enroll path validates the readback
     * first and refuses on the same bytes. */
    TEST_ASSERT(strstr(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_SELF_CORRUPT),
                       "do NOT") != (char *)0,
                "a corrupt kernel identity forbids enrolling past the refusal");
    TEST_ASSERT(strstr(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_SELF_CORRUPT),
                       "reinstall the kernel") != (char *)0,
                "and names the one action that actually resolves it");
    TEST_ASSERT(strstr(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_CORRUPT),
                       "REFUSE") != (char *)0,
                "a corrupt stored blob warns that re-enrolling refuses");

    /* Non-failure statuses have nothing to advise, and must say so with NULL
     * rather than a plausible-looking line. */
    TEST_ASSERT(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_OK)
                == (const char *)0, "OK has no repair guidance");
    TEST_ASSERT(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_NO_BASELINE)
                == (const char *)0, "an unenrolled machine has nothing to repair");
    TEST_ASSERT(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_NO_TPM)
                == (const char *)0, "a machine that could not measure has nothing to repair");
    TEST_ASSERT(tpm_baseline_status_repair(200u) == (const char *)0,
                "an out-of-range status yields no guidance rather than a stray pointer");

    /* THE TWO CONFIGURATION STATES. They are not failures, so they are absent
     * from the table above -- but they DO carry guidance, because each names an
     * action, and the actions are opposite: install an authority, or use the
     * authorized path. A shared line would be as wrong here as it would be in
     * the failure table, so they are asserted distinct from each other and from
     * every failure text. */
    {
        const char *noauth = tpm_baseline_status_repair((uint8_t)TPM_BASELINE_NOAUTH);
        const char *authreq = tpm_baseline_status_repair((uint8_t)TPM_BASELINE_AUTHREQ);
        TEST_ASSERT(noauth != (const char *)0,
                    "no authority provisioned names its action");
        TEST_ASSERT(authreq != (const char *)0,
                    "the wrong enroll entry point names its action");
        TEST_ASSERT(strcmp(noauth, authreq) != 0,
                    "installing an authority is not the same as using the authorized path");
        for (i = 0; i < 7u; i++) {
            TEST_ASSERT(strcmp(noauth, texts[i]) != 0,
                        "a configuration state does not borrow failure guidance");
            TEST_ASSERT(strcmp(authreq, texts[i]) != 0,
                        "nor does the other one");
        }
        TEST_ASSERT_EQ(tpm_baseline_status_is_failure(TPM_BASELINE_NOAUTH), 0,
                       "CONTROL: and neither is classed as an integrity failure");
        TEST_ASSERT_EQ(tpm_baseline_status_is_failure(TPM_BASELINE_AUTHREQ), 0,
                       "CONTROL: including the one the boot enroll path returns");
    }

    /* Both call sites render these into a klog entry that TRUNCATES at
     * message[256], and the enrollment path wraps the longest prefix around
     * them. A truncated safety instruction is worse than none -- "do NOT" can
     * be exactly what gets cut -- so the composite is bounded here. */
    for (i = 0; i < 7u; i++) {
        const uint32_t rendered =
            (uint32_t)strlen("Baseline enroll integrity failure (status 99): "
                             "not a clean first install -- ") +
            (uint32_t)strlen(texts[i]);
        TEST_ASSERT(rendered < (uint32_t)sizeof(((klog_entry_t *)0)->message),
                    "the longest rendered enroll-failure line fits a klog entry");
    }
}


/* ============================================================================
 * Wrapper-level verify / enroll coverage against the shared fake-TIS.
 *
 * Everything above this point is the PURE core: compare, validate, finalize.
 * The plumbing between that core and the operator -- which snapshots
 * tpm_baseline_verify_detail passes to the comparison, which capacity it hands
 * tpm_baseline_compare_pcrs, whether it forwards the cause out-param at all --
 * is what these exercise, because that plumbing is exactly what stays green
 * while the reported result is wrong.
 * ========================================================================== */

/* The digest the fake serves for a PCR. Distinct per index, so a wrapper
 * reading the WRONG PCR produces a wrong digest instead of an accidental
 * match. */
static void bv_digest(uint8_t pcr, uint8_t *out)
{
    uint32_t i;
    for (i = 0; i < TPM_BASELINE_DIGEST; i++)
        out[i] = (uint8_t)(0x40u + (uint32_t)pcr * 7u + i);
}

struct bv_fix {
    struct tpm_t_test_state prev_io;
    int prev_bypass;
};

static void bv_open(struct bv_fix *f)
{
    uint8_t d[TPM_BASELINE_DIGEST];
    uint32_t i;

    tpm_fake_tis_reset();
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++) {
        bv_digest(k_baseline_pcrs[i], d);
        tpm_fake_tis_pcr_set(k_baseline_pcrs[i], d);
    }
    /* No authority provisioned. tpm_baseline_verify_detail only consults the
     * bind record when tpm_authz_provisioned() is true, and the sibling authz
     * suites install one; clearing here makes the legacy path deterministic
     * regardless of test ORDER rather than dependent on it. */
    tpm_authz_test_clear_authority();
    f->prev_io = tpm_t_test_install(tpm_fake_tis_io(), TPM_T_IFACE_TIS, 1);
    /* The Phase-1 PCR cache is populated from the real platform, so on a
     * machine that HAS a TPM tpm_pcr_get would answer from live digests and
     * never reach the fake. */
    f->prev_bypass = tpm_pcr_test_cache_bypass(1);
}

static void bv_close(struct bv_fix *f)
{
    (void)tpm_pcr_test_cache_bypass(f->prev_bypass);
    tpm_t_test_restore(f->prev_io);
}

/* bv_open for a fixture that drives the PRODUCTION PCR cache: the boot's live
 * cache is pushed onto a save level first. The level is allocated, so the push
 * can fail; a fixture that ran on anyway would overwrite the boot's measured
 * digests with fake ones that nothing restores. On failure this records it,
 * undoes bv_open and returns 0, and the caller returns at once. */
static int bv_open_cache(struct bv_fix *f)
{
    bv_open(f);
    tpm_pcr_test_cache_bypass(0);
    if (tpm_pcr_test_cache_enter())
        return 1;
    TEST_ASSERT(0, "PCR cache save level allocated (the fixture cannot run without it)");
    bv_close(f);
    return 0;
}

/* Assemble the golden that the fixture's fake state implies, WITHOUT calling
 * tpm_baseline_snapshot.
 *
 * The circularity this avoids is the whole point: verify_detail obtains
 * `current` from tpm_baseline_snapshot, so a golden built by the same function
 * would reproduce a snapshot bug identically on both sides -- reading PCR 0 for
 * every slot, selecting the wrong bank, or sourcing the wrong Secure Boot field
 * would leave every verdict, count, per-PCR status and cause assertion green.
 * The PCR digests here come from the fake's own table and the scalars from
 * their primary sources. */
static void bv_golden(struct tpm_baseline *b, uint32_t gen)
{
    struct boot_integrity_report rep;
    const struct smbios_system_info *si;
    uint32_t i;

    memset(b, 0, sizeof(*b));
    b->alg = TPM_ALG_SHA256;
    b->generation = gen;
    b->pcr_count = TPM_BASELINE_MAX_PCRS;
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++) {
        b->pcrs[i].index = k_baseline_pcrs[i];
        b->pcrs[i].present = 1u;
        bv_digest(k_baseline_pcrs[i], b->pcrs[i].digest);
    }
    tpm_integrity_report_copy(&rep);
    b->secure_boot = rep.secure_boot;
    b->secure_boot_valid = rep.secure_boot_valid;
    si = smbios_get_info();
    if (si) {
        uint32_t n = 0;
        while (n < (uint32_t)sizeof(si->bios_version) && si->bios_version[n] != '\0')
            n++;
        if (n != 0u) {
            sha256(si->bios_version, n, b->fw_hash);
            b->fw_hash_present = 1u;
        }
    }
    if (boot_proto_abi_digest(b->abi_manifest))
        b->abi_manifest_present = 1u;
    (void)tpm_baseline_finalize(b);
}

/* tpm_fake_tis_nv_set IGNORES a length above its cap and returns void, so a
 * baseline blob that outgrew the fake would seed an EMPTY index -- every verify
 * test would then fail as NO_BASELINE and the failure would be attributed to
 * tpm_baseline_verify rather than to the fixture. Pin the relation here, where
 * the dependency actually lives. */
_Static_assert(sizeof(struct tpm_baseline) <= TPM_FAKE_TIS_NV_MAX,
               "the baseline blob must fit the fake's NV store");

static void bv_store(const struct tpm_baseline *b)
{
    tpm_fake_tis_nv_set(TPM_NV_INDEX_BASELINE, (const uint8_t *)b,
                        (uint16_t)sizeof(*b));
}

/* Assert that the PCR reads this verify issued were EXACTLY the canonical
 * measured set, in canonical order, each selecting one PCR in the SHA-256 bank.
 * The independently-built golden proves the comparison used the right values;
 * this proves the acquisition asked for the right ones. `first` is the log
 * index the PCR reads start at. */
static void bv_assert_pcr_transcript(uint32_t first)
{
    uint32_t i;
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++) {
        const struct tpm_fake_tis_req *r = tpm_fake_tis_log(first + i);
        uint8_t pcr = k_baseline_pcrs[i];
        uint8_t want[3];
        TEST_ASSERT(r != (const struct tpm_fake_tis_req *)0,
                    "one PCR read per measured PCR was issued");
        if (!r)
            return;
        TEST_ASSERT_EQ(r->cc, TPM2_CC_PCR_READ, "the measured reads are PCR_Read");
        TEST_ASSERT_EQ(r->index, (uint32_t)pcr,
                       "the measured set is read in canonical order");
        TEST_ASSERT_EQ((uint32_t)r->alg, (uint32_t)TPM_ALG_SHA256,
                       "every measured read names the SHA-256 bank");
        TEST_ASSERT_EQ((uint32_t)r->sel_count, 1u,
                       "each read selects exactly one bank");
        want[0] = 0u; want[1] = 0u; want[2] = 0u;
        want[pcr >> 3] = (uint8_t)(1u << (pcr & 7u));
        TEST_ASSERT(r->sel[0] == want[0] && r->sel[1] == want[1] &&
                    r->sel[2] == want[2],
                    "each read selects exactly its own PCR");
    }
}

/* Assert the transcript is EXACTLY `want`, in order, with nothing before,
 * between or after. A count-free scan cannot see a duplicated command: a second
 * NV_Write with the same valid request leaves the stored bytes identical, so
 * every content assertion still passes while the enroll has written the device
 * twice -- a persistent side effect, and one that reports failure after having
 * already changed TPM state if the duplicate is the one that fails. */
static void bv_assert_sequence(const uint32_t *want, uint32_t n, const char *what)
{
    uint32_t i;
    TEST_ASSERT_EQ((uint32_t)tpm_fake_tis_log_overflow(), 0u,
                   "the transcript captured every command");
    TEST_ASSERT_EQ(tpm_fake_tis_log_count(), n, what);
    for (i = 0; i < n; i++) {
        const struct tpm_fake_tis_req *r = tpm_fake_tis_log(i);
        TEST_ASSERT(r != (const struct tpm_fake_tis_req *)0,
                    "the transcript holds the expected number of commands");
        if (!r)
            return;
        TEST_ASSERT_EQ(r->cc, want[i],
                       "the transcript matches the expected command order");
    }
}

/* The one NV read a verify makes: the baseline index, from offset 0, for the
 * whole blob. A fake dispatching on command code alone would answer a read of
 * the wrong index with the right bytes. */
static void bv_assert_nv_read(uint32_t at)
{
    const struct tpm_fake_tis_req *r = tpm_fake_tis_log(at);
    TEST_ASSERT(r != (const struct tpm_fake_tis_req *)0, "an NV read was issued");
    if (!r)
        return;
    TEST_ASSERT_EQ(r->cc, TPM2_CC_NV_READ, "the blob is fetched with NV_Read");
    TEST_ASSERT_EQ(r->index, (uint32_t)TPM_NV_INDEX_BASELINE,
                   "the blob is read from the baseline index");
    TEST_ASSERT_EQ((uint32_t)r->offset, 0u, "the blob is read from offset 0");
    TEST_ASSERT_EQ((uint32_t)r->size, (uint32_t)sizeof(struct tpm_baseline),
                   "the whole blob is requested in one transfer");
}

static void test_baseline_verify_match(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;
    uint32_t i;

    bv_open(&f);
    bv_golden(&g, 3u);
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK, "a matching baseline verifies");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_VERIFIED,
                   "a full match publishes VERIFIED");
    TEST_ASSERT_EQ((uint32_t)pcr_n, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "every measured PCR was evaluated");
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
        TEST_ASSERT_EQ((uint32_t)pcr_status[i], (uint32_t)BOOT_INTEGRITY_VERIFIED,
                       "every PCR verifies against the golden");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "a match has no first-mismatch cause");
    TEST_ASSERT_EQ((uint32_t)cause.pcr_valid, 0u,
                   "a match names no PCR");

    /* The transcript: one NV read, then the measured set. Asserting the COUNT
     * is what makes the two positional checks below meaningful -- an extra
     * unexpected command would otherwise shift them silently. */
    TEST_ASSERT_EQ(tpm_fake_tis_log_count(), 1u + (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "a verify issues one NV read plus one read per measured PCR");
    TEST_ASSERT_EQ((uint32_t)tpm_fake_tis_log_overflow(), 0u,
                   "the transcript captured every command");
    bv_assert_nv_read(0u);
    bv_assert_pcr_transcript(1u);
}

static void test_baseline_verify_pcr_mismatch(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;
    uint32_t i;
    const uint32_t moved = 4u;   /* golden slot 4 == PCR 5 */

    bv_open(&f);
    bv_golden(&g, 3u);
    g.pcrs[moved].digest[0] ^= 0xFFu;   /* one PCR moved since enroll */
    (void)tpm_baseline_finalize(&g);
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK,
                   "a mismatch is a successful comparison, not an error");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_MISMATCH,
                   "a moved PCR publishes MISMATCH");
    TEST_ASSERT_EQ((uint32_t)pcr_n, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "the per-PCR detail still covers the whole measured set");
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
        TEST_ASSERT_EQ((uint32_t)pcr_status[i],
                       (uint32_t)((i == moved) ? BOOT_INTEGRITY_MISMATCH
                                               : BOOT_INTEGRITY_VERIFIED),
                       "exactly the moved PCR reports MISMATCH");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_PCR_DIGEST,
                   "the cause names a PCR digest difference");
    TEST_ASSERT_EQ((uint32_t)cause.pcr_valid, 1u, "the cause carries a PCR index");
    TEST_ASSERT_EQ((uint32_t)cause.pcr_index, (uint32_t)k_baseline_pcrs[moved],
                   "the cause names the PCR that actually moved");
}

static void test_baseline_verify_scalar_mismatch(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;
    uint32_t i;

    /* Secure Boot state: MISMATCH overall while every PCR verifies. This is the
     * shape that stops a Secure Boot change reading as PCR tampering, and it is
     * only observable through the wrapper -- tpm_baseline_compare stops at the
     * first scalar difference and never produces per-PCR detail at all. */
    bv_open(&f);
    bv_golden(&g, 3u);
    g.secure_boot = (uint8_t)(g.secure_boot ? 0u : 1u);
    (void)tpm_baseline_finalize(&g);
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK, "a scalar mismatch still compares");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_MISMATCH,
                   "a Secure Boot change publishes MISMATCH");
    TEST_ASSERT_EQ((uint32_t)pcr_n, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "a scalar mismatch still evaluates every PCR");
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
        TEST_ASSERT_EQ((uint32_t)pcr_status[i], (uint32_t)BOOT_INTEGRITY_VERIFIED,
                       "a scalar mismatch leaves every PCR VERIFIED");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_SB_STATE,
                   "the cause names the Secure Boot state");
    TEST_ASSERT_EQ((uint32_t)cause.pcr_valid, 0u,
                   "a scalar cause names no PCR");
}

static void test_baseline_verify_abi_mismatch(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;
    uint32_t i;

    bv_open(&f);
    bv_golden(&g, 3u);
    TEST_ASSERT_EQ((uint32_t)g.abi_manifest_present, 1u,
                   "the kernel always carries an ABI manifest digest");
    g.abi_manifest[0] ^= 0xFFu;   /* the running kernel is not the enrolled one */
    (void)tpm_baseline_finalize(&g);
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK, "an ABI change still compares");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_MISMATCH,
                   "a changed kernel-ABI manifest publishes MISMATCH");
    TEST_ASSERT_EQ((uint32_t)pcr_n, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "an ABI mismatch still evaluates every PCR");
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
        TEST_ASSERT_EQ((uint32_t)pcr_status[i], (uint32_t)BOOT_INTEGRITY_VERIFIED,
                       "an ABI mismatch leaves every PCR VERIFIED");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_ABI_CONTENT,
                   "the cause names the ABI manifest content");
}

static void test_baseline_verify_no_baseline(void)
{
    struct bv_fix f;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;

    bv_open(&f);
    tpm_fake_tis_nv_clear();     /* never enrolled: the index is undefined */
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_BASELINE,
                   "an undefined index verifies to NO_BASELINE");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_NO_BASELINE,
                   "NO_BASELINE is published rather than a mismatch");
    TEST_ASSERT_EQ((uint32_t)pcr_n, 0u, "nothing was evaluated");
    TEST_ASSERT_EQ((uint32_t)pcr_status[0], 0xEEu,
                   "a non-comparing path writes no per-PCR status");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "a path that never compared reports no cause");
    /* The measured state is never read when there is nothing to compare it
     * against: one NV read and no PCR traffic at all. */
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), 1u,
                   "the absent index was read exactly once");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), 0u,
                   "no PCR is read when no baseline exists");
}

static void test_baseline_verify_corrupt(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;

    bv_open(&f);
    bv_golden(&g, 3u);
    /* Corrupt AFTER finalize, so the stored bytes are well-shaped but the CRC
     * no longer covers them -- the defined-but-untrustworthy state. */
    g.pcrs[0].digest[0] ^= 0xFFu;
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_CORRUPT,
                   "a blob failing its CRC is CORRUPT, not a silent pass");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_MISMATCH,
                   "an untrustworthy stored golden publishes MISMATCH");
    TEST_ASSERT_EQ((uint32_t)pcr_n, 0u, "a corrupt golden evaluates nothing");
    TEST_ASSERT_EQ((uint32_t)pcr_status[0], 0xEEu,
                   "a corrupt golden writes no per-PCR status");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "a corrupt golden reports no comparison cause");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), 0u,
                   "no PCR is read against a golden that cannot be trusted");
}

static void test_baseline_verify_snapshot_fail(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;

    bv_open(&f);
    bv_golden(&g, 3u);
    bv_store(&g);
    /* One measured PCR is no longer readable in this bank: the snapshot is
     * PARTIAL, which cannot form a verifiable comparison. */
    tpm_fake_tis_pcr_clear(k_baseline_pcrs[2]);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));

    st = tpm_baseline_verify_detail(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                    &overall, pcr_status,
                                    (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                    &cause, (tpm_pairing_t *)0);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "a partial measured set reports NO_TPM (degraded)");
    TEST_ASSERT_EQ((uint32_t)overall, 0xEEu,
                   "a machine that could not measure is not one that failed to match");
    TEST_ASSERT_EQ((uint32_t)pcr_n, 0u, "a failed snapshot evaluates nothing");
    TEST_ASSERT_EQ((uint32_t)pcr_status[0], 0xEEu,
                   "a failed snapshot writes no per-PCR status");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "a failed snapshot reports no comparison cause");
}

/* An undersized detail buffer is refused BEFORE any TPM work, so the wrapper
 * cannot hand back a truncated array beside a whole-set verdict. Reachable only
 * through the wrapper: the pure comparison clamps instead. */
static void test_baseline_verify_undersized_detail(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;

    bv_open(&f);
    bv_golden(&g, 3u);
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));

    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status, (uint8_t)(TPM_BASELINE_MAX_PCRS - 1u),
                             &pcr_n);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_BADARG,
                   "a detail buffer that cannot hold the measured set is refused");
    TEST_ASSERT_EQ((uint32_t)pcr_n, 0u, "a refused verify evaluated nothing");
    TEST_ASSERT_EQ((uint32_t)pcr_status[0], 0xEEu,
                   "a refused verify writes no per-PCR status");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), 0u,
                   "the capacity check runs before any TPM work");
}

/* tpm_baseline_verify is the thin wrapper that declines the cause out-param.
 * Its own plumbing is worth one case: dropping the other out-params on the way
 * through would be invisible to every verify_detail test above. */
static void test_baseline_verify_wrapper_forwards(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;
    uint32_t i;

    bv_open(&f);
    bv_golden(&g, 9u);
    bv_store(&g);
    memset(pcr_status, 0xEEu, sizeof(pcr_status));

    st = tpm_baseline_verify(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &overall,
                             pcr_status, (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK, "the wrapper verifies a match");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_VERIFIED,
                   "the wrapper forwards the overall verdict");
    TEST_ASSERT_EQ((uint32_t)pcr_n, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "the wrapper forwards the evaluated count");
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
        TEST_ASSERT_EQ((uint32_t)pcr_status[i], (uint32_t)BOOT_INTEGRITY_VERIFIED,
                       "the wrapper forwards the per-PCR detail");
}

/* ---- Enroll wrapper against the same fake ---- */

static void test_baseline_enroll_first(void)
{
    struct bv_fix f;
    uint8_t blob[sizeof(struct tpm_baseline)];
    struct tpm_baseline stored;
    tpm_baseline_status_t st;
    uint16_t len;
    uint32_t i;
    int ok;

    bv_open(&f);
    tpm_fake_tis_nv_clear();      /* never enrolled */

    st = tpm_baseline_enroll(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256);
    len = tpm_fake_tis_nv_content(blob, (uint16_t)sizeof(blob));
    ok = tpm_baseline_validate(blob, len, &stored);
    {
        /* snapshot's measured set, the generation-guard read (which finds the
         * index absent), the define, then exactly one write. */
        uint32_t want[12];
        uint32_t k;
        for (k = 0; k < TPM_BASELINE_MAX_PCRS; k++)
            want[k] = TPM2_CC_PCR_READ;
        want[9] = TPM2_CC_NV_READ;
        want[10] = TPM2_CC_NV_DEFINE_SPACE;
        want[11] = TPM2_CC_NV_WRITE;
        bv_assert_sequence(want, 12u,
                           "a first enroll issues the measured reads, one guard "
                           "read, one define and exactly ONE write");
    }
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK, "a first enroll succeeds");
    TEST_ASSERT_EQ((uint32_t)len, (uint32_t)sizeof(struct tpm_baseline),
                   "the whole blob was stored");
    TEST_ASSERT_EQ(ok, 1, "the stored blob validates");
    TEST_ASSERT_EQ(stored.generation, 1u,
                   "a genuine first enroll starts at generation 1");
    TEST_ASSERT_EQ((uint32_t)stored.pcr_count, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "the enrolled blob pins the whole measured set");
    /* The enrolled digests are the ones the device actually reported, checked
     * against the fake's table rather than against another snapshot. */
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++) {
        uint8_t want[TPM_BASELINE_DIGEST];
        bv_digest(k_baseline_pcrs[i], want);
        TEST_ASSERT_EQ((uint32_t)stored.pcrs[i].index, (uint32_t)k_baseline_pcrs[i],
                       "the enrolled slots are the canonical measured set");
        TEST_ASSERT_EQ((uint32_t)stored.pcrs[i].present, 1u,
                       "every enrolled slot is present");
        TEST_ASSERT_EQ(memcmp(stored.pcrs[i].digest, want, TPM_BASELINE_DIGEST), 0,
                       "the enrolled digest is the one the device reported");
    }
}

static void test_baseline_enroll_rotates(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    uint8_t blob[sizeof(struct tpm_baseline)];
    struct tpm_baseline stored;
    tpm_baseline_status_t st;
    uint16_t len;
    uint32_t i, wr_index = 0u, wr_size = 0u, wr_offset = 0xFFFFu;
    uint32_t writes = 0u;
    int ok;

    bv_open(&f);
    bv_golden(&g, 7u);
    bv_store(&g);

    st = tpm_baseline_enroll(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256);
    len = tpm_fake_tis_nv_content(blob, (uint16_t)sizeof(blob));
    ok = tpm_baseline_validate(blob, len, &stored);
    for (i = 0; i < tpm_fake_tis_log_count(); i++) {
        const struct tpm_fake_tis_req *r = tpm_fake_tis_log(i);
        if (r && r->cc == TPM2_CC_NV_WRITE) {
            writes++;
            wr_index = r->index; wr_size = r->size; wr_offset = r->offset;
        }
    }
    {
        /* Same shape as a first enroll plus the ReadPublic that
         * nv_definition_matches issues when the define reports already-defined,
         * which is the normal rotation path. */
        uint32_t want[13];
        uint32_t k;
        for (k = 0; k < TPM_BASELINE_MAX_PCRS; k++)
            want[k] = TPM2_CC_PCR_READ;
        want[9] = TPM2_CC_NV_READ;
        want[10] = TPM2_CC_NV_DEFINE_SPACE;
        want[11] = TPM2_CC_NV_READ_PUBLIC;
        want[12] = TPM2_CC_NV_WRITE;
        bv_assert_sequence(want, 13u,
                           "a rotation re-reads the definition and then writes exactly once");
    }
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK, "a rotation succeeds");
    TEST_ASSERT_EQ(ok, 1, "the rotated blob validates");
    TEST_ASSERT_EQ(stored.generation, 8u,
                   "the generation guard read the existing blob and advanced it");
    TEST_ASSERT_EQ(writes, 1u,
                   "the rotation wrote the blob exactly once, not twice");
    TEST_ASSERT_EQ(wr_index, (uint32_t)TPM_NV_INDEX_BASELINE,
                   "the rotation wrote the baseline index");
    TEST_ASSERT_EQ((uint32_t)wr_offset, 0u, "the rotation wrote from offset 0");
    TEST_ASSERT_EQ(wr_size, (uint32_t)sizeof(struct tpm_baseline),
                   "the rotation wrote the whole blob");
}

static void test_baseline_enroll_corrupt_no_rollback(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    uint8_t blob[sizeof(struct tpm_baseline)];
    struct tpm_baseline stored;
    tpm_baseline_status_t st;
    uint16_t len;
    int ok;

    /* An existing blob that is present but UNREADABLE must not fall through to
     * generation 1: that would roll a high-generation baseline back over a
     * transient corruption, which is the anti-rollback the guard exists for. */
    bv_open(&f);
    bv_golden(&g, 42u);
    g.crc32 ^= 0xFFFFFFFFu;
    bv_store(&g);

    st = tpm_baseline_enroll(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256);
    len = tpm_fake_tis_nv_content(blob, (uint16_t)sizeof(blob));
    ok = tpm_baseline_validate(blob, len, &stored);
    bv_close(&f);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_CORRUPT,
                   "an unreadable existing blob fails the enroll closed");
    TEST_ASSERT_EQ(ok, 0, "the corrupt blob was left in place, not overwritten");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE), 0u,
                   "a refused enroll writes nothing");
}


/* The fake is shared test INFRASTRUCTURE, so its own robustness is part of the
 * contract: a handler that reads past the bytes a command actually delivered
 * would corrupt whichever suite happened to trip it, and the failure would be
 * attributed to the code under test rather than to the fixture. These drive the
 * TIS registers directly -- the wrappers above cannot produce a malformed
 * command, which is exactly why the boundary needs its own case. */
/* Drives the device registers DIRECTLY, which is the only way to submit a
 * command the wrappers cannot build. That also steps outside `tpm2_submit`'s
 * `s_busy` gate, which is what serializes every other path into the fake and is
 * the reason its file-scope state needs no lock of its own. Safe here only
 * because nothing else touches the TPM while the unit suite runs inline on the
 * BSP; it is written down because the safety argument is otherwise invisible at
 * this call site. */
static uint32_t bv_submit_raw(const uint8_t *cmd, uint32_t n,
                              uint8_t *rsp, uint32_t cap)
{
    const struct tpm_t_io *io = tpm_fake_tis_io();
    uint32_t i, got = 0;

    io->w32(TPM_FAKE_TIS_REG_STS, TPM_FAKE_TIS_STS_COMMAND_READY);
    for (i = 0; i < n; i++)
        io->w8(TPM_FAKE_TIS_REG_FIFO, cmd[i]);
    io->w32(TPM_FAKE_TIS_REG_STS, TPM_FAKE_TIS_STS_GO);
    while (got < cap &&
           (io->r32(TPM_FAKE_TIS_REG_STS) & TPM_FAKE_TIS_STS_DATA_AVAIL) != 0u)
        rsp[got++] = io->r8(TPM_FAKE_TIS_REG_FIFO);
    return got;
}

static void bv_assert_refused(const uint8_t *rsp, uint32_t n, const char *what)
{
    TEST_ASSERT_EQ(n, 10u, what);
    if (n < 10u)
        return;
    TEST_ASSERT_EQ((uint32_t)tpm2_be16_get(rsp + 0), (uint32_t)TPM2_ST_NO_SESSIONS,
                   "a refusal is a bare no-sessions header");
    TEST_ASSERT_EQ(tpm2_be32_get(rsp + 2), 10u, "the refusal declares its own size");
    TEST_ASSERT(tpm2_be32_get(rsp + 6) != TPM2_RC_SUCCESS,
                "a refusal carries a non-success response code");
}

static void test_baseline_fake_tis_malformed(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    uint8_t cmd[1024];
    uint8_t rsp[64];
    uint8_t before[sizeof(struct tpm_baseline)];
    uint8_t after[sizeof(struct tpm_baseline)];
    uint32_t n;
    uint16_t len_before, len_after;

    bv_open(&f);
    bv_golden(&g, 5u);
    bv_store(&g);
    len_before = tpm_fake_tis_nv_content(before, (uint16_t)sizeof(before));

    /* POSITIVE CONTROL FIRST. Every case below asserts a bare non-success
     * header -- which is also exactly what the fake returns when it receives
     * NOTHING (ft_cmd_has(10) fails and it answers a size error). io->w8 also
     * drops any write to an offset that is not the FIFO. So if bv_submit_raw
     * ever stopped delivering bytes -- a register-offset drift, a handshake
     * change -- all eight refusals would still "pass" as no-ops, and so would
     * the closing content comparison. One well-formed command proving the path
     * DELIVERS is what makes the eight refusals mean anything. */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_SESSIONS);
    tpm2_be32_put(cmd + 2, 35u);
    tpm2_be32_put(cmd + 6, TPM2_CC_NV_READ);
    tpm2_be32_put(cmd + 14, TPM_NV_INDEX_BASELINE);
    tpm2_be16_put(cmd + 31, 4u);                 /* read 4 bytes */
    tpm2_be16_put(cmd + 33, 0u);                 /* from offset 0 */
    n = bv_submit_raw(cmd, 35u, rsp, (uint32_t)sizeof(rsp));
    TEST_ASSERT_EQ(n, 25u,
                   "the control command reached the device and was answered");
    TEST_ASSERT_EQ(tpm2_be32_get(rsp + 6), TPM2_RC_SUCCESS,
                   "a well-formed command SUCCEEDS -- the refusals below are real");
    TEST_ASSERT_EQ(memcmp(rsp + 16, before, 4u), 0,
                   "the control read returned the seeded bytes");

    /* (1) NV_DefineSpace whose authPolicy length positions its dataSize field
     * far past the delivered bytes. Reading dataSize at 43 + policy_len without
     * re-validating is an out-of-bounds read of the fake's own buffer. */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_SESSIONS);
    tpm2_be32_put(cmd + 2, 45u);
    tpm2_be32_put(cmd + 6, TPM2_CC_NV_DEFINE_SPACE);
    tpm2_be16_put(cmd + 41, 0xFFFFu);            /* authPolicy size */
    n = bv_submit_raw(cmd, 45u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "an oversized authPolicy length is refused, not read past");

    /* (2) An NV_Write whose CAPTURED PREFIX is entirely valid -- right index,
     * a 4-byte payload at offset 0 -- but whose declared size runs past what
     * the fake can hold. Only the overflow flag refuses this one: every length
     * guard is satisfied by the prefix, so without it the write LANDS and
     * corrupts the stored blob. That is what makes this a regression test for
     * the overflow guard specifically rather than for the length guards. */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_SESSIONS);
    tpm2_be32_put(cmd + 2, 700u);                /* > FT_CMD_CAP (576) */
    tpm2_be32_put(cmd + 6, TPM2_CC_NV_WRITE);
    tpm2_be32_put(cmd + 14, TPM_NV_INDEX_BASELINE);
    tpm2_be16_put(cmd + 31, 4u);                 /* TPM2B length */
    cmd[33] = 0xDEu; cmd[34] = 0xADu; cmd[35] = 0xBEu; cmd[36] = 0xEFu;
    tpm2_be16_put(cmd + 37, 0u);                 /* offset */
    n = bv_submit_raw(cmd, 700u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "a command past the fake's capacity is refused");

    /* (3) A truncated NV_Read: a well-formed header whose fixed fields were
     * never delivered. Every one of those offsets lands inside the buffer. */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_SESSIONS);
    tpm2_be32_put(cmd + 2, 20u);
    tpm2_be32_put(cmd + 6, TPM2_CC_NV_READ);
    n = bv_submit_raw(cmd, 20u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "a truncated NV_Read is refused");

    /* (4) An NV_Write whose TPM2B length positions the offset field past the
     * delivered bytes -- the write-side twin of case (1). */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_SESSIONS);
    tpm2_be32_put(cmd + 2, 40u);
    tpm2_be32_put(cmd + 6, TPM2_CC_NV_WRITE);
    tpm2_be32_put(cmd + 14, TPM_NV_INDEX_BASELINE);
    tpm2_be16_put(cmd + 31, 100u);               /* claims 100 payload bytes */
    n = bv_submit_raw(cmd, 40u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "an NV_Write claiming undelivered payload is refused");

    /* (5) A truncated NV_ReadPublic (needs header + nvIndex). */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_NO_SESSIONS);
    tpm2_be32_put(cmd + 2, 12u);
    tpm2_be32_put(cmd + 6, TPM2_CC_NV_READ_PUBLIC);
    n = bv_submit_raw(cmd, 12u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "a truncated NV_ReadPublic is refused");

    /* (6) A truncated PCR_Read (needs the whole TPML_PCR_SELECTION). */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_NO_SESSIONS);
    tpm2_be32_put(cmd + 2, 16u);
    tpm2_be32_put(cmd + 6, TPM2_CC_PCR_READ);
    n = bv_submit_raw(cmd, 16u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "a truncated PCR_Read is refused");

    /* (7) Shorter than a header at all: the command code is itself a field. */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_NO_SESSIONS);
    tpm2_be32_put(cmd + 2, 6u);
    n = bv_submit_raw(cmd, 6u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "a command shorter than a header is refused");

    /* (8) A command the fake does not model FAILS CLOSED. Answering it with
     * success would let unexpected TPM traffic pass through any test that does
     * not assert the whole transcript. */
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, TPM2_ST_NO_SESSIONS);
    tpm2_be32_put(cmd + 2, 10u);
    tpm2_be32_put(cmd + 6, 0x0000017Au);         /* TPM2_CC_PCR_Extend */
    n = bv_submit_raw(cmd, 10u, rsp, (uint32_t)sizeof(rsp));
    bv_assert_refused(rsp, n, "an unmodelled command fails closed");

    len_after = tpm_fake_tis_nv_content(after, (uint16_t)sizeof(after));
    bv_close(&f);

    TEST_ASSERT_EQ((uint32_t)len_before, (uint32_t)sizeof(struct tpm_baseline),
                   "the fixture seeded the whole blob");
    TEST_ASSERT_EQ((uint32_t)len_after, (uint32_t)len_before,
                   "no refused command changed the stored length");
    /* Length alone would miss a same-length corruption, which is exactly what
     * case (2) writes if the overflow guard is removed. */
    TEST_ASSERT_EQ(memcmp(before, after, sizeof(before)), 0,
                   "no refused command changed a single stored byte");
}

/* The fake's NV public state has to behave like a real index or the identity
 * and lifecycle checks built on it prove nothing: dataSize is fixed at define,
 * TPMA_NV_WRITTEN is the TPM's to set, and a write past the defined size is
 * refused rather than allowed to grow the index. */
static void test_baseline_fake_tis_nv_public(void)
{
    struct bv_fix f;
    uint8_t payload[16];
    uint16_t size_fresh = 0xEEEEu, size_written = 0xEEEEu;
    uint32_t attrs_fresh = 0xEEEEEEEEu, attrs_written = 0xEEEEEEEEu;
    tpm_nv_status_t d_st, r_fresh, w_st, r_written, over_st;
    uint32_t i;

    bv_open(&f);
    tpm_fake_tis_nv_clear();
    for (i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(0x10u + i);

    d_st = tpm_nv_define_data(TPM_NV_INDEX_BASELINE, 32u);
    r_fresh = tpm_nv_read_public(TPM_NV_INDEX_BASELINE, &size_fresh, &attrs_fresh);
    w_st = tpm_nv_write(TPM_NV_INDEX_BASELINE, 0u, payload, (uint16_t)sizeof(payload));
    r_written = tpm_nv_read_public(TPM_NV_INDEX_BASELINE, &size_written,
                                   &attrs_written);
    /* Past the defined size: a real TPM refuses rather than growing the index. */
    over_st = tpm_nv_write(TPM_NV_INDEX_BASELINE, 24u, payload,
                           (uint16_t)sizeof(payload));
    bv_close(&f);

    TEST_ASSERT_EQ((int)d_st, (int)TPM_NV_OK, "the index defines");
    TEST_ASSERT_EQ((int)r_fresh, (int)TPM_NV_OK, "a fresh index reports its public area");
    TEST_ASSERT_EQ((uint32_t)size_fresh, 32u, "a fresh index reports its DEFINED size");
    TEST_ASSERT_EQ(attrs_fresh & (uint32_t)TPMA_NV_WRITTEN, 0u,
                   "a freshly defined index is not WRITTEN");
    TEST_ASSERT_EQ((int)w_st, (int)TPM_NV_OK, "a write within the defined size succeeds");
    TEST_ASSERT_EQ((int)r_written, (int)TPM_NV_OK, "the written index reports its public area");
    TEST_ASSERT_EQ((uint32_t)size_written, 32u,
                   "dataSize is immutable: a 16-byte write does not shrink or grow it");
    TEST_ASSERT(attrs_written & (uint32_t)TPMA_NV_WRITTEN,
                "a successful write sets TPMA_NV_WRITTEN");
    TEST_ASSERT_EQ((int)over_st, (int)TPM_NV_RANGE,
                   "a write past the defined size is refused, not allowed to grow it");
}

/* Failure injection is part of the shared API, so its DISABLE has to be real: a
 * disable that arms a success instead would intercept the command and answer it
 * with a bare success the handler never produced -- the caller sees its write
 * succeed while NV never moved, which is the exact shape a fixture must never
 * manufacture. */
static void test_baseline_fake_tis_injection_disable(void)
{
    struct bv_fix f;
    uint8_t payload[8];
    uint8_t got[8];
    tpm_nv_status_t d_st, w_failed, w_ok;
    uint16_t len;
    uint32_t writes, i;

    bv_open(&f);
    tpm_fake_tis_nv_clear();
    for (i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(0xA0u + i);

    d_st = tpm_nv_define_data(TPM_NV_INDEX_BASELINE, (uint16_t)sizeof(payload));
    tpm_fake_tis_fail_cc(TPM2_CC_NV_WRITE, TPM2_RC_NV_LOCKED, -1);
    w_failed = tpm_nv_write(TPM_NV_INDEX_BASELINE, 0u, payload,
                            (uint16_t)sizeof(payload));
    tpm_fake_tis_fail_cc(TPM2_CC_NV_WRITE, TPM2_RC_SUCCESS, -1);   /* disable */
    w_ok = tpm_nv_write(TPM_NV_INDEX_BASELINE, 0u, payload,
                        (uint16_t)sizeof(payload));
    len = tpm_fake_tis_nv_content(got, (uint16_t)sizeof(got));
    writes = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    bv_close(&f);

    TEST_ASSERT_EQ((int)d_st, (int)TPM_NV_OK, "the index defines");
    TEST_ASSERT_EQ((int)w_failed, (int)TPM_NV_LOCKED,
                   "an armed injection fails the write");
    TEST_ASSERT_EQ((int)w_ok, (int)TPM_NV_OK,
                   "the write succeeds once injection is disabled");
    TEST_ASSERT_EQ(writes, 2u, "both writes reached the device");
    TEST_ASSERT_EQ((uint32_t)len, (uint32_t)sizeof(payload),
                   "the disabled-injection write really stored its bytes");
    TEST_ASSERT_EQ(memcmp(got, payload, sizeof(payload)), 0,
                   "a disabled injection runs the handler, it does not fake success");
}


/* ---- headless enrollment: the transition-enforcing write path (section 30) ---
 *
 * These reach past the argument guards into the part that matters: the
 * predecessor read, the transition recomputation, the mismatch refusal, the
 * generation stamp and the NV write. The invariant under test is that the
 * bytes on the device are the bytes the authorization covered.
 */

/* The candidate a headless enrollment would authorize on this fixture, built
 * the way production builds it. */
static tpm_baseline_status_t bh_candidate(struct tpm_baseline *cand)
{
    return tpm_baseline_snapshot(TPM_ALG_SHA256, cand);
}

static void test_baseline_headless_first_enroll(void)
{
    struct bv_fix f;
    struct tpm_baseline cand, stored;
    uint8_t tid[TPM_BASELINE_DIGEST];
    uint8_t stored_tid[TPM_BASELINE_DIGEST];
    uint8_t blob[sizeof(struct tpm_baseline)];
    tpm_baseline_status_t st;
    uint16_t len;
    int ok, made, derived;

    bv_open(&f);
    tpm_fake_tis_nv_clear();                    /* never enrolled */
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);
    /* POISON EVERY PADDING BYTE before deriving. tpm_baseline_transition_id
     * canonicalizes padding itself, so a check that only recomputes the digest
     * cannot see whether the WRITE canonicalized it too -- the stored bytes are
     * asserted directly below for exactly that reason. Both levels are poisoned
     * including the LAST pcrs[] entry, which is where an off-by-one in the
     * write-side loop would show. */
    cand.pad = 0x5Au;
    cand.pcrs[0].pad[0] = 0xA5u;
    cand.pcrs[0].pad[1] = 0x5Au;
    cand.pcrs[TPM_BASELINE_MAX_PCRS - 1].pad[0] = 0xC3u;
    cand.pcrs[TPM_BASELINE_MAX_PCRS - 1].pad[1] = 0x3Cu;
    derived = (tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u,
                                          &cand, tid) == 0);
    /* MOVE THE PLATFORM UNDER THE WRITE. Everything the fake would report from
     * here on differs from what `cand` holds, so a write path that re-derived
     * the record instead of persisting the caller's bytes could not produce a
     * record matching `tid`. Without this the fixture is stable enough that
     * replacing the write with a second identical snapshot would pass. */
    {
        uint8_t moved[TPM_BASELINE_DIGEST];
        uint32_t k;
        for (k = 0; k < TPM_BASELINE_DIGEST; k++)
            moved[k] = (uint8_t)(0xE0u + k);
        tpm_fake_tis_pcr_set(k_baseline_pcrs[0], moved);
    }
    st = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    len = tpm_fake_tis_nv_content(blob, (uint16_t)sizeof blob);
    ok = tpm_baseline_validate(blob, len, &stored);
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ(derived, 1, "the first-enrollment transition is describable");
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK,
                   "an authorized first enrollment succeeds");
    TEST_ASSERT_EQ((uint32_t)len, (uint32_t)sizeof(struct tpm_baseline),
                   "the whole blob was stored");
    TEST_ASSERT_EQ(ok, 1, "the stored blob validates");
    TEST_ASSERT_EQ(stored.generation, 1u,
                   "a genuine first enroll starts at generation 1");

    /* THE SECTION'S CENTRAL CLAIM, asserted against the bytes actually on the
     * device: the record that landed digests to the transition that was
     * authorized. This is what catches a write path that re-derives, mutates
     * or re-snapshots anything after the check. */
    TEST_ASSERT_EQ(tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u,
                                              &stored, stored_tid), 0,
                   "the stored record's transition is describable");
    TEST_ASSERT_EQ(memcmp(stored_tid, tid, sizeof tid), 0,
                   "the persisted record is the record the authorization covered");

    /* And the RAW stored bytes, not a digest recomputed over them: the digest
     * canonicalizes padding, so only a direct read can show the write
     * canonicalized it too. Poisoned pads above, all zero here. */
    TEST_ASSERT_EQ((uint32_t)stored.pad, 0u,
                   "the persisted top-level pad is canonical");
    {
        uint32_t k;
        for (k = 0; k < (uint32_t)TPM_BASELINE_MAX_PCRS; k++) {
            TEST_ASSERT_EQ((uint32_t)stored.pcrs[k].pad[0], 0u,
                           "every persisted nested pad byte 0 is canonical");
            TEST_ASSERT_EQ((uint32_t)stored.pcrs[k].pad[1], 0u,
                           "every persisted nested pad byte 1 is canonical");
        }
    }

    /* The full invariant, stated as a byte comparison: the stored record and
     * the canonicalized candidate differ ONLY in generation and crc32. */
    {
        struct tpm_baseline want;
        memcpy(&want, &cand, sizeof want);
        want.magic   = TPM_BASELINE_MAGIC;
        want.version = TPM_BASELINE_VERSION;
        want.size    = (uint16_t)sizeof want;
        want.pad     = 0u;
        {
            uint32_t k;
            for (k = 0; k < (uint32_t)TPM_BASELINE_MAX_PCRS; k++) {
                want.pcrs[k].pad[0] = 0u;
                want.pcrs[k].pad[1] = 0u;
            }
        }
        want.generation = stored.generation;   /* assigned by the write */
        (void)tpm_baseline_finalize(&want);    /* stamps crc32 over the rest */
        TEST_ASSERT_EQ(memcmp(&want, &stored, sizeof want), 0,
                       "the stored record is the canonicalized candidate, "
                       "differing only in the generation the write assigned");
    }
}

static void test_baseline_headless_transition_mismatch(void)
{
    struct bv_fix f;
    struct tpm_baseline cand;
    uint8_t tid[TPM_BASELINE_DIGEST];
    tpm_baseline_status_t st;
    uint32_t writes, defines;
    int made, derived;

    bv_open(&f);
    tpm_fake_tis_nv_clear();
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);
    derived = (tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u,
                                          &cand, tid) == 0);
    tid[0] ^= 0xFFu;                 /* the ONLY perturbation */
    st = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    writes  = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    defines = tpm_fake_tis_cc_count(TPM2_CC_NV_DEFINE_SPACE);
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ(derived, 1, "the transition is describable");
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_TRANSITION,
                   "a digest that does not describe this transition is refused "
                   "with its OWN status, not the configuration-shaped BADARG");
    TEST_ASSERT_EQ(tpm_baseline_status_is_failure(TPM_BASELINE_TRANSITION), 1,
                   "and that status is an integrity FAILURE, so the boot "
                   "publishes a verdict instead of continuing silently");
    TEST_ASSERT_EQ(tpm_baseline_status_repair((uint8_t)TPM_BASELINE_TRANSITION)
                       != (const char *)0, 1,
                   "and it names a repair the operator can act on");
    TEST_ASSERT_EQ(writes, 0u, "a refused transition writes nothing");
    TEST_ASSERT_EQ(defines, 0u, "a refused transition defines nothing");
}

/* THE ROLLBACK CASE. A token derived against predecessor P must not be usable
 * on a machine that has since moved to Q -- the design-review finding this
 * section's predecessor binding exists to close. */
static void test_baseline_headless_predecessor_moved(void)
{
    struct bv_fix f;
    struct tpm_baseline cand, prev_p, prev_q;
    uint8_t tid[TPM_BASELINE_DIGEST];
    tpm_baseline_status_t st_ok, st_moved;
    uint32_t writes_before, writes_after_refusal;
    int made;

    bv_open(&f);
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);

    /* P is what the operator signed against. */
    bv_golden(&prev_p, 3u);
    bv_store(&prev_p);
    (void)tpm_baseline_transition_id(&prev_p, 3u, &cand, tid);

    /* Control: against P the same token is ACCEPTED, so the refusal below is
     * caused by the predecessor moving and not by the token being wrong. */
    st_ok = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);

    /* Q: a different golden at the same generation. */
    bv_golden(&prev_q, 3u);
    prev_q.fw_hash[0] ^= 0xFFu;
    (void)tpm_baseline_finalize(&prev_q);
    bv_store(&prev_q);
    writes_before = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    st_moved = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    writes_after_refusal =
        tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE) - writes_before;
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ((int)st_ok, (int)TPM_BASELINE_OK,
                   "against the authorized predecessor the token is accepted");
    TEST_ASSERT_EQ((int)st_moved, (int)TPM_BASELINE_TRANSITION,
                   "the same token is refused once the predecessor has moved, "
                   "and the refusal is the named ROLLBACK status rather than a "
                   "configuration state the boot would report as nothing");
    TEST_ASSERT_EQ(writes_after_refusal, 0u,
                   "a refused rollback writes nothing");
}

static void test_baseline_headless_generation_ceiling(void)
{
    struct bv_fix f;
    struct tpm_baseline cand, prev;
    uint8_t tid[TPM_BASELINE_DIGEST];
    tpm_baseline_status_t st;
    uint32_t writes;
    int made;

    bv_open(&f);
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);
    bv_golden(&prev, 0xFFFFFFFFu);
    bv_store(&prev);
    (void)tpm_baseline_transition_id(&prev, 0xFFFFFFFFu, &cand, tid);
    st = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    writes = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_TPMERR,
                   "a generation at the ceiling refuses rather than wrapping "
                   "backward");
    TEST_ASSERT_EQ(writes, 0u, "nothing is written at the ceiling");
}

/* The predecessor read's absence-versus-failure split. Only NOTFOUND and UNINIT
 * may become NO_BASELINE; everything else must stay a failure, because reading
 * an unreadable predecessor as an absent one is how a rollback gets authorized
 * as a first enrollment. */
static void test_baseline_predecessor_boundaries(void)
{
    struct bv_fix f;
    struct tpm_baseline prev, got;
    uint32_t gen = 0xA5A5A5A5u;
    tpm_baseline_status_t st_absent, st_present, st_null_out, st_null_gen, st_corrupt;
    uint32_t present_gen = 0u;
    uint8_t corrupt[sizeof(struct tpm_baseline)];

    bv_open(&f);

    st_null_out = tpm_baseline_predecessor(TPM_NV_INDEX_BASELINE,
                                           (struct tpm_baseline *)0, &gen);
    st_null_gen = tpm_baseline_predecessor(TPM_NV_INDEX_BASELINE, &got,
                                           (uint32_t *)0);

    tpm_fake_tis_nv_clear();
    memset(&got, 0xCC, sizeof got);
    st_absent = tpm_baseline_predecessor(TPM_NV_INDEX_BASELINE, &got, &gen);

    bv_golden(&prev, 9u);
    bv_store(&prev);
    st_present = tpm_baseline_predecessor(TPM_NV_INDEX_BASELINE, &got,
                                          &present_gen);

    /* A stored blob whose CRC no longer covers it is CORRUPT, never absent. */
    memcpy(corrupt, &prev, sizeof corrupt);
    corrupt[16] ^= 0xFFu;
    tpm_fake_tis_nv_set(TPM_NV_INDEX_BASELINE, corrupt, (uint16_t)sizeof corrupt);
    st_corrupt = tpm_baseline_predecessor(TPM_NV_INDEX_BASELINE, &got, &gen);

    bv_close(&f);

    TEST_ASSERT_EQ((int)st_null_out, (int)TPM_BASELINE_BADARG,
                   "a NULL output is refused");
    TEST_ASSERT_EQ((int)st_null_gen, (int)TPM_BASELINE_BADARG,
                   "a NULL generation output is refused");
    TEST_ASSERT_EQ((int)st_absent, (int)TPM_BASELINE_NO_BASELINE,
                   "an unwritten index reports no predecessor");
    TEST_ASSERT_EQ(gen, 0u, "an absent predecessor reports generation 0");
    TEST_ASSERT_EQ((int)st_present, (int)TPM_BASELINE_OK,
                   "a valid stored baseline is a predecessor");
    TEST_ASSERT_EQ(present_gen, 9u,
                   "the predecessor reports its own generation");
    TEST_ASSERT_EQ((int)st_corrupt, (int)TPM_BASELINE_CORRUPT,
                   "a corrupt predecessor is a failure, NEVER an absence");
}


/* A matching transition digest proves the bytes were AUTHORIZED; it says
 * nothing about whether they are a well-formed record, and the two are
 * independent because an authorization can be computed over any candidate at
 * all. A caller-supplied candidate must therefore be refused on SHAPE before
 * anything reaches NV -- otherwise a blob with a correct CRC and a matching
 * digest lands in the index and every later boot reports it CORRUPT. */
static void test_baseline_headless_refuses_malformed_candidate(void)
{
    struct bv_fix f;
    struct tpm_baseline cand;
    uint8_t tid[TPM_BASELINE_DIGEST];
    tpm_baseline_status_t st_bad, st_ok;
    uint32_t writes_bad, defines_bad;
    int made;

    bv_open(&f);
    tpm_fake_tis_nv_clear();
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);

    /* pcr_count 0: a full measured set is what makes a baseline verifiable, so
     * tpm_baseline_validate rejects this shape. The digest is derived over the
     * MALFORMED candidate, so the authorization genuinely matches it. */
    cand.pcr_count = 0u;
    (void)tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u, &cand, tid);
    st_bad = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    writes_bad  = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    defines_bad = tpm_fake_tis_cc_count(TPM2_CC_NV_DEFINE_SPACE);

    /* CONTROL: the same call with a well-formed candidate succeeds, so the
     * refusal above is caused by the shape and not by the fixture. */
    if (bh_candidate(&cand) == TPM_BASELINE_OK) {
        (void)tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u,
                                         &cand, tid);
        st_ok = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    } else {
        st_ok = TPM_BASELINE_TPMERR;
    }
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ((int)st_bad, (int)TPM_BASELINE_BADARG,
                   "a structurally invalid candidate is refused even when its "
                   "authorization matches it exactly");
    TEST_ASSERT_EQ(writes_bad, 0u, "and nothing is written");
    TEST_ASSERT_EQ(defines_bad, 0u, "and nothing is defined");
    TEST_ASSERT_EQ((int)st_ok, (int)TPM_BASELINE_OK,
                   "CONTROL: a well-formed candidate still enrolls");
}

/* The headless entry point must carry the SAME refusal the console one does
 * once an update authority is provisioned. Without it an owner-auth write
 * lands while the authenticated bind record still describes the previous
 * record, and the next verification reports RELABELED. */
static void test_baseline_headless_refuses_when_authority_provisioned(void)
{
    struct bv_fix f;
    struct tpm_authz_authority a;
    struct tpm_baseline cand;
    uint8_t pub[16];
    uint8_t tid[TPM_BASELINE_DIGEST];
    tpm_baseline_status_t st_guarded, st_control;
    uint32_t writes, defines, reads;
    int installed, made;

    bv_open(&f);
    tpm_fake_tis_nv_clear();
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);
    (void)tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u, &cand, tid);

    /* CONTROL FIRST, with no authority: the same arguments enroll. */
    st_control = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);

    memset(pub, 0x5C, sizeof pub);
    tpm2_be16_put(pub + 0, 0x0001u);
    tpm2_be16_put(pub + 2, TPM_ALG_SHA256);
    memset(&a, 0, sizeof a);
    a.public_area = pub;
    a.public_len = (uint16_t)sizeof pub;
    installed = (tpm_authz_set_authority(&a) == TPM_NV_OK);

    reads   = tpm_fake_tis_cc_count(TPM2_CC_NV_READ);
    writes  = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    defines = tpm_fake_tis_cc_count(TPM2_CC_NV_DEFINE_SPACE);
    st_guarded = tpm_baseline_enroll_headless(TPM_NV_INDEX_BASELINE, &cand, tid);
    reads   = tpm_fake_tis_cc_count(TPM2_CC_NV_READ)         - reads;
    writes  = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE)        - writes;
    defines = tpm_fake_tis_cc_count(TPM2_CC_NV_DEFINE_SPACE) - defines;

    tpm_authz_test_clear_authority();
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ((int)st_control, (int)TPM_BASELINE_OK,
                   "CONTROL: with no update authority the same call enrolls");
    TEST_ASSERT_EQ(installed, 1, "the update authority installs");
    TEST_ASSERT_EQ((int)st_guarded, (int)TPM_BASELINE_AUTHREQ,
                   "a provisioned update authority refuses the headless "
                   "owner-auth write, exactly as the console path is refused");
    TEST_ASSERT_EQ(reads, 0u, "the refusal costs no NV read");
    TEST_ASSERT_EQ(defines, 0u, "and no define");
    TEST_ASSERT_EQ(writes, 0u, "and no write");
}


/* THE PRODUCTION DISPATCH, which decides whether an admitted enrollment writes
 * the AUTHORIZED candidate or takes a fresh snapshot. Swapping this back to the
 * ordinary path is the one change that would spend the operator's one-shot
 * token and then store a record nobody approved, and with the choice inlined at
 * the Phase-1 call site no test could see it. */
static void test_baseline_enroll_dispatch_routes_by_authority(void)
{
    struct bv_fix f;
    struct tpm_baseline cand, stored;
    uint8_t tid[TPM_BASELINE_DIGEST];
    uint8_t cand_tid[TPM_BASELINE_DIGEST], stored_tid[TPM_BASELINE_DIGEST];
    uint8_t blob[sizeof(struct tpm_baseline)];
    tpm_baseline_status_t st_headless, st_console, st_no_transition;
    uint16_t len;
    uint32_t writes_before, writes_no_transition;
    int made, ok;

    bv_open(&f);
    tpm_fake_tis_nv_clear();
    made = (bh_candidate(&cand) == TPM_BASELINE_OK);
    (void)tpm_baseline_transition_id((const struct tpm_baseline *)0, 0u, &cand, tid);
    (void)tpm_baseline_canon_digest(&cand, cand_tid);

    /* MOVE THE PLATFORM. Everything a fresh snapshot would now report differs
     * from `cand`, so the stored record proves WHICH path ran. */
    {
        uint8_t moved[TPM_BASELINE_DIGEST];
        uint32_t k;
        for (k = 0; k < TPM_BASELINE_DIGEST; k++)
            moved[k] = (uint8_t)(0x70u + k);
        tpm_fake_tis_pcr_set(k_baseline_pcrs[0], moved);
    }

    st_headless = tpm_headless_enroll_dispatch(
        (uint8_t)TPM_ENROLL_AUTH_HEADLESS_SIGNED_AUTHORIZATION, 1,
        TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &cand, tid);
    len = tpm_fake_tis_nv_content(blob, (uint16_t)sizeof blob);
    ok = tpm_baseline_validate(blob, len, &stored);
    if (ok)
        (void)tpm_baseline_canon_digest(&stored, stored_tid);

    /* A headless authority with NO prepared transition must REFUSE, never fall
     * back to the snapshot path. */
    writes_before = tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE);
    st_no_transition = tpm_headless_enroll_dispatch(
        (uint8_t)TPM_ENROLL_AUTH_HEADLESS_SIGNED_AUTHORIZATION, 0,
        TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &cand, tid);
    writes_no_transition =
        tpm_fake_tis_cc_count(TPM2_CC_NV_WRITE) - writes_before;

    /* CONTROL: a console authority still takes the ordinary snapshot path, so
     * the routing above is caused by the AUTHORITY and not by the arguments. */
    tpm_fake_tis_nv_clear();
    st_console = tpm_headless_enroll_dispatch(
        (uint8_t)TPM_ENROLL_AUTH_LOCAL_CONSOLE_ON_TRUSTED_CHAIN, 1,
        TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256, &cand, tid);
    bv_close(&f);

    TEST_ASSERT_EQ(made, 1, "the fixture produces a candidate");
    TEST_ASSERT_EQ((int)st_headless, (int)TPM_BASELINE_OK,
                   "a headless authority enrolls");
    TEST_ASSERT_EQ(ok, 1, "the stored blob validates");
    TEST_ASSERT_EQ(memcmp(stored_tid, cand_tid, sizeof cand_tid), 0,
                   "a headless authority stores the AUTHORIZED candidate, not a "
                   "fresh snapshot taken after the platform moved");

    TEST_ASSERT_EQ((int)st_no_transition, (int)TPM_BASELINE_BADARG,
                   "a headless authority with no prepared transition REFUSES "
                   "rather than falling back to the snapshot path");
    TEST_ASSERT_EQ(writes_no_transition, 0u, "and writes nothing");

    TEST_ASSERT_EQ((int)st_console, (int)TPM_BASELINE_OK,
                   "CONTROL: a console authority still enrolls by snapshot");
}

/* Failure provenance travels with the verdict: the class and the first
 * differing field are published in the same snapshot, a cause is kept only for
 * a compared MISMATCH, and a later publication clears it. */
static void test_integrity_provenance(void)
{
    struct boot_integrity_report saved, a, b;
    struct tpm_baseline_mismatch c;
    uint8_t st[BOOT_INTEGRITY_MAX_PCRS];
    uint8_t i;

    tpm_integrity_report_copy(&saved);
    memset(&a, 0, sizeof(a));
    a.pcr_count = (uint8_t)BOOT_INTEGRITY_MAX_PCRS;
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++) {
        a.pcrs[i].pcr_index = (i < 8u) ? i : 11u;
        st[i] = (uint8_t)BOOT_INTEGRITY_MISMATCH;
    }
    a.replay_verdict = (uint8_t)TPM_REPLAY_VERIFIED;
    a.baseline_status = (uint8_t)BOOT_INTEGRITY_BS_UNPUBLISHED;
    tpm_integrity_test_republish(&a);

    /* Class 1: a compared field differs. The cause and its PCR are kept. */
    c.cause = (uint8_t)TPM_BASELINE_CAUSE_PCR_DIGEST;
    c.pcr_index = 7u;
    c.pcr_valid = 1u;
    c.pad = 0u;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, &c);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&b), (uint8_t)BOOT_INTEGRITY_CLASS_BASELINE_FIELD,
                   "compared mismatch -> baseline-field class");
    TEST_ASSERT_EQ(b.mismatch_cause, (uint8_t)TPM_BASELINE_CAUSE_PCR_DIGEST, "cause published");
    TEST_ASSERT_EQ(b.mismatch_pcr, 7u, "cause PCR published");
    TEST_ASSERT_EQ(b.mismatch_pcr_valid, 1u, "cause PCR marked valid");

    /* Class 2: the stored baseline failed. A cause handed in anyway is dropped,
     * and the previous cause does not survive. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, 0, 0,
                                   (uint8_t)TPM_BASELINE_TORN, &c);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&b), (uint8_t)BOOT_INTEGRITY_CLASS_STORED_BASELINE,
                   "torn record -> stored-baseline class");
    TEST_ASSERT_EQ(b.mismatch_cause, (uint8_t)TPM_BASELINE_CAUSE_NONE,
                   "a blob verdict carries no field cause");
    TEST_ASSERT_EQ(b.mismatch_pcr_valid, 0u, "and no cause PCR");

    /* Class 3: this kernel's own identity. Never routed with class 2. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, 0, 0,
                                   (uint8_t)TPM_BASELINE_SELF_CORRUPT, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&b), (uint8_t)BOOT_INTEGRITY_CLASS_SELF_IDENTITY,
                   "self-corrupt -> self-identity class, not stored-baseline");

    /* A MISMATCH with a non-failure status names no class it cannot prove. */
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_MISMATCH, 0, 0,
                                   (uint8_t)TPM_BASELINE_NOAUTH, 0);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&b), (uint8_t)BOOT_INTEGRITY_CLASS_UNKNOWN,
                   "unclassifiable mismatch -> unknown");

    /* VERIFIED clears provenance. */
    for (i = 0; i < BOOT_INTEGRITY_MAX_PCRS; i++)
        st[i] = (uint8_t)BOOT_INTEGRITY_VERIFIED;
    tpm_integrity_publish_baseline(BOOT_INTEGRITY_VERIFIED, st,
                                   (uint8_t)BOOT_INTEGRITY_MAX_PCRS,
                                   (uint8_t)TPM_BASELINE_OK, &c);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(b.overall_status, (uint8_t)BOOT_INTEGRITY_VERIFIED, "verified published");
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&b), (uint8_t)BOOT_INTEGRITY_CLASS_NONE,
                   "verified -> no class");
    TEST_ASSERT_EQ(b.mismatch_cause, (uint8_t)TPM_BASELINE_CAUSE_NONE,
                   "verified carries no cause even when one is passed");

    /* Class 4: replay tamper outranks every baseline class. */
    tpm_integrity_set_replay_verdict((uint8_t)TPM_REPLAY_TAMPER);
    tpm_integrity_report_copy(&b);
    TEST_ASSERT_EQ(tpm_integrity_failure_class(&b), (uint8_t)BOOT_INTEGRITY_CLASS_REPLAY_TAMPER,
                   "replay tamper -> event-log-tamper class");
    TEST_ASSERT(strcmp(tpm_integrity_failure_class_label(BOOT_INTEGRITY_CLASS_REPLAY_TAMPER),
                       "event-log-tamper") == 0, "tamper class label");
    TEST_ASSERT(strcmp(tpm_integrity_failure_class_label(0xEEu), "unknown") == 0,
                "out-of-range class renders unknown");
    TEST_ASSERT_EQ(tpm_integrity_failure_class((const struct boot_integrity_report *)0),
                   (uint8_t)BOOT_INTEGRITY_CLASS_NONE, "NULL -> none");

    tpm_integrity_test_republish(&saved);
}

/* ============================================================================
 * Production PCR-cache contention / retry / precedence coverage.
 *
 * Exercises tpm_pcr_cache_init() -> tpm_pcr_get() -> tpm_baseline_snapshot()
 * -> tpm_baseline_verify_detail() with the KERNEL_TESTS cache bypass DISABLED,
 * proving transient TPM_PCR_BUSY is never cached as a permanent refusal and
 * propagates as TPM_BASELINE_BUSY iff it is the sole failure of the attempt.
 * ========================================================================== */

struct pcr_seq_snap_ctx {
    struct tpm_baseline snap;
    tpm_baseline_status_t st;
};

static int pcr_seq_snap_cb(tpm2_seq_t seq, void *ctx)
{
    struct pcr_seq_snap_ctx *c = (struct pcr_seq_snap_ctx *)ctx;
    (void)seq;
    c->st = tpm_baseline_snapshot(TPM_ALG_SHA256, &c->snap);
    return 0;
}

static void test_baseline_pcr_busy_cache_retry(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall = 0xEEu;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n = 0xEEu;
    tpm_baseline_status_t st;
    uint32_t init_reads, nv_before, pcr_before, log_after_init;
    const struct tpm_fake_tis_req *req;
    uint32_t i;

    if (!bv_open_cache(&f))
        return;
    tpm_fake_tis_pcr_allow_inactive_banks(1);

    bv_golden(&g, 3u);
    bv_store(&g);

    /* Contend PCR 3 for cache init's first read AND its one retry pass, and
     * on the first attempt inside tpm_baseline_verify_retrying(); clear on the
     * second attempt so the production retry loop itself issues the retry and
     * succeeds. */
    tpm_pcr_test_busy_pcr(3u, 3u);
    tpm_pcr_cache_init();

    /* Prove cache init probed past SHA-1 into SHA-256 and populated the 8
     * non-contended measured PCRs (SHA1/0 + SHA256/{0,1,2,4,5,6,7,11} +
     * SHA384/0 + SHA512/0 = 11 PCR_Read commands). */
    init_reads = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    log_after_init = tpm_fake_tis_log_count();
    TEST_ASSERT_EQ(init_reads, 11u,
                   "cache init probes SHA-1/SHA-256/SHA-384/SHA-512 and skips busy PCR 3");
    req = tpm_fake_tis_log(0u);
    TEST_ASSERT(req != (const struct tpm_fake_tis_req *)0 &&
                req->cc == TPM2_CC_PCR_READ &&
                req->alg == TPM_ALG_SHA1 && req->index == 0u,
                "cache init probes SHA-1 PCR 0 first");
    req = tpm_fake_tis_log(1u);
    TEST_ASSERT(req != (const struct tpm_fake_tis_req *)0 &&
                req->cc == TPM2_CC_PCR_READ &&
                req->alg == TPM_ALG_SHA256 && req->index == 0u,
                "cache init reaches SHA-256 PCR 0 after inactive SHA-1 probe");

    /* Production retry loop: attempt 1 reads NV then hits BUSY on uncached
     * PCR 3; attempt 2 keeps the golden baseline it already read and issues
     * ONE live PCR_Read for SHA-256 PCR 3, then verifies cleanly. */
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));
    st = tpm_baseline_verify_retrying(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                      &overall, pcr_status,
                                      (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                      &cause, (tpm_pairing_t *)0);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK,
                   "boot retry loop succeeds once PCR contention clears");
    TEST_ASSERT_EQ((uint32_t)overall, (uint32_t)BOOT_INTEGRITY_VERIFIED,
                   "retry publishes BOOT_INTEGRITY_VERIFIED");
    TEST_ASSERT_EQ((uint32_t)pcr_n, (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "retry evaluates full measured PCR set");
    for (i = 0; i < TPM_BASELINE_MAX_PCRS; i++)
        TEST_ASSERT_EQ((uint32_t)pcr_status[i], (uint32_t)BOOT_INTEGRITY_VERIFIED,
                       "every measured PCR verifies on retry");
    TEST_ASSERT_EQ((uint32_t)cause.cause, (uint32_t)TPM_BASELINE_CAUSE_NONE,
                   "verified retry has no mismatch cause");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), 1u,
                   "a PCR-only BUSY does not read the golden baseline again");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), init_reads + 1u,
                   "retry submits exactly one live PCR read for the uncached PCR");
    /* Transcript after init: NV_Read (attempt 1), PCR_Read (SHA-256 PCR 3 on
     * attempt 2). */
    req = tpm_fake_tis_log(log_after_init + 1u);
    TEST_ASSERT(req != (const struct tpm_fake_tis_req *)0 &&
                req->cc == TPM2_CC_PCR_READ &&
                req->alg == TPM_ALG_SHA256 && req->index == 3u,
                "the single retry PCR read targets SHA-256 PCR 3");

    /* Persistent BUSY stops at TPM_BASELINE_VERIFY_RETRIES attempts and leaves
     * the overall verdict unpublished. */
    nv_before = tpm_fake_tis_cc_count(TPM2_CC_NV_READ);
    pcr_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    overall = 0xEEu;
    pcr_n = 0xEEu;
    memset(pcr_status, 0xEEu, sizeof(pcr_status));
    memset(&cause, 0xEEu, sizeof(cause));
    tpm_pcr_test_busy_pcr(3u, (uint32_t)TPM_BASELINE_VERIFY_RETRIES + 2u);
    st = tpm_baseline_verify_retrying(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                      &overall, pcr_status,
                                      (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                      &cause, (tpm_pairing_t *)0);

    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_BUSY,
                   "persistent contention returns TPM_BASELINE_BUSY");
    TEST_ASSERT_EQ((uint32_t)overall, 0xEEu,
                   "persistent BUSY leaves overall verdict unpublished");
    TEST_ASSERT_EQ((uint32_t)pcr_n, 0u,
                   "persistent BUSY evaluates no per-PCR comparison");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), nv_before + 1u,
                   "persistent PCR BUSY reads the golden baseline once");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), pcr_before,
                   "cached PCRs stay cached and contended PCR 3 is refused before submit");
    /* Exactly TPM_BASELINE_VERIFY_RETRIES of the RETRIES + 2 armed refusals
     * were spent: two remain, then the PCR reads. */
    {
        uint8_t d3[TPM_BASELINE_DIGEST];
        uint32_t d3_len = 0;
        TEST_ASSERT_EQ((int)tpm_pcr_get(3u, TPM_ALG_SHA256, d3, sizeof(d3), &d3_len),
                       (int)TPM_PCR_BUSY, "first of the two unspent refusals remains");
        TEST_ASSERT_EQ((int)tpm_pcr_get(3u, TPM_ALG_SHA256, d3, sizeof(d3), &d3_len),
                       (int)TPM_PCR_BUSY, "second of the two unspent refusals remains");
        TEST_ASSERT_EQ((int)tpm_pcr_get(3u, TPM_ALG_SHA256, d3, sizeof(d3), &d3_len),
                       (int)TPM_PCR_OK,
                       "persistent BUSY stopped at TPM_BASELINE_VERIFY_RETRIES attempts");
    }

    tpm_pcr_test_busy_pcr(0u, 0u);
    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

static void test_baseline_pcr_busy_real_transport_gate(void)
{
    struct bv_fix f;
    struct pcr_seq_snap_ctx ctx;
    struct tpm_baseline snap;
    tpm_baseline_status_t st;
    int seq_rc;

    if (!bv_open_cache(&f))
        return;
    tpm_fake_tis_pcr_allow_inactive_banks(1);

    /* Hold the real transport busy gate via tpm2_seq_run() and take a snapshot
     * with an uncached PCR table: tpm2_submit() returns TPM_T_ERR_BUSY ->
     * tpm2_pcr_read() returns TPM_PCR_BUSY -> snapshot returns BUSY. */
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = TPM_BASELINE_NO_TPM;
    seq_rc = tpm2_seq_run(500u, 500u, pcr_seq_snap_cb, &ctx);

    TEST_ASSERT_EQ(seq_rc, 0, "outer sequence ran cleanly");
    TEST_ASSERT_EQ((int)ctx.st, (int)TPM_BASELINE_BUSY,
                   "real transport busy gate produces TPM_BASELINE_BUSY");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), 0u,
                   "refused PCR reads never reach the transport");

    /* Once the sequence releases the gate, retrying issues live reads and
     * succeeds. */
    st = tpm_baseline_snapshot(TPM_ALG_SHA256, &snap);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_OK,
                   "snapshot succeeds once transport gate clears");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ),
                   (uint32_t)TPM_BASELINE_MAX_PCRS,
                   "uncached retry reads every measured PCR live");

    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

static void test_baseline_pcr_inactive_and_mixture(void)
{
    struct bv_fix f;
    struct tpm_baseline g;
    struct tpm_baseline_mismatch cause;
    uint8_t overall;
    uint8_t pcr_status[TPM_BASELINE_MAX_PCRS];
    uint8_t pcr_n;
    tpm_baseline_status_t st;
    uint32_t reads_after_first, nv_before;
    uint8_t d[TPM_BASELINE_DIGEST];

    if (!bv_open_cache(&f))
        return;
    tpm_fake_tis_pcr_allow_inactive_banks(1);
    bv_golden(&g, 3u);
    bv_store(&g);

    /* Case 1: pure inactive PCR through production cache -> NO_TPM, never
     * retried by tpm_baseline_verify_retrying() (exactly 1 NV read), and
     * permanent TPM_PCR_INACTIVE stays cached across calls. */
    tpm_fake_tis_pcr_clear(2u);
    tpm_pcr_cache_init();
    nv_before = tpm_fake_tis_cc_count(TPM2_CC_NV_READ);
    overall = 0xEEu;
    st = tpm_baseline_verify_retrying(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                      &overall, pcr_status,
                                      (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                      &cause, (tpm_pairing_t *)0);
    reads_after_first = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "inactive PCR reports NO_TPM, not BUSY");
    TEST_ASSERT_EQ((uint32_t)overall, 0xEEu,
                   "NO_TPM leaves overall verdict unpublished");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), nv_before + 1u,
                   "boot retry loop does not retry NO_TPM");
    nv_before = tpm_fake_tis_cc_count(TPM2_CC_NV_READ);
    st = tpm_baseline_verify_retrying(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                      &overall, pcr_status,
                                      (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                      &cause, (tpm_pairing_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "second verify still reports NO_TPM");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), nv_before + 1u,
                   "second NO_TPM is not retried either");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_after_first,
                   "permanent INACTIVE status remains cached with no extra read");

    /* Case 2: mixture BUSY (PCR 2) before INACTIVE (PCR 5) -> NO_TPM, not
     * retried (exactly 1 NV read). */
    tpm_pcr_test_cache_reset();
    bv_digest(2u, d);
    tpm_fake_tis_pcr_set(2u, d);
    tpm_fake_tis_pcr_clear(5u);
    tpm_pcr_test_busy_pcr(2u, 1u);
    nv_before = tpm_fake_tis_cc_count(TPM2_CC_NV_READ);
    st = tpm_baseline_verify_retrying(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                      &overall, pcr_status,
                                      (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                      &cause, (tpm_pairing_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "INACTIVE after BUSY dominates and reports NO_TPM");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), nv_before + 1u,
                   "BUSY+INACTIVE mixture is not retried");

    /* Case 3: mixture INACTIVE (PCR 2) before BUSY (PCR 5) -> NO_TPM, not
     * retried (exactly 1 NV read). */
    tpm_pcr_test_cache_reset();
    tpm_fake_tis_pcr_clear(2u);
    bv_digest(5u, d);
    tpm_fake_tis_pcr_set(5u, d);
    tpm_pcr_test_busy_pcr(5u, 1u);
    nv_before = tpm_fake_tis_cc_count(TPM2_CC_NV_READ);
    st = tpm_baseline_verify_retrying(TPM_NV_INDEX_BASELINE, TPM_ALG_SHA256,
                                      &overall, pcr_status,
                                      (uint8_t)TPM_BASELINE_MAX_PCRS, &pcr_n,
                                      &cause, (tpm_pairing_t *)0);
    TEST_ASSERT_EQ((int)st, (int)TPM_BASELINE_NO_TPM,
                   "BUSY after INACTIVE does not overwrite NO_TPM");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_NV_READ), nv_before + 1u,
                   "INACTIVE+BUSY mixture is not retried");

    tpm_pcr_test_busy_pcr(0u, 0u);
    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

static void test_baseline_pcr_cache_restore_preserves_boot(void)
{
    struct bv_fix f;
    uint8_t dig_a[TPM_BASELINE_DIGEST];
    uint8_t dig_b[TPM_BASELINE_DIGEST];
    uint8_t got[TPM_BASELINE_DIGEST];
    uint32_t got_len = 0u;
    uint32_t reads_before;
    tpm_pcr_status_t st;

    memset(dig_a, 0xA5, sizeof(dig_a));
    memset(dig_b, 0x5A, sizeof(dig_b));

    /* Part 1: deterministic populated-entry restore (2 cache inits = 24
     * commands, well under TPM_FAKE_TIS_LOG_MAX = 32). */
    bv_open(&f);
    tpm_pcr_test_cache_bypass(0);
    tpm_fake_tis_pcr_allow_inactive_banks(1);

    /* Outer enter preserves the real Phase-1 boot cache (slot 0) untouched. */
    if (!tpm_pcr_test_cache_enter()) {
        TEST_ASSERT(0, "outer cache enter succeeds");
        bv_close(&f);
        return;
    }

    tpm_fake_tis_pcr_set(0u, dig_a);
    tpm_pcr_cache_init();

    if (!tpm_pcr_test_cache_enter()) {
        TEST_ASSERT(0, "inner cache enter succeeds");
        tpm_pcr_test_cache_leave();
        bv_close(&f);
        return;
    }

    tpm_fake_tis_pcr_set(0u, dig_b);
    tpm_pcr_cache_init();
    /* A third nested enter must fail WITHOUT clearing the populated active cache. */
    TEST_ASSERT_EQ(tpm_pcr_test_cache_enter(), 0, "over-capacity enter rejected");
    reads_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    st = tpm_pcr_get(0u, TPM_ALG_SHA256, got, sizeof(got), &got_len);
    TEST_ASSERT_EQ((int)st, (int)TPM_PCR_OK, "inner fixture cached read succeeds");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_before,
                   "over-capacity enter did not clear digest B from active cache");
    TEST_ASSERT(memcmp(got, dig_b, TPM_BASELINE_DIGEST) == 0,
                "inner fixture sees digest B while active");

    tpm_pcr_test_cache_leave();
    reads_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    st = tpm_pcr_get(0u, TPM_ALG_SHA256, got, sizeof(got), &got_len);
    TEST_ASSERT_EQ((int)st, (int)TPM_PCR_OK, "restored populated entry read succeeds");
    TEST_ASSERT_EQ(got_len, (uint32_t)TPM_BASELINE_DIGEST, "restored digest len");
    TEST_ASSERT_EQ((uint32_t)tpm_fake_tis_log_overflow(), 0u,
                   "populated-entry transcript did not overflow");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_before,
                   "restored populated cache entry issues zero transport reads");
    TEST_ASSERT(memcmp(got, dig_a, TPM_BASELINE_DIGEST) == 0,
                "restored populated cache entry retains original digest A");

    tpm_pcr_test_cache_leave();
    bv_close(&f);

    /* Part 2: deterministic empty-entry restore in a fresh fixture so the
     * fake transcript starts empty (1 cache init + 1 live read = 13 < 32). */
    bv_open(&f);
    tpm_pcr_test_cache_bypass(0);
    tpm_fake_tis_pcr_allow_inactive_banks(1);

    if (!tpm_pcr_test_cache_enter()) {
        TEST_ASSERT(0, "empty-case outer enter succeeds");
        bv_close(&f);
        return;
    }
    if (!tpm_pcr_test_cache_enter()) {
        TEST_ASSERT(0, "empty-case inner enter succeeds");
        tpm_pcr_test_cache_leave();
        bv_close(&f);
        return;
    }
    tpm_fake_tis_pcr_set(0u, dig_a);
    tpm_pcr_cache_init();
    tpm_fake_tis_pcr_set(0u, dig_b);
    tpm_pcr_test_cache_leave();

    reads_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    st = tpm_pcr_get(0u, TPM_ALG_SHA256, got, sizeof(got), &got_len);
    TEST_ASSERT_EQ((int)st, (int)TPM_PCR_OK, "restored empty entry falls through live");
    TEST_ASSERT_EQ((uint32_t)tpm_fake_tis_log_overflow(), 0u,
                   "empty-entry transcript did not overflow");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_before + 1u,
                   "restored empty entry issues one live transport read");
    TEST_ASSERT(memcmp(got, dig_b, TPM_BASELINE_DIGEST) == 0,
                "restored empty entry does not retain stale fixture digest A");

    /* Outer leave restores the real Phase-1 boot cache verbatim. */
    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

/* A PCR that contention refused once during cache init is recovered by init's
 * retry pass and cached, so later readers issue no transaction for it. */
static void test_baseline_pcr_cache_init_recovers_busy(void)
{
    struct bv_fix f;
    uint8_t want[TPM_BASELINE_DIGEST], got[TPM_BASELINE_DIGEST];
    uint32_t got_len = 0, reads_before;

    if (!bv_open_cache(&f))
        return;
    tpm_fake_tis_pcr_allow_inactive_banks(1);
    bv_digest(3u, want);
    tpm_pcr_test_busy_pcr(3u, 1u);
    tpm_pcr_cache_init();
    tpm_pcr_test_busy_pcr(0u, 0u);

    reads_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    TEST_ASSERT_EQ((int)tpm_pcr_get(3u, TPM_ALG_SHA256, got, sizeof(got), &got_len),
                   (int)TPM_PCR_OK, "PCR 3 reads after init recovered it");
    TEST_ASSERT_EQ((int)tpm_pcr_get(3u, TPM_ALG_SHA256, got, sizeof(got), &got_len),
                   (int)TPM_PCR_OK, "PCR 3 reads again");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_before,
                   "a PCR recovered by init's retry pass is served from the cache");
    TEST_ASSERT(memcmp(got, want, TPM_BASELINE_DIGEST) == 0,
                "the recovered entry holds PCR 3's digest");

    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

/* A retry-pass read that fails with a transient TRANSPORT (TPM2_RC_TESTING
 * while self-test runs) is not cached: the next reader asks the TPM again and
 * gets the digest, instead of the boot being handed that refusal for good. */
static void test_baseline_pcr_cache_init_transport_not_cached(void)
{
    struct bv_fix f;
    uint8_t want[TPM_BASELINE_DIGEST], got[TPM_BASELINE_DIGEST];
    uint32_t got_len = 0, reads_before;

    if (!bv_open_cache(&f))
        return;
    tpm_fake_tis_pcr_allow_inactive_banks(1);
    bv_digest(3u, want);
    tpm_pcr_test_busy_pcr_then(3u, 1u, TPM_PCR_TRANSPORT, 1u);
    tpm_pcr_cache_init();
    tpm_pcr_test_busy_pcr(0u, 0u);

    reads_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    TEST_ASSERT_EQ((int)tpm_pcr_get(3u, TPM_ALG_SHA256, got, sizeof(got), &got_len),
                   (int)TPM_PCR_OK, "PCR 3 reads once the transient failure clears");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_before + 1u,
                   "the failed retry was not cached: the reader went to the TPM");
    TEST_ASSERT(memcmp(got, want, TPM_BASELINE_DIGEST) == 0,
                "the live read returns PCR 3's digest");

    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

/* A save level that cannot be allocated refuses the enter and leaves the
 * active cache exactly as it was: the digest seeded before the failed enter is
 * still served from the cache with no transport read, and the one level that
 * was pushed still restores. */
static void test_baseline_pcr_cache_enter_alloc_failure(void)
{
    struct bv_fix f;
    uint8_t seeded[TPM_BASELINE_DIGEST], got[TPM_BASELINE_DIGEST];
    uint32_t got_len = 0, reads_before;
    tpm_pcr_status_t st;

    if (!bv_open_cache(&f))
        return;
    tpm_fake_tis_pcr_allow_inactive_banks(1);
    bv_digest(0u, seeded);
    tpm_fake_tis_pcr_set(0u, seeded);
    tpm_pcr_cache_init();

    pmm_alloc_fail_next();
    TEST_ASSERT_EQ(tpm_pcr_test_cache_enter(), 0,
                   "an enter whose save level cannot be allocated is refused");
    reads_before = tpm_fake_tis_cc_count(TPM2_CC_PCR_READ);
    st = tpm_pcr_get(0u, TPM_ALG_SHA256, got, sizeof(got), &got_len);
    TEST_ASSERT_EQ((int)st, (int)TPM_PCR_OK, "the seeded entry still reads");
    TEST_ASSERT_EQ(tpm_fake_tis_cc_count(TPM2_CC_PCR_READ), reads_before,
                   "the refused enter did not clear the active cache");
    TEST_ASSERT(memcmp(got, seeded, TPM_BASELINE_DIGEST) == 0,
                "the active cache keeps the seeded digest");

    tpm_pcr_test_cache_leave();
    bv_close(&f);
}

/* The fake answers an inactive-bank probe only when it is framed exactly as the
 * kernel frames it. The valid probe is the control; the same probe with two
 * trailing bytes, or under a session tag, is refused. */
static uint32_t pcr_probe_rc(uint16_t tag, uint32_t len)
{
    uint8_t cmd[24], rsp[64];
    memset(cmd, 0, sizeof(cmd));
    tpm2_be16_put(cmd + 0, tag);
    tpm2_be32_put(cmd + 2, len);
    tpm2_be32_put(cmd + 6, TPM2_CC_PCR_READ);
    tpm2_be32_put(cmd + 10, 1u);
    tpm2_be16_put(cmd + 14, TPM_ALG_SHA1);
    cmd[16] = 3u;
    cmd[17] = 0x01u;                      /* PCR 0 */
    if (tpm2_submit(cmd, len, rsp, sizeof(rsp)) < 10)
        return 0xFFFFFFFFu;
    return tpm2_be32_get(rsp + 6);
}

static void test_baseline_fake_pcr_probe_framing(void)
{
    struct bv_fix f;

    bv_open(&f);
    tpm_fake_tis_pcr_allow_inactive_banks(1);
    TEST_ASSERT_EQ(pcr_probe_rc(TPM2_ST_NO_SESSIONS, 20u), TPM2_RC_SUCCESS,
                   "control: a well-formed inactive-bank probe succeeds");
    TEST_ASSERT_EQ(pcr_probe_rc(TPM2_ST_NO_SESSIONS, 22u), TPM2_RC_F1_SIZE,
                   "a probe with trailing bytes is refused");
    TEST_ASSERT_EQ(pcr_probe_rc(TPM2_ST_SESSIONS, 20u), TPM2_RC_F1_VALUE,
                   "a probe under a session tag is refused");
    bv_close(&f);
}

void test_register_tpm_baseline(void)
{
    test_suite_register_cat("tpm: baseline finalize/validate", test_baseline_finalize_validate, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline compare", test_baseline_compare, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline rotation guard", test_baseline_rotation, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: ABI manifest digest accessor", test_abi_manifest_digest, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: ABI manifest corruption paths",
                            test_abi_manifest_digest_corruption, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline ABI manifest compare",
                            test_baseline_abi_manifest_compare, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline manifest shape validation",
                            test_baseline_validate_manifest_shape, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline per-PCR compare detail",
                            test_baseline_compare_pcrs, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify per-PCR out-params (no transport)",
                            test_baseline_verify_no_transport, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline first-mismatch attribution",
                            test_baseline_compare_cause, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline mismatch cause labels",
                            test_baseline_cause_label, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline failure-status repair guidance",
                            test_baseline_status_repair, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify cause fail-closed (no transport)",
                            test_baseline_verify_detail_no_transport, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: boot-integrity report publication",
                            test_integrity_publication, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: boot-integrity failure provenance",
                            test_integrity_provenance, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: boot-integrity initial-report builder",
                            test_integrity_build_report, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify end-to-end match",
                            test_baseline_verify_match, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify one PCR moved",
                            test_baseline_verify_pcr_mismatch, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify scalar-only mismatch",
                            test_baseline_verify_scalar_mismatch, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify ABI-manifest mismatch",
                            test_baseline_verify_abi_mismatch, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify no baseline enrolled",
                            test_baseline_verify_no_baseline, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify corrupt stored blob",
                            test_baseline_verify_corrupt, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify snapshot failure",
                            test_baseline_verify_snapshot_fail, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify undersized detail buffer",
                            test_baseline_verify_undersized_detail, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline verify wrapper forwards out-params",
                            test_baseline_verify_wrapper_forwards, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline enroll first generation",
                            test_baseline_enroll_first, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline enroll rotates generation",
                            test_baseline_enroll_rotates, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline enroll corrupt no rollback",
                            test_baseline_enroll_corrupt_no_rollback, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline fake-TIS refuses malformed commands",
                            test_baseline_fake_tis_malformed, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline fake-TIS NV public state",
                            test_baseline_fake_tis_nv_public, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm: baseline fake-TIS injection disable",
                            test_baseline_fake_tis_injection_disable, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: headless first enrollment",
                            test_baseline_headless_first_enroll, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: headless transition mismatch",
                            test_baseline_headless_transition_mismatch, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: headless predecessor moved",
                            test_baseline_headless_predecessor_moved, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: headless generation ceiling",
                            test_baseline_headless_generation_ceiling, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: predecessor boundaries",
                            test_baseline_predecessor_boundaries, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: headless refuses malformed candidate",
                            test_baseline_headless_refuses_malformed_candidate, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: headless refuses with authority provisioned",
                            test_baseline_headless_refuses_when_authority_provisioned, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: enroll dispatch routes by authority",
                            test_baseline_enroll_dispatch_routes_by_authority, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR contention cache + retry",
                            test_baseline_pcr_busy_cache_retry, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR contention via transport gate",
                            test_baseline_pcr_busy_real_transport_gate, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR inactive and BUSY mixture",
                            test_baseline_pcr_inactive_and_mixture, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR cache restore preserves boot",
                            test_baseline_pcr_cache_restore_preserves_boot, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR cache enter refused when its level cannot be allocated",
                            test_baseline_pcr_cache_enter_alloc_failure, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR cache init recovers a contended entry",
                            test_baseline_pcr_cache_init_recovers_busy, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: PCR cache init does not cache a failed retry",
                            test_baseline_pcr_cache_init_transport_not_cached, TEST_CAT_SECURITY);
    test_suite_register_cat("tpm baseline: fake TIS refuses a misframed PCR probe",
                            test_baseline_fake_pcr_probe_framing, TEST_CAT_SECURITY);
}
