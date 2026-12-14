/* test_user_vm.c -- a process's private virtual memory (user_vm.h): each
 * root's pages are its own, a commit is all or nothing, and what a range loses
 * goes back to the frame allocator. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/tlb.h"
#include "kernel/test/klog_suppress.h"   /* TEST_KLOG_EXPECT */
#include "kernel/mm/user_range.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/swap.h"
#include "kernel/nt/nt_memory.h"         /* MEM_RELEASE */
#include "kernel/nt/ssdt.h"
#include "kernel/nt/zw.h"                /* ssdt_set_previous_mode */
#include "kernel/sched/task.h"
#include "kernel/nt/ntstatus.h"
#include "libc/string.h"

#define UVM_RW (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX)

/* The word at va in the memory `root` maps, or NULL. */
static uint64_t *uvm_word(uintptr_t root, uintptr_t va)
{
    uintptr_t phys;
    uint64_t prot;

    return vmm_user_leaf(root, va, &phys, &prot)
        ? (uint64_t *)mm_phys_to_hhdm(phys & ~(uintptr_t)0xFFF) : (uint64_t *)0;
}

static int uvm_fork(uintptr_t src, uintptr_t dst)
{
    struct vm_space *held = user_vm_hold(src);
    int rc = user_vm_fork(held, dst);

    user_vm_drop(held);
    return rc;
}

static void test_uvm_roots_are_private(void)
{
    uintptr_t a = vmm_create_user_pml4(), b = vmm_create_user_pml4();
    uintptr_t at = 0, same = 0;
    struct user_vm_info info;

    if (!a || !b) {
        TEST_SKIP("no memory for two roots");
        goto out;
    }
    TEST_ASSERT_EQ(user_vm_reserve(a, &at, 3, 1, UVM_RW, 0), USER_VM_OK, "the first process allocates");
    TEST_ASSERT(at >= USER_VM_BASE && at < USER_VM_LIMIT && (at & (USER_VM_GRANULE - 1)) == 0,
                "inside the range, on the granularity");
    TEST_ASSERT(uvm_word(a, at) != (uint64_t *)0, "and its root maps the page");
    TEST_ASSERT(uvm_word(b, at) == (uint64_t *)0, "which the other process does not see");
    TEST_ASSERT(uvm_word(vmm_get_kernel_cr3(), at) == (uint64_t *)0, "nor the kernel root");
    TEST_ASSERT_EQ(user_vm_query(b, at, &info), USER_VM_OK, "the other process can ask");
    TEST_ASSERT_EQ(info.reserved, 0, "and the address is free there");

    same = at;
    TEST_ASSERT_EQ(user_vm_reserve(b, &same, 1, 1, UVM_RW, 0), USER_VM_OK,
                   "so it allocates the same address");
    TEST_ASSERT_EQ((uint64_t)same, (uint64_t)at, "exactly there");
    if (uvm_word(a, at) && uvm_word(b, at)) {
        *uvm_word(a, at) = 0x41u;
        *uvm_word(b, at) = 0x42u;
        TEST_ASSERT_EQ(*uvm_word(a, at), 0x41ULL, "in a frame of its own");
    }
    same = at;
    TEST_ASSERT_EQ(user_vm_reserve(a, &same, 1, 0, UVM_RW, 0), USER_VM_CONFLICT, "a taken page is refused");
    TEST_ASSERT_EQ(user_vm_reserve(vmm_get_kernel_cr3(), &same, 1, 1, UVM_RW, 0), USER_VM_RANGE,
                   "the kernel root never holds a process's memory");
    same = USER_VM_LIMIT - VMM_PAGE_SIZE;
    TEST_ASSERT_EQ(user_vm_reserve(a, &same, 2, 0, UVM_RW, 0), USER_VM_RANGE, "nor an address past the range");
out:
    if (a)
        vmm_destroy_user_pml4(a);
    if (b)
        vmm_destroy_user_pml4(b);
}

