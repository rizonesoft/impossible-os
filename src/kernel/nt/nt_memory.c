/* ============================================================================
 * nt_memory.c -- NT virtual memory SSDT handlers
 *
 * NtAllocateVirtualMemory, NtFreeVirtualMemory, NtProtectVirtualMemory,
 * NtQueryVirtualMemory, NtLock/Unlock/Flush, NtRead/WriteVirtualMemory,
 * and AWE stubs. The memory itself is mm/user_vm.c: private pages in the
 * calling process's own root.
 * ============================================================================ */

#include "kernel/nt/nt_memory.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/nt/zw.h"           /* ssdt_previous_mode, try_copy_* */
#include "kernel/mm/swap.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "kernel/pe_loader.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"
#include "libc/string.h"

/* ---- Helper: convert PAGE_* protection to VMM flags ---------------------
 * Returns 0 and *flags (0 for PAGE_NOACCESS), or -1 for a protection private
 * memory cannot have: none or several base values, copy-on-write, PAGE_GUARD
 * (no guard pages yet), or NOCACHE and WRITECOMBINE: the frame's direct-map
 * alias is write-back, and one frame must not have two memory types. */
static int page_protect_to_vmm(uint32_t protect, uint64_t *flags)
{
    switch (protect) {
    case PAGE_NOACCESS:
        *flags = 0;
        return 0;
    case PAGE_READONLY:
        *flags = VMM_FLAG_PRESENT | VMM_FLAG_NX;
        return 0;
    case PAGE_READWRITE:
        *flags = VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX;
        return 0;
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
        *flags = VMM_FLAG_PRESENT;
        return 0;
    case PAGE_EXECUTE_READWRITE:
        *flags = VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
        return 0;
    default:
        return -1;
    }
}

static uint32_t vmm_to_page_protect(uint64_t flags)
{
    if (!(flags & VMM_FLAG_PRESENT))
        return PAGE_NOACCESS;
    if (flags & VMM_FLAG_WRITABLE)
        return (flags & VMM_FLAG_NX) ? PAGE_READWRITE : PAGE_EXECUTE_READWRITE;
    return (flags & VMM_FLAG_NX) ? PAGE_READONLY : PAGE_EXECUTE_READ;
}

static NTSTATUS nt_vm_status(int rc)
{
    switch (rc) {
    case USER_VM_OK:            return STATUS_SUCCESS;
    case USER_VM_NOMEM:         return STATUS_NO_MEMORY;
    case USER_VM_CONFLICT:      return STATUS_CONFLICTING_ADDRESSES;
    case USER_VM_NOT_OWNED:     return STATUS_MEMORY_NOT_ALLOCATED;
    case USER_VM_NOT_COMMITTED: return STATUS_NOT_COMMITTED;
    case USER_VM_RANGE:         return STATUS_INVALID_PARAMETER;
    case USER_VM_UNTOLD:        return STATUS_ACCESS_VIOLATION;
    default:                    return STATUS_UNSUCCESSFUL;
    }
}

/* The calling process's root. Another process's memory is not reachable yet;
 * -1 is Windows' NtCurrentProcess(). */
#ifdef KERNEL_TESTS
static const void *s_test_thread;
static uintptr_t s_test_root;

void nt_vm_test_root(uintptr_t root)
{
    s_test_root = root;
    __atomic_store_n(&s_test_thread, root ? (const void *)thread_current() : (const void *)0, __ATOMIC_RELEASE);
}
#endif

static NTSTATUS nt_vm_root(uint64_t handle, uintptr_t *root)
{
    const struct task *t = task_current();
    HANDLE h = (HANDLE)handle;

    if (h != CURRENT_PROCESS && h != -1)
        return STATUS_NOT_SUPPORTED;
    *root = t ? t->cr3 : 0;
#ifdef KERNEL_TESTS
    if (s_test_thread && __atomic_load_n(&s_test_thread, __ATOMIC_ACQUIRE) == (const void *)thread_current())
        *root = s_test_root;
#endif
    return STATUS_SUCCESS;
}

/* Where the call will write a result: one that cannot be written fails the
 * call before anything has changed. Its value is not disturbed. */
static NTSTATUS nt_vm_probe(uint64_t ptr, uint64_t n)
{
    return ProbeForWriteIfUser((void *)ptr, n, 1);
}

