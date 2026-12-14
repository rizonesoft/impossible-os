/* ============================================================================
 * user_vm.c -- private virtual memory of one process (user_vm.h)
 *
 * A process has one mutex, which serializes every change, and one sorted list
 * of its allocations. Which pages of an allocation are committed, and how, is
 * in its leaves. A fork holds the parent's mutex from its start
 * (user_vm_hold), so the child's copy is of one moment.
 * ============================================================================ */

#include "kernel/bugcheck.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/swap.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/pressure.h"
#include "kernel/mm/tlb.h"
#include "kernel/pe_loader.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/spinlock.h"
#include "kernel/cpuid.h"
#include "kernel/klog.h"
#include "libc/string.h"

#define PT_SPAN       (512ULL * VMM_PAGE_SIZE)
#define VM_PAGES      ((USER_VM_LIMIT - USER_VM_BASE) / VMM_PAGE_SIZE)

/* The window lies below 4 GiB, so a region's bounds are 32-bit: a record is 12
 * bytes, smaller than the 16 two pointers took before AllocationProtect was kept,
 * so keeping it costs no capacity and no copying. */
struct vm_region {
    uint32_t base, end;
    uint32_t alloc_protect; /* the caller's code for what it reserved with (NT: PAGE_*):
                             * NtQueryVirtualMemory's AllocationProtect, kept when it changes */
};
_Static_assert(USER_VM_LIMIT <= 0x100000000ULL, "region bounds are 32-bit");
_Static_assert(sizeof(struct vm_region) == 12, "a region record is 12 bytes");

struct vm_space {
    struct vm_space  *next;
    uintptr_t         root;
    mutex_t           lock;
    struct vm_region *r;         /* by address, none overlapping */
    uint32_t          count;
    uint32_t          frames;    /* what r has room for */
    uintptr_t         low;       /* no granule below it is free */
};

/* A process may hold one reservation per granule of the window (8192 of them),
 * whatever a region costs: the frames follow from that, not the other way. */
#define VM_MAX_REGIONS ((uint32_t)((USER_VM_LIMIT - USER_VM_BASE) / USER_VM_GRANULE))
/* Records may cross frame boundaries, so capacity is counted in bytes. */
#define VM_CAPACITY(frames) ((uint32_t)((uint64_t)(frames) * VMM_PAGE_SIZE / sizeof(struct vm_region)))
#define VM_FRAMES_FOR(n) \
    ((uint32_t)(((uint64_t)(n) * sizeof(struct vm_region) + VMM_PAGE_SIZE - 1u) / VMM_PAGE_SIZE))
#define VM_MAX_FRAMES       VM_FRAMES_FOR(VM_MAX_REGIONS)
_Static_assert(VM_CAPACITY(VM_MAX_FRAMES) >= VM_MAX_REGIONS, "the list holds one region per granule");
/* The window in page-table chunks, for a protection change's map of the chunks it changes. */
#define VM_CHUNKS     ((uint32_t)((USER_VM_LIMIT - USER_VM_BASE) / PT_SPAN))
_Static_assert((USER_VM_LIMIT - USER_VM_BASE) % PT_SPAN == 0 && VM_CHUNKS % 64u == 0, "whole chunks");

static spinlock_t s_vm_lock = SPINLOCK_INIT;    /* the list of spaces, not what is in them */
static struct vm_space *s_vm_spaces;    /* one per process that has memory */

static struct vm_space *vm_space_find(uintptr_t root)
{
    struct vm_space *s;
    uint64_t rflags;

    spin_lock_irqsave(&s_vm_lock, &rflags);
    for (s = s_vm_spaces; s && s->root != (root & PTE_ADDR_MASK); s = s->next)
        ;
    spin_unlock_irqrestore(&s_vm_lock, rflags);
    return s;
}

/* The root's space, made now when it has none; NULL for no memory. */
static struct vm_space *vm_space_get(uintptr_t root)
{
    struct vm_space *s = vm_space_find(root), *made, *was;
    uint64_t rflags;

    if (s)
        return s;
    made = kmalloc_zeroed(sizeof(*made));
    if (!made)
        return (struct vm_space *)0;
    made->root = root & PTE_ADDR_MASK;
    if (vmm_make_user_pd(made->root, USER_VM_BASE) != 0) {
        kfree(made);
        return (struct vm_space *)0;
    }
    made->low = USER_VM_BASE;
    mutex_init(&made->lock, "user_vm");
    spin_lock_irqsave(&s_vm_lock, &rflags);
    for (was = s_vm_spaces; was && was->root != made->root; was = was->next)
        ;
    if (!was) {
        made->next = s_vm_spaces;
        s_vm_spaces = made;
    }
    spin_unlock_irqrestore(&s_vm_lock, rflags);
    if (was)
        kfree(made);    /* a sibling thread was first */
    return was ? was : made;
}

