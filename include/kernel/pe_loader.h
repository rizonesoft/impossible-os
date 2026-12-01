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