/* The caller's in/out base and size. */
static NTSTATUS nt_vm_get_range(uint64_t base_ptr, uint64_t size_ptr, uint64_t *base, uint64_t *size)
{
    NTSTATUS st;

    if (!base_ptr || !size_ptr)
        return STATUS_INVALID_PARAMETER;
    st = nt_vm_probe(base_ptr, sizeof(*base));
    if (NT_SUCCESS(st))
        st = nt_vm_probe(size_ptr, sizeof(*size));
    if (NT_SUCCESS(st))
        st = nt_get(base, (const void *)base_ptr, sizeof(*base));
    if (NT_SUCCESS(st))
        st = nt_get(size, (const void *)size_ptr, sizeof(*size));
    return st;
}

/* Report a change that is made. As on Windows, the call has succeeded even if
 * this now fails, as when the caller freed the very page the values are in. */
static void nt_vm_put_range(uint64_t base_ptr, uint64_t size_ptr, uint64_t base, uint64_t pages)
{
    uint64_t size = pages * VMM_PAGE_SIZE;

    (void)nt_put((void *)base_ptr, &base, sizeof(base));
    (void)nt_put((void *)size_ptr, &size, sizeof(size));
}

/* The whole pages [base, base + size) touches, its start rounded down to
 * `align`. A zero size, a wrap, or more than the range holds is refused. */
static NTSTATUS nt_vm_pages(uint64_t base, uint64_t size, uint64_t align,
                            uint64_t *start, uint64_t *pages)
{
    if (size == 0 || size > USER_VM_LIMIT || base > USER_VM_LIMIT)
        return STATUS_INVALID_PARAMETER;
    *start = base & ~(align - 1);
    *pages = (base + size - *start + VMM_PAGE_SIZE - 1) / VMM_PAGE_SIZE;
    return STATUS_SUCCESS;
}

/* ---- NtAllocateVirtualMemory (0x0050) -----------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t* BaseAddress (in/out),
 * a3 = uint64_t ZeroBits (ignored, like MEM_TOP_DOWN: only a wish for where),
 * a4 = uint64_t* RegionSize (in/out), a5 = AllocationType, a6 = Protect.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtAllocateVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                                uint64_t a4, uint64_t a5, uint64_t a6)
{
    uint32_t type = (uint32_t)a5;
    uint64_t base, size, start, pages, prot;
    uintptr_t root, at;
    NTSTATUS st;
    int rc, reserve;

    (void)a3;

    st = nt_vm_get_range(a2, a4, &base, &size);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    if (page_protect_to_vmm((uint32_t)a6, &prot) != 0)
        return STATUS_INVALID_PAGE_PROTECTION;
    if ((type & ~(uint32_t)(MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN)) != 0 ||
        !(type & (MEM_COMMIT | MEM_RESERVE)))
        return STATUS_INVALID_PARAMETER;

    /* Windows reserves what a commit with no address needs. */
    reserve = (type & MEM_RESERVE) != 0 || base == 0;
    st = nt_vm_pages(base, size, reserve ? USER_VM_GRANULE : VMM_PAGE_SIZE, &start, &pages);
    if (!NT_SUCCESS(st))
        return st;
    at = (uintptr_t)start;
    if (base != 0 && at == 0)
        return STATUS_INVALID_PARAMETER;    /* rounds down to the NULL page */
    rc = reserve ? user_vm_reserve(root, &at, pages, (type & MEM_COMMIT) != 0, prot, (uint32_t)a6)
                 : user_vm_commit(root, at, pages, prot);
    if (rc == USER_VM_NOT_OWNED)
        return STATUS_CONFLICTING_ADDRESSES;    /* commit of what was never reserved */
    if (rc != USER_VM_OK)
        return nt_vm_status(rc);
    nt_vm_put_range(a2, a4, at, pages);
    return STATUS_SUCCESS;
}

