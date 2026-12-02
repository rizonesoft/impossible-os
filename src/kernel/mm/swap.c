/* ============================================================================
 * swap.c -- Swap / Page File Support
 *
 * Disk-backed swap with Clock (second-chance) page replacement.
 * Uses pagefile.sys on the IXFS partition as the backing store.
 *
 *   1. Copy page contents to a swap slot (pagefile)
 *   2. Write SWAP_ENCODE_PTE(slot_id) into the PTE, verifying the leaf still
 *      maps the captured frame -- the marker goes in BEFORE the frame is freed
 *   3. Free the physical frame directly -- only after the marker is committed,
 *      so a failed/raced encode never strands the page
 *
 * Swap in flow (on page fault):
 *   1. Read PTE → decode swap slot ID
 *   2. Allocate a new physical frame
 *   3. Copy swap slot contents to the frame
 *   4. Map the page back (virt → new phys)
 *   5. Free the swap slot
 *
 * Clock algorithm:
 *   Circular scan of tracked pages. For each candidate:
 *   - If Accessed bit clear → victim found
 *   - If Accessed bit set → clear it, advance clock hand
 * ============================================================================ */

#include "kernel/mm/swap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/heap.h"
#include "kernel/klog.h"
#include "kernel/fs/vfs.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "registry.h"

/* Path to the pagefile on disk */
#define PAGEFILE_PATH  "C:\\Impossible\\System\\pagefile.sys"

/* --- Swap slot storage (disk-backed via pagefile.sys) --- */
static struct vfs_node *pagefile = (void *)0;  /* open file handle */
/* Page-copy staging buffer: one pmm page reached through its HHDM alias, NOT a
 * 4 KiB static. The freestanding-kernel rule bans large statics, and freeing
 * this page keeps the section-9 walker conversion under the pre-section-7 image
 * ceiling. HHDM (not the raw identity address) so the buffer survives section
 * 5's identity teardown -- ixfs copies it CPU-side (ixfs_file_write), so it is
 * never DMA'd from this pointer. Allocated in swap_init; NULL until then. */
static uint8_t  *swap_temp_buf = (void *)0;
swap_slot_t  swap_slots[SWAP_MAX_SLOTS];
static uint8_t      s_swap_in_io[SWAP_MAX_SLOTS];
static uint8_t      s_swap_pending_free[SWAP_MAX_SLOTS];
static uint64_t     s_swap_orig_flags[SWAP_MAX_SLOTS];
static uint8_t      s_swap_temp_busy = 0;
static spinlock_t   s_swap_lock = SPINLOCK_INIT;
static uint32_t     swap_num_slots = 0;
uint32_t     swap_used = 0;
static uint32_t     swap_inited = 0;

/* --- Clock replacement state --- */
static clock_entry_t clock_entries[CLOCK_MAX_PAGES];
static uint32_t      clock_hand = 0;
static uint32_t      clock_count = 0;

/* --- PTE manipulation helpers --- */

/* Read a PTE value for a virtual address via the VMM-locked active-CR3 walker
 * so empty-table reclamation cannot free an intermediate table mid-walk. */
static uint64_t swap_read_pte(uintptr_t virt)
{
    return vmm_read_active_pte(virt);
}

/* Write a PTE value for a virtual address at the 4 KiB PT level under the VMM
 * page-table lock, verifying it still maps expected_phys. */
static int swap_write_pte(uintptr_t virt, uint64_t pte_val, uintptr_t expected_phys)
{
    return vmm_cas_active_pte(virt, pte_val, expected_phys);
}

/* --- API implementation --- */

