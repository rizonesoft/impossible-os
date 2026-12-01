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
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"
#include "kernel/fs/vfs.h"
#include "kernel/drivers/framebuffer.h"
#include "registry.h"

/* Path to the pagefile on disk */
#define PAGEFILE_PATH  "C:\\Impossible\\System\\pagefile.sys"

/* --- Swap slot storage (disk-backed via pagefile.sys) --- */
static struct vfs_node *pagefile = (void *)0;  /* open file handle */
swap_slot_t  swap_slots[SWAP_MAX_SLOTS];
static uint32_t     swap_num_slots = 0;
uint32_t     swap_used = 0;
static uint32_t     swap_inited = 0;
static spinlock_t   s_swap_lock = SPINLOCK_INIT;
static struct thread *s_swap_wait_head = (struct thread *)0;

static void swap_wake_slot_waiters_locked(uint32_t slot)
{
    struct thread **pp = &s_swap_wait_head;
    uint16_t tag = (uint16_t)(slot + 1);

    while (*pp) {
        struct thread *thr = *pp;
        if (thr->swap_wait_slot_plus1 == tag) {
            uint32_t pid = thr->swap_wait_pid;
            uint32_t tid = thr->id;
            uint32_t j;
            struct task *t;
            *pp = thr->swap_wait_next;
            thr->swap_wait_next = (struct thread *)0;
            thr->swap_wait_pid = 0;
            thr->swap_wait_slot_plus1 = 0;
            t = task_get_by_pid(pid);
            if (t) {
                for (j = 0; j < t->num_threads; j++) {
                    if (t->threads[j].id == tid) {
                        if (__atomic_load_n(&t->threads[j].suspend_count,
                                            __ATOMIC_ACQUIRE) == 0)
                            task_wake_thread(t, j);
                        break;
                    }
                }
            }
        } else {
            pp = &thr->swap_wait_next;
        }
    }
}

