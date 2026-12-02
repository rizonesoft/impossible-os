/* ============================================================================
 * boot_info.c -- boot_info handoff validators (S16)
 *
 * Pure functions with no side effects.  Tests call these directly with
 * synthetic buffers.  Production code in boot_phase0() calls them to
 * reject malformed handoff data BEFORE copying struct boot_info from
 * the bootloader-supplied pointer.
 *
 * Split into two phases so the boot_hw.c failure-log path can safely
 * dereference the header AFTER the address phase has confirmed the
 * pointer is aligned and within mapped memory:
 *
 *   1. boot_info_validate_addr()   -- NULL, alignment, bounds, wrap
 *   2. boot_info_validate_header() -- magic, version, size
 *
 * boot_info_validate() chains both with max_addr = (uintptr_t)-1, so
 * unit tests using kernel-VA static buffers are not rejected by the
 * early-boot 4 GiB envelope.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/boot_info.h"
#include "kernel/boot_init.h"
#include "kernel/boot_version.h"
#include "kernel/kchecksum.h"

/* BOOT_INFO_MIN_ADDR (the NULL-page / IVT / BDA floor) is single-sourced
 * from kernel/boot_version_constants.h via kernel/boot_info.h, beside the
 * BOOT_INFO_PHYS_ADDR it bounds -- a _Static_assert there pins the compiled
 * handoff base above this floor, so the value cannot drift out from under
 * the check below. */

boot_result_t boot_info_validate_addr(const void *p,
                                      size_t kernel_struct_size,
                                      uintptr_t max_addr)
{
    uintptr_t addr;
    uintptr_t end;

    if (p == (const void *)0)
        return BOOT_FATAL;

    addr = (uintptr_t)p;

    if (addr < BOOT_INFO_MIN_ADDR)
        return BOOT_FATAL;

    /* 8-byte alignment: struct boot_info contains uint64_t fields and
     * the header itself is uint32 + uint16 + uint16 = 8 bytes.  Natural
     * alignment also avoids cache-line straddling on the read path. */
    if ((addr & 7u) != 0u)
        return BOOT_FATAL;

    /* Must be able to hold the header we are about to dereference. */
    if (kernel_struct_size < sizeof(struct boot_info_header))
        return BOOT_FATAL;

    /* header.size is uint16_t -- anything bigger cannot round-trip. */
    if (kernel_struct_size > 65535u)
        return BOOT_FATAL;

    /* Wraparound check: addr + size must not overflow uintptr_t.  Must
     * run before the range check below so we do not wrap into a valid
     * max_addr comparison. */
    end = addr + (uintptr_t)kernel_struct_size;
    if (end < addr)
        return BOOT_FATAL;

    /* Range check: [addr, end) must fit within max_addr.  Callers pass
     * BOOT_INFO_EARLY_MAP_END during boot_phase0() to restrict the
     * handoff to the bootloader's 4 GiB identity map; tests pass
     * (uintptr_t)-1 so kernel-VA buffers are accepted. */
    if (end > max_addr)
        return BOOT_FATAL;

    return BOOT_OK;
}

boot_result_t boot_info_validate_base(const void *p)
{
    if ((uintptr_t)p != (uintptr_t)BOOT_INFO_PHYS_ADDR)
        return BOOT_FATAL;
    return BOOT_OK;
}

boot_result_t boot_info_validate_header(const struct boot_info_header *hdr,
                                        size_t kernel_struct_size)
{
    if (hdr == (const struct boot_info_header *)0)
        return BOOT_FATAL;

    if (hdr->magic != BOOT_INFO_MAGIC)
        return BOOT_FATAL;

    if (hdr->version != BOOT_INFO_VERSION)
        return BOOT_FATAL;

    if ((size_t)hdr->size != kernel_struct_size)
        return BOOT_FATAL;

    return BOOT_OK;
}

uint32_t boot_info_compute_body_crc32c(const struct boot_info *info)
{
    static const uint8_t zero4[4] = { 0u, 0u, 0u, 0u };
    const uint8_t *base;
    size_t crc_off;
    size_t tail_off;
    uint32_t crc;

    if (info == (const struct boot_info *)0)
        return 0u;

    base     = (const uint8_t *)info;
    crc_off  = __builtin_offsetof(struct boot_info, body_crc32c);
    tail_off = crc_off + sizeof(info->body_crc32c);

    /* Compute CRC-32C (Castagnoli) over the entire struct treating the 4-byte
     * body_crc32c slot as zero, without mutating the caller's const buffer. */
    crc = kcrc32c_cont(0u, base, crc_off);
    crc = kcrc32c_cont(crc, zero4, sizeof(zero4));
    if (tail_off < sizeof(struct boot_info))
        crc = kcrc32c_cont(crc, base + tail_off,
                           sizeof(struct boot_info) - tail_off);
    return crc;
}

