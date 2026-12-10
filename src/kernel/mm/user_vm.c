/* ============================================================================
 * user_vm.c -- private virtual memory of one process (user_vm.h)
 *
 * A mutex picked by the root serializes every change of its layout; it is
 * never held while a commit's frames are allocated or zeroed. s_vm_lock covers
 * one page table's worth of leaf writes, so a fork (which may not block) never
 * copies a frame that is on its way back to the PMM. Tables are only added
 * while the root lives.
 * ============================================================================ */

#include "kernel/mm/user_vm.h"
#include "kernel/mm/user_range.h"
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

/* What a leaf keeps from its reservation until it is freed. */
#define VM_KEEP       (VMM_FLAG_VM_START | VMM_FLAG_VM_MADE_P | VMM_FLAG_VM_MADE_W | VMM_FLAG_VM_MADE_NX)

/* The lock of every root that hashes here, and where the last one searched
 * has its first free granule (a lower bound; 0 = not known). */
struct vm_space {
    mutex_t   lock;
    uintptr_t hint_root;
    uintptr_t hint;
};

#define VM_SPACE_BITS 4u
#define VM_SPACE_INIT { .lock = MUTEX_INIT("user_vm") }
static struct vm_space s_vm_spaces[1u << VM_SPACE_BITS] = {
    VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT,
    VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT,
    VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT,
    VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT, VM_SPACE_INIT,
};
static spinlock_t s_vm_lock = SPINLOCK_INIT;

static struct vm_space *vm_space(uintptr_t root)
{
    return &s_vm_spaces[((root >> 12) * 0x9E3779B97F4A7C15ULL) >> (64u - VM_SPACE_BITS)];
}

static struct vm_space *vm_lock(uintptr_t root)
{
    struct vm_space *s = vm_space(root);

    mutex_lock(&s->lock);
    return s;
}

static void vm_unlock(struct vm_space *s)
{
    mutex_unlock(&s->lock);
}