static void swap_dequeue_waiter_locked(struct thread *thr)
{
    struct thread **pp = &s_swap_wait_head;
    if (!thr || thr->swap_wait_slot_plus1 == 0)
        return;
    while (*pp) {
        if (*pp == thr) {
            *pp = thr->swap_wait_next;
            break;
        }
        pp = &(*pp)->swap_wait_next;
    }
    thr->swap_wait_next = (struct thread *)0;
    thr->swap_wait_pid = 0;
    thr->swap_wait_slot_plus1 = 0;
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

    vfs_create(PAGEFILE_PATH, VFS_FILE);
    pagefile = vfs_open(PAGEFILE_PATH, VFS_O_READ | VFS_O_WRITE);
    if (!pagefile) {
        klog(LOG_WARN, "swap", "Failed to open pagefile -- swap disabled");
        return;
    }

    /* Pre-allocate pagefile size by writing a zero byte at the end */
    {
        uint8_t zero = 0;
        uint32_t end_offset = num_slots * SWAP_SLOT_SIZE - 1;
        vfs_write(pagefile, end_offset, 1, &zero);
    }

    /* Initialize slot table */
    for (i = 0; i < num_slots; i++) {
        swap_slots[i].in_use = 0;
        swap_slots[i].in_io = 0;
        swap_slots[i].cancelled = 0;
        swap_slots[i].io_dir = 0;
        swap_slots[i].has_owner = 0;
        swap_slots[i].owner_pid = 0;
        swap_slots[i].owner_tid = 0;
        swap_slots[i].pending_frame = 0;
        swap_slots[i].virt_addr = 0;
        swap_slots[i].orig_flags = 0;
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
    uint64_t orig_pte, orig_flags;
    uintptr_t phys;
    void *src_va;
    uint32_t slot_offset;
    uint64_t rflags;
    int rc;

    if (!swap_inited || !pagefile)
        return -1;

    /* Capture the active 4 KiB leaf PTE so we preserve original protection
     * bits (USER/WRITABLE/NX) and reject absent or huge-page mappings. */
    orig_pte = swap_read_pte(virt_addr);
    if (!(orig_pte & VMM_FLAG_PRESENT)) {
        klog(LOG_WARN, "swap", "Cannot swap out %p: not mapped", virt_addr);
        return -1;
    }
    if (orig_pte & VMM_FLAG_HUGE) {
        klog(LOG_WARN, "swap", "Cannot swap out huge page %p", virt_addr);
        return -1;
    }
    phys = orig_pte & 0x000FFFFFFFFFF000ULL;
    if (!phys)
        return -1;
    orig_flags = (orig_pte & ~(0x000FFFFFFFFFF000ULL |
                               VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY)) |
                 VMM_FLAG_PRESENT;
    src_va = mm_phys_to_hhdm(phys);
    if (!src_va)
        return -1;

    /* Reserve a free swap slot BEFORE writing to disk or publishing the swap
     * marker PTE so a concurrent unmap/swap_release_slot always sees the slot
     * as owned (in_use=1, in_io=1) rather than racing a post-publish update. */
    {
        struct task *cur = task_current();
        struct thread *thr = thread_current();
        uint8_t has_own = (cur != (void *)0 && thr != (void *)0) ? 1 : 0;
        uint32_t cur_pid = has_own ? cur->pid : 0;
        uint32_t cur_tid = has_own ? thr->id : 0;
        spin_lock_irqsave(&s_swap_lock, &rflags);
        for (i = 0; i < swap_num_slots; i++) {
            if (!swap_slots[i].in_use) {
                swap_slots[i].in_use = 1;
                swap_slots[i].in_io = 1;
                swap_slots[i].cancelled = 0;
                swap_slots[i].io_dir = 1;
                swap_slots[i].has_owner = has_own;
                swap_slots[i].owner_pid = cur_pid;
                swap_slots[i].owner_tid = cur_tid;
                swap_slots[i].pending_frame = 0;
                swap_slots[i].virt_addr = virt_addr;
                swap_slots[i].orig_flags = orig_flags;
                swap_used++;
                break;
            }
        }
        spin_unlock_irqrestore(&s_swap_lock, rflags);
    }

    if (i >= swap_num_slots) {
        klog(LOG_WARN, "swap", "No free swap slots");
        return -1;
    }

    /* Write directly from the page's HHDM alias (no shared staging buffer)
     * and require a full SWAP_SLOT_SIZE transfer before publishing the marker. */
    slot_offset = i * SWAP_SLOT_SIZE;
    rc = vfs_write(pagefile, slot_offset, SWAP_SLOT_SIZE, src_va);
    if (rc != SWAP_SLOT_SIZE) {
        klog(LOG_ERROR, "swap", "Failed to write slot %u to pagefile", (uint64_t)i);
        goto fail_release;
    }

    /* Atomically publish the swap marker and clear in_io under s_swap_lock so
     * no fault observer can ever see the marker while in_io is still 1, and
     * require an exact PTE match so any concurrent vmm_protect() or dirty
     * transition aborts eviction cleanly without losing permissions or data. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (!swap_slots[i].in_use || !swap_slots[i].in_io ||
        swap_slots[i].io_dir != 1) {
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        return -1;
    }
    rc = vmm_cas_active_pte_exact(virt_addr, orig_pte, SWAP_ENCODE_PTE(i));
    if (rc != 0) {
        swap_slots[i].in_use = 0;
        swap_slots[i].in_io = 0;
        swap_slots[i].cancelled = 0;
        swap_slots[i].io_dir = 0;
        swap_slots[i].has_owner = 0;
        swap_slots[i].owner_pid = 0;
        swap_slots[i].owner_tid = 0;
        swap_slots[i].pending_frame = 0;
        swap_slots[i].virt_addr = 0;
        swap_slots[i].orig_flags = 0;
        if (swap_used > 0)
            swap_used--;
        swap_wake_slot_waiters_locked(i);
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        klog(LOG_ERROR, "swap", "swap_out: %p PTE absent/changed since capture -- aborting", virt_addr);
        return -1;
    }
    /* Free the detached physical frame BEFORE releasing s_swap_lock (IRQs off)
     * so preemption/termination cannot strand `phys` after marker publication. */
    pmm_free_frame(phys);
    swap_slots[i].in_io = 0;
    swap_slots[i].io_dir = 0;
    swap_slots[i].has_owner = 0;
    swap_slots[i].owner_pid = 0;
    swap_slots[i].owner_tid = 0;
    if (swap_slots[i].cancelled) {
        swap_slots[i].in_use = 0;
        swap_slots[i].cancelled = 0;
        swap_slots[i].virt_addr = 0;
        swap_slots[i].orig_flags = 0;
        if (swap_used > 0)
            swap_used--;
    }
    swap_wake_slot_waiters_locked(i);
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    return (int)i;

fail_release:
    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (swap_slots[i].in_use && swap_slots[i].in_io &&
        swap_slots[i].io_dir == 1) {
        swap_slots[i].in_use = 0;
        swap_slots[i].in_io = 0;
        swap_slots[i].cancelled = 0;
        swap_slots[i].io_dir = 0;
        swap_slots[i].has_owner = 0;
        swap_slots[i].owner_pid = 0;
        swap_slots[i].owner_tid = 0;
        swap_slots[i].pending_frame = 0;
        swap_slots[i].virt_addr = 0;
        swap_slots[i].orig_flags = 0;
        if (swap_used > 0)
            swap_used--;
        swap_wake_slot_waiters_locked(i);
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);
    return -1;
}

int swap_in(uint32_t swap_id, uintptr_t virt_addr)
{
    uintptr_t new_frame;
    void *new_frame_va;
    uint32_t slot_offset;
    uint64_t orig_flags;
    uint64_t rflags;
    uint64_t cur_pte;
    int rc;

    if (!swap_inited || !pagefile || swap_id >= swap_num_slots)
        return -1;

    /* Claim in-flight I/O ownership of the slot. Validate the live PTE under
     * s_swap_lock BEFORE claiming or waiting so a late caller can never claim
     * a recycled slot owned by a different page. */
    for (;;) {
        struct task *cur = task_current();
        struct thread *thr = thread_current();

        spin_lock_irqsave(&s_swap_lock, &rflags);
        cur_pte = swap_read_pte(virt_addr);
        if (cur_pte != SWAP_ENCODE_PTE(swap_id)) {
            swap_dequeue_waiter_locked(thr);
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            if (cur_pte & VMM_FLAG_PRESENT) {
                vmm_flush_tlb(virt_addr);
                return 0;
            }
            return SWAP_IS_SWAPPED(cur_pte) ? 0 : -1;
        }
        if (!swap_slots[swap_id].in_use || swap_slots[swap_id].cancelled) {
            swap_dequeue_waiter_locked(thr);
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            return -1;
        }
        if (!swap_slots[swap_id].in_io) {
            uint8_t has_own = (cur != (void *)0 && thr != (void *)0) ? 1 : 0;
            swap_dequeue_waiter_locked(thr);
            swap_slots[swap_id].in_io = 1;
            swap_slots[swap_id].io_dir = 2;
            swap_slots[swap_id].has_owner = has_own;
            swap_slots[swap_id].owner_pid = has_own ? cur->pid : 0;
            swap_slots[swap_id].owner_tid = has_own ? thr->id : 0;
            swap_slots[swap_id].pending_frame = 0;
            orig_flags = swap_slots[swap_id].orig_flags;
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            break;
        }
        if (cur && thr) {
            if (thr->swap_wait_slot_plus1 == 0) {
                thr->swap_wait_next = s_swap_wait_head;
                s_swap_wait_head = thr;
            }
            thr->swap_wait_pid = cur->pid;
            thr->swap_wait_slot_plus1 = (uint16_t)(swap_id + 1);
            __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        if (cur && thr)
            yield();
        else
            __asm__ volatile ("pause" ::: "memory");
    }

    if (orig_flags == 0)
        orig_flags = VMM_KERNEL_RW;

    /* Allocate a new physical frame and record it in pending_frame atomically
     * under s_swap_lock (IRQs off) so termination can never strand the frame. */
    for (;;) {
        spin_lock_irqsave(&s_swap_lock, &rflags);
        if (!swap_slots[swap_id].in_use || !swap_slots[swap_id].in_io ||
            swap_slots[swap_id].io_dir != 2) {
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            cur_pte = swap_read_pte(virt_addr);
            return ((cur_pte & VMM_FLAG_PRESENT) || SWAP_IS_SWAPPED(cur_pte)) ? 0 : -1;
        }
        new_frame = pmm_alloc_frame();
        if (new_frame) {
            swap_slots[swap_id].pending_frame = new_frame;
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            break;
        }
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        /* OOM: try evicting one victim page once outside the lock. */
        {
            uintptr_t victim = swap_clock_victim();
            if (!victim || swap_out(victim) < 0) {
                klog(LOG_ERROR, "swap", "Cannot swap in: out of physical memory");
                goto fail_io;
            }
        }
        spin_lock_irqsave(&s_swap_lock, &rflags);
        if (!swap_slots[swap_id].in_use || !swap_slots[swap_id].in_io ||
            swap_slots[swap_id].io_dir != 2) {
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            cur_pte = swap_read_pte(virt_addr);
            return ((cur_pte & VMM_FLAG_PRESENT) || SWAP_IS_SWAPPED(cur_pte)) ? 0 : -1;
        }
        new_frame = pmm_alloc_frame();
        if (new_frame) {
            swap_slots[swap_id].pending_frame = new_frame;
            spin_unlock_irqrestore(&s_swap_lock, rflags);
            break;
        }
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        klog(LOG_ERROR, "swap", "Cannot swap in: out of physical memory");
        goto fail_io;
    }

    /* Read swap slot directly into the unpublished frame's HHDM alias (no
     * shared staging buffer) and require a full SWAP_SLOT_SIZE read. */
    new_frame_va = mm_phys_to_hhdm(new_frame);
    if (!new_frame_va)
        goto fail_io;
    slot_offset = swap_id * SWAP_SLOT_SIZE;
    rc = vfs_read(pagefile, slot_offset, SWAP_SLOT_SIZE, new_frame_va);
    if (rc != SWAP_SLOT_SIZE) {
        klog(LOG_ERROR, "swap", "Failed to read slot %u from pagefile", (uint64_t)swap_id);
        goto fail_io;
    }

    /* Atomically replace the exact swap marker PTE and consume slot ownership
     * under s_swap_lock. On failure, free new_frame BEFORE releasing the lock
     * so termination cannot strand it. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (!swap_slots[swap_id].in_use || !swap_slots[swap_id].in_io ||
        swap_slots[swap_id].io_dir != 2 ||
        swap_slots[swap_id].pending_frame != new_frame) {
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        cur_pte = swap_read_pte(virt_addr);
        return ((cur_pte & VMM_FLAG_PRESENT) || SWAP_IS_SWAPPED(cur_pte)) ? 0 : -1;
    }
    rc = vmm_cas_active_pte_exact(virt_addr, SWAP_ENCODE_PTE(swap_id),
                                  new_frame | orig_flags);
    swap_slots[swap_id].pending_frame = 0;
    if (rc != 0) {
        pmm_free_frame(new_frame);
        swap_slots[swap_id].in_io = 0;
        swap_slots[swap_id].io_dir = 0;
        swap_slots[swap_id].has_owner = 0;
        swap_slots[swap_id].owner_pid = 0;
        swap_slots[swap_id].owner_tid = 0;
        if (swap_slots[swap_id].cancelled) {
            swap_slots[swap_id].in_use = 0;
            swap_slots[swap_id].cancelled = 0;
            swap_slots[swap_id].virt_addr = 0;
            swap_slots[swap_id].orig_flags = 0;
            if (swap_used > 0)
                swap_used--;
        }
        swap_wake_slot_waiters_locked(swap_id);
        spin_unlock_irqrestore(&s_swap_lock, rflags);
        cur_pte = swap_read_pte(virt_addr);
        return ((cur_pte & VMM_FLAG_PRESENT) || SWAP_IS_SWAPPED(cur_pte)) ? 0 : -1;
    }

    swap_slots[swap_id].in_use = 0;
    swap_slots[swap_id].in_io = 0;
    swap_slots[swap_id].io_dir = 0;
    swap_slots[swap_id].has_owner = 0;
    swap_slots[swap_id].cancelled = 0;
    swap_slots[swap_id].owner_pid = 0;
    swap_slots[swap_id].owner_tid = 0;
    swap_slots[swap_id].virt_addr = 0;
    swap_slots[swap_id].orig_flags = 0;
    if (swap_used > 0)
        swap_used--;
    swap_wake_slot_waiters_locked(swap_id);
    spin_unlock_irqrestore(&s_swap_lock, rflags);

    /* Re-register the page for clock tracking */
    swap_clock_register(virt_addr);

    return 0;

fail_io:
    /* Free any unpublished frame owned by this op under s_swap_lock (IRQs off)
     * and clear in_io; if unmap called swap_release_slot() while in_io was
     * set, finish freeing the slot. */
    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (swap_slots[swap_id].in_use && swap_slots[swap_id].in_io &&
        swap_slots[swap_id].io_dir == 2) {
        uintptr_t pf = swap_slots[swap_id].pending_frame;
        swap_slots[swap_id].pending_frame = 0;
        if (pf)
            pmm_free_frame(pf);
        swap_slots[swap_id].in_io = 0;
        swap_slots[swap_id].io_dir = 0;
        swap_slots[swap_id].has_owner = 0;
        swap_slots[swap_id].owner_pid = 0;
        swap_slots[swap_id].owner_tid = 0;
        if (swap_slots[swap_id].cancelled) {
            swap_slots[swap_id].in_use = 0;
            swap_slots[swap_id].cancelled = 0;
            swap_slots[swap_id].virt_addr = 0;
            swap_slots[swap_id].orig_flags = 0;
            if (swap_used > 0)
                swap_used--;
        }
        swap_wake_slot_waiters_locked(swap_id);
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);
    return -1;
}

static void swap_abort_common(uint32_t pid, uint32_t tid, int match_tid)
{
    uint32_t i;
    uint64_t rflags;
    struct thread **pp;

    if (!swap_inited)
        return;

    spin_lock_irqsave(&s_swap_lock, &rflags);
    /* Unlink matching dead waiter thread(s) (including PID 0 kernel threads)
     * before their TCB can be reused. */
    pp = &s_swap_wait_head;
    while (*pp) {
        struct thread *thr = *pp;
        if (thr->swap_wait_pid == pid && (!match_tid || thr->id == tid)) {
            *pp = thr->swap_wait_next;
            thr->swap_wait_next = (struct thread *)0;
            thr->swap_wait_pid = 0;
            thr->swap_wait_slot_plus1 = 0;
        } else {
            pp = &thr->swap_wait_next;
        }
    }
    /* Release in_io ownership, reclaim any pre-publish swap_out reservation or
     * unpublished swap_in frame under lock, and wake peer waiters. */
    for (i = 0; i < swap_num_slots; i++) {
        if (swap_slots[i].in_use && swap_slots[i].in_io &&
            swap_slots[i].has_owner && swap_slots[i].owner_pid == pid &&
            (!match_tid || swap_slots[i].owner_tid == tid)) {
            uintptr_t pf = swap_slots[i].pending_frame;
            int pre_publish_out = (swap_slots[i].io_dir == 1);
            swap_slots[i].pending_frame = 0;
            if (pf)
                pmm_free_frame(pf);
            swap_slots[i].in_io = 0;
            swap_slots[i].io_dir = 0;
            swap_slots[i].has_owner = 0;
            swap_slots[i].owner_pid = 0;
            swap_slots[i].owner_tid = 0;
            if (pre_publish_out || swap_slots[i].cancelled) {
                swap_slots[i].in_use = 0;
                swap_slots[i].cancelled = 0;
                swap_slots[i].virt_addr = 0;
                swap_slots[i].orig_flags = 0;
                if (swap_used > 0)
                    swap_used--;
            }
            swap_wake_slot_waiters_locked(i);
        }
    }
    spin_unlock_irqrestore(&s_swap_lock, rflags);
}

void swap_abort_owner(uint32_t pid)
{
    swap_abort_common(pid, 0, 0);
}

void swap_abort_thread(uint32_t pid, uint32_t tid)
{
    swap_abort_common(pid, tid, 1);
}

void swap_release_slot(uint32_t slot)
{
    uint64_t rflags;

    if (slot >= SWAP_MAX_SLOTS)
        return;

    spin_lock_irqsave(&s_swap_lock, &rflags);
    if (swap_slots[slot].in_use) {
        if (swap_slots[slot].in_io) {
            swap_slots[slot].cancelled = 1;
        } else {
            swap_slots[slot].in_use = 0;
            swap_slots[slot].cancelled = 0;
            swap_slots[slot].virt_addr = 0;
            swap_slots[slot].orig_flags = 0;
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

    /* If another CPU or task completed page-in between the hardware #PF and
     * this software read, retry cleanly whenever the live present PTE permits
     * the faulting access. */
    if ((pte & VMM_FLAG_PRESENT) != 0) {
        if (((error_code & 0x2ULL) == 0 || (pte & VMM_FLAG_WRITABLE) != 0) &&
            ((error_code & 0x10ULL) == 0 || (pte & VMM_FLAG_NX) == 0) &&
            ((error_code & 0x4ULL) == 0 || (pte & VMM_FLAG_USER) != 0)) {
            vmm_flush_tlb(fault_addr);
            return 1;
        }
        return 0;
    }

    /* Check if this PTE has our swap marker */
    if (!SWAP_IS_SWAPPED(pte))
        return 0;  /* not a swapped page */

    /* Decode the swap slot ID */
    swap_id = SWAP_DECODE_PTE(pte);

    klog(LOG_DEBUG, "swap", "Swapping in page at %p (slot %u)",
           fault_addr, (uint64_t)swap_id);

    /* Return to the faulting instruction after successful page-in and let
     * hardware re-check the live translation (so a concurrent re-eviction or
     * permission check is handled cleanly on the next fault). */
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
                /* Second chance: clear Accessed only if the full leaf PTE is
                 * unchanged so a concurrent vmm_protect() is never clobbered. */
                vmm_cas_active_pte_exact(vaddr, pte, pte & ~VMM_FLAG_ACCESSED);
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
