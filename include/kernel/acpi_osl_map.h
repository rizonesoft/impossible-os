/* ============================================================================
 * acpi_osl_map.h -- the ACPICA OS layer's mapping decisions and cache.
 *
 * Kept apart from acpi_osl.c, which links only into the release flavor (it
 * needs the vendored ACPICA tree), so the unit tests in the test flavor can
 * pin the page-versus-byte arithmetic the cache depends on.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/firmware_tables.h"

/* How a map request is served, from firmware_phys_alias_span() of its span:
 * a writable direct-map alias directly; device memory and anything outside
 * the map through the uncached mapper; a span that is partly aliased (it
 * would give a page two memory types) or in the read-only runtime-data alias
 * (the caller may store through the pointer) is refused. */
#define ACPI_OSL_ROUTE_ALIAS     0
#define ACPI_OSL_ROUTE_UNCACHED  1
#define ACPI_OSL_ROUTE_REFUSE    2

static inline int acpi_osl_map_route(int alias_span)
{
    switch (alias_span) {
    case FW_ALIAS_SPAN_RW:   return ACPI_OSL_ROUTE_ALIAS;
    case FW_ALIAS_SPAN_NONE: return ACPI_OSL_ROUTE_UNCACHED;
    default:                 return ACPI_OSL_ROUTE_REFUSE;
    }
}

/* The uncached-mapping cache. A slot is FREE, RESERVED (claimed under the
 * cache lock while its mapping is made outside it, so two mappers never take
 * the same slot and every successful mapping has somewhere to be registered)
 * or LIVE. Only a LIVE slot is matched by lookups. */
#define ACPI_OSL_SLOT_FREE      0u
#define ACPI_OSL_SLOT_RESERVED  1u
#define ACPI_OSL_SLOT_LIVE      2u

struct acpi_osl_mapping {
    uint64_t phys_base;     /* page-aligned */
    uint64_t pages;
    void    *virt;          /* page-aligned VA from the MMIO mapper */
    uint32_t refs;
    uint32_t state;         /* ACPI_OSL_SLOT_* */
};

/* Claim a slot for a new mapping, under the caller's lock: `first_free` when
 * the caller's own scan found a FREE slot below *count (it passes `max`
 * otherwise), else the next unused one. Returns its index, marked RESERVED,
 * or `max` when the table is full. The mapper's covering-map search already
 * visits every slot, so it notes the first FREE one and the claim does not
 * scan again under the lock. */
static inline uint32_t acpi_osl_slot_claim(struct acpi_osl_mapping *maps, uint32_t *count,
                                           uint32_t max, uint32_t first_free)
{
    uint32_t slot = first_free;

    if (slot >= *count || maps[slot].state != ACPI_OSL_SLOT_FREE) {
        slot = *count;
        if (*count >= max)
            return max;
        (*count)++;
    }
    maps[slot].state = ACPI_OSL_SLOT_RESERVED;
    return slot;
}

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