void swap_init(uint32_t num_slots)
{
    uint32_t i;
    uint32_t reg_slots;

    if (num_slots == 0)
        num_slots = SWAP_MAX_SLOTS;
    if (num_slots > SWAP_MAX_SLOTS)
        num_slots = SWAP_MAX_SLOTS;

    /* Check Registry for configured swap size */
    {
        HKEY hMem = (HKEY)0;
        uint32_t disp;
        long rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory",
                               0, KEY_READ, &hMem);
        if (rc != ERROR_SUCCESS) {
            rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory",
                                0, (const char *)0, 0, KEY_ALL_ACCESS,
                                (void *)0, &hMem, &disp);
        }
        if (rc == ERROR_SUCCESS) {
            if (RegGetDword(hMem, "SwapSlots", &reg_slots) == ERROR_SUCCESS) {
                if (reg_slots > 0 && reg_slots <= SWAP_MAX_SLOTS)
                    num_slots = reg_slots;
            } else {
                /* Store default value in Registry */
                RegSetDword(hMem, "SwapSlots", num_slots);
            }
            RegCloseKey(hMem);
        }
    }

    /* Create the pagefile on disk */
    if (!vfs_is_mounted('C')) {
        klog(LOG_DEBUG, "swap", "C: drive not mounted -- swap disabled");
        return;
    }

    vfs_create(PAGEFILE_PATH, VFS_FILE);
    pagefile = vfs_open(PAGEFILE_PATH, VFS_O_READ | VFS_O_WRITE);
    if (!pagefile) {
        klog(LOG_WARN, "swap", "Failed to open pagefile -- swap disabled");
        return;
    }

    /* Allocate the page-copy staging buffer (one page), reached via its HHDM
     * alias. Without it there is no buffer to stage swap I/O through, so a
     * failure disables swap. On an HHDM-translation failure the frame did
     * allocate, so reclaim it before bailing. */
    uintptr_t staging_phys = pmm_alloc_contiguous(1);
    swap_temp_buf = (uint8_t *)mm_phys_to_hhdm(staging_phys);
    if (!swap_temp_buf) {
        klog(LOG_WARN, "swap", "Failed to allocate swap staging buffer -- swap disabled");
        if (staging_phys)
            pmm_free_frame(staging_phys);
        pagefile = (void *)0;
        return;
    }

    /* Pre-allocate pagefile sequentially (zero sparse holes) so every slot
     * 0..num_slots-1 has a real backing block in IXFS before any swap_out. */
    {
        uint32_t k;
        for (k = 0; k < SWAP_SLOT_SIZE; k++)
            swap_temp_buf[k] = 0;
        for (i = 0; i < num_slots; i++) {
            int wrc = vfs_write(pagefile, i * SWAP_SLOT_SIZE,
                                SWAP_SLOT_SIZE, swap_temp_buf);
            if (wrc != SWAP_SLOT_SIZE) {
                klog(LOG_WARN, "swap",
                     "Failed to preallocate pagefile slot %u (%d) -- swap disabled",
                     (uint64_t)i, (int64_t)wrc);
                pmm_free_frame(staging_phys);
                swap_temp_buf = (void *)0;
                pagefile = (void *)0;
                return;
            }
        }
    }

    /* Initialize slot table */
    for (i = 0; i < num_slots; i++) {
        swap_slots[i].in_use = 0;
        swap_slots[i].virt_addr = 0;
        s_swap_in_io[i] = 0;
        s_swap_pending_free[i] = 0;
        s_swap_orig_flags[i] = VMM_KERNEL_RW;
    }
    s_swap_temp_busy = 0;

    /* Initialize clock entries */
    for (i = 0; i < CLOCK_MAX_PAGES; i++) {
        clock_entries[i].in_use = 0;
        clock_entries[i].virt_addr = 0;
    }

    swap_num_slots = num_slots;
    swap_used = 0;
    clock_hand = 0;
    clock_count = 0;
    swap_inited = 1;

    klog(LOG_INFO, "swap", "Initialized: %u slots (%u KiB) -- pagefile.sys",
           (uint64_t)num_slots, ((uint64_t)num_slots * 4));
}

