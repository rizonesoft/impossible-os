/* test_user_vm.c -- a process's private virtual memory (user_vm.h): each
 * root's pages are its own, a commit is all or nothing, and what a range loses
 * goes back to the frame allocator. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"

#define UVM_RW (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX)

/* The word at va in the memory `root` maps, or NULL. */
static uint64_t *uvm_word(uintptr_t root, uintptr_t va)
{
    uintptr_t phys;
    uint64_t prot;

    return vmm_user_leaf(root, va, &phys, &prot)
        ? (uint64_t *)mm_phys_to_hhdm(phys & ~(uintptr_t)0xFFF) : (uint64_t *)0;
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
    TEST_ASSERT_EQ(user_vm_reserve(a, &at, 3, 1, UVM_RW), USER_VM_OK, "the first process allocates");
    TEST_ASSERT(at >= USER_VM_BASE && at < USER_VM_LIMIT && (at & (USER_VM_GRANULE - 1)) == 0,
                "inside the range, on the granularity");
    TEST_ASSERT(uvm_word(a, at) != (uint64_t *)0, "and its root maps the page");
    TEST_ASSERT(uvm_word(b, at) == (uint64_t *)0, "which the other process does not see");
    TEST_ASSERT(uvm_word(vmm_get_kernel_cr3(), at) == (uint64_t *)0, "nor the kernel root");
    TEST_ASSERT_EQ(user_vm_query(b, at, &info), USER_VM_OK, "the other process can ask");
    TEST_ASSERT_EQ(info.reserved, 0, "and the address is free there");

    same = at;
    TEST_ASSERT_EQ(user_vm_reserve(b, &same, 1, 1, UVM_RW), USER_VM_OK,
                   "so it allocates the same address");
    TEST_ASSERT_EQ((uint64_t)same, (uint64_t)at, "exactly there");
    if (uvm_word(a, at) && uvm_word(b, at)) {
        *uvm_word(a, at) = 0x41u;
        *uvm_word(b, at) = 0x42u;
        TEST_ASSERT_EQ(*uvm_word(a, at), 0x41ULL, "in a frame of its own");
    }
    same = at;
    TEST_ASSERT_EQ(user_vm_reserve(a, &same, 1, 0, UVM_RW), USER_VM_CONFLICT, "a taken page is refused");
    TEST_ASSERT_EQ(user_vm_reserve(vmm_get_kernel_cr3(), &same, 1, 1, UVM_RW), USER_VM_RANGE,
                   "the kernel root never holds a process's memory");
    same = USER_VM_LIMIT - VMM_PAGE_SIZE;
    TEST_ASSERT_EQ(user_vm_reserve(a, &same, 2, 0, UVM_RW), USER_VM_RANGE, "nor an address past the range");
out:
    if (a)
        vmm_destroy_user_pml4(a);
    if (b)
        vmm_destroy_user_pml4(b);
}

