/* ============================================================================
 * acpi_osl_map.h -- the ACPICA OS layer's mapping-cache arithmetic.
 *
 * Kept apart from acpi_osl.c, which links only into the release flavor (it
 * needs the vendored ACPICA tree), so the unit tests in the test flavor can
 * pin the page-versus-byte arithmetic the cache depends on.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Whether a cached mapping of `pages` pages at page-aligned `phys_base`
 * covers a request of `req_pages` pages at page-aligned `base`, and, when it
 * does, the byte offset of physical `base + offset` inside the cached virtual
 * range. Pages are compared with pages and the offset is in bytes. */
static inline int acpi_osl_mapping_covers(uint64_t phys_base, uint64_t pages, uint64_t base,
                                          uint64_t req_pages, uint64_t offset,
                                          uint64_t *byte_off)
{
    uint64_t have_end = phys_base + (pages << 12);
    uint64_t want_end = base + (req_pages << 12);

    if (base < phys_base || want_end < base || have_end < phys_base || want_end > have_end)
        return 0;
    if (byte_off)
        *byte_off = (base - phys_base) + offset;
    return 1;
}