int swap_out(uintptr_t virt_addr)
{
    uint32_t i;
    uintptr_t phys;
    uint32_t slot_offset;
    uintptr_t stage_phys = 0;
    uint8_t *stage_buf = (void *)0;
    int using_temp_buf = 0;
    uint64_t rflags;
    uint64_t pte;
    uint32_t level = 0;
    int rc;

    if (!swap_inited || !pagefile)
        return -1;

    virt_addr &= ~(uintptr_t)0xFFF;

    /* Swap operates on present 4 KiB pages only. Reject absent or huge
     * (2 MiB / 1 GiB) leaves BEFORE claiming a slot or touching the pagefile. */
    pte = vmm_read_active_leaf(virt_addr, &level);
    if (level != 1 || !(pte & VMM_FLAG_PRESENT)) {
        klog(LOG_WARN, "swap", "Cannot swap out %p: not a present 4 KiB page", virt_addr);
        return -1;
    }
    phys = (uintptr_t)(pte & PTE_ADDR_MASK);

    /* Capture original protection/ownership/cache flags (minus volatile A/D)
     * so swap_in restores exact permissions instead of hardcoding KERNEL_RW. */
    uint64_t orig_flags = pte & ~(PTE_ADDR_MASK | VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY);
    uint64_t ro_pte = pte & ~VMM_FLAG_WRITABLE;

    /* Atomically reserve a free slot (!in_use && !in_io) under s_swap_lock. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    for (i = 0; i < swap_num_slots; i++) {
        if (!swap_slots[i].in_use && !s_swap_in_io[i]) {
            s_swap_in_io[i] = 1;
            s_swap_pending_free[i] = 0;
            s_swap_orig_flags[i] = orig_flags;
            break;
        }
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    if (i >= swap_num_slots) {
        klog(LOG_WARN, "swap", "No free swap slots");
        return -1;
    }

    /* Freeze writes on this page BEFORE snapshotting so concurrent stores
     * cannot mutate the frame while pagefile I/O is in flight. */
    if (ro_pte != pte) {
        if (vmm_cas_active_pte_exact(virt_addr, pte, ro_pte) != 0) {
            spin_lock_irqsave(&s_swap_lock, &rflags);
            s_swap_in_io[i] = 0;
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            return -1;
        }
    }

    /* Give each in-flight eviction exclusive staging storage through write
     * completion. Prefer a private frame; under OOM fall back to the reserved
     * swap_temp_buf serialized by s_swap_temp_busy. */
    stage_phys = pmm_alloc_frame();
    if (stage_phys) {
        stage_buf = (uint8_t *)mm_phys_to_hhdm(stage_phys);
    } else {
        uint32_t spins = 0;
        for (;;) {
            spin_lock_irqsave(&s_swap_lock, &rflags);
            if (!s_swap_temp_busy) {
                s_swap_temp_busy = 1;
                using_temp_buf = 1;
                spin_unlock_irqrestore(&s_swap_lock, rflags);
                break;
            }
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            if (++spins > 10000u) {
                if (ro_pte != pte)
                    (void)vmm_cas_active_pte_exact(virt_addr, ro_pte, pte);
                spin_lock_irqsave(&s_swap_lock, &rflags);
                s_swap_in_io[i] = 0;
                spin_unlock_irqrestore(&s_swap_lock, rflags);
                return -1;
            }
            yield();
        }
        stage_buf = swap_temp_buf;
    }

    /* Snapshot the page contents without faulting, then write a full page to
     * pagefile.sys. Require rc == SWAP_SLOT_SIZE so a short write never
     * discards the only complete copy. */
    if (vmm_copy_active_nofault(virt_addr, stage_buf, SWAP_SLOT_SIZE) != 0) {
        rc = -1;
    } else {
        slot_offset = i * SWAP_SLOT_SIZE;
        rc = vfs_write(pagefile, slot_offset, SWAP_SLOT_SIZE, stage_buf);
    }

    if (using_temp_buf) {
        spin_lock_irqsave(&s_swap_lock, &rflags);
        s_swap_temp_busy = 0;
        spin_unlock_irqrestore(&s_swap_lock, rflags);
    }
    if (stage_phys)
        pmm_free_frame(stage_phys);

    if (rc != SWAP_SLOT_SIZE) {
        klog(LOG_ERROR, "swap", "Failed to write full slot %u to pagefile (rc=%d)",
             (uint64_t)i, (int64_t)rc);
        if (ro_pte != pte)
            (void)vmm_cas_active_pte_exact(virt_addr, ro_pte, pte);
        spin_lock_irqsave(&s_swap_lock, &rflags);
        s_swap_in_io[i] = 0;
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        return -1;
    }

    /* Publish slot metadata BEFORE installing the swap marker (while in_io=1
     * holds any concurrent fault until CAS finishes). On CAS failure we roll
     * back metadata and restore the original writable PTE. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    swap_slots[i].in_use = 1;
    swap_slots[i].virt_addr = virt_addr;
    swap_used++;
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    if (vmm_cas_active_pte_exact(virt_addr, ro_pte, SWAP_ENCODE_PTE(i)) != 0) {
        klog(LOG_ERROR, "swap", "swap_out: %p PTE absent/changed since freeze -- aborting", virt_addr);
        if (ro_pte != pte)
            (void)vmm_cas_active_pte_exact(virt_addr, ro_pte, pte);
        spin_lock_irqsave(&s_swap_lock, &rflags);
        swap_slots[i].in_use = 0;
        swap_slots[i].virt_addr = 0;
        if (swap_used > 0)
            swap_used--;
        s_swap_in_io[i] = 0;
        s_swap_pending_free[i] = 0;
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        return -1;
    }

    /* Marker is committed; release in_io (honoring any concurrent release). */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    s_swap_in_io[i] = 0;
    if (s_swap_pending_free[i]) {
        s_swap_pending_free[i] = 0;
        if (swap_slots[i].in_use) {
            swap_slots[i].in_use = 0;
            swap_slots[i].virt_addr = 0;
            if (swap_used > 0)
                swap_used--;
        }
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    /* PTE now holds the swap marker; free the frame directly. */
    pmm_free_frame(phys);

    return (int)i;
}

int swap_in(uint32_t swap_id, uintptr_t virt_addr)
{
    uintptr_t new_frame;
    uint32_t slot_offset;
    uint64_t expected_pte;
    uint64_t rflags;
    int rc;

    if (!swap_inited || !pagefile || swap_id >= swap_num_slots)
        return -1;

    virt_addr &= ~(uintptr_t)0xFFF;
    expected_pte = SWAP_ENCODE_PTE(swap_id);

    /* Claim exclusive reader ownership of this slot under s_swap_lock. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (!swap_slots[swap_id].in_use) {
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        /* Another CPU may have already swapped the page in and released the
         * slot between fault decode and here; recheck the live PTE before
         * declaring failure. */
        if (swap_read_pte(virt_addr) & VMM_FLAG_PRESENT)
            return 0;
        return -1;
    }
    if (s_swap_in_io[swap_id]) {
        uint32_t spins = 0;
        uint64_t cur_pte;
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        /* Wait boundedly for the active owner to finish I/O. */
        while (spins < 10000u) {
            spin_lock_irqsave(&s_swap_lock, &rflags);
            if (!s_swap_in_io[swap_id]) {
                spin_unlock_irqrestore(&s_swap_lock, rflags);
                break;
            }
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            yield();
            spins++;
        }
        cur_pte = swap_read_pte(virt_addr);
        if (cur_pte & VMM_FLAG_PRESENT)
            return 0;  /* winner published the page */
        if (cur_pte == expected_pte)
            return 0;  /* owner still doing valid I/O: retry faulting insn */
        return -1;     /* unmapped or replaced with non-present */
    }
    s_swap_in_io[swap_id] = 1;
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    /* Allocate a private physical frame for this reader. */
    new_frame = pmm_alloc_frame();
    if (!new_frame) {
        uintptr_t victim = swap_clock_victim();
        if (victim) {
            swap_out(victim);
            new_frame = pmm_alloc_frame();
        }
        if (!new_frame) {
            klog(LOG_ERROR, "swap", "Cannot swap in: out of physical memory");
            spin_lock_irqsave(&s_swap_lock, &rflags);
            s_swap_in_io[swap_id] = 0;
            if (s_swap_pending_free[swap_id]) {
                s_swap_pending_free[swap_id] = 0;
                if (swap_slots[swap_id].in_use) {
                    swap_slots[swap_id].in_use = 0;
                    swap_slots[swap_id].virt_addr = 0;
                    if (swap_used > 0)
                        swap_used--;
                }
            }
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            return -1;
        }
    }

    /* Read directly from pagefile into the private frame via HHDM (no shared
     * swap_temp_buf race), requiring a full-page read. */
    slot_offset = swap_id * SWAP_SLOT_SIZE;
    rc = vfs_read(pagefile, slot_offset, SWAP_SLOT_SIZE,
                  (void *)mm_phys_to_hhdm(new_frame));
    if (rc != SWAP_SLOT_SIZE) {
        klog(LOG_ERROR, "swap", "Failed to read full slot %u from pagefile (rc=%d)",
             (uint64_t)swap_id, (int64_t)rc);
        pmm_free_frame(new_frame);
        spin_lock_irqsave(&s_swap_lock, &rflags);
        s_swap_in_io[swap_id] = 0;
        if (s_swap_pending_free[swap_id]) {
            s_swap_pending_free[swap_id] = 0;
            if (swap_slots[swap_id].in_use) {
                swap_slots[swap_id].in_use = 0;
                swap_slots[swap_id].virt_addr = 0;
                if (swap_used > 0)
                    swap_used--;
            }
        }
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        return -1;
    }

    /* Publish the initialized frame atomically with its saved original flags
     * ONLY if the active PTE still holds the exact swap marker. */
    {
        uint64_t restore_flags = s_swap_orig_flags[swap_id];
        if (!(restore_flags & VMM_FLAG_PRESENT))
            restore_flags = VMM_KERNEL_RW;
        if (vmm_cas_active_pte_exact(virt_addr, expected_pte,
                                     (new_frame & PTE_ADDR_MASK) | restore_flags) != 0) {
        uint64_t cur_pte;
        pmm_free_frame(new_frame);
        spin_lock_irqsave(&s_swap_lock, &rflags);
        s_swap_in_io[swap_id] = 0;
        if (s_swap_pending_free[swap_id]) {
            s_swap_pending_free[swap_id] = 0;
            if (swap_slots[swap_id].in_use) {
                swap_slots[swap_id].in_use = 0;
                swap_slots[swap_id].virt_addr = 0;
                if (swap_used > 0)
                    swap_used--;
            }
        }
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        cur_pte = swap_read_pte(virt_addr);
        return (cur_pte & VMM_FLAG_PRESENT) ? 0 : -1;
        }
    }

    /* Publication won: release the slot and clear in_io atomically. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    s_swap_in_io[swap_id] = 0;
    s_swap_pending_free[swap_id] = 0;
    if (swap_slots[swap_id].in_use) {
        swap_slots[swap_id].in_use = 0;
        swap_slots[swap_id].virt_addr = 0;
        if (swap_used > 0)
            swap_used--;
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    /* Re-register the page for clock tracking */
    swap_clock_register(virt_addr);

    return 0;
}