static void test_uvm_lifecycle(void)
{
    uintptr_t r = vmm_create_user_pml4(), at = 0;
    uint64_t pages = 0, old = 0;
    struct user_vm_info info;

    if (!r) {
        TEST_SKIP("no memory for a root");
        return;
    }
    TEST_ASSERT_EQ(user_vm_reserve(r, &at, 4, 0, 0), USER_VM_OK, "four pages reserved");
    TEST_ASSERT(uvm_word(r, at) == (uint64_t *)0, "a reservation maps nothing");
    TEST_ASSERT_EQ(user_vm_protect(r, at, 1, UVM_RW, &old), USER_VM_NOT_COMMITTED,
                   "and has no protection to change");

    user_vm_test_fail_after(3);
    TEST_ASSERT_EQ(user_vm_commit(r, at, 4, UVM_RW), USER_VM_NOMEM, "the third frame is refused");
    user_vm_test_fail_after(0);
    for (uint32_t i = 0; i < 4; i++)
        TEST_ASSERT(uvm_word(r, at + i * VMM_PAGE_SIZE) == (uint64_t *)0, "so no page is committed");

    TEST_ASSERT_EQ(user_vm_commit(r, at + VMM_PAGE_SIZE, 2, UVM_RW), USER_VM_OK, "two in the middle commit");
    TEST_ASSERT(uvm_word(r, at + VMM_PAGE_SIZE) && *uvm_word(r, at + VMM_PAGE_SIZE) == 0, "zeroed");
    TEST_ASSERT_EQ(user_vm_query(r, at + VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.pages, 2ULL, "two pages alike");
    TEST_ASSERT_EQ(info.committed, 1, "committed");
    TEST_ASSERT_EQ((uint64_t)info.alloc_base, (uint64_t)at, "in the allocation that starts the range");

    TEST_ASSERT_EQ(user_vm_protect(r, at + VMM_PAGE_SIZE, 1, 0, &old), USER_VM_OK, "no access");
    TEST_ASSERT_EQ(old, (uint64_t)UVM_RW, "was read-write");
    TEST_ASSERT(uvm_word(r, at + VMM_PAGE_SIZE) == (uint64_t *)0, "is not reachable");
    TEST_ASSERT_EQ(user_vm_query(r, at + VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.committed, 1, "but still committed");

    TEST_ASSERT_EQ(user_vm_decommit(r, at + 2 * VMM_PAGE_SIZE, 1), USER_VM_OK, "a page decommits");
    TEST_ASSERT_EQ(user_vm_query(r, at + 2 * VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved && !info.committed, 1, "and stays reserved");

    pages = 0;
    TEST_ASSERT_EQ(user_vm_release(r, at + VMM_PAGE_SIZE, &pages), USER_VM_NOT_OWNED,
                   "size 0 frees only from the base");
    TEST_ASSERT_EQ(user_vm_release(r, at, &pages), USER_VM_OK, "which frees");
    TEST_ASSERT_EQ(pages, 4ULL, "the whole allocation");
    TEST_ASSERT_EQ(user_vm_query(r, at, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved, 0, "nothing is left of it");
    vmm_destroy_user_pml4(r);
}

/* A fork copies; a destroyed or released root gives every frame back, pages
 * with no access included. */
static void test_uvm_fork_and_reclaim(void)
{
    uint64_t before = pmm_get_free_frames(), old;
    uintptr_t a = vmm_create_user_pml4(), b = vmm_create_user_pml4(), at = 0;

    if (a && b && user_vm_reserve(a, &at, 64, 1, UVM_RW) == USER_VM_OK && uvm_word(a, at)) {
        *uvm_word(a, at) = 0x77u;
        TEST_ASSERT_EQ(user_vm_fork(a, b), USER_VM_OK, "the child gets the memory");
        TEST_ASSERT(uvm_word(b, at) && *uvm_word(b, at) == 0x77u, "with its contents");
        TEST_ASSERT(uvm_word(b, at) != uvm_word(a, at), "in frames of its own");
        TEST_ASSERT_EQ(user_vm_protect(a, at, 8, 0, &old), USER_VM_OK, "some pages lose all access");
        TEST_ASSERT_EQ(user_vm_release_all(b), USER_VM_OK, "every CPU let go of it");
        TEST_ASSERT(uvm_word(b, at) == (uint64_t *)0, "exec drops the old image's memory");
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

/* Where a reservation lands, and what it remembers. */
static void test_uvm_placement(void)
{
    uintptr_t r = vmm_create_user_pml4(), a = 0, b = 0, c = 0, top = 0, end = USER_VM_LIMIT - USER_VM_GRANULE;
    uintptr_t low;
    uint64_t pages = 0, old;
    struct user_vm_info info;

    if (!r) {
        TEST_SKIP("no memory for a root");
        return;
    }
    TEST_ASSERT_EQ(user_vm_reserve(r, &top, 1, USER_VM_TOP_DOWN, 0), USER_VM_OK, "from the top");
    TEST_ASSERT_EQ((uint64_t)top, (uint64_t)end, "the highest granule");
    top = 0;
    TEST_ASSERT_EQ(user_vm_reserve(r, &top, 17, USER_VM_TOP_DOWN, 0), USER_VM_OK, "again");
    TEST_ASSERT_EQ((uint64_t)top, (uint64_t)(end - 2 * USER_VM_GRANULE), "below the first");

    TEST_ASSERT_EQ(user_vm_reserve(r, &a, 1, 0, 0), USER_VM_OK, "one");
    TEST_ASSERT_EQ(user_vm_reserve(r, &b, 1, 0, 0), USER_VM_OK, "two");
    TEST_ASSERT_EQ(user_vm_reserve(r, &c, 1, 0, 0), USER_VM_OK, "three");
    low = a;
    TEST_ASSERT(low >= USER_VM_BASE && low < b, "the first is lowest");
    TEST_ASSERT_EQ((uint64_t)c, (uint64_t)(a + 2 * USER_VM_GRANULE), "in order");
    TEST_ASSERT_EQ(user_vm_release(r, a, &pages), USER_VM_OK, "the first goes");
    a = 0;
    TEST_ASSERT_EQ(user_vm_reserve(r, &a, 1, 0, 0), USER_VM_OK, "and is found again");
    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)low, "in its place");

    user_vm_test_fail_after(2);
    c = 0;
    TEST_ASSERT_EQ(user_vm_reserve(r, &c, 2, USER_VM_COMMIT, UVM_RW), USER_VM_NOMEM, "no frame for a commit");
    user_vm_test_fail_after(0);
    TEST_ASSERT_EQ(user_vm_query(r, a + 3 * USER_VM_GRANULE, &info), USER_VM_OK, "query");
    TEST_ASSERT_EQ(info.reserved, 0, "so nothing was reserved either");

    TEST_ASSERT_EQ(user_vm_reserve(r, &c, 3, USER_VM_COMMIT, UVM_RW), USER_VM_OK, "read-write");
    TEST_ASSERT_EQ(user_vm_protect(r, c, 3, VMM_FLAG_PRESENT, &old), USER_VM_OK, "then read-only");
    TEST_ASSERT_EQ(user_vm_decommit(r, c + 2 * VMM_PAGE_SIZE, 1), USER_VM_OK, "then a page decommitted");
    pages = 1;
    TEST_ASSERT_EQ(user_vm_release(r, c, &pages), USER_VM_OK, "and the first page freed");
    for (uint32_t i = 1; i < 3; i++) {
        TEST_ASSERT_EQ(user_vm_query(r, c + i * VMM_PAGE_SIZE, &info), USER_VM_OK, "query");
        TEST_ASSERT_EQ(info.alloc_prot, (uint64_t)UVM_RW, "each page still says what it was made with");
    }
    vmm_destroy_user_pml4(r);
}

/* The system-call surface refuses what it cannot do instead of doing half. */
static void test_uvm_syscall_refusals(void)
{
    uint64_t base = 0, size = 0x1000;

#define UVM_ALLOC(type, prot) \
    ssdt_dispatch(0x0050u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, 0, (uint64_t)(uintptr_t)&size, (type), (prot))
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x05u), STATUS_INVALID_PAGE_PROTECTION, "two protections at once");
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x104u), STATUS_INVALID_PAGE_PROTECTION, "a guard page is not offered");
    TEST_ASSERT_EQ(UVM_ALLOC(0x0u, 0x04u), STATUS_INVALID_PARAMETER, "neither reserve nor commit");
    TEST_ASSERT_EQ(UVM_ALLOC(0x40003000u, 0x04u), STATUS_INVALID_PARAMETER, "an unknown allocation type");
    TEST_ASSERT_EQ(ssdt_dispatch(0x0050u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, 30, (uint64_t)(uintptr_t)&size,
                                 0x3000u, 0x04u), STATUS_INVALID_PARAMETER, "ZeroBits out of range");
    TEST_ASSERT_EQ(ssdt_dispatch(0x0050u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, 4, (uint64_t)(uintptr_t)&size,
                                 0x3000u, 0x04u), STATUS_NO_MEMORY, "a bound below the whole range");
    size = 0;
    TEST_ASSERT_EQ(UVM_ALLOC(0x3000u, 0x04u), STATUS_INVALID_PARAMETER, "no bytes");
    size = 0x1000;
    base = 0x1000;
    TEST_ASSERT_EQ(UVM_ALLOC(0x2000u, 0x04u), STATUS_INVALID_PARAMETER, "an address that rounds to NULL");
    base = 0;
    TEST_ASSERT_EQ(ssdt_dispatch(0x0050u, 0x7FFFu, (uint64_t)(uintptr_t)&base, 0, (uint64_t)(uintptr_t)&size,
                                 0x3000u, 0x04u), STATUS_NOT_SUPPORTED, "another process's memory");
    TEST_ASSERT_EQ(ssdt_dispatch(0x0051u, (uint64_t)-1, (uint64_t)(uintptr_t)&base, (uint64_t)(uintptr_t)&size,
                                 0xC000u, 0, 0), STATUS_INVALID_PARAMETER, "release and decommit at once");
#undef UVM_ALLOC
}

void test_register_user_vm(void)
{
    test_suite_register_cat("UserVm: roots are private", test_uvm_roots_are_private, TEST_CAT_MM);
    test_suite_register_cat("UserVm: reserve, commit, protect, free", test_uvm_lifecycle, TEST_CAT_MM);
    test_suite_register_cat("UserVm: fork copies, destroy reclaims", test_uvm_fork_and_reclaim, TEST_CAT_MM);
    test_suite_register_cat("UserVm: placement", test_uvm_placement, TEST_CAT_MM);
    test_suite_register_cat("UserVm: system calls refuse", test_uvm_syscall_refusals, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
