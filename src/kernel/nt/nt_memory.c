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
#include "kernel/mm/user_vm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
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
    default:                    return STATUS_UNSUCCESSFUL;
    }
}

/* A caller's parameter block: fault-safe for ring 3, direct for the kernel. */
static NTSTATUS nt_vm_get(void *dst, const void *src, uint64_t n)
{
    if (ssdt_previous_mode() == SSDT_USER_MODE)
        return try_copy_from_user(dst, src, n);
    memcpy(dst, src, n);
    return STATUS_SUCCESS;
}

static NTSTATUS nt_vm_put(void *dst, const void *src, uint64_t n)
{
    if (ssdt_previous_mode() == SSDT_USER_MODE)
        return try_copy_to_user(dst, src, n);
    memcpy(dst, src, n);
    return STATUS_SUCCESS;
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
        st = nt_vm_get(base, (const void *)base_ptr, sizeof(*base));
    if (NT_SUCCESS(st))
        st = nt_vm_get(size, (const void *)size_ptr, sizeof(*size));
    return st;
}

/* Report a change that is made. As on Windows, the call has succeeded even if
 * this now fails, as when the caller freed the very page the values are in. */
static void nt_vm_put_range(uint64_t base_ptr, uint64_t size_ptr, uint64_t base, uint64_t pages)
{
    uint64_t size = pages * VMM_PAGE_SIZE;

    (void)nt_vm_put((void *)base_ptr, &base, sizeof(base));
    (void)nt_vm_put((void *)size_ptr, &size, sizeof(size));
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
static NTSTATUS NtAllocateVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                                 uint64_t a3, uint64_t a4,
                                                 uint64_t a5, uint64_t a6)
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
    rc = reserve ? user_vm_reserve(root, &at, pages, (type & MEM_COMMIT) != 0, prot)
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
static NTSTATUS NtFreeVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6)
{
    uint32_t type = (uint32_t)a4;
    uint64_t base, size, start, pages = 0;
    uintptr_t root;
    NTSTATUS st;
    int rc;

    (void)a5; (void)a6;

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
static NTSTATUS NtProtectVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                                uint64_t a3, uint64_t a4,
                                                uint64_t a5, uint64_t a6)
{
    uint64_t base, size, start, pages, prot, old = 0;
    uint32_t old_page;
    uintptr_t root;
    NTSTATUS st;
    int rc;

    (void)a6;

    if (!a5)
        return STATUS_ACCESS_VIOLATION;
    st = nt_vm_probe(a5, sizeof(old_page));
    if (NT_SUCCESS(st))
        st = nt_vm_get_range(a2, a3, &base, &size);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    if (page_protect_to_vmm((uint32_t)a4, &prot) != 0)
        return STATUS_INVALID_PAGE_PROTECTION;
    st = nt_vm_pages(base, size, VMM_PAGE_SIZE, &start, &pages);
    if (!NT_SUCCESS(st))
        return st;
    rc = user_vm_protect(root, start, pages, prot, &old);
    if (rc != USER_VM_OK)
        return nt_vm_status(rc);
    old_page = vmm_to_page_protect(old);
    (void)nt_vm_put((void *)a5, &old_page, sizeof(old_page));
    nt_vm_put_range(a2, a3, start, pages);
    return STATUS_SUCCESS;
}

/* ---- NtQueryVirtualMemory (0x0053) --------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t BaseAddress,
 * a3 = MemoryInformationClass, a4 = void* Buffer,
 * a5 = uint64_t Length, a6 = uint64_t* ReturnLength.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtQueryVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                              uint64_t a3, uint64_t a4,
                                              uint64_t a5, uint64_t a6)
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
    if (a2 >= MM_USER_PROBE_ADDRESS)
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
            mbi.AllocationProtect = mbi.Protect;
            mbi.Type = MEM_PRIVATE;
        }
    } else if (root && vmm_user_leaf(root, (uintptr_t)mbi.BaseAddress, &phys, &prot)) {
        /* An image, a stack or a section view: one page at a time. */
        mbi.AllocationBase = mbi.BaseAddress;
        mbi.State = MEM_COMMITTED;
        mbi.Protect = vmm_to_page_protect(prot | VMM_FLAG_PRESENT);
        mbi.AllocationProtect = mbi.Protect;
        mbi.Type = MEM_PRIVATE;
    }
    st = nt_vm_put((void *)a4, &mbi, sizeof(mbi));
    if (NT_SUCCESS(st) && a6)
        st = nt_vm_put((void *)a6, &n, sizeof(n));
    return st;
}

/* Copy `size` bytes between the caller's buffer and process memory, which is
 * always a user address whoever calls. *done is what was copied. */