static void test_uvm_lifecycle(void)
{
    uintptr_t r = vmm_create_user_pml4(), at = 0, child;
    uint64_t pages = 0, old = 0, dirty = 0;
    struct user_vm_info info;

    if (!r) {
        TEST_SKIP("no memory for a root");
        return;
    }
    TEST_ASSERT_EQ(user_vm_reserve(r, &at, 4, 0, 0, 0), USER_VM_OK, "four pages reserved");
    TEST_ASSERT(uvm_word(r, at) == (uint64_t *)0, "a reservation maps nothing");
    TEST_ASSERT_EQ(user_vm_protect(r, at, 1, UVM_RW, &old), USER_VM_NOT_COMMITTED,
                   "and has no protection to change");

    user_vm_test_fail_after(3);
    TEST_ASSERT_EQ(user_vm_commit(r, at, 4, UVM_RW), USER_VM_NOMEM, "the third frame is refused");
    user_vm_test_fail_after(0);
    for (uint32_t i = 0; i < 4; i++)
        TEST_ASSERT(uvm_word(r, at + i * VMM_PAGE_SIZE) == (uint64_t *)0, "so no page is committed");

    TEST_ASSERT_EQ(user_vm_commit(r, at + VMM_PAGE_SIZE, 2, UVM_RW), USER_VM_OK, "two in the middle commit");
    TEST_ASSERT(user_vm_test_leaf(r, at + VMM_PAGE_SIZE) != (uint64_t *)0, "with a leaf each");
    if (!user_vm_test_leaf(r, at + VMM_PAGE_SIZE)) {    /* nothing to go on with */
        vmm_destroy_user_pml4(r);
        return;
    }
    TEST_ASSERT(uvm_word(r, at + VMM_PAGE_SIZE) && *uvm_word(r, at + VMM_PAGE_SIZE) == 0, "zeroed");
    TEST_ASSERT_EQ(user_vm_query(r, at + VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.pages, 2ULL, "two pages alike");
    TEST_ASSERT_EQ(info.committed, 1, "committed");
    TEST_ASSERT_EQ((uint64_t)info.alloc_base, (uint64_t)at, "in the allocation that starts the range");

    /* Two pages of different protection; the flush is not confirmed. */
    TEST_ASSERT_EQ(user_vm_protect(r, at + 2 * VMM_PAGE_SIZE, 1, 0, &old), USER_VM_OK, "the second shut");
    {
        uint64_t *leaf = user_vm_test_leaf(r, at + VMM_PAGE_SIZE);

        *leaf |= VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY;
        tlb_test_fail_next(3);
        TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 2, VMM_FLAG_PRESENT, &old), USER_VM_STALE,
                       "a change no CPU confirms");
        TEST_ASSERT_EQ(tlb_test_fail_none(), 0u, "nor its undoing, twice");
        TEST_ASSERT_EQ(*leaf & (VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY), VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY,
                       "leaves what the CPU marked");
    }
    TEST_ASSERT_EQ(user_vm_query(r, at + VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.prot, (uint64_t)UVM_RW, "leaves the first as it was");
    TEST_ASSERT_EQ(info.pages, 1ULL, "alone");
    TEST_ASSERT_EQ(user_vm_query(r, at + 2 * VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.prot, 0ULL, "and the second as it was");
    TEST_ASSERT_EQ(user_vm_protect(r, at + 2 * VMM_PAGE_SIZE, 1, UVM_RW, &old), USER_VM_OK, "reopened");
    TEST_ASSERT_EQ(old, 0ULL, "from no access");
    *user_vm_test_leaf(r, at + VMM_PAGE_SIZE) |= VMM_FLAG_DIRTY;
    TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 1, VMM_FLAG_PRESENT, &old), USER_VM_OK, "read-only");
    TEST_ASSERT(*user_vm_test_leaf(r, at + VMM_PAGE_SIZE) & VMM_FLAG_DIRTY, "a change keeps it too");
    TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 1, UVM_RW, &old), USER_VM_OK, "read-write");
    tlb_test_fail_next(1);
    TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 2, UVM_RW, &old), USER_VM_OK,
                   "what they have already needs no flush");
    TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 2, VMM_FLAG_PRESENT, &old), USER_VM_STALE,
                   "so the next change meets the failure");
    (void)tlb_test_fail_none();

    /* A release no CPU confirms leaves every page, for a fork too. */
    if (uvm_word(r, at + VMM_PAGE_SIZE))
        *uvm_word(r, at + VMM_PAGE_SIZE) = 0x5Au;
    pages = 0;
    TEST_KLOG_EXPECT("vmm", "not acknowledged");
    tlb_test_fail_next(1);
    TEST_ASSERT_EQ(user_vm_release(r, at, &pages), USER_VM_STALE, "a release no CPU confirms");
    (void)tlb_test_fail_none();
    TEST_ASSERT_EQ(user_vm_query(r, at + VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.prot, (uint64_t)UVM_RW, "leaves the protection");
    pmm_test_track_begin();
    child = vmm_create_user_pml4();
    TEST_ASSERT(child && uvm_fork(r, child) == USER_VM_OK, "and a fork after it");
    TEST_ASSERT(child && uvm_word(child, at + VMM_PAGE_SIZE) && *uvm_word(child, at + VMM_PAGE_SIZE) == 0x5Au,
                "has the page");
    if (child) {
        vmm_destroy_user_pml4(child);
    }
    {
        uint32_t taken = 0;

        TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1, "which frees every frame the child took");
        TEST_ASSERT(taken >= 2u, "and it took some");
    }

    TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 1, 0, &old), USER_VM_OK, "no access");
    TEST_ASSERT_EQ(old, (uint64_t)UVM_RW, "was read-write");
    TEST_ASSERT(uvm_word(r, at + VMM_PAGE_SIZE) == (uint64_t *)0, "is not reachable");
    TEST_ASSERT_EQ(user_vm_query(r, at + VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.committed, 1, "but still committed");

    pages = 1;
    TEST_ASSERT_EQ(user_vm_decommit(r, at + 2 * VMM_PAGE_SIZE, &pages), USER_VM_OK, "a page decommits");
    TEST_ASSERT_EQ(user_vm_query(r, at + 2 * VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved && !info.committed, 1, "and stays reserved");

    /* A whole allocation decommits; what comes back is zeroed throughout. */
    TEST_ASSERT_EQ(user_vm_commit(r, at, 4, UVM_RW), USER_VM_OK, "all of it commits");
    if (uvm_word(r, at))
        memset(uvm_word(r, at), 0xA5, VMM_PAGE_SIZE);
    pages = 0;
    TEST_ASSERT_EQ(user_vm_decommit(r, at + VMM_PAGE_SIZE, &pages), USER_VM_NOT_OWNED,
                   "size 0 decommits only from the base");
    TEST_ASSERT_EQ(user_vm_decommit(r, at, &pages), USER_VM_OK, "which decommits");
    TEST_ASSERT_EQ(pages, 4ULL, "every page");
    TEST_ASSERT_EQ(user_vm_query(r, at, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved && !info.committed, 1, "and keeps the reservation");
    TEST_ASSERT_EQ(info.pages, 4ULL, "whole");
    TEST_ASSERT_EQ(user_vm_commit(r, at, 4, UVM_RW), USER_VM_OK, "it commits again");
    for (uint32_t i = 0; i < 4u; i++) {
        const uint64_t *w = uvm_word(r, at + i * VMM_PAGE_SIZE);

        for (uint32_t j = 0; j < VMM_PAGE_SIZE / sizeof(uint64_t); j++)
            dirty |= w ? w[j] : 1u;
    }
    TEST_ASSERT_EQ(dirty, 0ULL, "to zeroes");

    pages = 0;
    TEST_ASSERT_EQ(user_vm_release(r, at + VMM_PAGE_SIZE, &pages), USER_VM_NOT_OWNED,
                   "size 0 frees only from the base");
    TEST_ASSERT_EQ(user_vm_release(r, at, &pages), USER_VM_OK, "which frees");
    TEST_ASSERT_EQ(pages, 4ULL, "the whole allocation");
    TEST_ASSERT_EQ(user_vm_query(r, at, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved, 0, "nothing is left of it");
    vmm_destroy_user_pml4(r);
}

/* The leaf of `va`, which is mapped in `root`. */
static pte_t *uvm_leaf(uintptr_t root, uintptr_t va)
{
    pte_t *t = mm_phys_to_hhdm(root);
    int shift;

    for (shift = 39; shift > 12; shift -= 9)
        t = mm_phys_to_hhdm(t[(va >> shift) & 511u] & PTE_ADDR_MASK);
    return &t[(va >> 12) & 511u];
}

/* A fork copies; a destroyed root gives every frame back, pages
 * with no access included. */
static void test_uvm_fork_and_reclaim(void)
{
    uint64_t before = pmm_get_free_frames(), old;
    uintptr_t a = vmm_create_user_pml4(), b = vmm_create_user_pml4(), at = 0;

    if (a && b && user_vm_reserve(a, &at, 64, 1, UVM_RW, 0) == USER_VM_OK && uvm_word(a, at)) {
        uint32_t taken = 0;
        uintptr_t c;
        pte_t *leaf, was;

        *uvm_word(a, at) = 0x77u;
        /* A fork that runs out half way: the child's teardown frees it all. */
        pmm_test_track_begin();
        c = vmm_create_user_pml4();
        user_vm_test_fail_after(10);
        TEST_ASSERT(c && uvm_fork(a, c) == USER_VM_NOMEM, "no frame for a child's page");
        user_vm_test_fail_after(0);
        if (c)
            vmm_destroy_user_pml4(c);
        TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1, "so every frame it took goes back");
        TEST_ASSERT(taken >= 9u, "and it took some");
        TEST_ASSERT_EQ(*uvm_word(a, at), 0x77ULL, "the parent has its own still");

        /* Nor can a child have a page whose content is out on a disk. */
        c = vmm_create_user_pml4();
        leaf = uvm_leaf(a, at + VMM_PAGE_SIZE);
        was = *leaf;
        *leaf = SWAP_ENCODE_PTE(1);
        TEST_ASSERT(c && uvm_fork(a, c) == USER_VM_NOMEM, "a swapped page is not copied");
        *leaf = was;
        if (c)
            vmm_destroy_user_pml4(c);

        TEST_ASSERT_EQ(uvm_fork(a, b), USER_VM_OK, "the child gets the memory");
        TEST_ASSERT(uvm_word(b, at) && *uvm_word(b, at) == 0x77u, "with its contents");
        TEST_ASSERT(uvm_word(b, at) != uvm_word(a, at), "in frames of its own");
        TEST_ASSERT_EQ(user_vm_protect(a, at, 8, 0, &old), USER_VM_OK, "some pages lose all access");
    } else {
        TEST_SKIP("no memory for two roots");
    }
    if (a)
        vmm_destroy_user_pml4(a);
    if (b)
        vmm_destroy_user_pml4(b);
    /* Other threads allocate meanwhile, so a bound rather than an equality:
     * 64 committed pages lost would be far outside it. */
    TEST_ASSERT(pmm_get_free_frames() + 32u >= before, "and every frame came back");
}

/* Where a reservation lands, and what is left of one that loses its middle. */
static void test_uvm_placement(void)
{
    uintptr_t r = vmm_create_user_pml4(), a = 0, b = 0, c = 0, low, big = 0;
    uint32_t taken = 0;
    uint64_t pages = 0;
    struct user_vm_info info;

    if (!r) {
        TEST_SKIP("no memory for a root");
        return;
    }
    TEST_ASSERT_EQ(user_vm_reserve(r, &a, 1, 0, 0, 0), USER_VM_OK, "one");
    TEST_ASSERT_EQ(user_vm_reserve(r, &b, 1, 0, 0, 0), USER_VM_OK, "two");
    TEST_ASSERT_EQ(user_vm_reserve(r, &c, 17, 0, 0, 0), USER_VM_OK, "three");
    low = a;
    TEST_ASSERT(low >= USER_VM_BASE && low < b, "the first is lowest");
    TEST_ASSERT_EQ((uint64_t)c, (uint64_t)(a + 2 * USER_VM_GRANULE), "in order");
    TEST_ASSERT_EQ(user_vm_release(r, a, &pages), USER_VM_OK, "the first goes");
    TEST_ASSERT_EQ(user_vm_query(r, a, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.pages, (uint64_t)(USER_VM_GRANULE / VMM_PAGE_SIZE), "free up to the second");
    a = 0;
    TEST_ASSERT_EQ(user_vm_reserve(r, &a, 17, 0, 0, 0), USER_VM_OK, "one too large for the gap");
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)(c + 2 * USER_VM_GRANULE), "goes after the last");
    a = 0;
    TEST_ASSERT_EQ(user_vm_reserve(r, &a, 1, 0, 0, 0), USER_VM_OK, "one that fits");
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)low, "takes the gap");

    /* 24 pages across two page tables that are not there yet. */
    big = ((USER_VM_BASE + 0x8000000ULL) & ~0x1FFFFFULL) - USER_VM_GRANULE;
    user_vm_test_fail_after(26);
    pmm_test_track_begin();
    TEST_ASSERT_EQ(user_vm_reserve(r, &big, 24, 1, UVM_RW, 0), USER_VM_NOMEM, "no frame for a commit");
    TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1, "so every frame it took goes back, page tables' too");
    TEST_ASSERT(taken >= 24u, "and it took them");
    user_vm_test_fail_after(0);
    TEST_ASSERT_EQ(user_vm_reserve(r, &big, 24, 1, UVM_RW, 0), USER_VM_OK, "so nothing was reserved either");

    pages = 1;
    TEST_ASSERT_EQ(user_vm_release(r, c + 4 * VMM_PAGE_SIZE, &pages), USER_VM_OK, "a page out of the middle");
    TEST_ASSERT_EQ(user_vm_query(r, c, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.pages, 4ULL, "what precedes it ends there");
    TEST_ASSERT_EQ(user_vm_query(r, c + 5 * VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ((uint64_t)info.alloc_base, (uint64_t)(c + 5 * VMM_PAGE_SIZE), "what follows starts its own");
    TEST_ASSERT_EQ(info.pages, 12ULL, "to the old end");
    TEST_ASSERT_EQ(user_vm_commit(r, c + 3 * VMM_PAGE_SIZE, 3, UVM_RW), USER_VM_NOT_OWNED,
                   "nothing commits across the hole");
    vmm_destroy_user_pml4(r);
}

/* The list outgrows its first frame. */
static void test_uvm_many_allocations(void)
{
    uintptr_t r = vmm_create_user_pml4(), f = vmm_create_user_pml4(), at, first = 0;
    struct user_vm_info info;
    uint64_t pages;
    uint32_t i, bad = 0;

    if (!r || !f) {
        TEST_SKIP("no memory for two roots");
        goto out;
    }
    for (i = 0; i < 600; i++) {
        at = 0;
        if (user_vm_reserve(r, &at, 1, 0, 0, 0) != USER_VM_OK || (i && at != first + i * USER_VM_GRANULE))
            bad++;
        first = i ? first : at;
    }
    TEST_ASSERT_EQ(bad, 0u, "600 allocations, one after another");
    TEST_ASSERT_EQ(uvm_fork(r, f), USER_VM_OK, "a fork takes them all");
    TEST_ASSERT_EQ(user_vm_query(f, first + 599 * USER_VM_GRANULE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved, 1, "the last one too");
    for (i = 0; i < 600; i += 2) {
        pages = 0;
        if (user_vm_release(r, first + i * USER_VM_GRANULE, &pages) != USER_VM_OK)
            bad++;
    }
    for (i = 0; i < 600; i++) {
        if (user_vm_query(r, first + i * USER_VM_GRANULE, &info) != USER_VM_OK || info.reserved != (int)(i & 1u))
            bad++;
    }
    TEST_ASSERT_EQ(bad, 0u, "every second one is freed");
out:
    if (r)
        vmm_destroy_user_pml4(r);
    if (f)
        vmm_destroy_user_pml4(f);
}

/* With the list at its longest, what adds nothing to it can still be freed. */
static void test_uvm_full(void)
{
    uintptr_t r = vmm_create_user_pml4(), at = 0, first = 0;
    uint64_t pages, n = 0, i;
    int rc = USER_VM_OK;

    if (!r) {
        TEST_SKIP("no memory for a root");
        return;
    }
    while (n < 5000u && user_vm_reserve(r, &at, 16, 0, 0, 0) == USER_VM_OK) {
        first = first ? first : at;
        at = 0;
        n++;
    }
    TEST_ASSERT_EQ(n, 5000ULL, "5000 allocations");
    for (i = 0; i < n && rc == USER_VM_OK; i++) {
        pages = 1;
        rc = user_vm_release(r, first + i * USER_VM_GRANULE + 8 * VMM_PAGE_SIZE, &pages);
    }
    TEST_ASSERT_EQ(rc, USER_VM_NOMEM, "holes in their middles fill the list");
    pages = 16;
    TEST_ASSERT_EQ(user_vm_release(r, first + (n - 1) * USER_VM_GRANULE, &pages), USER_VM_OK,
                   "a whole one still goes by its size");
    vmm_destroy_user_pml4(r);
}

#define UVM_CHURN_PAGES 600u
#define UVM_CHURN_AT    (USER_VM_BASE + 0x1000000ULL)
static volatile uint32_t s_uvm_churn_stop;
static uint32_t s_uvm_churned;

static void uvm_churn(void *arg)
{
    uintptr_t root = (uintptr_t)arg;

    while (!s_uvm_churn_stop) {
        uintptr_t at = UVM_CHURN_AT;
        uint64_t pages = 0;

        if (user_vm_reserve(root, &at, UVM_CHURN_PAGES, 1, UVM_RW, 0) == USER_VM_OK &&
            user_vm_release(root, at, &pages) == USER_VM_OK)
            __atomic_fetch_add(&s_uvm_churned, 1u, __ATOMIC_RELAXED);
        yield();
    }
    thread_exit(0);
}

/* A fork sees a sibling's allocation whole or not at all. */
static void test_uvm_fork_is_one_moment(void)
{
    uintptr_t r = vmm_create_user_pml4(), keep = UVM_CHURN_AT + 0x1000000ULL;
    struct user_vm_info info;
    uint32_t i, torn = 0;
    int tid;

    if (!r || user_vm_reserve(r, &keep, 1, 0, 0, 0) != USER_VM_OK) {
        TEST_SKIP("no memory for a root");
        goto out;
    }
    s_uvm_churn_stop = 0;
    s_uvm_churned = 0;
    tid = kthread_create(uvm_churn, (void *)r, 0);
    TEST_ASSERT(tid >= 0, "a sibling thread");
    for (i = 0; i < 40u && tid >= 0; i++) {
        uintptr_t f = vmm_create_user_pml4();

        yield();
        if (!f)
            break;
        if (uvm_fork(r, f) != USER_VM_OK || user_vm_query(f, UVM_CHURN_AT, &info) != USER_VM_OK ||
            (info.reserved && (!info.committed || info.pages != UVM_CHURN_PAGES)))
            torn++;
        vmm_destroy_user_pml4(f);
    }
    s_uvm_churn_stop = 1;
    if (tid >= 0)
        thread_join((uint32_t)tid);
    TEST_ASSERT_EQ(torn, 0u, "never part of one");
    TEST_ASSERT(s_uvm_churned != 0, "while it allocated");
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

/* A child of a process with a full list, not a power of two long, may go on
 * allocating; and a request a hole is too small for leaves the hole usable. */
static void test_uvm_list_and_hole(void)
{
    uintptr_t r = vmm_create_user_pml4(), c = vmm_create_user_pml4(), at, hole;
    const uint32_t full = user_vm_test_capacity(17u);
    uint64_t one = 1;
    uint32_t i;

    if (!r || !c) {
        TEST_SKIP("no memory for two roots");
        goto out;
    }
    for (i = 0; i < full; i++) {
        at = 0;
        if (user_vm_reserve(r, &at, 1, 0, UVM_RW, 0) != USER_VM_OK)
            break;
    }
    TEST_ASSERT_EQ(i, full, "seventeen frames of regions");
    TEST_ASSERT_EQ(uvm_fork(r, c), USER_VM_OK, "are forked");
    at = 0;
    TEST_ASSERT_EQ(user_vm_reserve(c, &at, 1, 0, UVM_RW, 0), USER_VM_OK, "and the child reserves one more");

    vmm_destroy_user_pml4(c);
    c = vmm_create_user_pml4();
    if (!c)
        goto out;
    hole = 0;
    TEST_ASSERT_EQ(user_vm_reserve(c, &hole, 2, 0, UVM_RW, 0), USER_VM_OK, "two pages");
    TEST_ASSERT_EQ(user_vm_release(c, hole, &one), USER_VM_OK, "the first goes");
    at = 0;
    TEST_ASSERT_EQ(user_vm_reserve(c, &at, 2, 0, UVM_RW, 0), USER_VM_OK, "two more do not fit there");
    TEST_ASSERT(at != hole, "so they go elsewhere");
    at = 0;
    TEST_ASSERT_EQ(user_vm_reserve(c, &at, 1, 0, UVM_RW, 0), USER_VM_OK, "one page");
    TEST_ASSERT_EQ((uint64_t)at, (uint64_t)hole, "goes in the hole");
out:
    if (r)
        vmm_destroy_user_pml4(r);
    if (c)
        vmm_destroy_user_pml4(c);
}

/* The system-call surface refuses what it cannot do instead of doing half. */
static void test_uvm_syscall_refusals(void)
{
    uint64_t base = 0, size = 0x1000;

#define UVM_ALLOC(type, prot) \
    ssdt_dispatch(0x0050u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, 0, (uint64_t)(uintptr_t)&size, (type), (prot))
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x05u), STATUS_INVALID_PAGE_PROTECTION, "two protections at once");
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x104u), STATUS_INVALID_PAGE_PROTECTION, "a guard page is not offered");
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x204u), STATUS_INVALID_PAGE_PROTECTION, "nor uncached memory");
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x401u), STATUS_INVALID_PAGE_PROTECTION, "nor write-combined");
    TEST_ASSERT_EQ(UVM_ALLOC(0x0u, 0x04u), STATUS_INVALID_PARAMETER, "neither reserve nor commit");
    TEST_ASSERT_EQ(UVM_ALLOC(0x40003000u, 0x04u), STATUS_INVALID_PARAMETER, "an unknown allocation type");
    size = 0;
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x04u), STATUS_INVALID_PARAMETER, "no bytes");
    size = 0x1000;
    base = 0x1000;
    TEST_ASSERT_EQ(UVM_ALLOC(0x2000u, 0x04u), STATUS_INVALID_PARAMETER, "an address that rounds to NULL");
    base = 0;
    TEST_ASSERT_EQ(ssdt_dispatch(0x0050u, 0x7FFFu, (uint64_t)(uintptr_t)&base, 0, (uint64_t)(uintptr_t)&size,
                                 0x3000u, 0x04u), STATUS_NOT_SUPPORTED, "another process's memory");
    TEST_ASSERT_EQ(ssdt_dispatch(0x0050u, task_current()->pid, (uint64_t)(uintptr_t)&base, 0,
                                 (uint64_t)(uintptr_t)&size, 0x3000u, 0x04u), STATUS_NOT_SUPPORTED,
                   "nor is a process id a handle");
    TEST_ASSERT_EQ(ssdt_dispatch(0x0051u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, (uint64_t)(uintptr_t)&size,
                                 0xC000u, 0, 0), STATUS_INVALID_PARAMETER, "release and decommit at once");
    TEST_ASSERT_EQ(ssdt_dispatch(0x0052u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, (uint64_t)(uintptr_t)&size,
                                 0x02u, 0, 0), STATUS_ACCESS_VIOLATION, "nowhere to report the old protection");