/* ---- NtFreeVirtualMemory (0x0051) ---------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t* BaseAddress (in/out),
 * a3 = uint64_t* RegionSize (in/out), a4 = FreeType: MEM_RELEASE or
 * MEM_DECOMMIT. A RegionSize of 0 is the whole allocation at Base.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtFreeVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                            uint64_t a4)
{
    uint32_t type = (uint32_t)a4;
    uint64_t base, size, start, pages = 0;
    uintptr_t root;
    NTSTATUS st;
    int rc;

    st = nt_vm_get_range(a2, a3, &base, &size);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    if (type != MEM_RELEASE && type != MEM_DECOMMIT)
        return STATUS_INVALID_PARAMETER;
    if (base == 0)
        return STATUS_MEMORY_NOT_ALLOCATED;
    start = base & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    if (size != 0) {
        st = nt_vm_pages(base, size, VMM_PAGE_SIZE, &start, &pages);
        if (!NT_SUCCESS(st))
            return st;
    }
    rc = type == MEM_RELEASE ? user_vm_release(root, start, &pages)
                             : user_vm_decommit(root, start, &pages);
    if (rc == USER_VM_OK)
        nt_vm_put_range(a2, a3, start, pages);
    return nt_vm_status(rc);
}

/* ---- NtProtectVirtualMemory (0x0052) ------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t* BaseAddress (in/out),
 * a3 = uint64_t* RegionSize (in/out), a4 = NewProtect,
 * a5 = uint32_t* OldProtect (out).
 * ----------------------------------------------------------------------- */
/* The change may cover the page OldProtect is in, so it is written before. */
static int nt_vm_tell_old(void *ctx, uint64_t old_prot)
{
    uint32_t page = vmm_to_page_protect(old_prot);

    return NT_SUCCESS(nt_put(ctx, &page, sizeof(page))) ? 0 : -1;
}

/* Like nt_vm_pages(), but allows any canonical user-mode range up to
 * MM_USER_END so NtProtectVirtualMemory can reach live PE images loaded at
 * 4 GiB+ as well as private VM allocations (keeping output-buffer probes on
 * MM_USER_PROBE_ADDRESS unchanged). */
static NTSTATUS nt_vm_protect_pages(uint64_t base, uint64_t size,
                                    uint64_t *start, uint64_t *pages)
{
    uint64_t s, end;
    if (size == 0 || base >= MM_USER_END ||
        size > MM_USER_END - base)
        return STATUS_INVALID_PARAMETER;
    s = base & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    end = (base + size + VMM_PAGE_SIZE - 1) & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    if (end <= s || end > MM_USER_END)
        return STATUS_INVALID_PARAMETER;
    *start = s;
    *pages = (end - s) / VMM_PAGE_SIZE;
    return STATUS_SUCCESS;
}

static NTSTATUS NtProtectVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                               uint64_t a4, uint64_t a5)
{
    uint64_t base, size, start, pages, prot;
    uintptr_t root;
    NTSTATUS st;
    int rc;

    if (!a5)
        return STATUS_ACCESS_VIOLATION;
    st = nt_vm_probe(a5, sizeof(uint32_t));
    if (NT_SUCCESS(st))
        st = nt_vm_get_range(a2, a3, &base, &size);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    if (page_protect_to_vmm((uint32_t)a4, &prot) != 0)
        return STATUS_INVALID_PAGE_PROTECTION;
    st = nt_vm_protect_pages(base, size, &start, &pages);
    if (!NT_SUCCESS(st))
        return st;
    rc = user_vm_protect_tell(root, start, pages, prot, nt_vm_tell_old, (void *)a5);
    if (rc == USER_VM_NOT_OWNED || rc == USER_VM_RANGE) {
        int prc = pe_protect_range(root, start, pages, prot, nt_vm_tell_old, (void *)a5);
        if (prc == PE_PROT_OK) {
            nt_vm_put_range(a2, a3, start, pages);
            return STATUS_SUCCESS;
        }
        if (prc == PE_PROT_UNTOLD)
            return STATUS_ACCESS_VIOLATION;
        if (prc == PE_PROT_NOMEM)
            return STATUS_NO_MEMORY;
        if (prc == PE_PROT_STALE)
            return STATUS_UNSUCCESSFUL;
        return STATUS_MEMORY_NOT_ALLOCATED;
    }
    if (rc != USER_VM_OK)
        return nt_vm_status(rc);
    nt_vm_put_range(a2, a3, start, pages);
    return STATUS_SUCCESS;
}

