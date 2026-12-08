/* ============================================================================
 * boot_hhdm_retag.h -- Pure HHDM arena mmap retag & tail-reclamation helpers
 *
 * Shared between src/boot/uefi/bootx64.c (POST-EBS memory-map update after
 * HHDM + firmware-alias page-table installation) and the host test suite in
 * tools/memmap-check/test-memmap-layout.c.
 *
 * Pure C11 with no external headers or UEFI/kernel typedef dependencies.
 * Callers that already define `struct boot_mmap_entry` define
 * BOOT_HHDM_MMAP_ENTRY_TYPE to `struct boot_mmap_entry` before including this
 * header so the helpers operate directly on the canonical array with zero
 * type-punning or strict-aliasing issues.
 * ============================================================================ */

#pragma once

#define BOOT_HHDM_PAGE_4K            0x1000ULL
#define BOOT_HHDM_MMAP_TYPE_RESERVED 2u
#define BOOT_HHDM_UEFI_RESERVED      0u
#define BOOT_HHDM_UEFI_LOADER_CODE   1u
#define BOOT_HHDM_UEFI_LOADER_DATA   2u
#define BOOT_HHDM_UEFI_BS_CODE       3u
#define BOOT_HHDM_UEFI_BS_DATA       4u
#define BOOT_HHDM_UEFI_CONVENTIONAL  7u

#ifndef BOOT_HHDM_MMAP_ENTRY_TYPE
struct boot_hhdm_mmap_entry {
    unsigned long long base_addr;
    unsigned long long length;
    unsigned int       type;
    unsigned int       uefi_memory_type;
    unsigned long long attribute;
};
#define BOOT_HHDM_MMAP_ENTRY_TYPE struct boot_hhdm_mmap_entry
#endif

/* Exact match to pmm_init() freeable UEFI memory types (src/kernel/mm/pmm.c)
 * and bl_hhdm_type_usable() (src/boot/uefi/bootx64.c). */
static inline int boot_hhdm_uefi_type_pmm_freeable(unsigned int uefi_type)
{
    return (uefi_type == BOOT_HHDM_UEFI_CONVENTIONAL ||
            uefi_type == BOOT_HHDM_UEFI_LOADER_CODE  ||
            uefi_type == BOOT_HHDM_UEFI_LOADER_DATA  ||
            uefi_type == BOOT_HHDM_UEFI_BS_CODE      ||
            uefi_type == BOOT_HHDM_UEFI_BS_DATA) ? 1 : 0;
}

/* Two-phase interval retag over a normalized memory map:
 *   Phase 1: dry-run across all overlapping entries to compute total split
 *            growth. If count + total_extra > cap, returns -1 with the map
 *            completely UNCHANGED.
 *   Phase 2: splits overlapping entries in place (preserving sort order,
 *            non-overlap, and total byte conservation) and tags [alo, ahi)
 *            with (res_type, res_utype).
 * Returns 0 on success, -1 on invalid arguments or capacity overflow. */
