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
#include "kernel/pe.h"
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

/* in_io[] state values (low bits = direction, high bit = priority boosted) */
#define SWAP_IO_NONE     0x00u
#define SWAP_IO_OUT      0x01u
#define SWAP_IO_IN       0x02u
#define SWAP_IO_DIR_MASK 0x03u
#define SWAP_IO_BOOSTED  0x80u
#define SWAP_OWNER_NONE  0xFFFFu

/* --- Swap slot storage (disk-backed via pagefile.sys) --- */
static struct vfs_node *pagefile = (void *)0;  /* open file handle */
typedef struct swap_slot_meta {
    spinlock_t lock;
    uint8_t    in_io[SWAP_MAX_SLOTS];
    uint8_t    pending_free[SWAP_MAX_SLOTS];
    uint8_t    boost_prio[SWAP_MAX_SLOTS];
    uint16_t   owner_pid[SWAP_MAX_SLOTS];
    uint16_t   owner_tid[SWAP_MAX_SLOTS];
    uint64_t   orig_flags[SWAP_MAX_SLOTS];
} swap_slot_meta_t;

static void swap_record_owner_locked(swap_slot_meta_t *m, uint32_t slot, uint8_t dir)
{
    struct task   *cur = task_current();
    struct thread *thr = thread_current();

    m->in_io[slot] = dir;
    m->owner_pid[slot] = (cur && cur->pid < SWAP_OWNER_NONE)
                             ? (uint16_t)cur->pid : SWAP_OWNER_NONE;
    m->owner_tid[slot] = (thr && thr->id < SWAP_OWNER_NONE)
                             ? (uint16_t)thr->id : SWAP_OWNER_NONE;
}

static void swap_finish_io_locked(swap_slot_meta_t *m, uint32_t slot, int force_free)
{
    int was_boosted = (m->in_io[slot] & SWAP_IO_BOOSTED) != 0;
    uint8_t donated_prio = m->boost_prio[slot];

    m->in_io[slot] = SWAP_IO_NONE;
    m->boost_prio[slot] = 0;
    m->owner_pid[slot] = SWAP_OWNER_NONE;
    m->owner_tid[slot] = SWAP_OWNER_NONE;
    if (force_free || m->pending_free[slot]) {
        m->pending_free[slot] = 0;
        if (swap_slots[slot].in_use) {
            swap_slots[slot].in_use = 0;
            swap_slots[slot].virt_addr = 0;
            if (swap_used > 0)
                swap_used--;
        }
    }
    if (was_boosted) {
        struct thread *thr = thread_current();
        if (thr)
            thread_unboost_sched_priority(thr->parent_task, thr->id, donated_prio);
    }
}

_Static_assert(sizeof(swap_slot_meta_t) <= SWAP_SLOT_SIZE,
               "swap_slot_meta_t must fit in one 4 KiB page");

/* One PMM page reached via HHDM: used as zero-fill staging during swap_init(),
 * then repurposed as swap_slot_meta_t (lock + per-slot I/O & saved flags) so
 * swap adds zero static .bss bytes to the kernel image. */
static uint8_t  *swap_temp_buf = (void *)0;
swap_slot_t  swap_slots[SWAP_MAX_SLOTS];
static uint32_t     swap_num_slots = 0;
uint32_t     swap_used = 0;
static uint32_t     swap_inited = 0;