/* ---- NtQueryVirtualMemory (0x0053) --------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t BaseAddress,
 * a3 = MemoryInformationClass, a4 = void* Buffer,
 * a5 = uint64_t Length, a6 = uint64_t* ReturnLength.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtQueryVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5, uint64_t a6)
{
    MEMORY_BASIC_INFORMATION mbi;
    struct user_vm_info info;
    uint64_t n = sizeof(mbi), prot;
    uintptr_t root, phys;
    NTSTATUS st;

    if ((uint32_t)a3 != MemoryBasicInformation)
        return STATUS_INVALID_INFO_CLASS;
    if (!a4 || a5 < sizeof(MEMORY_BASIC_INFORMATION))
        return STATUS_BUFFER_TOO_SMALL;
    st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    if (a2 >= MM_USER_END)
        return STATUS_INVALID_PARAMETER;
    st = nt_vm_probe(a4, sizeof(mbi));
    if (NT_SUCCESS(st) && a6)
        st = nt_vm_probe(a6, sizeof(n));
    if (!NT_SUCCESS(st))
        return st;

    memset(&mbi, 0, sizeof(mbi));
    mbi.BaseAddress = a2 & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    mbi.RegionSize = VMM_PAGE_SIZE;
    mbi.State = MEM_FREE;
    mbi.Protect = PAGE_NOACCESS;
    if (user_vm_query(root, (uintptr_t)a2, &info) == USER_VM_OK) {
        mbi.RegionSize = info.pages * VMM_PAGE_SIZE;
        if (info.reserved) {
            mbi.AllocationBase = info.alloc_base;
            mbi.State = info.committed ? MEM_COMMITTED : MEM_RESERVED;
            mbi.Protect = info.committed ? vmm_to_page_protect(info.prot) : 0;
            /* The protection the allocation was made with, not what a later
             * NtProtectVirtualMemory or mprotect changed it to. */
            mbi.AllocationProtect = info.alloc_protect ? info.alloc_protect : mbi.Protect;
            mbi.Type = MEM_PRIVATE;
        }
    } else if (root) {
        uint64_t alloc_prot = 0, region_size = VMM_PAGE_SIZE;
        if (pe_query_va(root, (uintptr_t)mbi.BaseAddress, &phys, &region_size,
                        &prot, &alloc_prot)) {
            /* Live PE image page (backed, PAGE_NOACCESS, or untouched deferred BSS). */
            mbi.AllocationBase = phys;
            mbi.RegionSize = region_size;
            mbi.State = MEM_COMMITTED;
            mbi.Protect = vmm_to_page_protect(prot);
            mbi.AllocationProtect = vmm_to_page_protect(alloc_prot);
            mbi.Type = MEM_IMAGE;
        } else if (vmm_user_leaf(root, (uintptr_t)mbi.BaseAddress, &phys, &prot)) {
            /* A stack or a section view: one page at a time. */
            mbi.AllocationBase = mbi.BaseAddress;
            mbi.State = MEM_COMMITTED;
            mbi.Protect = vmm_to_page_protect(prot | VMM_FLAG_PRESENT);
            mbi.AllocationProtect = mbi.Protect;
            mbi.Type = MEM_PRIVATE;
        } else {
            uint64_t raw_pte = vmm_query_pte_raw_in(root, (uintptr_t)mbi.BaseAddress);
            if ((raw_pte & VMM_FLAG_PAGE_OWNED) != 0 && !SWAP_IS_SWAPPED(raw_pte)) {
                /* Occupied non-present owned leaf (e.g. PROT_NONE stack guard). */
                mbi.AllocationBase = mbi.BaseAddress;
                mbi.State = MEM_COMMITTED;
                mbi.Protect = PAGE_NOACCESS;
                mbi.AllocationProtect = PAGE_NOACCESS;
                mbi.Type = MEM_PRIVATE;
            } else if (raw_pte == 0) {
                /* A free extent runs to the next used leaf, the next image, or
                 * the private window, so walking the address space by
                 * BaseAddress + RegionSize takes one call per extent. */
                uintptr_t from = (uintptr_t)mbi.BaseAddress + VMM_PAGE_SIZE;
                uintptr_t limit = from <= USER_VM_BASE ? USER_VM_BASE : MM_USER_END;

                limit = pe_next_image_base(root, (uintptr_t)mbi.BaseAddress, limit);
                mbi.RegionSize = vmm_next_used_in(root, from, limit) - mbi.BaseAddress;
            }
        }
    }
    st = nt_put((void *)a4, &mbi, sizeof(mbi));
    if (NT_SUCCESS(st) && a6)
        st = nt_put((void *)a6, &n, sizeof(n));
    return st;
}

/* Copy `size` bytes between the caller's buffer and process memory, which is
 * always a user address whoever calls. *done is what was copied. */
