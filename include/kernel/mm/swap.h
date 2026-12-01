/* ============================================================================
 * swap.h -- Swap / Page File Support
 *
 * Virtual memory swap subsystem. When physical memory is low, pages can be
 * "swapped out" to a backing store and retrieved on demand via page faults.
 *
 * Backing store: pagefile.sys on the IXFS partition
 * (C:\Impossible\System\pagefile.sys). Swap I/O uses VFS read/write.
 *
 * Page replacement uses a Clock (second-chance) algorithm scanning the
 * Accessed bit in page table entries.
 *
 * Swap encoding in PTEs:
 *   When a page is swapped out, its PTE has Present=0 and bits 9-62
 *   encode the swap slot ID. Bit 1 (our custom SWAP flag) is set to 1
 *   to distinguish swapped pages from truly unmapped pages.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Swap slot size = one page (4 KiB) */
#define SWAP_SLOT_SIZE   4096

/* Maximum number of swap slots (= max pages in swap).
 * Default: 256 slots = 1 MiB of swap space.
 * Can be increased for larger swap files. */
#define SWAP_MAX_SLOTS   256

/* PTE bits used for swap encoding */
#define SWAP_PTE_FLAG    (1ULL << 1)   /* bit 1: swap marker (Present=0, Swap=1) */
#define SWAP_PTE_SHIFT   9            /* swap slot ID stored in bits 9-62 */
#define SWAP_PTE_MASK    0x7FFFFFFFFFE00ULL  /* mask for swap slot ID bits */

/* Encode a swap slot ID into a PTE value (Present=0, Swap=1) */
#define SWAP_ENCODE_PTE(slot) (SWAP_PTE_FLAG | ((uint64_t)(slot) << SWAP_PTE_SHIFT))

/* Decode a swap slot ID from a PTE value */
#define SWAP_DECODE_PTE(pte) ((uint32_t)(((pte) & SWAP_PTE_MASK) >> SWAP_PTE_SHIFT))

/* Check if a PTE represents a swapped page */
#define SWAP_IS_SWAPPED(pte) (((pte) & 1) == 0 && ((pte) & SWAP_PTE_FLAG) != 0)

/* --- Swap slot tracking --- */
typedef struct swap_slot {
    uint8_t   in_use;         /* 1 = slot reserved or contains a swapped page */
    uint8_t   in_io;          /* 1 = swap_out or swap_in I/O in flight */
    uint8_t   cancelled;      /* 1 = unmapped while in_io; owner frees slot on finish */
    uint8_t   io_dir;         /* 1 = swap_out (pre-publish), 2 = swap_in */
    uint8_t   has_owner;      /* 1 = owned by a scheduled task/thread (including PID 0) */
    uint32_t  owner_pid;      /* PID holding in_io when has_owner == 1 */
    uint32_t  owner_tid;      /* TID holding in_io when has_owner == 1 */
    uintptr_t pending_frame;  /* unpublished swap_in frame owned by in-flight op */
    uintptr_t virt_addr;      /* virtual address that was swapped (for reverse lookup) */
    uint64_t  orig_flags;     /* original PTE attribute bits restored on swap_in */
} swap_slot_t;

/* --- Clock page replacement tracking --- */
#define CLOCK_MAX_PAGES  512  /* max tracked pages for replacement */

typedef struct clock_entry {
    uintptr_t virt_addr;     /* virtual address */
    uint8_t   in_use;        /* 1 = entry is valid */
} clock_entry_t;

/* --- Globals (defined in swap.c) --- */
extern swap_slot_t  swap_slots[];
extern uint32_t     swap_used;

/* --- API --- */

/* Initialize the swap subsystem.
 * num_slots: number of swap slots to allocate (each = 4 KiB).
 * If 0, uses SWAP_MAX_SLOTS. */
void swap_init(uint32_t num_slots);

/* Swap out a page: write its contents to a swap slot, free the physical frame,
 * and update the PTE to encode the swap slot ID.
 * Returns the swap slot ID, or -1 on failure. */
int swap_out(uintptr_t virt_addr);

/* Swap in a page: allocate a physical frame, read the swap slot contents,
 * map the page back, and free the swap slot.
 * Returns 0 on success, -1 on failure. */
int swap_in(uint32_t swap_id, uintptr_t virt_addr);

/* Handle a page fault -- check if the faulting address is swapped.
 * Returns 1 if handled (page was swapped in), 0 if not a swap fault. */
int swap_handle_fault(uintptr_t fault_addr, uint64_t error_code);

/* Release a swap slot owned by a page being unmapped/torn down. */
void swap_release_slot(uint32_t slot);

/* Release in-flight swap I/O ownership and wake peer waiters if `pid` dies. */
void swap_abort_owner(uint32_t pid);

/* Release in-flight swap I/O ownership and unlink waiter if one thread dies. */
void swap_abort_thread(uint32_t pid, uint32_t tid);

/* Register a page for clock replacement tracking. */
void swap_clock_register(uintptr_t virt_addr);

/* Select a victim page to swap out using the Clock algorithm.
 * Returns the virtual address of the victim, or 0 if none found. */
uintptr_t swap_clock_victim(void);

/* Get swap statistics */
uint32_t swap_get_total_slots(void);
uint32_t swap_get_used_slots(void);
uint32_t swap_get_free_slots(void);