void user_vm_root_gone(uintptr_t root)
{
    uintptr_t was = root;

    (void)__atomic_compare_exchange_n(&vm_space(root)->hint_root, &was, 0, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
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

/* va can be reserved: its leaf is 0, or its page table does not exist yet. */
static int vm_is_free(uintptr_t root, uintptr_t va)
{
    pte_t pde = *vm_pd_slot(root, va);

    return pde == 0 || (vm_pd_owned(pde) && vm_read(root, va) == 0);
}

static int vm_is_committed(pte_t l)
{
    return (l & VMM_FLAG_PAGE_OWNED) && (l & PTE_ADDR_MASK) &&
           ((l & VMM_FLAG_PRESENT) || !(l & VMM_FLAG_VM_GOING));
}

static int vm_is_reserved(pte_t l)
{
    return (l & VMM_FLAG_PAGE_OWNED) && !(l & PTE_ADDR_MASK);
}

static uint64_t vm_prot_bits(uint64_t prot)
{
    if (!cpu_has(CPU_FEATURE_NX))
        prot &= ~VMM_FLAG_NX;
    return (prot & VMM_FLAG_PRESENT) ? (prot & USER_VM_PROT_MASK) | VMM_FLAG_USER : 0;
}

/* The protection an allocation is made with, in its leaves' software bits. */
static uint64_t vm_made_bits(uint64_t prot)
{
    prot = vm_prot_bits(prot);
    return ((prot & VMM_FLAG_PRESENT) ? VMM_FLAG_VM_MADE_P : 0) |
           ((prot & VMM_FLAG_WRITABLE) ? VMM_FLAG_VM_MADE_W : 0) |
           ((prot & VMM_FLAG_NX) ? VMM_FLAG_VM_MADE_NX : 0);
}

static uint64_t vm_made_prot(pte_t l)
{
    return ((l & VMM_FLAG_VM_MADE_P) ? VMM_FLAG_PRESENT : 0) |
           ((l & VMM_FLAG_VM_MADE_W) ? VMM_FLAG_WRITABLE : 0) |
           ((l & VMM_FLAG_VM_MADE_NX) ? VMM_FLAG_NX : 0);
}

/* Pages of [va, end) inside va's page table, for one hold of s_vm_lock. */
static uintptr_t vm_chunk_end(uintptr_t va, uintptr_t end)
{
    uintptr_t next = (va & ~(uintptr_t)(PT_SPAN - 1)) + PT_SPAN;

    return next < end ? next : end;
}

/* Every page table of [va, end) exists and is the root's. Lock held. */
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

/* Lowest run of free pages that starts on a granule. Lock held. */
static uintptr_t vm_find(uintptr_t root, struct vm_space *s, uint64_t pages)
{
    uintptr_t start = s->hint_root == root && s->hint ? s->hint : USER_VM_BASE;
    uintptr_t va = start, first = 0;

    while (va < USER_VM_LIMIT) {
        pte_t pde = *vm_pd_slot(root, va);
        uintptr_t chunk = vm_chunk_end(va, USER_VM_LIMIT);

        if (pde != 0 && !vm_pd_owned(pde)) {
            start = va = chunk;
            continue;
        }
        if (pde == 0) {
            first = first ? first : start;
            va = chunk;
        } else {
            const pte_t *l = pt_walk(pde & PTE_ADDR_MASK);

            while (va < chunk && (va - start) / VMM_PAGE_SIZE < pages) {
                if (l[(va >> 12) & 511u] == 0) {
                    first = first ? first : start;
                    va += VMM_PAGE_SIZE;
                } else {
                    start = va = (va & ~(uintptr_t)(USER_VM_GRANULE - 1)) + USER_VM_GRANULE;
                }
            }
        }
        if ((va - start) / VMM_PAGE_SIZE >= pages)
            break;
    }
    /* Nothing below `first` starts a run; a release moves it back down. */
    s->hint = first ? first : va;
    s->hint_root = root;
    return va > start && (va - start) / VMM_PAGE_SIZE >= pages ? start : 0;
}

/* The highest run. Lock held. */
static uintptr_t vm_find_top(uintptr_t root, uint64_t pages)
{
    uint64_t span = pages * VMM_PAGE_SIZE;
    uintptr_t end = USER_VM_LIMIT;

    while (end - USER_VM_BASE >= span) {
        uintptr_t start = (end - span) & ~(uintptr_t)(USER_VM_GRANULE - 1), va = start + span;

        /* Down from the run's end to its first taken page. */
        while (va > start) {
            uintptr_t chunk = (va - 1) & ~(uintptr_t)(PT_SPAN - 1);

            if (*vm_pd_slot(root, va - 1) == 0)
                va = chunk > start ? chunk : start;
            else if (vm_is_free(root, va - VMM_PAGE_SIZE))
                va -= VMM_PAGE_SIZE;
            else
                break;
        }
        if (va == start)
            return start;
        end = va - VMM_PAGE_SIZE;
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

/* How many pages of [va, end) a commit must back; USER_VM_NOT_OWNED (< 0) when
 * one is not allocated. Lock held. */
static int64_t vm_count_uncommitted(uintptr_t root, uintptr_t va, uintptr_t end)
{
    int64_t need = 0;

    for (; va < end; va += VMM_PAGE_SIZE) {
        pte_t l = vm_read(root, va);

        if (vm_is_reserved(l))
            need++;
        else if (!vm_is_committed(l))
            return USER_VM_NOT_OWNED;
    }
    return need;
}

int user_vm_commit(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot)
{
    struct vm_space *s;
    uintptr_t end, va, chain = 0;
    int64_t need, now;
    uint64_t bits = vm_prot_bits(prot), rflags;

    if (!vm_range_ok(root, base, pages))
        return USER_VM_RANGE;
    end = base + pages * VMM_PAGE_SIZE;

    s = vm_lock(root);
    need = vm_count_uncommitted(root, base, end);
    vm_unlock(s);
    if (need < 0)
        return (int)need;
    if (vm_chain_alloc((uint64_t)need, &chain) != USER_VM_OK)
        return USER_VM_NOMEM;

    /* A sibling thread may have changed the range meanwhile. */
    s = vm_lock(root);
    now = vm_count_uncommitted(root, base, end);
    if (now < 0 || now > need) {
        vm_unlock(s);
        vm_chain_free(chain);
        return now < 0 ? (int)now : USER_VM_CONFLICT;
    }
    for (va = base; va < end;) {
        uintptr_t stop = vm_chunk_end(va, end);
        pte_t *l = vm_leaf(root, va);

        spin_lock_irqsave(&s_vm_lock, &rflags);
        for (; va < stop; va += VMM_PAGE_SIZE, l++) {
            uintptr_t frame = chain;

            if (!vm_is_reserved(*l))
                continue;
            chain = *(uintptr_t *)mm_phys_to_hhdm(frame);
            *(uintptr_t *)mm_phys_to_hhdm(frame) = 0;
            __atomic_store_n(l, frame | bits | VMM_FLAG_PAGE_OWNED | (*l & VM_KEEP),
                             __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&s_vm_lock, rflags);
    }
    vm_unlock(s);
    vm_chain_free(chain);
    return USER_VM_OK;
}

int user_vm_reserve(uintptr_t root, uintptr_t *base, uint64_t pages, int how, uint64_t prot)
{
    uintptr_t at = *base, end, va, chain = 0;
    uint64_t keep = vm_made_bits(prot), bits = vm_prot_bits(prot);
    struct vm_space *s;
    int rc = USER_VM_OK;

    if (pages > VM_PAGES)
        return at ? USER_VM_RANGE : USER_VM_NOMEM;
    if (!vm_range_ok(root, at ? at : USER_VM_BASE, pages))
        return USER_VM_RANGE;
    if ((how & USER_VM_COMMIT) && vm_chain_alloc(pages, &chain) != USER_VM_OK)
        return USER_VM_NOMEM;

    s = vm_lock(root);
    if (!at) {
        at = (how & USER_VM_TOP_DOWN) ? vm_find_top(root, pages) : vm_find(root, s, pages);
        if (!at)
            rc = USER_VM_NOMEM;
    }
    end = at + pages * VMM_PAGE_SIZE;
    for (va = at; rc == USER_VM_OK && va < end; va += VMM_PAGE_SIZE) {
        if (!vm_is_free(root, va))
            rc = USER_VM_CONFLICT;
    }
    if (rc == USER_VM_OK)
        rc = vm_build_tables(root, at, end);
    /* Reserved and committed in one step: no other thread finds the pages
     * taken but not yet backed. */
    for (va = at; rc == USER_VM_OK && va < end; va += VMM_PAGE_SIZE) {
        pte_t l = VMM_FLAG_PAGE_OWNED | keep | (va == at ? VMM_FLAG_VM_START : 0);

        if (chain) {
            uintptr_t frame = chain;

            chain = *(uintptr_t *)mm_phys_to_hhdm(frame);
            *(uintptr_t *)mm_phys_to_hhdm(frame) = 0;
            l |= frame | bits;
        }
        __atomic_store_n(vm_leaf(root, va), l, __ATOMIC_RELEASE);
    }
    vm_unlock(s);
    vm_chain_free(chain);
    if (rc == USER_VM_OK)
        *base = at;
    return rc;
}

/* Take the frames of [va, end) back, leaving each page reserved (`keep`) or
 * free. A leaf stays VM_GOING, its frame unusable, until every CPU has dropped
 * the translation. Lock held. */
static int vm_retire(uintptr_t root, uintptr_t start, uintptr_t end, int keep)
{
    uintptr_t va, frame;
    uint64_t rflags;
    pte_t *l, v;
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
            v = *l;
            if (v & PTE_ADDR_MASK) {
                going = 1;
                __atomic_store_n(l, (v & (PTE_ADDR_MASK | VM_KEEP)) |
                                    VMM_FLAG_PAGE_OWNED | VMM_FLAG_VM_GOING, __ATOMIC_RELEASE);
            } else if (!keep) {
                __atomic_store_n(l, 0, __ATOMIC_RELEASE);
            }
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
            frame = *l & PTE_ADDR_MASK;
            if (!frame)
                continue;
            __atomic_store_n(l, keep ? VMM_FLAG_PAGE_OWNED | (*l & VM_KEEP) : 0, __ATOMIC_RELEASE);
            pmm_free_frame(frame);
        }
    }
    return USER_VM_OK;
}

int user_vm_decommit(uintptr_t root, uintptr_t base, uint64_t pages)
{
    struct vm_space *s;
    uintptr_t va, end;
    int rc = USER_VM_OK;

    if (!vm_range_ok(root, base, pages))
        return USER_VM_RANGE;
    end = base + pages * VMM_PAGE_SIZE;
    s = vm_lock(root);
    for (va = base; va < end && rc == USER_VM_OK; va += VMM_PAGE_SIZE) {
        if (!(vm_read(root, va) & VMM_FLAG_PAGE_OWNED))
            rc = USER_VM_NOT_OWNED;
    }
    if (rc == USER_VM_OK)
        rc = vm_retire(root, base, end, 1);
    vm_unlock(s);
    return rc;
}

/* First page after va's allocation. */
static uintptr_t vm_alloc_end(uintptr_t root, uintptr_t va)
{
    pte_t l;

    do {
        va += VMM_PAGE_SIZE;
        l = va < USER_VM_LIMIT ? vm_read(root, va) : 0;
    } while (l && !(l & VMM_FLAG_VM_START));
    return va;
}

int user_vm_release(uintptr_t root, uintptr_t base, uint64_t *pages)
{
    struct vm_space *s;
    uintptr_t va, end;
    int rc = USER_VM_OK;

    if (!vm_range_ok(root, base, *pages ? *pages : 1))
        return USER_VM_RANGE;
    s = vm_lock(root);
    if (*pages == 0) {
        if (!(vm_read(root, base) & VMM_FLAG_VM_START)) {
            vm_unlock(s);
            return USER_VM_NOT_OWNED;
        }
        *pages = (vm_alloc_end(root, base) - base) / VMM_PAGE_SIZE;
    }
    end = base + *pages * VMM_PAGE_SIZE;
    for (va = base; va < end && rc == USER_VM_OK; va += VMM_PAGE_SIZE) {
        if (!(vm_read(root, va) & VMM_FLAG_PAGE_OWNED))
            rc = USER_VM_NOT_OWNED;
    }
    if (rc == USER_VM_OK) {
        /* What follows the range becomes an allocation of its own. */
        if (end < USER_VM_LIMIT && (vm_read(root, end) & VMM_FLAG_PAGE_OWNED))
            (void)__atomic_fetch_or(vm_leaf(root, end), VMM_FLAG_VM_START, __ATOMIC_ACQ_REL);
        if (s->hint_root == root && base < s->hint)
            s->hint = base & ~(uintptr_t)(USER_VM_GRANULE - 1);
        rc = vm_retire(root, base, end, 0);
    }
    vm_unlock(s);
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
    end = base + pages * VMM_PAGE_SIZE;
    s = vm_lock(root);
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
                __atomic_store_n(l, (*l & (PTE_ADDR_MASK | VM_KEEP)) |
                                    VMM_FLAG_PAGE_OWNED | bits, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&s_vm_lock, rflags);
        }
        if (tlb_shootdown(base, (uint32_t)pages) != 0)
            rc = USER_VM_STALE;
    }
    vm_unlock(s);
    return rc;
}

/* What a query reports of a leaf: pages with equal values form one region. */
static uint64_t vm_state(pte_t l)
{
    if (vm_is_committed(l))
        return VMM_FLAG_PAGE_OWNED | VMM_FLAG_USER | (l & USER_VM_PROT_MASK);
    return l ? VMM_FLAG_PAGE_OWNED : 0;
}

int user_vm_query(uintptr_t root, uintptr_t va, struct user_vm_info *out)
{
    struct vm_space *s;
    uintptr_t at;
    uint64_t state;
    int same = 1;
    pte_t l;

    va &= ~(uintptr_t)(VMM_PAGE_SIZE - 1);
    if (!vm_range_ok(root, va, 1))
        return USER_VM_RANGE;
    s = vm_lock(root);
    l = vm_read(root, va);
    state = vm_state(l);
    out->base = va;
    out->reserved = l != 0;
    out->committed = vm_is_committed(l);
    out->prot = out->committed ? l & USER_VM_PROT_MASK : 0;
    out->alloc_prot = vm_made_prot(l);
    out->alloc_base = 0;
    if (l) {
        for (at = va; !(l & VMM_FLAG_VM_START) && at > USER_VM_BASE;) {
            at -= VMM_PAGE_SIZE;
            l = vm_read(root, at);
        }
        out->alloc_base = at;
    }
    for (at = va + VMM_PAGE_SIZE; at < USER_VM_LIMIT && same;) {
        uintptr_t stop = vm_chunk_end(at, USER_VM_LIMIT);
        const pte_t *p = vm_leaf(root, at);

        if (!p) {                       /* a whole table of free pages */
            if (state != 0)
                break;
            at = stop;
            continue;
        }
        for (; at < stop && same; p++) {
            same = vm_state(*p) == state && !(*p & VMM_FLAG_VM_START);
            at += same ? VMM_PAGE_SIZE : 0;
        }
    }
    out->pages = (at - va) / VMM_PAGE_SIZE;
    vm_unlock(s);
    return USER_VM_OK;
}

int user_vm_fork(uintptr_t src, uintptr_t dst)
{
    uintptr_t va, frame = 0;
    uint64_t rflags;
    int rc = USER_VM_OK;

    if (!vm_range_ok(src, USER_VM_BASE, 1) || !vm_range_ok(dst, USER_VM_BASE, 1))
        return USER_VM_RANGE;
    for (va = USER_VM_BASE; va < USER_VM_LIMIT && rc == USER_VM_OK;) {
        pte_t *from = vm_leaf(src, va), *to, v;

        if (!from) {
            va = vm_chunk_end(va, USER_VM_LIMIT);
            continue;
        }
        if (__atomic_load_n(from, __ATOMIC_RELAXED) == 0) {
            va += VMM_PAGE_SIZE;
            continue;
        }
        rc = vm_build_tables(dst, va, va + VMM_PAGE_SIZE);
        if (rc == USER_VM_OK && !frame && vm_is_committed(__atomic_load_n(from, __ATOMIC_RELAXED))) {
            frame = vm_frame_alloc();
            if (!frame)
                rc = USER_VM_NOMEM;
        }
        if (rc != USER_VM_OK)
            break;
        to = vm_leaf(dst, va);
        spin_lock_irqsave(&s_vm_lock, &rflags);
        v = *from;
        if (vm_is_committed(v) && frame) {
            memcpy(mm_phys_to_hhdm(frame), mm_phys_to_hhdm(v & PTE_ADDR_MASK), VMM_PAGE_SIZE);
            *to = (v & (VMM_FLAG_USER | VM_KEEP | USER_VM_PROT_MASK)) | VMM_FLAG_PAGE_OWNED | frame;
            frame = 0;
            va += VMM_PAGE_SIZE;
        } else if (!vm_is_committed(v)) {
            if (v)
                *to = VMM_FLAG_PAGE_OWNED | (v & VM_KEEP);
            va += VMM_PAGE_SIZE;
        }   /* else it was committed since the look above: go round with a frame */
        spin_unlock_irqrestore(&s_vm_lock, rflags);
    }
    if (frame)
        pmm_free_frame(frame);
    return rc;
}

int user_vm_release_all(uintptr_t root)
{
    struct vm_space *s;
    int rc;

    if (!vm_range_ok(root, USER_VM_BASE, 1))
        return USER_VM_OK;    /* it never held any */
    s = vm_lock(root);
    user_vm_root_gone(root);
    rc = vm_retire(root, USER_VM_BASE, USER_VM_LIMIT, 0);
    vm_unlock(s);
    return rc;
}
