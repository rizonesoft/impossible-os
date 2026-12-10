/* ============================================================================
 * user_vm.c -- private virtual memory of one process (user_vm.h)
 *
 * A process has one mutex, which serializes every change, and one sorted list
 * of its allocations. Which pages of an allocation are committed, and how, is
 * in its leaves. s_vm_lock covers a change of the list and one page table's
 * worth of leaf writes, so a fork (which may not block) reads neither half
 * done and never copies a frame that is on its way back to the PMM.
 * ============================================================================ */

#include "kernel/mm/user_vm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/tlb.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/spinlock.h"
#include "kernel/cpuid.h"
#include "kernel/klog.h"
#include "libc/string.h"

#define PT_SPAN       (512ULL * VMM_PAGE_SIZE)
#define VM_PAGES      ((USER_VM_LIMIT - USER_VM_BASE) / VMM_PAGE_SIZE)

struct vm_region {
    uintptr_t base, end;
};

struct vm_space {
    struct vm_space  *next;
    uintptr_t         root;
    mutex_t           lock;
    struct vm_region *r;         /* by address, none overlapping */
    uint32_t          count;
    uint32_t          frames;    /* what r has room for */
};

#define VM_PER_FRAME  ((uint32_t)(VMM_PAGE_SIZE / sizeof(struct vm_region)))
#define VM_MAX_FRAMES 32u

static spinlock_t s_vm_lock = SPINLOCK_INIT;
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
    uint64_t rflags;

    if (s->count < s->frames * VM_PER_FRAME)
        return USER_VM_OK;
    if (frames > VM_MAX_FRAMES)
        return USER_VM_NOMEM;
    r = pmm_alloc_run(frames);
    if (!r)
        return USER_VM_NOMEM;
    if (old)
        memcpy(r, old, s->count * sizeof(*r));
    spin_lock_irqsave(&s_vm_lock, &rflags);
    s->r = r;
    s->frames = frames;
    spin_unlock_irqrestore(&s_vm_lock, rflags);
    if (old)
        pmm_free_run(old, had);
    return USER_VM_OK;
}

/* Add [base, end) to the list; vm_room() came first. Mutex held. */
static void vm_add(struct vm_space *s, uintptr_t base, uintptr_t end)
{
    uint32_t at = vm_index(s, base), i;
    uint64_t rflags;

    spin_lock_irqsave(&s_vm_lock, &rflags);
    for (i = s->count++; i > at; i--)
        s->r[i] = s->r[i - 1u];
    s->r[at].base = base;
    s->r[at].end = end;
    spin_unlock_irqrestore(&s_vm_lock, rflags);
}

/* Take [base, end) out of the region that holds it; what follows becomes a
 * region of its own (vm_room() came first). Mutex held. */
static void vm_cut(struct vm_space *s, uintptr_t base, uintptr_t end)
{
    struct vm_region *r = vm_region(s, base, end);
    uintptr_t after;
    uint64_t rflags;

    if (!r)
        return;
    after = r->end;
    spin_lock_irqsave(&s_vm_lock, &rflags);
    if (r->base == base && r->end == end) {
        for (s->count--; r < s->r + s->count; r++)
            *r = *(r + 1);
    } else if (r->base == base) {
        r->base = end;
    } else {
        r->end = base;
    }
    spin_unlock_irqrestore(&s_vm_lock, rflags);
    if (r < s->r + s->count && r->end == base && after > end)
        vm_add(s, end, after);
}

static int vm_range_ok(uintptr_t root, uintptr_t va, uint64_t pages)
{
    return root != 0 && (root & PTE_ADDR_MASK) != (vmm_get_kernel_cr3() & PTE_ADDR_MASK) &&
           (va & (VMM_PAGE_SIZE - 1)) == 0 && va >= USER_VM_BASE && va < USER_VM_LIMIT &&
           pages != 0 && pages <= (USER_VM_LIMIT - va) / VMM_PAGE_SIZE;
}