#undef UVM_ALLOC
}

static NTSTATUS uvm_user_call(uint32_t number, uint64_t base_ptr, uint64_t size_ptr, uint64_t a4, uint64_t a5)
{
    uint32_t mode = ssdt_previous_mode();
    NTSTATUS st;

    ssdt_set_previous_mode(SSDT_USER_MODE);
    st = ssdt_dispatch(number, (uint64_t)-1, base_ptr, size_ptr, a4, a5, 0);
    ssdt_set_previous_mode(mode);
    return st;
}

/* A result that cannot be written is found before the call does anything, and
 * the look leaves the caller's word as it is. This task has no memory of its
 * own, so a call that gets past the look answers STATUS_INVALID_PARAMETER. */
static void test_uvm_results_are_probed(void)
{
    uintptr_t r = vmm_create_user_pml4(), at = 0, rw, ro;
    uint64_t old, home;
    NTSTATUS st_ro = 0, st_rw = 0, st_old = 0, st_query = 0;
    uint32_t mode;

    if (!r || user_vm_reserve(r, &at, 2, 1, UVM_RW, 0) != USER_VM_OK || !uvm_word(r, at)) {
        TEST_SKIP("no memory for a root");
        goto out;
    }
    rw = at;
    ro = at + VMM_PAGE_SIZE;
    uvm_word(r, rw)[0] = at;
    uvm_word(r, rw)[1] = VMM_PAGE_SIZE;
    uvm_word(r, ro)[0] = VMM_PAGE_SIZE;
    TEST_ASSERT_EQ(user_vm_protect(r, ro, 1, VMM_FLAG_PRESENT | VMM_FLAG_NX, &old), USER_VM_OK, "one page read-only");

    /* Run on the root, so that the pages really are what they are mapped as. */
    __asm__ volatile("mov %%cr3, %0" : "=r"(home));
    sched_set_root_override(r);
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint64_t)r) : "memory");
    st_ro = uvm_user_call(0x0051u, rw, ro, MEM_RELEASE, 0);
    st_rw = uvm_user_call(0x0051u, rw, rw + 8, MEM_RELEASE, 0);
    st_old = uvm_user_call(0x0052u, rw, rw + 8, 0x02u, ro);
    mode = ssdt_previous_mode();
    ssdt_set_previous_mode(SSDT_USER_MODE);
    st_query = ssdt_dispatch(0x0053u, (uint64_t)-1, rw, MemoryBasicInformation, rw,
                             sizeof(MEMORY_BASIC_INFORMATION), ro);
    ssdt_set_previous_mode(mode);
    sched_set_root_override(0);
    __asm__ volatile("mov %0, %%cr3" : : "r"(home) : "memory");

    TEST_ASSERT_EQ(st_ro, STATUS_ACCESS_VIOLATION, "a size that can be read but not written");
    TEST_ASSERT_EQ(st_old, STATUS_ACCESS_VIOLATION, "an old protection that cannot be written");
    TEST_ASSERT_EQ(st_query, STATUS_ACCESS_VIOLATION, "a query's length that cannot be written");
    TEST_ASSERT_EQ(st_rw, STATUS_INVALID_PARAMETER, "two that can be written get past it");
    TEST_ASSERT_EQ(uvm_word(r, rw)[0], (uint64_t)at, "the base is undisturbed");
    TEST_ASSERT_EQ(uvm_word(r, rw)[1], VMM_PAGE_SIZE, "and the size");
    TEST_ASSERT(uvm_word(r, ro) && uvm_word(r, ro)[0] == VMM_PAGE_SIZE, "and the pages are still there");
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