void swap_release_slot(uint32_t slot)
{
    uint64_t rflags;

    if (slot >= SWAP_MAX_SLOTS)
        return;

    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (swap_slots[slot].in_use) {
        if (s_swap_in_io[slot]) {
            /* Defer reuse until the in-flight reader finishes I/O. */
            s_swap_pending_free[slot] = 1;
        } else {
            swap_slots[slot].in_use = 0;
            swap_slots[slot].virt_addr = 0;
            if (swap_used > 0)
                swap_used--;
        }
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);
}

int swap_handle_fault(uintptr_t fault_addr, uint64_t error_code)
{
    uint64_t pte;
    uint32_t swap_id;

    if (!swap_inited)
        return 0;

    /* Only handle "page not present" faults */
    if (error_code & 1)
        return 0;  /* protection violation, not a swap fault */

    /* Page-align the fault address */
    fault_addr &= ~(uintptr_t)0xFFF;

    /* Read the PTE */
    pte = swap_read_pte(fault_addr);

    /* Check if this PTE has our swap marker */
    if (!SWAP_IS_SWAPPED(pte))
        return 0;  /* not a swapped page */

    /* Decode the swap slot ID */
    swap_id = SWAP_DECODE_PTE(pte);

    klog(LOG_DEBUG, "swap", "Swapping in page at %p (slot %u)",
           fault_addr, (uint64_t)swap_id);

    if (swap_in(swap_id, fault_addr) == 0)
        return 1;  /* handled -- retry the faulting instruction */

    return 0;  /* swap_in failed */
}