/* The root's page-directory slot for va: the root's own directory, since the
 * range lies in the first GiB (vmm_create_user_pml4). */
static pte_t *vm_pd_slot(uintptr_t root, uintptr_t va)
{
    const pte_t *pml4 = pt_walk(root & PTE_ADDR_MASK);
    const pte_t *pdpt = pt_walk(pml4[0] & PTE_ADDR_MASK);
    pte_t *pd = pt_walk(pdpt[0] & PTE_ADDR_MASK);

    return &pd[(va >> 21) & 511u];
}

static int vm_pd_owned(pte_t pde)
{
    return (pde & (VMM_FLAG_PRESENT | VMM_FLAG_HUGE | VMM_FLAG_PT_OWNED)) ==
           (VMM_FLAG_PRESENT | VMM_FLAG_PT_OWNED);
}

/* The leaf of va, or NULL when its page table is absent or not this root's. */
static pte_t *vm_leaf(uintptr_t root, uintptr_t va)
{
    pte_t pde = *vm_pd_slot(root, va);

    return vm_pd_owned(pde) ? pt_walk(pde & PTE_ADDR_MASK) + ((va >> 12) & 511u) : (pte_t *)0;
}

static pte_t vm_read(uintptr_t root, uintptr_t va)
{
    const pte_t *l = vm_leaf(root, va);

    return l ? __atomic_load_n(l, __ATOMIC_RELAXED) : 0;
}

/* A committed page's leaf; any other leaf in an allocation is a reserved page. */
static int vm_is_committed(pte_t l)
{
    return (l & VMM_FLAG_PAGE_OWNED) && (l & PTE_ADDR_MASK) &&
           ((l & VMM_FLAG_PRESENT) || !(l & VMM_FLAG_VM_GOING));
}

static uint64_t vm_prot_bits(uint64_t prot)
{
    if (!cpu_has(CPU_FEATURE_NX))
        prot &= ~VMM_FLAG_NX;
    return (prot & VMM_FLAG_PRESENT) ? (prot & USER_VM_PROT_MASK) | VMM_FLAG_USER : 0;
}

/* Pages of [va, end) inside va's page table, for one hold of s_vm_lock. */
static uintptr_t vm_chunk_end(uintptr_t va, uintptr_t end)
{
    uintptr_t next = (va & ~(uintptr_t)(PT_SPAN - 1)) + PT_SPAN;

    return next < end ? next : end;
}