void user_vm_root_gone(uintptr_t root)
{
    struct vm_space **at, *s;
    uint64_t rflags;

    spin_lock_irqsave(&s_vm_lock, &rflags);
    for (at = &s_vm_spaces; *at && (*at)->root != (root & PTE_ADDR_MASK); at = &(*at)->next)
        ;
    s = *at;
    if (s)
        *at = s->next;
    spin_unlock_irqrestore(&s_vm_lock, rflags);
    if (!s)
        return;
    if (s->r)
        pmm_free_run(s->r, s->frames);
    kfree(s);
}

/* The first region that ends above va. */
static uint32_t vm_index(const struct vm_space *s, uintptr_t va)
{
    uint32_t lo = 0, hi = s->count;

    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2u;

        if (s->r[mid].end <= va)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

/* The region that holds all of [va, end), or NULL. */
static struct vm_region *vm_region(const struct vm_space *s, uintptr_t va, uintptr_t end)
{
    uint32_t i = vm_index(s, va);

    return i < s->count && s->r[i].base <= va && end <= s->r[i].end ? &s->r[i] : (struct vm_region *)0;
}

/* Room for one more region. Mutex held. */
static int vm_room(struct vm_space *s)
{
    uint32_t frames = s->frames ? s->frames * 2u : 1u, had = s->frames;
    struct vm_region *r, *old = s->r;

    if (s->count < VM_CAPACITY(s->frames))
        return USER_VM_OK;
    if (frames > VM_MAX_FRAMES)
        frames = VM_MAX_FRAMES;
    if (frames == had)
        return USER_VM_NOMEM;
    r = pmm_alloc_run(frames);
    if (!r)
        return USER_VM_NOMEM;
    if (old) {
        memcpy(r, old, s->count * sizeof(*r));
        pmm_free_run(old, had);
    }
    s->r = r;
    s->frames = frames;
    return USER_VM_OK;
}

/* Add [base, end), reserved with alloc_protect, to the list; vm_room() came
 * first. Mutex held. */
static void vm_add(struct vm_space *s, uintptr_t base, uintptr_t end, uint32_t alloc_protect)
{
    uint32_t at = vm_index(s, base);

    memmove(&s->r[at + 1u], &s->r[at], (s->count++ - at) * sizeof(s->r[0]));
    s->r[at].base = (uint32_t)base;
    s->r[at].end = (uint32_t)end;
    s->r[at].alloc_protect = alloc_protect;
}

/* Take [base, end) out of the region that holds it. A hole in its middle makes
 * a second region (vm_room() came first). Mutex held. */
static void vm_cut(struct vm_space *s, uintptr_t base, uintptr_t end)
{
    struct vm_region *r = vm_region(s, base, end);
    uintptr_t after;

    if (!r)
        return;
    if ((base & ~(uintptr_t)(USER_VM_GRANULE - 1)) < s->low)
        s->low = base & ~(uintptr_t)(USER_VM_GRANULE - 1);
    after = r->end;
    if (r->base == base && after == end) {
        s->count--;
        memmove(r, r + 1, (size_t)(s->r + s->count - r) * sizeof(*r));
    } else if (r->base == base) {
        r->base = (uint32_t)end;
    } else {
        r->end = (uint32_t)base;
        if (after > end)
            vm_add(s, end, after, r->alloc_protect);
    }
}

static int vm_range_ok(uintptr_t root, uintptr_t va, uint64_t pages)
{
    return root != 0 && (root & PTE_ADDR_MASK) != (vmm_get_kernel_cr3() & PTE_ADDR_MASK) &&
           (va & (VMM_PAGE_SIZE - 1)) == 0 && va >= USER_VM_BASE && va < USER_VM_LIMIT &&
           pages != 0 && pages <= (USER_VM_LIMIT - va) / VMM_PAGE_SIZE;
}

/* The root's page-directory slot for va, NULL before the directory is made.
 * The range lies in one GiB, so vm_space_get() makes the one it needs: what
 * works on a space does not ask. */
static pte_t *vm_pd_slot(uintptr_t root, uintptr_t va)
{
    const pte_t *pml4 = pt_walk(root & PTE_ADDR_MASK);
    const pte_t *pdpt;

    if (!(pml4[0] & VMM_FLAG_PRESENT))
        return (pte_t *)0;
    pdpt = pt_walk(pml4[0] & PTE_ADDR_MASK);
    if (!(pdpt[0] & VMM_FLAG_PRESENT))
        return (pte_t *)0;
    return pt_walk(pdpt[0] & PTE_ADDR_MASK) + ((va >> 21) & 511u);
}

static int vm_pd_owned(pte_t pde)
{
    return (pde & (VMM_FLAG_PRESENT | VMM_FLAG_HUGE | VMM_FLAG_PT_OWNED)) ==
           (VMM_FLAG_PRESENT | VMM_FLAG_PT_OWNED);
}

/* The leaf of va, or NULL when its page table is absent or not this root's. */
static pte_t *vm_leaf(uintptr_t root, uintptr_t va)
{
    const pte_t *slot = vm_pd_slot(root, va);
    pte_t pde = slot ? *slot : 0;

    return vm_pd_owned(pde) ? pt_walk(pde & PTE_ADDR_MASK) + ((va >> 12) & 511u) : (pte_t *)0;
}

#ifdef KERNEL_TESTS
uint64_t *user_vm_test_leaf(uintptr_t root, uintptr_t va)
{
    return (uint64_t *)vm_leaf(root, va);
}

uint32_t user_vm_test_capacity(uint32_t frames)
{
    return VM_CAPACITY(frames);
}
#endif

static pte_t vm_read(uintptr_t root, uintptr_t va)
{
    const pte_t *l = vm_leaf(root, va);

    return l ? __atomic_load_n(l, __ATOMIC_RELAXED) : 0;
}

/* A committed page's leaf; any other leaf in an allocation is a reserved page. */
static int vm_is_committed(pte_t l)
{
    return (l & VMM_FLAG_PAGE_OWNED) && (l & PTE_ADDR_MASK);
}

static uint64_t vm_prot_bits(uint64_t prot)
{
    if (!cpu_has(CPU_FEATURE_NX))
        prot &= ~VMM_FLAG_NX;
    return (prot & VMM_FLAG_PRESENT) ? (prot & USER_VM_PROT_MASK) | VMM_FLAG_USER : 0;
}

/* Where the part of [va, end) inside va's page table ends. */
static uintptr_t vm_chunk_end(uintptr_t va, uintptr_t end)
{
    uintptr_t next = (va & ~(uintptr_t)(PT_SPAN - 1)) + PT_SPAN;

    return next < end ? next : end;
}

/* Make `frame`, zeroed, the page table of va. */
static void vm_set_table(uintptr_t root, uintptr_t va, uintptr_t frame)
{
    __atomic_store_n(vm_pd_slot(root, va), frame | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                                           VMM_FLAG_USER | VMM_FLAG_PT_OWNED, __ATOMIC_RELEASE);
}

/* Where the first page table of [va, end) that is not this root's ends; 0 when
 * every one is its own or absent. */
static uintptr_t vm_foreign(uintptr_t root, uintptr_t va, uintptr_t end)
{
    for (; va < end; va = vm_chunk_end(va, end)) {
        pte_t pde = *vm_pd_slot(root, va);

        if (pde != 0 && !vm_pd_owned(pde))
            return vm_chunk_end(va, USER_VM_LIMIT);
    }
    return 0;
}

/* The lowest free place for `span` bytes, on a granule; 0 for none. Passes
 * the granules at s->low that turn out to be taken. Mutex held. */
static uintptr_t vm_find(uintptr_t root, struct vm_space *s, uint64_t span)
{
    uintptr_t at = s->low, next;
    uint32_t i = vm_index(s, at);

    while (at < USER_VM_LIMIT && span <= USER_VM_LIMIT - at) {
        if (i < s->count && s->r[i].base < at + span) {
            next = (s->r[i].end + USER_VM_GRANULE - 1) & ~(uintptr_t)(USER_VM_GRANULE - 1);
            if (at == s->low && next > at && s->r[i].base <= at)
                s->low = next;
            i++;
        } else {
            next = vm_foreign(root, at, at + span);
            if (!next)
                return at;
        }
        at = next > at ? next : at;
    }
    return 0;
}

/* Frames for a commit, linked through their first word (the direct map). */
static void vm_chain_free(uintptr_t chain)
{
    while (chain) {
        uintptr_t next = *(uintptr_t *)mm_phys_to_hhdm(chain);

        pmm_free_frame(chain);
        chain = next;
    }
}

#ifdef KERNEL_TESTS
/* The frame request that fails, counted down; 0 = none does. */
static uint32_t s_vm_fail_after;

void user_vm_test_fail_after(uint32_t frames)
{
    __atomic_store_n(&s_vm_fail_after, frames, __ATOMIC_RELAXED);
}
#endif

/* Non-blocking single-frame allocation for fork/page-table construction where
 * task_fork_held() forbids yielding while the child task slot is unpublished. */
static uintptr_t vm_frame_alloc(void)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_vm_fail_after, __ATOMIC_RELAXED) != 0 &&
        __atomic_sub_fetch(&s_vm_fail_after, 1u, __ATOMIC_RELAXED) == 0)
        return 0;