static inline int boot_hhdm_retag_range(
    BOOT_HHDM_MMAP_ENTRY_TYPE *m,
    unsigned int *count_inout,
    unsigned int cap,
    unsigned long long alo,
    unsigned long long ahi,
    unsigned int res_type,
    unsigned int res_utype)
{
    unsigned int count;
    unsigned int total_extra = 0u;
    unsigned int i;

    if (!m || !count_inout)
        return -1;
    count = *count_inout;
    if (count > cap)
        return -1;
    if (ahi <= alo)
        return 0;

    /* Phase 1: capacity pre-check (zero mutations on failure).
     * On a sorted, non-overlapping map a contiguous range [alo, ahi) can split
     * at most its two endpoints (net growth <= 2), so skip the dry run when at
     * least 2 free slots remain; Phase 2 still bounds-checks defensively. */
    if (cap - count < 2u) {
        for (i = 0u; i < count; i++) {
            unsigned long long ebase = m[i].base_addr;
            unsigned long long elen  = m[i].length;
            unsigned long long eend;
            unsigned long long olo, ohi;
            unsigned int extra;

            if (elen == 0ULL)
                continue;
            eend = (ebase > ~0ULL - elen) ? ~0ULL : (ebase + elen);
            if (ahi <= ebase || alo >= eend)
                continue;
            olo = (alo > ebase) ? alo : ebase;
            ohi = (ahi < eend)  ? ahi : eend;
            extra = ((olo > ebase) ? 1u : 0u) + ((ohi < eend) ? 1u : 0u);
            if (extra > cap - count - total_extra)
                return -1;
            total_extra += extra;
        }
    }

    /* Phase 2: apply splits in place (guaranteed to fit in cap). */
    for (i = 0u; i < count; i++) {
        unsigned long long ebase = m[i].base_addr;
        unsigned long long elen  = m[i].length;
        unsigned long long eend;
        unsigned long long olo, ohi;
        unsigned int want_left, want_right, extra, idx;
        unsigned int orig_type, orig_utype;
        unsigned long long orig_attr;

        if (elen == 0ULL)
            continue;
        eend = (ebase > ~0ULL - elen) ? ~0ULL : (ebase + elen);
        if (ahi <= ebase || alo >= eend)
            continue;
        olo = (alo > ebase) ? alo : ebase;
        ohi = (ahi < eend)  ? ahi : eend;
        want_left  = (olo > ebase) ? 1u : 0u;
        want_right = (ohi < eend)  ? 1u : 0u;
        extra = want_left + want_right;
        orig_type  = m[i].type;
        orig_utype = m[i].uefi_memory_type;
        orig_attr  = m[i].attribute;

        if (extra != 0u) {
            unsigned int k;
            if (extra > cap - count)
                return -1;
            for (k = count; k > i + 1u; k--)
                m[k + extra - 1u] = m[k - 1u];
        }
        idx = i;
        if (want_left) {
            m[idx].base_addr        = ebase;
            m[idx].length           = olo - ebase;
            m[idx].type             = orig_type;
            m[idx].uefi_memory_type = orig_utype;
            m[idx].attribute        = orig_attr;
            idx++;
        }
        m[idx].base_addr        = olo;
        m[idx].length           = ohi - olo;
        m[idx].type             = res_type;
        m[idx].uefi_memory_type = res_utype;
        m[idx].attribute        = orig_attr;
        idx++;
        if (want_right) {
            m[idx].base_addr        = ohi;
            m[idx].length           = eend - ohi;
            m[idx].type             = orig_type;
            m[idx].uefi_memory_type = orig_utype;
            m[idx].attribute        = orig_attr;
            idx++;
        }
        count += extra;
        i = idx - 1u;
    }

    *count_inout = count;
    return 0;
}

/* Count 4 KiB pages inside [range_lo, range_hi) that are covered by
 * PMM-freeable entries in the final normalized memory map handed to the kernel
 * (prior to pmm_init()'s own fixed reservations such as KUSD and the user-PT
 * window). Uses a high-water cursor so even non-coalesced or overlapping inputs
 * are never double-counted; returns 0 when the range is absent (e.g. truncated
 * map) or reserved. */
static inline unsigned long long boot_hhdm_count_pmm_freeable_pages(
    const BOOT_HHDM_MMAP_ENTRY_TYPE *m,
    unsigned int count,
    unsigned long long range_lo,
    unsigned long long range_hi)
{
    unsigned long long pages = 0ULL;
    unsigned long long cursor = range_lo;
    unsigned int i;

    if (!m || range_hi <= range_lo)
        return 0ULL;

    for (i = 0u; i < count; i++) {
        unsigned long long ebase, elen, eend, olo, ohi, pg_lo, pg_hi;
        if (!boot_hhdm_uefi_type_pmm_freeable(m[i].uefi_memory_type))
            continue;
        ebase = m[i].base_addr;
        elen  = m[i].length;
        if (elen == 0ULL)
            continue;
        eend = (ebase > ~0ULL - elen) ? ~0ULL : (ebase + elen);
        if (eend <= cursor || ebase >= range_hi)
            continue;
        olo = (ebase > cursor)   ? ebase    : cursor;
        ohi = (eend  < range_hi) ? eend     : range_hi;
        /* Inward 4 KiB page alignment (overflow-safe). */
        if (olo > ~0ULL - (BOOT_HHDM_PAGE_4K - 1ULL))
            continue;
        pg_lo = (olo + (BOOT_HHDM_PAGE_4K - 1ULL)) & ~(BOOT_HHDM_PAGE_4K - 1ULL);
        pg_hi = ohi & ~(BOOT_HHDM_PAGE_4K - 1ULL);
        if (pg_hi > pg_lo) {
            pages += (pg_hi - pg_lo) / BOOT_HHDM_PAGE_4K;
            cursor = pg_hi;
        }
    }
    return pages;
}