static NTSTATUS nt_vm_copy(uint64_t mem, uint64_t buf, uint64_t size, int write, uint64_t *done)
{
    uint8_t bounce[512];
    uint64_t left;
    NTSTATUS st;

    for (*done = 0; *done < size;) {
        uint64_t n = size - *done < sizeof(bounce) ? size - *done : sizeof(bounce);
        void *user = (void *)(mem + *done), *local = (void *)(buf + *done);

        /* Stop at a page boundary, so a hole is reported where it starts. */
        if (n > VMM_PAGE_SIZE - ((uintptr_t)user & (VMM_PAGE_SIZE - 1)))
            n = VMM_PAGE_SIZE - ((uintptr_t)user & (VMM_PAGE_SIZE - 1));
        st = write ? nt_get(bounce, local, n) : try_copy_from_user(bounce, user, n);
        left = n;
        if (NT_SUCCESS(st) && (write || ssdt_previous_mode() == SSDT_USER_MODE))
            st = try_copy_to_user_left(write ? user : local, bounce, n, &left);
        else if (NT_SUCCESS(st)) {
            __builtin_memcpy(local, bounce, n);
            left = 0;
        }
        *done += n - left;
        if (!NT_SUCCESS(st))
            return *done ? STATUS_PARTIAL_COPY : st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS nt_vm_copy_call(uint64_t a1, uint64_t mem, uint64_t buf, uint64_t size,
                                uint64_t done_ptr, int write)
{
    uint64_t done = 0;
    uintptr_t root;
    NTSTATUS st;

    if (!buf || size == 0)
        return STATUS_INVALID_PARAMETER;
    st = done_ptr ? nt_vm_probe(done_ptr, sizeof(done)) : STATUS_SUCCESS;
    if (NT_SUCCESS(st))
        st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_vm_copy(mem, buf, size, write, &done);
    if (done_ptr)
        (void)nt_put((void *)done_ptr, &done, sizeof(done));   /* it is copied, told or not */
    return st;
}

/* ---- NtReadVirtualMemory (0x0057) ---------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t BaseAddress,
 * a3 = void* Buffer, a4 = uint64_t BufferSize,
 * a5 = uint64_t* NumberOfBytesRead.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtReadVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                            uint64_t a4, uint64_t a5)
{
    return nt_vm_copy_call(a1, a2, a3, a4, a5, 0);
}

/* ---- NtWriteVirtualMemory (0x0058) -------------------------------------- */
static NTSTATUS NtWriteVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5)
{
    return nt_vm_copy_call(a1, a2, a3, a4, a5, 1);
}

/* ---- NtLockVirtualMemory (0x0054) --------------------------------------- */
static NTSTATUS NtLockVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                            uint64_t a4)
{
    (void)a1; (void)a2; (void)a3; (void)a4;
    /* All pages are already pinned (no swap yet) */
    return STATUS_SUCCESS;
}

/* ---- NtUnlockVirtualMemory (0x0055) ------------------------------------- */
static NTSTATUS NtUnlockVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                              uint64_t a4)
{
    (void)a1; (void)a2; (void)a3; (void)a4;
    return STATUS_SUCCESS;
}

/* ---- NtFlushVirtualMemory (0x0056) -------------------------------------- */
static NTSTATUS NtFlushVirtualMemory_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4)
{
    (void)a1; (void)a2; (void)a3; (void)a4;
    /* No dirty page tracking or backing store yet */
    return STATUS_SUCCESS;
}

/* ---- AWE stubs (0x0059-0x005B) -- owned by advanced-virtual-memory
 * Address Windowing Extensions (needs per-process physical page windows) - */
static NTSTATUS NtAWE_stub(void)
{
    return STATUS_NOT_IMPLEMENTED;
}

/* ---- Registration ------------------------------------------------------- */

void nt_memory_register_ssdt(void)
{
    /* Core virtual memory (0x0050-0x0058) */
    ssdt_register(SSDT_ENTRY(SSDT_NtAllocateVirtualMemory, NtAllocateVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtFreeVirtualMemory, NtFreeVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtProtectVirtualMemory, NtProtectVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryVirtualMemory, NtQueryVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtLockVirtualMemory, NtLockVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtUnlockVirtualMemory, NtUnlockVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtFlushVirtualMemory, NtFlushVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtReadVirtualMemory, NtReadVirtualMemory_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtWriteVirtualMemory, NtWriteVirtualMemory_handler));

    /* AWE stubs (0x0059-0x005B) */
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtAllocateUserPhysicalPages, NtAWE_stub));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtFreeUserPhysicalPages, NtAWE_stub));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtMapUserPhysicalPages, NtAWE_stub));

    klog(LOG_INFO, "nt", "NT memory: 12 handlers registered (SSDT 0x0050-0x005B)");
}