#endif
    return pmm_alloc_frame();
}

/* Sleepable shared-budget frame allocation for user_vm_commit() bulk chains. */
static uintptr_t vm_frame_alloc_budget(uint64_t *io_deadline_ns)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_vm_fail_after, __ATOMIC_RELAXED) != 0 &&
        __atomic_sub_fetch(&s_vm_fail_after, 1u, __ATOMIC_RELAXED) == 0)
        return 0;
#endif
    return pmm_alloc_frame_wait_budget(MM_PRESSURE_ALLOC_WAIT_MS, io_deadline_ns);
}

static int vm_chain_alloc(uint64_t count, uintptr_t *out)
{
    uintptr_t chain = 0;
    uint64_t bulk_deadline = 0ULL;

    while (count--) {
        uintptr_t frame = vm_frame_alloc_budget(&bulk_deadline);

        if (!frame) {
            vm_chain_free(chain);
            return USER_VM_NOMEM;
        }
        *(uintptr_t *)mm_phys_to_hhdm(frame) = chain;
        chain = frame;
    }
    *out = chain;
    return USER_VM_OK;
}

/* The first frame of a chain, zeroed. */
static uintptr_t vm_chain_take(uintptr_t *chain)
{
    uintptr_t frame = *chain;

    *chain = *(uintptr_t *)mm_phys_to_hhdm(frame);
    memset(mm_phys_to_hhdm(frame), 0, VMM_PAGE_SIZE);
    return frame;
}