/* A size of 0 is the whole allocation, and a call may free the page it reports
 * into: the report is lost, the memory is not. */
static void test_uvm_frees_through_the_call(void)
{
    uintptr_t r = vmm_create_user_pml4(), words = 0, at = 0;
    struct user_vm_info info;
    NTSTATUS st_dec, st_rel;
    uint64_t home, got_base = 0, got_size = 0;

    if (!r || user_vm_reserve(r, &words, 1, 1, UVM_RW, 0) != USER_VM_OK ||
        user_vm_reserve(r, &at, 4, 1, UVM_RW, 0) != USER_VM_OK || !uvm_word(r, words)) {
        TEST_SKIP("no memory for a root");
        goto out;
    }
    uvm_word(r, words)[0] = at;
    uvm_word(r, words)[1] = 0;
    uvm_word(r, words)[2] = words;
    uvm_word(r, words)[3] = 0;

    __asm__ volatile("mov %%cr3, %0" : "=r"(home));
    sched_set_root_override(r);
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint64_t)r) : "memory");
    nt_vm_test_root(r);
    st_dec = uvm_user_call(0x0051u, words, words + 8, MEM_DECOMMIT, 0);
    got_base = uvm_word(r, words)[0];
    got_size = uvm_word(r, words)[1];
    st_rel = uvm_user_call(0x0051u, words + 16, words + 24, MEM_RELEASE, 0);
    nt_vm_test_root(0);
    sched_set_root_override(0);
    __asm__ volatile("mov %0, %%cr3" : : "r"(home) : "memory");

    TEST_ASSERT_EQ(st_dec, STATUS_SUCCESS, "size 0 decommits");
    TEST_ASSERT_EQ(got_base, (uint64_t)at, "from the base");
    TEST_ASSERT_EQ(got_size, 4ULL * VMM_PAGE_SIZE, "every page, and says so");
    TEST_ASSERT_EQ(user_vm_query(r, at, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved && !info.committed && info.pages == 4u, 1, "which stay reserved");
    TEST_ASSERT_EQ(st_rel, STATUS_SUCCESS, "the page of results can go");
    TEST_ASSERT_EQ(user_vm_query(r, words, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved, 0, "and is gone");
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

static int uvm_tell(void *ctx, uint64_t old_prot)
{
    ((uint64_t *)ctx)[0]++;
    ((uint64_t *)ctx)[1] = old_prot;
    return ((uint64_t *)ctx)[2] ? -1 : 0;
}

/* The old protection is told before the change, and a caller that cannot be
 * told stops it. */
static void test_uvm_protect_tells(void)
{
    uintptr_t r = vmm_create_user_pml4(), at = 0;
    uint64_t told[3] = {0}, old = 0;

    if (!r || user_vm_reserve(r, &at, 2, 0, 0, 0) != USER_VM_OK ||
        user_vm_commit(r, at, 1, UVM_RW) != USER_VM_OK) {
        TEST_SKIP("no memory for a root");
        goto out;
    }
    TEST_ASSERT_EQ(user_vm_protect_tell(r, at, 2, VMM_FLAG_PRESENT | VMM_FLAG_NX, uvm_tell, told),
                   USER_VM_NOT_COMMITTED,
                   "a range with a hole is refused");
    TEST_ASSERT_EQ(told[0], 0, "and nothing is told");
    told[2] = 1;
    TEST_ASSERT_EQ(user_vm_protect_tell(r, at, 1, VMM_FLAG_PRESENT | VMM_FLAG_NX, uvm_tell, told), USER_VM_UNTOLD,
                   "a caller that cannot be told");
    TEST_ASSERT_EQ(user_vm_protect(r, at, 1, UVM_RW, &old), USER_VM_OK, "leaves the page");
    TEST_ASSERT_EQ(old, told[1], "as it was told it is");
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

/* One native memory call on root, from kernel mode. */
static NTSTATUS uvm_nt(uintptr_t root, uint32_t number, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                       uint64_t a6)
{
    uint32_t mode = ssdt_previous_mode();
    NTSTATUS st;

    nt_vm_test_root(root);
    ssdt_set_previous_mode(SSDT_KERNEL_MODE);
    st = ssdt_dispatch(number, (uint64_t)-1, a2, a3, a4, a5, a6);
    ssdt_set_previous_mode(mode);
    nt_vm_test_root(0);
    return st;
}

/* NtAllocateVirtualMemory of `pages` with `type` and `protect`; 0 when refused. */
static uintptr_t uvm_nt_alloc(uintptr_t root, uint64_t pages, uint32_t type, uint32_t protect)
{
    uint64_t base = 0, size = pages * VMM_PAGE_SIZE;

    return uvm_nt(root, 0x0050u, (uint64_t)(uintptr_t)&base, 0, (uint64_t)(uintptr_t)&size, type,
                  protect) == STATUS_SUCCESS ? (uintptr_t)base : 0;
}

/* NtQueryVirtualMemory of va. */
static NTSTATUS uvm_nt_query(uintptr_t root, uintptr_t va, MEMORY_BASIC_INFORMATION *mbi)
{
    memset(mbi, 0, sizeof(*mbi));
    return uvm_nt(root, 0x0053u, va, MemoryBasicInformation, (uint64_t)(uintptr_t)mbi, sizeof(*mbi), 0);
}

/* AllocationProtect is the protection the allocation was asked for with, as
 * asked: a later change of the pages changes Protect, not it; PAGE_NOACCESS and
 * PAGE_EXECUTE come back as themselves, before a commit too; a fork keeps it. */
static void test_uvm_allocation_protect_kept(void)
{
    uintptr_t r = vmm_create_user_pml4(), child = vmm_create_user_pml4(), rw = 0, na = 0, x = 0;
    uint64_t base, size = VMM_PAGE_SIZE, old = 0;
    struct user_vm_info info;
    MEMORY_BASIC_INFORMATION mbi;

    if (r && child) {
        rw = uvm_nt_alloc(r, 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        na = uvm_nt_alloc(r, 1, MEM_RESERVE, PAGE_NOACCESS);
        x = uvm_nt_alloc(r, 1, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE);
    }
    if (!rw || !na || !x) {
        TEST_SKIP("no memory for the allocations");
        goto out;
    }
    base = rw;
    TEST_ASSERT_EQ(uvm_nt(r, 0x0052u, (uint64_t)(uintptr_t)&base, (uint64_t)(uintptr_t)&size, PAGE_READONLY,
                          (uint64_t)(uintptr_t)&old, 0), STATUS_SUCCESS, "a read-write page made read-only");
    TEST_ASSERT_EQ(uvm_nt_query(r, rw, &mbi), STATUS_SUCCESS, "and asked about");
    TEST_ASSERT_EQ(mbi.Protect, PAGE_READONLY, "Protect is the protection now");
    TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_READWRITE, "AllocationProtect is the one it was made with");

    TEST_ASSERT_EQ(uvm_nt_query(r, na, &mbi), STATUS_SUCCESS, "a PAGE_NOACCESS reservation");
    TEST_ASSERT_EQ(mbi.State, MEM_RESERVED, "is reserved");
    TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_NOACCESS, "and says PAGE_NOACCESS before a commit");
    base = na;
    size = VMM_PAGE_SIZE;
    TEST_ASSERT_EQ(uvm_nt(r, 0x0050u, (uint64_t)(uintptr_t)&base, 0, (uint64_t)(uintptr_t)&size, MEM_COMMIT,
                          PAGE_READWRITE), STATUS_SUCCESS, "committed read-write");
    TEST_ASSERT_EQ(uvm_nt_query(r, na, &mbi), STATUS_SUCCESS, "asked again");
    TEST_ASSERT_EQ(mbi.Protect, PAGE_READWRITE, "it is read-write");
    TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_NOACCESS, "and was made PAGE_NOACCESS");

    TEST_ASSERT_EQ(uvm_nt_query(r, x, &mbi), STATUS_SUCCESS, "a PAGE_EXECUTE allocation");
    TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_EXECUTE, "says PAGE_EXECUTE, not PAGE_EXECUTE_READ");

    TEST_ASSERT_EQ(uvm_fork(r, child), USER_VM_OK, "the process forks");
    TEST_ASSERT_EQ(user_vm_query(child, rw, &info), USER_VM_OK, "the child asks");
    TEST_ASSERT_EQ(info.alloc_protect, PAGE_READWRITE, "and its copy keeps it");
out:
    if (child)
        vmm_destroy_user_pml4(child);
    if (r)
        vmm_destroy_user_pml4(r);
}