/* Retag the used prefix [arena_base, arena_base + used_pages * 4 KiB) as
 * RESERVED so pmm_init() keeps every live HHDM/FW-alias page-table frame and
 * the probe frame pinned, leaving the unused tail in its original EfiLoaderData
 * descriptor for pmm_init() to reclaim.
 *
 * Capacity fallback: if splitting off the unused tail would overflow `cap`
 * (for example, a full 512-entry map with an exact-fit arena entry), the
 * unchanged map is retried with the whole-arena reservation
 * [arena_base, arena_base + total_pages * 4 KiB) so a previously bootable
 * machine never halts on tail reclamation.
 *
 * Returns 0 on success (with *out_used_fallback = 1 if whole-arena fallback
 * was taken, and *out_pmm_freeable_tail_pages set to the exact count of tail
 * pages actually covered by PMM-freeable entries in the final map), or -1 on
 * invalid bounds / unrecoverable capacity overflow. */
static inline int boot_hhdm_retag_arena_with_fallback(
    BOOT_HHDM_MMAP_ENTRY_TYPE *m,
    unsigned int *count_inout,
    unsigned int cap,
    unsigned long long arena_base,
    unsigned long long total_pages,
    unsigned long long used_pages,
    int *out_used_fallback,
    unsigned long long *out_pmm_freeable_tail_pages)
{
    unsigned long long total_bytes, used_bytes, arena_end, used_end;

    if (out_used_fallback)
        *out_used_fallback = 0;
    if (out_pmm_freeable_tail_pages)
        *out_pmm_freeable_tail_pages = 0ULL;

    if (!m || !count_inout)
        return -1;
    if (used_pages > total_pages)
        return -1;
    if (total_pages == 0ULL)
        return 0;
    if (total_pages > (~0ULL / BOOT_HHDM_PAGE_4K))
        return -1;
    total_bytes = total_pages * BOOT_HHDM_PAGE_4K;
    if (arena_base > ~0ULL - total_bytes)
        return -1;

    used_bytes = used_pages * BOOT_HHDM_PAGE_4K;
    used_end   = arena_base + used_bytes;
    arena_end  = arena_base + total_bytes;

    if (boot_hhdm_retag_range(m, count_inout, cap, arena_base, used_end,
                              BOOT_HHDM_MMAP_TYPE_RESERVED,
                              BOOT_HHDM_UEFI_RESERVED) == 0) {
        if (out_pmm_freeable_tail_pages && used_pages < total_pages) {
            *out_pmm_freeable_tail_pages = boot_hhdm_count_pmm_freeable_pages(
                m, *count_inout, used_end, arena_end);
        }
        return 0;
    }

    /* Prefix split did not fit in `cap`; map is guaranteed unchanged.
     * If used_pages < total_pages, fall back to the whole-arena reservation
     * (which needs zero extra entries when an entry exactly covers the arena). */
    if (used_pages < total_pages) {
        if (boot_hhdm_retag_range(m, count_inout, cap, arena_base, arena_end,
                                  BOOT_HHDM_MMAP_TYPE_RESERVED,
                                  BOOT_HHDM_UEFI_RESERVED) == 0) {
            if (out_used_fallback)
                *out_used_fallback = 1;
            if (out_pmm_freeable_tail_pages)
                *out_pmm_freeable_tail_pages = 0ULL;
            return 0;
        }
    }

    return -1;
}