/* Every page table of [va, end) exists and is the root's. Mutex held. */
static int vm_build_tables(uintptr_t root, uintptr_t va, uintptr_t end)
{
    for (; va < end; va = vm_chunk_end(va, end)) {
        pte_t *slot = vm_pd_slot(root, va);
        uintptr_t frame;

        if (vm_pd_owned(*slot))
            continue;
        frame = pmm_alloc_frame();
        if (!frame)
            return USER_VM_NOMEM;
        memset(pt_walk(frame), 0, VMM_PAGE_SIZE);
        __atomic_store_n(slot, frame | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                               VMM_FLAG_USER | VMM_FLAG_PT_OWNED, __ATOMIC_RELEASE);
    }
    return USER_VM_OK;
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

/* The lowest free place for `span` bytes, on a granule; 0 for none. Mutex
 * held. */
static uintptr_t vm_find(uintptr_t root, const struct vm_space *s, uint64_t span)
{
    uintptr_t at = USER_VM_BASE, next;
    uint32_t i = 0;

    while (at < USER_VM_LIMIT && span <= USER_VM_LIMIT - at) {
        if (i < s->count && s->r[i].base < at + span) {
            next = (s->r[i++].end + USER_VM_GRANULE - 1) & ~(uintptr_t)(USER_VM_GRANULE - 1);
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

static uintptr_t vm_frame_alloc(void)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_vm_fail_after, __ATOMIC_RELAXED) != 0 &&
        __atomic_sub_fetch(&s_vm_fail_after, 1u, __ATOMIC_RELAXED) == 0)
        return 0;
#endif
    return pmm_alloc_frame();
}

static int vm_chain_alloc(uint64_t count, uintptr_t *out)
{
    uintptr_t chain = 0;

    while (count--) {
        uintptr_t frame = vm_frame_alloc();

        if (!frame) {
            vm_chain_free(chain);
            return USER_VM_NOMEM;
        }
        memset(mm_phys_to_hhdm(frame), 0, VMM_PAGE_SIZE);
        *(uintptr_t *)mm_phys_to_hhdm(frame) = chain;
        chain = frame;
    }
    *out = chain;
    return USER_VM_OK;
}

/* Back [base, end) of one region with frames. Mutex held. */
static int vm_commit_held(uintptr_t root, uintptr_t base, uintptr_t end, uint64_t bits)
{
    uintptr_t va, chain = 0;
    uint64_t need = 0, rflags;
    int rc = vm_build_tables(root, base, end);

    if (rc != USER_VM_OK)
        return rc;
    for (va = base; va < end; va += VMM_PAGE_SIZE) {
        pte_t l = vm_read(root, va);

        if (l == 0)
            need++;
        else if (!vm_is_committed(l))
            return USER_VM_CONFLICT;    /* its old frame is not free yet */
    }
    if (vm_chain_alloc(need, &chain) != USER_VM_OK)
        return USER_VM_NOMEM;
    for (va = base; va < end;) {
        uintptr_t stop = vm_chunk_end(va, end);
        pte_t *l = vm_leaf(root, va);

        spin_lock_irqsave(&s_vm_lock, &rflags);
        for (; va < stop; va += VMM_PAGE_SIZE, l++) {
            uintptr_t frame = chain;

            if (*l != 0)
                continue;
            chain = *(uintptr_t *)mm_phys_to_hhdm(frame);
            *(uintptr_t *)mm_phys_to_hhdm(frame) = 0;
            __atomic_store_n(l, frame | bits | VMM_FLAG_PAGE_OWNED, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&s_vm_lock, rflags);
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

int user_vm_reserve(uintptr_t root, uintptr_t *base, uint64_t pages, int commit, uint64_t prot)
{
    uintptr_t at = *base, end;
    struct vm_space *s;
    uint32_t i;
    int rc;

    if (pages > VM_PAGES)
        return at ? USER_VM_RANGE : USER_VM_NOMEM;
    if (!vm_range_ok(root, at ? at : USER_VM_BASE, pages))
        return USER_VM_RANGE;
    s = vm_space_get(root);
    if (!s)
        return USER_VM_NOMEM;
    mutex_lock(&s->lock);
    rc = vm_room(s);
    if (rc == USER_VM_OK && !at) {
        at = vm_find(root, s, pages * VMM_PAGE_SIZE);
        if (!at)
            rc = USER_VM_NOMEM;
    }
    end = at + pages * VMM_PAGE_SIZE;
    if (rc == USER_VM_OK) {
        i = vm_index(s, at);
        if ((i < s->count && s->r[i].base < end) || vm_foreign(root, at, end))
            rc = USER_VM_CONFLICT;
    }
    if (rc == USER_VM_OK) {
        vm_add(s, at, end);
        if (commit)
            rc = vm_commit_held(root, at, end, vm_prot_bits(prot));
        if (rc == USER_VM_OK)
            *base = at;
        else
            vm_cut(s, at, end);
    }
    mutex_unlock(&s->lock);
    return rc;
}

/* Take the frames of [start, end) back. A leaf stays VM_GOING, its frame
 * unusable, until every CPU has dropped the translation. Mutex held. */
static int vm_retire(uintptr_t root, uintptr_t start, uintptr_t end)
{
    uintptr_t va, frame;
    uint64_t rflags;
    pte_t *l;
    int going = 0;

    for (va = start; va < end;) {
        uintptr_t stop = vm_chunk_end(va, end);

        l = vm_leaf(root, va);
        if (!l) {
            va = stop;
            continue;
        }
        spin_lock_irqsave(&s_vm_lock, &rflags);
        for (; va < stop; va += VMM_PAGE_SIZE, l++) {
            if (!(*l & VMM_FLAG_PAGE_OWNED))
                continue;
            going = 1;
            __atomic_store_n(l, (*l & PTE_ADDR_MASK) | VMM_FLAG_PAGE_OWNED | VMM_FLAG_VM_GOING,
                             __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&s_vm_lock, rflags);
    }
    if (!going)
        return USER_VM_OK;
    if (tlb_shootdown(start, (uint32_t)((end - start) / VMM_PAGE_SIZE)) != 0) {
        klog(LOG_ERROR, "vmm", "user_vm: flush of 0x%x not acknowledged -- its frames stay out of use",
             (uint64_t)start);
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

int user_vm_decommit(uintptr_t root, uintptr_t base, uint64_t pages)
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
    rc = vm_region(s, base, end) ? vm_retire(root, base, end) : USER_VM_NOT_OWNED;
    mutex_unlock(&s->lock);
    return rc;
}

int user_vm_release(uintptr_t root, uintptr_t base, uint64_t *pages)
{
    const struct vm_region *r;
    struct vm_space *s;
    uintptr_t end;
    int rc;

    if (!vm_range_ok(root, base, *pages ? *pages : 1))
        return USER_VM_RANGE;
    s = vm_space_find(root);
    if (!s)
        return USER_VM_NOT_OWNED;
    mutex_lock(&s->lock);
    rc = vm_room(s);
    end = base + (*pages ? *pages : 1) * VMM_PAGE_SIZE;
    r = vm_region(s, base, end);
    if (!r || (*pages == 0 && r->base != base)) {
        rc = USER_VM_NOT_OWNED;
    } else if (*pages == 0) {
        end = r->end;
        rc = USER_VM_OK;                /* the whole of it needs no room */
    }
    if (rc == USER_VM_OK)
        rc = vm_retire(root, base, end);
    if (rc == USER_VM_OK) {
        vm_cut(s, base, end);
        *pages = (end - base) / VMM_PAGE_SIZE;
    }
    mutex_unlock(&s->lock);
    return rc;
}

int user_vm_protect(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot, uint64_t *old_prot)
{
    struct vm_space *s;
    uintptr_t va, end;
    uint64_t bits = vm_prot_bits(prot), rflags;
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
    for (va = base; va < end && rc == USER_VM_OK; va += VMM_PAGE_SIZE) {
        if (!vm_is_committed(vm_read(root, va)))
            rc = USER_VM_NOT_COMMITTED;
    }
    if (rc == USER_VM_OK) {
        if (old_prot)
            *old_prot = vm_read(root, base) & USER_VM_PROT_MASK;
        for (va = base; va < end;) {
            uintptr_t stop = vm_chunk_end(va, end);
            pte_t *l = vm_leaf(root, va);

            spin_lock_irqsave(&s_vm_lock, &rflags);
            for (; va < stop; va += VMM_PAGE_SIZE, l++)
                __atomic_store_n(l, (*l & PTE_ADDR_MASK) | VMM_FLAG_PAGE_OWNED | bits, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&s_vm_lock, rflags);
        }
        if (tlb_shootdown(base, (uint32_t)pages) != 0)
            rc = USER_VM_STALE;
    }
    mutex_unlock(&s->lock);
    return rc;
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
    out->committed = state != 0;
    out->prot = state & USER_VM_PROT_MASK;
    while (at < r->end && vm_state(vm_read(root, at)) == state)
        at = state == 0 && !vm_leaf(root, at) ? vm_chunk_end(at, r->end) : at + VMM_PAGE_SIZE;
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

/* Give dst a copy of src's list. A sibling of the forking thread may change
 * the list meanwhile. */
static int vm_fork_list(struct vm_space *src, struct vm_space *dst)
{
    uint64_t rflags;

    for (;;) {
        uint32_t frames = __atomic_load_n(&src->frames, __ATOMIC_RELAXED);
        struct vm_region *r;

        if (!frames)
            return USER_VM_OK;
        r = pmm_alloc_run(frames);
        if (!r)
            return USER_VM_NOMEM;
        spin_lock_irqsave(&s_vm_lock, &rflags);
        if (src->frames == frames) {
            memcpy(r, src->r, src->count * sizeof(*r));
            dst->r = r;
            dst->count = src->count;
            dst->frames = frames;
            r = (struct vm_region *)0;
        }
        spin_unlock_irqrestore(&s_vm_lock, rflags);
        if (!r)
            return USER_VM_OK;
        pmm_free_run(r, frames);
    }
}

/* Copy the committed pages of [va, end). */
static int vm_fork_pages(uintptr_t src, uintptr_t dst, uintptr_t va, uintptr_t end)
{
    uintptr_t frame = 0;
    uint64_t rflags;
    int rc = USER_VM_OK;

    while (va < end) {
        pte_t *from = vm_leaf(src, va), *to, v;

        if (!from) {
            va = vm_chunk_end(va, end);
            continue;
        }
        if (!vm_is_committed(__atomic_load_n(from, __ATOMIC_RELAXED))) {
            va += VMM_PAGE_SIZE;
            continue;
        }
        rc = vm_build_tables(dst, va, va + VMM_PAGE_SIZE);
        if (rc == USER_VM_OK && !frame) {
            frame = vm_frame_alloc();
            if (!frame)
                rc = USER_VM_NOMEM;
        }
        if (rc != USER_VM_OK)
            break;
        to = vm_leaf(dst, va);
        spin_lock_irqsave(&s_vm_lock, &rflags);
        v = *from;
        if (vm_is_committed(v)) {
            memcpy(mm_phys_to_hhdm(frame), mm_phys_to_hhdm(v & PTE_ADDR_MASK), VMM_PAGE_SIZE);
            *to = (v & (VMM_FLAG_USER | USER_VM_PROT_MASK)) | VMM_FLAG_PAGE_OWNED | frame;
            frame = 0;
        }
        spin_unlock_irqrestore(&s_vm_lock, rflags);
        va += VMM_PAGE_SIZE;
    }
    if (frame)
        pmm_free_frame(frame);
    return rc;
}

int user_vm_fork(uintptr_t src, uintptr_t dst)
{
    struct vm_space *from, *to;
    int rc;

    if (!vm_range_ok(src, USER_VM_BASE, 1) || !vm_range_ok(dst, USER_VM_BASE, 1))
        return USER_VM_RANGE;
    from = vm_space_find(src);
    if (!from)
        return USER_VM_OK;
    to = vm_space_get(dst);
    if (!to)
        return USER_VM_NOMEM;
    rc = vm_fork_list(from, to);
    for (uint32_t i = 0; i < to->count && rc == USER_VM_OK; i++)
        rc = vm_fork_pages(src, dst, to->r[i].base, to->r[i].end);
    return rc;
}

int user_vm_release_all(uintptr_t root)
{
    struct vm_space *s = vm_space_find(root);
    int rc = USER_VM_OK;

    if (!s)
        return USER_VM_OK;    /* it never held any */
    mutex_lock(&s->lock);
    while (s->count && rc == USER_VM_OK) {
        uintptr_t base = s->r[s->count - 1u].base, end = s->r[s->count - 1u].end;

        rc = vm_retire(root, base, end);
        if (rc == USER_VM_OK)
            vm_cut(s, base, end);
    }
    mutex_unlock(&s->lock);
    return rc;
}