static inline swap_slot_meta_t *swap_meta(void)
{
    return (swap_slot_meta_t *)(void *)swap_temp_buf;
}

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

    /* Always replace any pre-existing (possibly sparse) pagefile with a verified
     * fresh zero-length backing file before sequentially preallocating slots
     * 0..num_slots-1 (zero sparse holes). Keep the provisional handle local so
     * any failure closes and unlinks it cleanly without leaking a VFS ref. */
    {
        struct vfs_stat st;
        struct vfs_node *pf;
        uintptr_t staging_phys;
        uint8_t *staging_buf;
        uint32_t k;

        if (vfs_stat(PAGEFILE_PATH, &st) == 0) {
            if (vfs_unlink(PAGEFILE_PATH) != 0 ||
                vfs_stat(PAGEFILE_PATH, &st) == 0) {
                klog(LOG_WARN, "swap",
                     "Failed to remove existing pagefile -- swap disabled");
                return;
            }
        }
        if (vfs_create(PAGEFILE_PATH, VFS_FILE) != 0) {
            klog(LOG_WARN, "swap", "Failed to create fresh pagefile -- swap disabled");
            return;
        }
        pf = vfs_open(PAGEFILE_PATH, VFS_O_READ | VFS_O_WRITE);
        if (!pf) {
            klog(LOG_WARN, "swap", "Failed to open pagefile -- swap disabled");
            (void)vfs_unlink(PAGEFILE_PATH);
            return;
        }
        if (vfs_stat(PAGEFILE_PATH, &st) != 0 || st.size != 0) {
            klog(LOG_WARN, "swap",
                 "Pagefile is not a fresh empty file -- swap disabled");
            vfs_close(pf);
            (void)vfs_unlink(PAGEFILE_PATH);
            return;
        }

        /* Allocate the page-copy staging buffer (one page), reached via its HHDM
         * alias. On failure, close and unlink the provisional pagefile handle. */
        staging_phys = pmm_alloc_contiguous(1);
        staging_buf = (uint8_t *)mm_phys_to_hhdm(staging_phys);
        if (!staging_buf) {
            klog(LOG_WARN, "swap",
                 "Failed to allocate swap staging buffer -- swap disabled");
            if (staging_phys)
                pmm_free_frame(staging_phys);
            vfs_close(pf);
            (void)vfs_unlink(PAGEFILE_PATH);
            return;
        }

        /* Pre-allocate pagefile sequentially (zero sparse holes) so every slot
         * 0..num_slots-1 has a real backing block in IXFS before any swap_out. */
        for (k = 0; k < SWAP_SLOT_SIZE; k++)
            staging_buf[k] = 0;
        for (i = 0; i < num_slots; i++) {
            int wrc = vfs_write(pf, i * SWAP_SLOT_SIZE,
                                SWAP_SLOT_SIZE, staging_buf);
            if (wrc != SWAP_SLOT_SIZE) {
                klog(LOG_WARN, "swap",
                     "Failed to preallocate pagefile slot %u (%d) -- swap disabled",
                     (uint64_t)i, (int64_t)wrc);
                pmm_free_frame(staging_phys);
                vfs_close(pf);
                (void)vfs_unlink(PAGEFILE_PATH);
                return;
            }
        }

        {
            swap_slot_meta_t *m = (swap_slot_meta_t *)(void *)staging_buf;
            spinlock_t init_lock = SPINLOCK_INIT;
            m->lock = init_lock;
            for (i = 0; i < num_slots; i++) {
                swap_slots[i].in_use = 0;
                swap_slots[i].virt_addr = 0;
                m->in_io[i] = SWAP_IO_NONE;
                m->pending_free[i] = 0;
                m->owner_pid[i] = SWAP_OWNER_NONE;
                m->owner_tid[i] = SWAP_OWNER_NONE;
                m->orig_flags[i] = VMM_KERNEL_RW;
            }
        }
        pagefile = pf;
        swap_temp_buf = staging_buf;
    }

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
    uint64_t rflags;
    uint64_t pte;
    uint64_t orig_flags;
    uint32_t level = 0;
    int rc;

    swap_slot_meta_t *m = swap_meta();

    if (!swap_inited || !pagefile || !m)
        return -1;

    virt_addr &= ~(uintptr_t)0xFFF;

    /* PE image pages are pinned (non-swappable) in this kernel. */
    if (pe_is_image_va(virt_addr))
        return -1;

    /* Swap operates on present 4 KiB pages only. Reject absent or huge
     * (2 MiB / 1 GiB) leaves BEFORE claiming a slot or touching the pagefile. */
    pte = vmm_read_active_leaf(virt_addr, &level);
    if (level != 1 || !(pte & VMM_FLAG_PRESENT)) {
        klog(LOG_WARN, "swap", "Cannot swap out %p: not a present 4 KiB page", virt_addr);
        return -1;
    }
    phys = (uintptr_t)(pte & PTE_ADDR_MASK);
    orig_flags = pte & ~(PTE_ADDR_MASK | VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY);

    /* Atomically reserve a free slot (!in_use && !in_io) and mark it in_io=1
     * BEFORE publishing the swap marker so any concurrent fault on the marker
     * sees the in-flight eviction and waits cleanly instead of taking a
     * spurious protection fault or racing against the write. */
    spin_lock_irqsave(&m->lock, &rflags);
    for (i = 0; i < swap_num_slots; i++) {
        if (!swap_slots[i].in_use && !m->in_io[i]) {
            swap_record_owner_locked(m, i, SWAP_IO_OUT);
            m->pending_free[i] = 0;
            m->orig_flags[i] = orig_flags;
            swap_slots[i].in_use = 1;
            swap_slots[i].virt_addr = virt_addr;
            swap_used++;
            break;
        }
    }
    spin_unlock_irqrestore(&m->lock, rflags);

    if (i >= swap_num_slots) {
        klog(LOG_WARN, "swap", "No free swap slots");
        return -1;
    }

    /* Install the non-present swap marker BEFORE writing to disk, comparing all
     * software-controlled PTE bits (ignoring hardware Accessed/Dirty). If a
     * concurrent vmm_protect() changed permissions on the same frame between
     * victim selection and publication, re-snapshot orig_flags and retry so
     * neither short-write rollback nor swap-in can restore revoked permissions. */
    {
        int published = 0;
        uint32_t attempt;
        for (attempt = 0; attempt < 4; attempt++) {
            uint64_t expected_sw = (phys & PTE_ADDR_MASK) | orig_flags;
            uint64_t actual_pte = 0;
            int prc = pe_swap_publish_if_unpinned(virt_addr, expected_sw,
                                                  SWAP_ENCODE_PTE(i), &actual_pte);
            if (prc == 0) {
                published = 1;
                break;
            }
            if (prc == -2) {
                /* VA became PE-owned concurrently: refuse eviction. */
                break;
            }
            if (!(actual_pte & VMM_FLAG_PRESENT) ||
                (actual_pte & PTE_ADDR_MASK) != phys) {
                break;
            }
            orig_flags = actual_pte & ~(PTE_ADDR_MASK | VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY);
            spin_lock_irqsave(&m->lock, &rflags);
            m->orig_flags[i] = orig_flags;
            spin_unlock_irqrestore(&m->lock, rflags);
        }
        if (!published) {
            klog(LOG_ERROR, "swap", "swap_out: %p PTE absent/changed -- aborting", virt_addr);
            spin_lock_irqsave(&m->lock, &rflags);
            swap_finish_io_locked(m, i, 1);
            spin_unlock_irqrestore(&m->lock, rflags);
            return -1;
        }
    }

    /* Write the detached frame directly via HHDM (zero shared-buffer race,
     * zero extra staging frame). Require a full-page write. */
    slot_offset = i * SWAP_SLOT_SIZE;
    rc = vfs_write(pagefile, slot_offset, SWAP_SLOT_SIZE,
                   (const void *)mm_phys_to_hhdm(phys));
    if (rc != SWAP_SLOT_SIZE) {
        klog(LOG_ERROR, "swap", "Failed to write full slot %u to pagefile (rc=%d)",
             (uint64_t)i, (int64_t)rc);
        /* Roll back: restore the original mapping + flags if the marker is
         * still ours. If the CAS fails, another path already removed
         * SWAP_ENCODE_PTE(i) and owns calling swap_release_slot(i): free phys
         * now, clear in_io, and only release the slot if that remover already
         * set pending_free (otherwise leave in_use=1 until its delayed
         * swap_release_slot(i) runs so the slot cannot be reused early). */
        if (vmm_cas_active_pte_exact(virt_addr, SWAP_ENCODE_PTE(i),
                                     (phys & PTE_ADDR_MASK) | orig_flags |
                                     VMM_FLAG_DIRTY) == 0) {
            spin_lock_irqsave(&m->lock, &rflags);
            swap_finish_io_locked(m, i, 1);
            spin_unlock_irqrestore(&m->lock, rflags);
        } else {
            pmm_free_frame(phys);
            spin_lock_irqsave(&m->lock, &rflags);
            swap_finish_io_locked(m, i, 0);
            spin_unlock_irqrestore(&m->lock, rflags);
        }
        return -1;
    }

    /* Full page is durable on disk; release in_io (honoring any concurrent
     * unmap/replace that marked pending_free) and free the physical frame. */
    spin_lock_irqsave(&m->lock, &rflags);
    swap_finish_io_locked(m, i, 0);
    spin_unlock_irqrestore(&m->lock, rflags);

    pmm_free_frame(phys);
    return (int)i;
}