void swap_clock_register(uintptr_t virt_addr)
{
    uint32_t i;

    /* Check if already registered */
    for (i = 0; i < CLOCK_MAX_PAGES; i++) {
        if (clock_entries[i].in_use && clock_entries[i].virt_addr == virt_addr)
            return;  /* already tracked */
    }

    /* Find a free entry */
    for (i = 0; i < CLOCK_MAX_PAGES; i++) {
        if (!clock_entries[i].in_use) {
            clock_entries[i].virt_addr = virt_addr;
            clock_entries[i].in_use = 1;
            clock_count++;
            return;
        }
    }
}

uintptr_t swap_clock_victim(void)
{
    uint32_t passes;
    uint32_t i;

    if (clock_count == 0)
        return 0;

    /* Scan up to 2× the array to give every page a second chance */
    for (passes = 0; passes < CLOCK_MAX_PAGES * 2; passes++) {
        i = clock_hand;
        clock_hand = (clock_hand + 1) % CLOCK_MAX_PAGES;

        if (!clock_entries[i].in_use)
            continue;

        {
            uintptr_t vaddr = clock_entries[i].virt_addr;
            uint64_t pte = swap_read_pte(vaddr);

            /* Skip non-present pages */
            if (!(pte & VMM_FLAG_PRESENT))
                continue;

            /* Check Accessed bit */
            if (pte & VMM_FLAG_ACCESSED) {
                /* Second chance: clear the Accessed bit, keeping the same
                 * frame (expected_phys = the frame just read, so the leaf
                 * verify is a no-op here -- no I/O between read and write). */
                swap_write_pte(vaddr, pte & ~VMM_FLAG_ACCESSED,
                               pte & PTE_ADDR_MASK);
                continue;
            }

            /* Victim found! Remove from clock tracking */
            clock_entries[i].in_use = 0;
            clock_count--;
            return vaddr;
        }
    }

    /* Fallback: return the first valid entry */
    for (i = 0; i < CLOCK_MAX_PAGES; i++) {
        if (clock_entries[i].in_use) {
            uintptr_t vaddr = clock_entries[i].virt_addr;
            clock_entries[i].in_use = 0;
            clock_count--;
            return vaddr;
        }
    }

    return 0;  /* nothing to evict */
}

uint32_t swap_get_total_slots(void)
{
    return swap_num_slots;
}

uint32_t swap_get_used_slots(void)
{
    return swap_used;
}

uint32_t swap_get_free_slots(void)
{
    return swap_num_slots - swap_used;
}