boot_result_t boot_info_validate_body(const struct boot_info *info,
                                      size_t kernel_struct_size,
                                      uint32_t *out_observed,
                                      uint32_t *out_expected)
{
    uint32_t observed = 0u;
    uint32_t expected = 0u;

    if (out_observed)
        *out_observed = 0u;
    if (out_expected)
        *out_expected = 0u;

    if (info == (const struct boot_info *)0)
        return BOOT_FATAL;

    if (kernel_struct_size != sizeof(struct boot_info))
        return BOOT_FATAL;

    if ((size_t)info->header.size != kernel_struct_size)
        return BOOT_FATAL;

    observed = info->body_crc32c;
    expected = boot_info_compute_body_crc32c(info);

    if (out_observed)
        *out_observed = observed;
    if (out_expected)
        *out_expected = expected;

    if (observed != expected)
        return BOOT_FATAL;

    return BOOT_OK;
}

/* Single-copy TOCTOU-free ingestion into caller-owned `dst` (in Phase 0,
 * `dst` is `g_boot_info`, which is zero-initialized and unread until Phase 0
 * finishes or halts). Copying directly into `dst` instead of a 28 KiB stack
 * staging buffer keeps Phase 0 stack usage tiny (< 256 B, safe even on an
 * undersized incoming loader stack before boot_stack_init() validates it) and
 * adds zero static .bss; on any header or body refusal, `dst` is scrubbed to
 * all-zeroes so no unverified handoff bytes survive. */
__attribute__((noinline))
enum boot_info_ingest_result boot_info_ingest_into(
    const void *src_handoff,
    struct boot_info *dst,
    struct boot_version_fault *out_fault,
    uint32_t *out_obs_crc,
    uint32_t *out_exp_crc)
{
    struct boot_version_fault fault;
    const volatile uint8_t *s;
    uint8_t *d;
    size_t idx;
    uint32_t obs_crc = 0u;
    uint32_t exp_crc = 0u;

    if (out_obs_crc)
        *out_obs_crc = 0u;
    if (out_exp_crc)
        *out_exp_crc = 0u;

    if (src_handoff == (const void *)0 || dst == (struct boot_info *)0) {
        if (dst != (struct boot_info *)0) {
            d = (uint8_t *)dst;
            for (idx = 0u; idx < sizeof(struct boot_info); idx++)
                d[idx] = 0u;
        }
        if (out_fault)
            (void)boot_version_classify((const struct boot_info_header *)0,
                                        sizeof(struct boot_info), out_fault);
        return BOOT_INFO_INGEST_BAD_HEADER;
    }

    s = (const volatile uint8_t *)src_handoff;
    d = (uint8_t *)dst;
    /* The 8-byte header is copied and classified BEFORE any body byte is
     * read: a stale producer's object may be shorter than this kernel's
     * struct, and its refusal must not depend on bytes past what it wrote
     * being readable. Each source byte is still read exactly once. */
    if (src_handoff != (const void *)dst) {
        for (idx = 0u; idx < sizeof(struct boot_info_header); idx++)
            d[idx] = s[idx];
    }

    if (boot_version_classify(&dst->header, sizeof(struct boot_info), &fault) != BOOT_OK) {
        for (idx = 0u; idx < sizeof(struct boot_info); idx++)
            d[idx] = 0u;
        if (out_fault)
            *out_fault = fault;
        return BOOT_INFO_INGEST_BAD_HEADER;
    }

    if (src_handoff != (const void *)dst) {
        for (idx = sizeof(struct boot_info_header); idx < sizeof(struct boot_info); idx++)
            d[idx] = s[idx];
    }

    if (boot_info_validate_body(dst, sizeof(struct boot_info),
                                &obs_crc, &exp_crc) != BOOT_OK) {
        for (idx = 0u; idx < sizeof(struct boot_info); idx++)
            d[idx] = 0u;
        if (out_obs_crc)
            *out_obs_crc = obs_crc;
        if (out_exp_crc)
            *out_exp_crc = exp_crc;
        return BOOT_INFO_INGEST_BAD_BODY;
    }

    return BOOT_INFO_INGEST_OK;
}

boot_result_t boot_info_validate(const void *p, size_t kernel_struct_size)
{
    boot_result_t r;

    r = boot_info_validate_addr(p, kernel_struct_size, (uintptr_t)-1);
    if (r != BOOT_OK)
        return r;

    r = boot_info_validate_header((const struct boot_info_header *)p,
                                  kernel_struct_size);
    if (r != BOOT_OK)
        return r;

    return boot_info_validate_body((const struct boot_info *)p,
                                   kernel_struct_size,
                                   (uint32_t *)0, (uint32_t *)0);
}