static NTSTATUS nt_vm_copy(uint64_t mem, uint64_t buf, uint64_t size, int write, uint64_t *done)
{
    uint8_t bounce[512];
    NTSTATUS st;

    for (*done = 0; *done < size;) {
        uint64_t n = size - *done < sizeof(bounce) ? size - *done : sizeof(bounce);
        void *user = (void *)(mem + *done), *local = (void *)(buf + *done);

        /* Stop at a page boundary, so a hole is reported where it starts. */
        if (n > VMM_PAGE_SIZE - ((uintptr_t)user & (VMM_PAGE_SIZE - 1)))
            n = VMM_PAGE_SIZE - ((uintptr_t)user & (VMM_PAGE_SIZE - 1));
        st = write ? nt_vm_get(bounce, local, n) : try_copy_from_user(bounce, user, n);
        if (NT_SUCCESS(st))
            st = write ? try_copy_to_user(user, bounce, n) : nt_vm_put(local, bounce, n);
        if (!NT_SUCCESS(st))
            return *done ? STATUS_PARTIAL_COPY : st;
        *done += n;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS nt_vm_copy_call(uint64_t a1, uint64_t mem, uint64_t buf, uint64_t size,
                                uint64_t done_ptr, int write)
{
    uint64_t done = 0;
    uintptr_t root;
    NTSTATUS st, put;

    if (!buf || size == 0)
        return STATUS_INVALID_PARAMETER;
    st = nt_vm_root(a1, &root);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_vm_copy(mem, buf, size, write, &done);
    if (done_ptr) {
        put = nt_vm_put((void *)done_ptr, &done, sizeof(done));
        if (!NT_SUCCESS(put))
            return put;
    }
    return st;
}

/* ---- NtReadVirtualMemory (0x0057) ---------------------------------------
 * a1 = HANDLE ProcessHandle, a2 = uintptr_t BaseAddress,
 * a3 = void* Buffer, a4 = uint64_t BufferSize,
 * a5 = uint64_t* NumberOfBytesRead.
 * ----------------------------------------------------------------------- */
static NTSTATUS NtReadVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6)
{
    (void)a6;
    return nt_vm_copy_call(a1, a2, a3, a4, a5, 0);
}

/* ---- NtWriteVirtualMemory (0x0058) -------------------------------------- */
static NTSTATUS NtWriteVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                              uint64_t a3, uint64_t a4,
                                              uint64_t a5, uint64_t a6)
{
    (void)a6;
    return nt_vm_copy_call(a1, a2, a3, a4, a5, 1);
}

/* ---- NtLockVirtualMemory (0x0054) --------------------------------------- */
static NTSTATUS NtLockVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4,
                                             uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* All pages are already pinned (no swap yet) */
    return STATUS_SUCCESS;
}

/* ---- NtUnlockVirtualMemory (0x0055) ------------------------------------- */
static NTSTATUS NtUnlockVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                               uint64_t a3, uint64_t a4,
                                               uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return STATUS_SUCCESS;
}

/* ---- NtFlushVirtualMemory (0x0056) -------------------------------------- */
static NTSTATUS NtFlushVirtualMemory_handler(uint64_t a1, uint64_t a2,
                                              uint64_t a3, uint64_t a4,
                                              uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    /* No dirty page tracking or backing store yet */
    return STATUS_SUCCESS;
}

/* ---- AWE stubs (0x0059-0x005B) -- owned by advanced-virtual-memory
 * Address Windowing Extensions (needs per-process physical page windows) - */
static NTSTATUS NtAWE_stub(uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return STATUS_NOT_IMPLEMENTED;
}

/* ---- Registration ------------------------------------------------------- */

void nt_memory_register_ssdt(void)
{
    /* Core virtual memory (0x0050-0x0058) */
    ssdt_register(SSDT_NtAllocateVirtualMemory,  (SSDT_HANDLER)NtAllocateVirtualMemory_handler);
    ssdt_register(SSDT_NtFreeVirtualMemory,      (SSDT_HANDLER)NtFreeVirtualMemory_handler);
    ssdt_register(SSDT_NtProtectVirtualMemory,   (SSDT_HANDLER)NtProtectVirtualMemory_handler);
    ssdt_register(SSDT_NtQueryVirtualMemory,     (SSDT_HANDLER)NtQueryVirtualMemory_handler);
    ssdt_register(SSDT_NtLockVirtualMemory,      (SSDT_HANDLER)NtLockVirtualMemory_handler);
    ssdt_register(SSDT_NtUnlockVirtualMemory,    (SSDT_HANDLER)NtUnlockVirtualMemory_handler);
    ssdt_register(SSDT_NtFlushVirtualMemory,     (SSDT_HANDLER)NtFlushVirtualMemory_handler);
    ssdt_register(SSDT_NtReadVirtualMemory,      (SSDT_HANDLER)NtReadVirtualMemory_handler);
    ssdt_register(SSDT_NtWriteVirtualMemory,     (SSDT_HANDLER)NtWriteVirtualMemory_handler);

    /* AWE stubs (0x0059-0x005B) */
    ssdt_register(SSDT_NtAllocateUserPhysicalPages, (SSDT_HANDLER)NtAWE_stub);
    ssdt_register(SSDT_NtFreeUserPhysicalPages,     (SSDT_HANDLER)NtAWE_stub);
    ssdt_register(SSDT_NtMapUserPhysicalPages,      (SSDT_HANDLER)NtAWE_stub);

    klog(LOG_INFO, "nt", "NT memory: 12 handlers registered (SSDT 0x0050-0x005B)");
}