/* A user fault is a stack overflow exactly in the page below the faulting
 * thread's stack: a secondary thread's own, else the main stack's. */
static void test_uvm_stack_guard_classified(void)
{
    const uintptr_t main_stack = 0x8FC000ULL, own = 0x30000000ULL;

    TEST_ASSERT(pf_hits_user_stack_guard(0, main_stack, main_stack - 1), "main: last byte of the guard");
    TEST_ASSERT(pf_hits_user_stack_guard(0, main_stack, main_stack - VMM_PAGE_SIZE), "main: first byte");
    TEST_ASSERT(!pf_hits_user_stack_guard(0, main_stack, main_stack), "main: the stack itself is not");
    TEST_ASSERT(!pf_hits_user_stack_guard(0, main_stack, main_stack - VMM_PAGE_SIZE - 1), "main: below the guard");
    TEST_ASSERT(pf_hits_user_stack_guard(own, main_stack, own - 8), "secondary: its own guard");
    TEST_ASSERT(pf_hits_user_stack_guard(own, main_stack, own - 1), "secondary: last byte of its guard");
    TEST_ASSERT(pf_hits_user_stack_guard(own, main_stack, own - VMM_PAGE_SIZE), "secondary: first byte");
    TEST_ASSERT(!pf_hits_user_stack_guard(own, main_stack, own - VMM_PAGE_SIZE - 1), "secondary: below its guard");
    TEST_ASSERT(!pf_hits_user_stack_guard(own, main_stack, main_stack - 8), "secondary: not the main guard");
    TEST_ASSERT(!pf_hits_user_stack_guard(own, main_stack, own), "secondary: its stack is not");
    TEST_ASSERT(!pf_hits_user_stack_guard(0, 0, 0x10), "no stack: nothing is a guard");
}