/* Back [base, end) of one region with frames. Every frame, the page tables'
 * too, is there before anything changes. Mutex held. */
static int vm_commit_held(uintptr_t root, uintptr_t base, uintptr_t end, uint64_t bits)
{
    uintptr_t va, stop, chain = 0;
    uint64_t need = 0;
    pte_t *l;

    for (va = base; va < end; va = stop) {
        stop = vm_chunk_end(va, end);
        l = vm_leaf(root, va);
        if (!l)
            need += 1u + (stop - va) / VMM_PAGE_SIZE;
        for (; l && va < stop; va += VMM_PAGE_SIZE, l++) {
            if (*l == 0)
                need++;
            else if (!vm_is_committed(*l))
                return USER_VM_CONFLICT;    /* its old frame is not free yet */
        }
    }
    if (!need)
        return USER_VM_OK;
    if (vm_chain_alloc(need, &chain) != USER_VM_OK)
        return USER_VM_NOMEM;
    for (va = base; va < end;) {
        stop = vm_chunk_end(va, end);
        if (!vm_leaf(root, va))
            vm_set_table(root, va, vm_chain_take(&chain));
        l = vm_leaf(root, va);
        for (; va < stop; va += VMM_PAGE_SIZE, l++) {
            if (*l == 0)
                __atomic_store_n(l, vm_chain_take(&chain) | bits | VMM_FLAG_PAGE_OWNED, __ATOMIC_RELEASE);
        }
    }
    return USER_VM_OK;
}

int user_vm_commit(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot)
{
    struct vm_space *s;
    uintptr_t end;
    int rc;

    if (!vm_range_ok(root, base, pages))
        return USER_VM_RANGE;
    s = vm_space_find(root);
    if (!s)
        return USER_VM_NOT_OWNED;
    end = base + pages * VMM_PAGE_SIZE;
    mutex_lock(&s->lock);
    rc = vm_region(s, base, end) ? vm_commit_held(root, base, end, vm_prot_bits(prot))
                                 : USER_VM_NOT_OWNED;
    mutex_unlock(&s->lock);
    return rc;
}