static int swap_in_impl(uint32_t swap_id, uintptr_t virt_addr)
{
    uintptr_t new_frame;
    uint32_t slot_offset;
    uint64_t expected_pte;
    uint64_t rflags;
    int rc;

    swap_slot_meta_t *m = swap_meta();

    if (!swap_inited || !pagefile || !m || swap_id >= swap_num_slots)
        return -1;

    virt_addr &= ~(uintptr_t)0xFFF;
    expected_pte = SWAP_ENCODE_PTE(swap_id);

    /* Claim exclusive reader ownership of this slot under m->lock. If another
     * task is currently evicting or swapping in this slot, wait for in_io to
     * clear and then either return 0 if the page is now resident, retry
     * claiming ownership if eviction completed leaving the swap marker intact,
     * or return 1 (retry fault) if valid in-flight I/O still owns expected_pte
     * when the bounded wait expires. Never return 0 while non-present. */
retry_claim:
    spin_lock_irqsave(&m->lock, &rflags);
    if (!swap_slots[swap_id].in_use) {
        spin_unlock_irqrestore(&m->lock, rflags);
        if (swap_read_pte(virt_addr) & VMM_FLAG_PRESENT)
            return 0;
        return -1;
    }
    if (m->in_io[swap_id]) {
        uint32_t spins = 0;
        int io_cleared = 0;
        uint64_t cur_pte;
        spin_unlock_irqrestore(&m->lock, rflags);
        /* Wait without storing stack pointers in swap metadata (so reaping this
         * thread cannot leave dangling nodes). On each iteration:
         * - If the recorded I/O owner was terminated, immediately recover (take
         *   over swap-in if SWAP_IO_IN, or fail cleanly if SWAP_IO_OUT).
         * - Otherwise donate our priority to a lower-priority owner so 1-CPU
         *   round-robin yield() schedules the owner ahead of us immediately. */
        while (spins < 10000u) {
            spin_lock_irqsave(&m->lock, &rflags);
            if (!m->in_io[swap_id]) {
                io_cleared = 1;
                spin_unlock_irqrestore(&m->lock, rflags);
                break;
            }
            {
                uint16_t opid = m->owner_pid[swap_id];
                uint16_t otid = m->owner_tid[swap_id];
                if (opid != SWAP_OWNER_NONE) {
                    struct task *ot = task_get_by_pid((uint32_t)opid);
                    int dead = (!ot || ot->state == TASK_DEAD ||
                                otid >= ot->num_threads ||
                                ot->threads[otid].state == THREAD_DEAD);
                    if (dead) {
                        uint8_t dir = (uint8_t)(m->in_io[swap_id] & SWAP_IO_DIR_MASK);
                        m->in_io[swap_id] = SWAP_IO_NONE;
                        m->owner_pid[swap_id] = SWAP_OWNER_NONE;
                        m->owner_tid[swap_id] = SWAP_OWNER_NONE;
                        if (m->pending_free[swap_id]) {
                            m->pending_free[swap_id] = 0;
                            if (swap_slots[swap_id].in_use) {
                                swap_slots[swap_id].in_use = 0;
                                swap_slots[swap_id].virt_addr = 0;
                                if (swap_used > 0)
                                    swap_used--;
                            }
                        }
                        spin_unlock_irqrestore(&m->lock, rflags);
                        if (dir == SWAP_IO_OUT)
                            return -1; /* interrupted eviction: slot data incomplete */
                        io_cleared = 1;
                        break; /* interrupted swap-in: durable slot can be claimed */
                    } else {
                        struct thread *my_thr = thread_current();
                        if (my_thr && !(m->in_io[swap_id] & SWAP_IO_BOOSTED)) {
                            uint8_t wprio = my_thr->sched_prio;
                            if (thread_boost_sched_priority(ot->pid, otid, wprio)) {
                                m->boost_prio[swap_id] = wprio;
                                m->in_io[swap_id] |= SWAP_IO_BOOSTED;
                            }
                        } else if (my_thr && my_thr->sched_prio < m->boost_prio[swap_id]) {
                            uint8_t old_prio = m->boost_prio[swap_id];
                            uint8_t wprio = my_thr->sched_prio;
                            if (thread_boost_sched_priority(ot->pid, otid, wprio)) {
                                thread_unboost_sched_priority(ot->pid, otid, old_prio);
                                m->boost_prio[swap_id] = wprio;
                            }
                        }
                    }
                }
            }
            spin_unlock_irqrestore(&m->lock, rflags);
            yield();
            spins++;
        }
        cur_pte = swap_read_pte(virt_addr);
        if (cur_pte & VMM_FLAG_PRESENT)
            return 0;  /* winner published the page */
        if (cur_pte == expected_pte) {
            if (io_cleared)
                goto retry_claim; /* eviction finished or dead reader recovered */
            spin_lock_irqsave(&m->lock, &rflags);
            if (swap_slots[swap_id].in_use && m->in_io[swap_id]) {
                spin_unlock_irqrestore(&m->lock, rflags);
                return 1; /* valid in-flight I/O still owns marker: retry fault */
            }
            spin_unlock_irqrestore(&m->lock, rflags);
            goto retry_claim;
        }
        return -1;     /* unmapped or replaced */
    }
    swap_record_owner_locked(m, swap_id, SWAP_IO_IN);
    spin_unlock_irqrestore(&m->lock, rflags);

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
            spin_lock_irqsave(&m->lock, &rflags);
            swap_finish_io_locked(m, swap_id, 0);
            spin_unlock_irqrestore(&m->lock, rflags);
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
        spin_lock_irqsave(&m->lock, &rflags);
        swap_finish_io_locked(m, swap_id, 0);
        spin_unlock_irqrestore(&m->lock, rflags);
        return -1;
    }

    /* Publish the initialized frame atomically with its saved original flags
     * ONLY if the active PTE still holds the exact swap marker. */
    {
        uint64_t restore_flags = m->orig_flags[swap_id];
        if (!(restore_flags & VMM_FLAG_PRESENT))
            restore_flags = VMM_KERNEL_RW;
        if (vmm_cas_active_pte_exact(virt_addr, expected_pte,
                                     (new_frame & PTE_ADDR_MASK) | restore_flags) != 0) {
            uint64_t cur_pte;
            pmm_free_frame(new_frame);
            spin_lock_irqsave(&m->lock, &rflags);
            swap_finish_io_locked(m, swap_id, 0);
            spin_unlock_irqrestore(&m->lock, rflags);
            cur_pte = swap_read_pte(virt_addr);
            return (cur_pte & VMM_FLAG_PRESENT) ? 0 : -1;
        }
    }

    /* Publication won: release the slot and clear in_io atomically. */
    spin_lock_irqsave(&m->lock, &rflags);
    swap_finish_io_locked(m, swap_id, 1);
    spin_unlock_irqrestore(&m->lock, rflags);

    /* Re-register the page for clock tracking */
    swap_clock_register(virt_addr);

    return 0;
}