/* A free extent outside the private window is reported whole: up to the next
 * used leaf, past empty tables, and never across the window or the user end. */
static void test_uvm_free_extent_whole(void)
{
    const uintptr_t far = 0x100000000000ULL, below = 0x10000000ULL;
    uintptr_t r = vmm_create_user_pml4(), frame = 0;
    MEMORY_BASIC_INFORMATION mbi;

    if (!r || !(frame = pmm_alloc_frame())) {
        TEST_SKIP("no memory for a root");
        goto out;
    }
    if (vmm_map_user_page(r, far + 0x200000ULL + 3 * VMM_PAGE_SIZE, frame) != 0) {
        pmm_free_frame(frame);
        TEST_SKIP("no memory for tables");
        goto out;
    }
    TEST_ASSERT_EQ(uvm_nt_query(r, far, &mbi), STATUS_SUCCESS, "query of a free page far up");
    TEST_ASSERT_EQ(mbi.State, MEM_FREE, "it is free");
    TEST_ASSERT_EQ(mbi.RegionSize, 0x200000ULL + 3 * VMM_PAGE_SIZE, "the extent runs to the mapped page");
    TEST_ASSERT_EQ(uvm_nt_query(r, far + 0x200000ULL + 4 * VMM_PAGE_SIZE, &mbi), STATUS_SUCCESS, "past it");
    TEST_ASSERT_EQ(mbi.BaseAddress + mbi.RegionSize, MM_USER_END, "the last extent runs to the user end");
    TEST_ASSERT_EQ(uvm_nt_query(r, below, &mbi), STATUS_SUCCESS, "below the window");
    TEST_ASSERT(mbi.RegionSize > VMM_PAGE_SIZE && mbi.BaseAddress + mbi.RegionSize <= USER_VM_BASE,
                "a free extent below the window stops at it");
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

/* A protection change over a large range rewrites only the leaves whose
 * protection differs: a mark in a bit the change would not keep survives on the
 * others, and the one that differed is changed. */
static void test_uvm_protect_touches_only_what_differs(void)
{
    uintptr_t r = vmm_create_user_pml4(), at = 0;
    const uint64_t mark = 1ULL << 58;
    uint64_t old = 0, *l0, *l10, *l63;

    if (!r || user_vm_reserve(r, &at, 64, 1, UVM_RW, 0) != USER_VM_OK) {
        TEST_SKIP("no memory for a root");
        goto out;
    }
    TEST_ASSERT_EQ(user_vm_protect(r, at + 10 * VMM_PAGE_SIZE, 1, VMM_FLAG_PRESENT | VMM_FLAG_NX, &old), USER_VM_OK,
                   "one page made read-only");
    l0 = user_vm_test_leaf(r, at);
    l10 = user_vm_test_leaf(r, at + 10 * VMM_PAGE_SIZE);
    l63 = user_vm_test_leaf(r, at + 63 * VMM_PAGE_SIZE);
    if (!l0 || !l10 || !l63) {
        TEST_SKIP("no leaves");
        goto out;
    }
    *l0 |= mark;
    *l63 |= mark;
    TEST_ASSERT_EQ(user_vm_protect(r, at, 64, UVM_RW, &old), USER_VM_OK, "all 64 made read-write");
    TEST_ASSERT((*l10 & VMM_FLAG_WRITABLE) != 0, "the one that differed is writable again");
    TEST_ASSERT_EQ(*l10 & (0x1FULL << 52), 0, "and keeps no old protection");
    TEST_ASSERT((*l0 & mark) && (*l63 & mark), "the leaves that did not differ were not rewritten");
    *l0 &= ~mark;
    *l63 &= ~mark;
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

/* A change no CPU confirms over a span whose ends differ and whose middle,
 * a whole page-table chunk included, does not: the ends go back to what they
 * were, the middle is never touched, and no rollback mark is left anywhere. */
static void test_uvm_protect_rollback_spares_unchanged(void)
{
    const uint64_t pages = 1100, mark = 1ULL << 58;
    uintptr_t r = vmm_create_user_pml4(), at = 0;
    uint64_t old = 0, *lo, *hi, *in1, *mid;
    uint64_t i;
    int stray = 0;

    if (!r || user_vm_reserve(r, &at, pages, 1, UVM_RW, 0) != USER_VM_OK) {
        TEST_SKIP("no memory for 1100 pages");
        goto out;
    }
    TEST_ASSERT_EQ(user_vm_protect(r, at, 1, VMM_FLAG_PRESENT | VMM_FLAG_NX, &old), USER_VM_OK,
                   "first page read-only");
    TEST_ASSERT_EQ(user_vm_protect(r, at + (pages - 1) * VMM_PAGE_SIZE, 1, VMM_FLAG_PRESENT | VMM_FLAG_NX, &old),
                   USER_VM_OK, "last page read-only");
    lo = user_vm_test_leaf(r, at);
    hi = user_vm_test_leaf(r, at + (pages - 1) * VMM_PAGE_SIZE);
    in1 = user_vm_test_leaf(r, at + VMM_PAGE_SIZE);
    mid = user_vm_test_leaf(r, at + 550 * VMM_PAGE_SIZE);
    if (!lo || !hi || !in1 || !mid) {
        TEST_SKIP("no leaves");
        goto out;
    }
    *in1 |= mark;
    *mid |= mark;
    tlb_test_fail_next(1);
    TEST_ASSERT_EQ(user_vm_protect(r, at, pages, UVM_RW, &old), USER_VM_STALE, "a change no CPU confirms");
    (void)tlb_test_fail_none();
    TEST_ASSERT((*lo & VMM_FLAG_WRITABLE) == 0 && (*hi & VMM_FLAG_WRITABLE) == 0, "both ends read-only again");
    TEST_ASSERT((*in1 & mark) && (*mid & mark), "the unchanged leaves were not rewritten");
    for (i = 0; i < pages; i++) {
        uint64_t *l = user_vm_test_leaf(r, at + i * VMM_PAGE_SIZE);

        if (!l || (*l & (0x1FULL << 52)))
            stray++;
    }
    TEST_ASSERT_EQ(stray, 0, "no leaf keeps a rollback mark");
    *in1 &= ~mark;
    *mid &= ~mark;
out:
    if (r)
        vmm_destroy_user_pml4(r);
}

/* A process may hold one reservation for every granule of the window, however
 * large a region's record is. */
static void test_uvm_reservation_count(void)
{
    uintptr_t r = vmm_create_user_pml4(), at;
    const uint32_t want = (uint32_t)((USER_VM_LIMIT - USER_VM_BASE) / USER_VM_GRANULE);
    uint32_t n = 0;

    if (!r) {
        TEST_SKIP("no memory for a root");
        return;
    }
    for (at = 0; n < want; n++, at = 0)
        if (user_vm_reserve(r, &at, 1, 0, 0, 0) != USER_VM_OK)
            break;
    TEST_ASSERT_EQ(n, want, "every granule holds a reservation");
    at = 0;
    TEST_ASSERT(user_vm_reserve(r, &at, 1, 0, 0, 0) != USER_VM_OK, "and the window is then full");
    vmm_destroy_user_pml4(r);
}

void test_register_user_vm(void)
{
    test_suite_register_cat("UserVm: AllocationProtect is kept", test_uvm_allocation_protect_kept, TEST_CAT_MM);
    test_suite_register_cat("UserVm: a reservation per granule", test_uvm_reservation_count, TEST_CAT_MM);
    test_suite_register_cat("UserVm: protect touches only what differs", test_uvm_protect_touches_only_what_differs,
                            TEST_CAT_MM);
    test_suite_register_cat("UserVm: a free extent is reported whole", test_uvm_free_extent_whole, TEST_CAT_MM);
    test_suite_register_cat("UserVm: a stack guard fault is classified", test_uvm_stack_guard_classified, TEST_CAT_MM);
    test_suite_register_cat("UserVm: a failed protect spares what did not change",
                            test_uvm_protect_rollback_spares_unchanged, TEST_CAT_MM);
    test_suite_register_cat("UserVm: the old protection is told", test_uvm_protect_tells, TEST_CAT_MM);
    test_suite_register_cat("UserVm: roots are private", test_uvm_roots_are_private, TEST_CAT_MM);
    test_suite_register_cat("UserVm: reserve, commit, protect, free", test_uvm_lifecycle, TEST_CAT_MM);
    test_suite_register_cat("UserVm: fork copies, destroy reclaims", test_uvm_fork_and_reclaim, TEST_CAT_MM);
    test_suite_register_cat("UserVm: placement", test_uvm_placement, TEST_CAT_MM);
    test_suite_register_cat("UserVm: many allocations", test_uvm_many_allocations, TEST_CAT_MM);
    test_suite_register_cat("UserVm: list and hole", test_uvm_list_and_hole, TEST_CAT_MM);
    test_suite_register_cat("UserVm: the range filled", test_uvm_full, TEST_CAT_MM);
    test_suite_register_cat("UserVm: a fork is one moment", test_uvm_fork_is_one_moment, TEST_CAT_MM);
    test_suite_register_cat("UserVm: system calls refuse", test_uvm_syscall_refusals, TEST_CAT_MM);
    test_suite_register_cat("UserVm: freed through the call", test_uvm_frees_through_the_call, TEST_CAT_MM);
    test_suite_register_cat("UserVm: results are probed", test_uvm_results_are_probed, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