int user_vm_reserve(uintptr_t root, uintptr_t *base, uint64_t pages, int commit, uint64_t prot,
                    uint32_t alloc_protect)
{
    uintptr_t at = *base, end;
    struct vm_space *s;
    uint32_t i;
    int found = !at;
    int rc = USER_VM_OK;

    if (pages > VM_PAGES)
        return at ? USER_VM_RANGE : USER_VM_NOMEM;
    if (!vm_range_ok(root, at ? at : USER_VM_BASE, pages))
        return USER_VM_RANGE;
    s = vm_space_get(root);
    if (!s)
        return USER_VM_NOMEM;
    mutex_lock(&s->lock);
    if (!at) {
        at = vm_find(root, s, pages * VMM_PAGE_SIZE);
        if (!at)
            rc = USER_VM_NOMEM;
    }
    end = at + pages * VMM_PAGE_SIZE;
    if (rc == USER_VM_OK) {
        i = vm_index(s, at);
        if ((i < s->count && s->r[i].base < end) ||
            vm_foreign(root, at, end) ||
            pe_overlaps_range(root, at, end - at))
            rc = USER_VM_CONFLICT;
    }
    if (rc == USER_VM_OK)
        rc = vm_room(s);
    if (rc == USER_VM_OK) {
        vm_add(s, at, end, alloc_protect);
        if (commit)
            rc = vm_commit_held(root, at, end, vm_prot_bits(prot));
        if (rc != USER_VM_OK)
            vm_cut(s, at, end);
        else
            *base = at;
        if (rc == USER_VM_OK && found && at == s->low)
            s->low = (end + USER_VM_GRANULE - 1) & ~(uintptr_t)(USER_VM_GRANULE - 1);
    }
    mutex_unlock(&s->lock);
    return rc;
}

/* A committed leaf's protection before a change, kept in bits the CPU ignores
 * until every CPU has dropped the old translation. VM_WAS_VALID marks a leaf
 * the change rewrote: an old PAGE_NOACCESS is all zero, and the change touches
 * only the leaves whose protection differs. */
#define VM_WAS_SHIFT 52
#define VM_WAS_VALID (1ULL << 56)
#define VM_WAS_MASK  ((0xFULL << VM_WAS_SHIFT) | VM_WAS_VALID)
_Static_assert((VM_WAS_MASK & (PTE_ADDR_MASK | VMM_PKU_KEY(0xF) | VMM_FLAG_NX)) == 0,
               "the old protection lives in bits the CPU ignores");
#define VM_AD        (VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY)

static pte_t vm_leaf_changed(pte_t l, uint64_t bits)
{
    uint64_t was = (l & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER)) |
                   ((l & VMM_FLAG_NX) ? 8u : 0u);

    return (l & (PTE_ADDR_MASK | VM_AD)) | VMM_FLAG_PAGE_OWNED | bits | (was << VM_WAS_SHIFT) | VM_WAS_VALID;
}

static pte_t vm_leaf_restored(pte_t l)
{
    uint64_t was = (l & VM_WAS_MASK) >> VM_WAS_SHIFT;

    return (l & (PTE_ADDR_MASK | VM_AD)) | VMM_FLAG_PAGE_OWNED | (was & 7u) | ((was & 8u) ? VMM_FLAG_NX : 0);
}

