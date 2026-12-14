/* ============================================================================
 * pe_loader.h -- PE32+ kernel loader API and error codes
 *
 * Consumes the authoritative PE32+ format structures in include/kernel/pe.h
 * and exposes the typed error-code loader (pe_load_ex), human-readable error
 * strings (pe_strerror), image teardown (pe_unload), and demand-zero page
 * fault hook (pe_handle_demand_zero_fault).
 * ============================================================================ */

#pragma once

#include "kernel/pe.h"

/* Load a PE32+ image from raw file bytes, mapping file-backed pages eagerly
 * and recording zero-fill pages (BSS / alignment tail) for demand-zero fault
 * backing. On success writes the entry point VA to *entry_va_out (if non-NULL)
 * and returns PE_OK; on failure rolls back all mappings and returns PE_ERR_*. */
int pe_load_ex(const uint8_t *data, uint64_t size, uint64_t *entry_va_out);

/* Unmap all present pages of an active PE32+ image loaded at image_base, free
 * its demand-zero range table, and release its VA interval reservation. */
void pe_unload(uint64_t image_base);

/* Return 1 if [base, base + size) overlaps any live PE32+ image reservation in
 * `root` (or any global root-0 reservation), 0 otherwise. */
int pe_overlaps_range(uintptr_t root, uintptr_t base, uint64_t size);

/* Result codes for pe_protect_range(). */
#define PE_PROT_OK        0
#define PE_PROT_NOT_OWNED (-1)
#define PE_PROT_UNTOLD    (-2)
#define PE_PROT_STALE     (-3)
#define PE_PROT_NOMEM     (-4)

/* Change protection on [base, base + pages * 4096) within a live PE32+ image
 * owned by `root`, covering both already-mapped pages and deferred demand-zero
 * (BSS) pages whose PTEs do not exist yet. Serializes with concurrent first-
 * touch faults so no fault can install stale permissions. If `tell` is
 * non-NULL, invokes `tell(ctx, old_vmm_prot)` before mutating any state. */
int pe_protect_range(uintptr_t root, uintptr_t base, uint64_t pages,
                     uint64_t new_vmm_flags,
                     int (*tell)(void *ctx, uint64_t old_prot), void *ctx);