void swap_release_slot(uint32_t slot)
{
    swap_slot_meta_t *m = swap_meta();
    uint64_t rflags;

    if (slot >= SWAP_MAX_SLOTS)
        return;

    if (!m) {
        if (swap_slots[slot].in_use) {
            swap_slots[slot].in_use = 0;
            swap_slots[slot].virt_addr = 0;
            if (swap_used > 0)
                swap_used--;
        }
        return;
    }

    spin_lock_irqsave(&m->lock, &rflags);
    if (swap_slots[slot].in_use) {
        if (m->in_io[slot]) {
            /* Defer reuse until the in-flight reader finishes I/O. */
            m->pending_free[slot] = 1;
        } else {
            swap_slots[slot].in_use = 0;
            swap_slots[slot].virt_addr = 0;
            if (swap_used > 0)
                swap_used--;
        }
    }
    spin_unlock_irqrestore(&m->lock, rflags);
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

    /* Return 1 (retry faulting instruction) both when swap_in_impl made the
     * page resident (0) and when valid in-flight I/O still owns expected_pte
     * after the bounded wait (1), preventing spurious panic on slow storage. */
    if (swap_in_impl(swap_id, fault_addr) >= 0)
        return 1;  /* handled -- retry the faulting instruction */

    return 0;  /* swap_in failed */
}

int swap_in(uint32_t swap_id, uintptr_t virt_addr)
{
    /* Direct callers require residency on 0 return; map wait-retry (1) to -1. */
    return (swap_in_impl(swap_id, virt_addr) == 0) ? 0 : -1;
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
                /* Second chance: atomically clear ONLY Accessed for this exact
                 * physical frame across the canonical leaf and any private
                 * aliases, preserving concurrent Dirty/permission updates and
                 * never aging a replacement mapping. */
                vmm_clear_active_accessed(vaddr, pte & PTE_ADDR_MASK);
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