/* Change a leaf, or undo the change, keeping what the CPU marks meanwhile. */
static void vm_leaf_change(pte_t *l, uint64_t bits)
{
    pte_t was = __atomic_load_n(l, __ATOMIC_RELAXED);

    while (!__atomic_compare_exchange_n(l, &was, vm_leaf_changed(was, bits), 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        ;
}

static void vm_leaf_restore(pte_t *l)
{
    pte_t was = __atomic_load_n(l, __ATOMIC_RELAXED);

    while (!__atomic_compare_exchange_n(l, &was, vm_leaf_restored(was), 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        ;
}

/* Give the committed leaves of [start, end) back what they were before a change
 * that was not confirmed. The flush is for the CPUs that did take it; one that
 * answers none in VM_UNDO_TRIES rounds of 2 s is dead, and might keep access
 * the process has lost. */
#define VM_UNDO_TRIES 3u
static void vm_restore(uintptr_t root, uintptr_t start, uintptr_t end)
{
    uintptr_t va, stop;
    uint32_t tries;
    pte_t *l;

    for (va = start; va < end; va = stop) {
        stop = vm_chunk_end(va, end);
        l = vm_leaf(root, va);
        for (; l && va < stop; va += VMM_PAGE_SIZE, l++) {
            if ((*l & (VMM_FLAG_PAGE_OWNED | VM_WAS_VALID)) == (VMM_FLAG_PAGE_OWNED | VM_WAS_VALID))
                vm_leaf_restore(l);
        }
    }
    for (tries = 0; tlb_shootdown(start, (uint32_t)((end - start) / VMM_PAGE_SIZE)) != 0; tries++) {
        if (tries + 1u == VM_UNDO_TRIES)
            KeBugCheckEx(BUGCHECK_IOS_INVARIANT_VIOLATION, root, start, end, tries);
    }
}

/* Take the frames of [start, end), all of it this process's own, back, once
 * every CPU has dropped the translations. When one does not, every page stays
 * as it was. Mutex held. */
static int vm_retire(uintptr_t root, uintptr_t start, uintptr_t end)
{
    uintptr_t va, frame, low = 0, high = 0;
    pte_t *l;

    for (va = start; va < end;) {
        uintptr_t stop = vm_chunk_end(va, end);

        l = vm_leaf(root, va);
        if (!l) {
            va = stop;
            continue;
        }
        for (; va < stop; va += VMM_PAGE_SIZE, l++) {
            if (!(*l & VMM_FLAG_PAGE_OWNED))
                continue;
            low = high ? low : va;
            high = va + VMM_PAGE_SIZE;
            vm_leaf_change(l, 0);
        }
    }
    if (!high)
        return USER_VM_OK;
    start = low;    /* only what held a page is flushed */
    end = high;
    if (tlb_shootdown(start, (uint32_t)((end - start) / VMM_PAGE_SIZE)) != 0) {
        klog(LOG_ERROR, "vmm", "user_vm: flush of 0x%x not acknowledged -- its frames are kept",
             (uint64_t)start);
        vm_restore(root, start, end);
        return USER_VM_STALE;
    }
    for (va = start; va < end;) {
        uintptr_t stop = vm_chunk_end(va, end);

        l = vm_leaf(root, va);
        if (!l) {
            va = stop;
            continue;
        }
        for (; va < stop; va += VMM_PAGE_SIZE, l++) {
            if (!(*l & VMM_FLAG_PAGE_OWNED))
                continue;
            frame = *l & PTE_ADDR_MASK;
            __atomic_store_n(l, 0, __ATOMIC_RELEASE);
            pmm_free_frame(frame);
        }
    }
    return USER_VM_OK;
}

static int vm_give_back(uintptr_t root, uintptr_t base, uint64_t *pages, int release)
{
    const struct vm_region *r;
    struct vm_space *s;
    uintptr_t end;
    int rc = USER_VM_OK;

    if (!vm_range_ok(root, base, *pages ? *pages : 1))
        return USER_VM_RANGE;
    s = vm_space_find(root);
    if (!s)
        return USER_VM_NOT_OWNED;
    mutex_lock(&s->lock);
    end = base + (*pages ? *pages : 1) * VMM_PAGE_SIZE;
    r = vm_region(s, base, end);
    if (!r || (*pages == 0 && r->base != base)) {
        rc = USER_VM_NOT_OWNED;
    } else {
        if (*pages == 0)
            end = r->end;
        if (release && r->base < base && end < r->end)
            rc = vm_room(s);
    }
    if (rc == USER_VM_OK)
        rc = vm_retire(root, base, end);
    if (rc == USER_VM_OK) {
        if (release)
            vm_cut(s, base, end);
        *pages = (end - base) / VMM_PAGE_SIZE;
    }
    mutex_unlock(&s->lock);
    return rc;
}

int user_vm_decommit(uintptr_t root, uintptr_t base, uint64_t *pages)
{
    return vm_give_back(root, base, pages, 0);
}

int user_vm_release(uintptr_t root, uintptr_t base, uint64_t *pages)
{
    return vm_give_back(root, base, pages, 1);
}

int user_vm_protect_tell(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot,
                         int (*tell)(void *ctx, uint64_t old_prot), void *ctx)
{
    struct vm_space *s;
    uintptr_t va, end, first = 0, last = 0;
    uint64_t bits = vm_prot_bits(prot), chunks[VM_CHUNKS / 64u] = { 0 };
    int rc = USER_VM_OK;

    if (!vm_range_ok(root, base, pages))
        return USER_VM_RANGE;
    s = vm_space_find(root);
    if (!s)
        return USER_VM_NOT_OWNED;
    end = base + pages * VMM_PAGE_SIZE;
    mutex_lock(&s->lock);
    if (!vm_region(s, base, end))
        rc = USER_VM_NOT_OWNED;
    for (va = base; va < end && rc == USER_VM_OK;) {
        uintptr_t stop = vm_chunk_end(va, end);
        const pte_t *l = vm_leaf(root, va);

        if (!l)
            rc = USER_VM_NOT_COMMITTED;
        for (; l && va < stop && rc == USER_VM_OK; va += VMM_PAGE_SIZE, l++) {
            if (!vm_is_committed(*l))
                rc = USER_VM_NOT_COMMITTED;
            else if ((*l ^ bits) & (USER_VM_PROT_MASK | VMM_FLAG_USER)) {
                uint32_t c = (uint32_t)((va - USER_VM_BASE) / PT_SPAN);

                first = first ? first : va;
                last = va + VMM_PAGE_SIZE;
                chunks[c / 64u] |= 1ULL << (c % 64u);
            }
        }
    }
    if (rc == USER_VM_OK && tell && tell(ctx, vm_read(root, base) & USER_VM_PROT_MASK) != 0)
        rc = USER_VM_UNTOLD;
    if (rc == USER_VM_OK && first) {
        /* Keep local interrupts disabled across leaf mutation, SMP shootdown,
         * and bounded rollback so a timer tick cannot preempt this CPU and
         * expose uncommitted restrictive PTEs to a sibling thread on this CPU.
         * Only [first, last), the span of leaves whose protection differs, is
         * flushed, and inside it only the chunks holding such leaves are
         * walked, and only those leaves rewritten. */
        uint64_t tx_irq = local_irq_save();
        for (va = first; va < last;) {
            uintptr_t stop = vm_chunk_end(va, last);
            uint32_t c = (uint32_t)((va - USER_VM_BASE) / PT_SPAN);
            pte_t *l = vm_leaf(root, va);

            if (!(chunks[c / 64u] & (1ULL << (c % 64u)))) {
                va = stop;
                continue;
            }
            for (; va < stop; va += VMM_PAGE_SIZE, l++)
                if ((*l ^ bits) & (USER_VM_PROT_MASK | VMM_FLAG_USER))
                    vm_leaf_change(l, bits);
        }
        if (tlb_shootdown(first, (uint32_t)((last - first) / VMM_PAGE_SIZE)) != 0)
            rc = USER_VM_STALE;
        if (rc != USER_VM_OK)
            vm_restore(root, first, last);
        for (va = first; va < last && rc == USER_VM_OK;) {
            uintptr_t stop = vm_chunk_end(va, last);
            uint32_t c = (uint32_t)((va - USER_VM_BASE) / PT_SPAN);
            pte_t *l = vm_leaf(root, va);

            if (!(chunks[c / 64u] & (1ULL << (c % 64u)))) {
                va = stop;
                continue;
            }
            /* The CPU may set A and D meanwhile. */
            for (; va < stop; va += VMM_PAGE_SIZE, l++)
                if (*l & VM_WAS_VALID)
                    (void)__atomic_fetch_and(l, ~VM_WAS_MASK, __ATOMIC_RELEASE);
        }
        local_irq_restore(tx_irq);
    }
    mutex_unlock(&s->lock);
    return rc;
}

static int vm_tell_kernel(void *ctx, uint64_t old_prot)
{
    *(uint64_t *)ctx = old_prot;
    return 0;
}

int user_vm_protect(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot, uint64_t *old_prot)
{
    return user_vm_protect_tell(root, base, pages, prot, old_prot ? vm_tell_kernel : NULL, old_prot);
}

/* What a query reports of a leaf: an allocation's pages with equal values form
 * one run. */
static uint64_t vm_state(pte_t l)
{
    return vm_is_committed(l) ? VMM_FLAG_PAGE_OWNED | (l & USER_VM_PROT_MASK) : 0;
}

/* Mutex held. */
static void vm_query_held(uintptr_t root, const struct vm_space *s, struct user_vm_info *out)
{
    const struct vm_region *r = vm_region(s, out->base, out->base + VMM_PAGE_SIZE);
    uintptr_t at = out->base + VMM_PAGE_SIZE;
    uint64_t state;
    uint32_t i;

    if (!r) {
        i = vm_index(s, out->base);
        out->pages = ((i < s->count ? s->r[i].base : USER_VM_LIMIT) - out->base) / VMM_PAGE_SIZE;
        return;
    }
    state = vm_state(vm_read(root, out->base));
    out->reserved = 1;
    out->alloc_base = r->base;
    out->alloc_protect = r->alloc_protect;
    out->committed = state != 0;
    out->prot = state & USER_VM_PROT_MASK;
    while (at < r->end) {
        uintptr_t stop = vm_chunk_end(at, r->end);
        const pte_t *l = vm_leaf(root, at);

        if (!l && state == 0)
            at = stop;
        for (; l && at < stop && vm_state(*l) == state; l++)
            at += VMM_PAGE_SIZE;
        if (at < stop)
            break;
    }
    out->pages = (at - out->base) / VMM_PAGE_SIZE;
}

int user_vm_query(uintptr_t root, uintptr_t va, struct user_vm_info *out)
{
    struct vm_space *s;

    va &= ~(uintptr_t)(VMM_PAGE_SIZE - 1);
    if (!vm_range_ok(root, va, 1))
        return USER_VM_RANGE;
    memset(out, 0, sizeof(*out));
    out->base = va;
    out->pages = (USER_VM_LIMIT - va) / VMM_PAGE_SIZE;
    s = vm_space_find(root);
    if (!s)
        return USER_VM_OK;
    mutex_lock(&s->lock);
    vm_query_held(root, s, out);
    mutex_unlock(&s->lock);
    return USER_VM_OK;
}

struct vm_space *user_vm_hold(uintptr_t root)
{
    struct vm_space *s = vm_space_find(root);

    if (s)
        mutex_lock(&s->lock);
    return s;
}

void user_vm_drop(struct vm_space *s)
{
    if (s)
        mutex_unlock(&s->lock);
}

/* Copy the committed pages of [va, end). *table is the child's page table for
 * the PT_SPAN from *span, NULL for none yet: regions share one. */
static int vm_fork_pages(uintptr_t src, uintptr_t dst, uintptr_t va, uintptr_t end, pte_t **table,
                         uintptr_t *span)
{
    while (va < end) {
        const pte_t *from = vm_leaf(src, va);
        uintptr_t stop = vm_chunk_end(va, end), frame;

        if (*span != (va & ~(uintptr_t)(PT_SPAN - 1))) {
            *span = va & ~(uintptr_t)(PT_SPAN - 1);
            *table = (pte_t *)0;        /* until a page needs it */
        }
        for (; from && va < stop; va += VMM_PAGE_SIZE, from++) {
            if (SWAP_IS_SWAPPED(*from))
                return USER_VM_NOMEM;   /* its content is not in memory */
            if (!vm_is_committed(*from))
                continue;
            if (!*table) {
                pte_t *leaf = vm_leaf(dst, va);

                if (!leaf) {
                    frame = vm_frame_alloc();
                    if (!frame)
                        return USER_VM_NOMEM;
                    memset(pt_walk(frame), 0, VMM_PAGE_SIZE);
                    vm_set_table(dst, va, frame);
                    leaf = vm_leaf(dst, va);
                }
                *table = leaf - ((va >> 12) & 511u);
            }
            frame = vm_frame_alloc();
            if (!frame)
                return USER_VM_NOMEM;
            memcpy(mm_phys_to_hhdm(frame), mm_phys_to_hhdm(*from & PTE_ADDR_MASK), VMM_PAGE_SIZE);
            (*table)[(va >> 12) & 511u] = (*from & (VMM_FLAG_USER | USER_VM_PROT_MASK)) | VMM_FLAG_PAGE_OWNED | frame;
        }
        va = stop;
    }
    return USER_VM_OK;
}

int user_vm_fork(const struct vm_space *from, uintptr_t dst)
{
    struct vm_space *to;
    pte_t *table = (pte_t *)0;
    uintptr_t span = 0;
    int rc = USER_VM_OK;

    if (!vm_range_ok(dst, USER_VM_BASE, 1))
        return USER_VM_RANGE;
    if (!from || !from->count)
        return USER_VM_OK;
    to = vm_space_get(dst);
    if (!to)
        return USER_VM_NOMEM;
    to->frames = VM_FRAMES_FOR(from->count);
    to->r = pmm_alloc_run(to->frames);
    if (!to->r)
        return USER_VM_NOMEM;
    memcpy(to->r, from->r, from->count * sizeof(*to->r));
    to->count = from->count;
    to->low = from->low;
    for (uint32_t i = 0; i < to->count && rc == USER_VM_OK; i++)
        rc = vm_fork_pages(from->root, dst, to->r[i].base, to->r[i].end, &table, &span);
    return rc;
}
