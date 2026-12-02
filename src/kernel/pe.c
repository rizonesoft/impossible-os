/* ============================================================================
 * pe.c -- PE32+ header parser and loader
 *
 * Loads PE32+ (Windows x64) executables for the exec dispatcher: maps the
 * headers and sections pe_preflight (pe_validate.c) accepted, resolves imports
 * through pe_walk_imports, parses .pdata and registers the module.
 * ============================================================================ */

#include "kernel/pe.h"
#include "kernel/pe_loader.h"
#include "kernel/le_bytes.h"
#include "kernel/exec.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "kernel/boot_init.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/swap.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/sched/spinlock.h"

/* ---- Helpers for identity-mapped copy ----------------------------------- */

extern void *memcpy(void *dst, const void *src, uint64_t n);
extern void *memset(void *s, int c, uint64_t n);

/* ---- Kernel-side Win32 export tables -------------------------------
 * Each table maps function names to SSDT service numbers. Tables are sorted
 * by name for binary search. Export entries are const -- no mutable state. */

static int pe_strcmp(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

/* Case-insensitive compare for DLL names (kernel32.dll vs KERNEL32.DLL) */
static int pe_stricmp(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)(uint8_t)ca - (int)(uint8_t)cb;
        a++; b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

/* kernel32.dll exports (sorted by name).
 *
 * Each entry is a name->SSDT-slot mapping. Per the existing pattern
 * (CreateFileA/W -> SSDT_NtCreateFile), the kernel-side table reserves
 * the syscall slot; the user-mode kernel32 trampoline (the
 * Win32 API surface TODO at todo/10-platform-services/TODO-08-win32-api-surface.md,
 * Console & Process API, not yet shipped) handles ANSI/Wide
 * conversion, GUID-string parsing, error-code mapping, and the
 * SystemFirmwareTableInformation packing for the firmware-table API.
 *
 * Adding a raw name->slot entry here does not by itself produce a
 * working Win32 call: the user-mode trampoline gap is tracked in the
 * Win32 API surface TODO with reciprocal XREFs.
 */
static const pe_export_entry_t s_kernel32_exports[] = {
    { "CloseHandle",                      SSDT_NtClose },
    { "CreateFileA",                      SSDT_NtCreateFile },
    { "CreateFileW",                      SSDT_NtCreateFile },
    { "EnumSystemFirmwareTables",         SSDT_NtQuerySystemInformation },
    { "ExitProcess",                      SSDT_NtTerminateProcess },
    { "GetFirmwareEnvironmentVariableA",  SSDT_NtQuerySystemEnvironmentValueEx },
    { "GetFirmwareEnvironmentVariableW",  SSDT_NtQuerySystemEnvironmentValueEx },
    { "GetLastError",                     SSDT_NtQueryInformationThread },
    { "GetSystemFirmwareTable",           SSDT_NtQuerySystemInformation },
    { "ReadFile",                         SSDT_NtReadFile },
    { "SetFirmwareEnvironmentVariableA",  SSDT_NtSetSystemEnvironmentValueEx },
    { "SetFirmwareEnvironmentVariableW",  SSDT_NtSetSystemEnvironmentValueEx },
    { "SetLastError",                     SSDT_NtSetInformationThread },
    { "WriteFile",                        SSDT_NtWriteFile },
};

/* ntdll.dll exports (sorted by name) */
/* Export names MUST be in strictly ascending order (case-sensitive byte
 * compare) because pe_lookup_export() below does binary search. Adding
 * an entry out of order silently breaks import resolution for every
 * name at or beyond the misplaced entry. The assertion in
 * pe_test_ntdll_exports_sorted() verifies this invariant at boot. */
static const pe_export_entry_t s_ntdll_exports[] = {
    { "NtAcceptConnectPort",         SSDT_NtAcceptConnectPort },
    { "NtAdjustGroupsToken",         SSDT_NtAdjustGroupsToken },
    { "NtAdjustPrivilegesToken",     SSDT_NtAdjustPrivilegesToken },
    { "NtAllocateLocallyUniqueId",   SSDT_NtAllocateLocallyUniqueId },
    { "NtAlpcAcceptConnectPort",     SSDT_NtAlpcAcceptConnectPort },
    { "NtAlpcCancelMessage",         SSDT_NtAlpcCancelMessage },
    { "NtAlpcConnectPort",           SSDT_NtAlpcConnectPort },
    { "NtAlpcConnectPortEx",         SSDT_NtAlpcConnectPortEx },
    { "NtAlpcCreatePort",            SSDT_NtAlpcCreatePort },
    { "NtAlpcCreatePortSection",     SSDT_NtAlpcCreatePortSection },
    { "NtAlpcCreateResourceReserve", SSDT_NtAlpcCreateResourceReserve },
    { "NtAlpcCreateSectionView",     SSDT_NtAlpcCreateSectionView },
    { "NtAlpcDeletePortSection",     SSDT_NtAlpcDeletePortSection },
    { "NtAlpcDeleteResourceReserve", SSDT_NtAlpcDeleteResourceReserve },
    { "NtAlpcDeleteSectionView",     SSDT_NtAlpcDeleteSectionView },
    { "NtAlpcDisconnectPort",        SSDT_NtAlpcDisconnectPort },
    { "NtAlpcQueryInformation",      SSDT_NtAlpcQueryInformation },
    { "NtAlpcQueryInformationMessage", SSDT_NtAlpcQueryInformationMessage },
    { "NtAlpcSendWaitReceivePort",   SSDT_NtAlpcSendWaitReceivePort },
    { "NtAlpcSetInformation",        SSDT_NtAlpcSetInformation },
    { "NtAreMappedFilesTheSame",     SSDT_NtAreMappedFilesTheSame },
    { "NtAssignProcessToJobObject",  SSDT_NtAssignProcessToJobObject },
    { "NtCancelTimer",               SSDT_NtCancelTimer },
    { "NtClose",                     SSDT_NtClose },
    { "NtCompleteConnectPort",       SSDT_NtCompleteConnectPort },
    { "NtConnectPort",               SSDT_NtConnectPort },
    { "NtCreateDirectoryObject",     SSDT_NtCreateDirectoryObject },
    { "NtCreateFile",                SSDT_NtCreateFile },
    { "NtCreateJobObject",           SSDT_NtCreateJobObject },
    { "NtCreateJobSet",              SSDT_NtCreateJobSet },
    { "NtCreateKey",                 SSDT_NtCreateKey },
    { "NtCreatePort",                SSDT_NtCreatePort },
    { "NtCreateSection",             SSDT_NtCreateSection },
    { "NtCreateSymbolicLinkObject",  SSDT_NtCreateSymbolicLinkObject },
    { "NtCreateTimer",               SSDT_NtCreateTimer },
    { "NtCreateWaitablePort",        SSDT_NtCreateWaitablePort },
    { "NtDeleteKey",                 SSDT_NtDeleteKey },
    { "NtDeleteValueKey",            SSDT_NtDeleteValueKey },
    { "NtEnumerateKey",              SSDT_NtEnumerateKey },
    { "NtEnumerateValueKey",         SSDT_NtEnumerateValueKey },
    { "NtExtendSection",             SSDT_NtExtendSection },
    { "NtFlushKey",                  SSDT_NtFlushKey },
    { "NtGetRandom",                 SSDT_NtGetRandom },
    { "NtImpersonateClientOfPort",   SSDT_NtImpersonateClientOfPort },
    { "NtIsProcessInJob",            SSDT_NtIsProcessInJob },
    { "NtListenPort",                SSDT_NtListenPort },
    { "NtLoadKey",                   SSDT_NtLoadKey },
    { "NtLoadKeyEx",                 SSDT_NtLoadKeyEx },
    { "NtMapViewOfSection",          SSDT_NtMapViewOfSection },
    { "NtNotifyChangeKey",           SSDT_NtNotifyChangeKey },
    { "NtOpenDirectoryObject",       SSDT_NtOpenDirectoryObject },
    { "NtOpenJobObject",             SSDT_NtOpenJobObject },
    { "NtOpenKey",                   SSDT_NtOpenKey },
    { "NtOpenKeyEx",                 SSDT_NtOpenKeyEx },
    { "NtOpenProcessToken",          SSDT_NtOpenProcessToken },
    { "NtOpenProcessTokenEx",        SSDT_NtOpenProcessTokenEx },
    { "NtOpenSection",               SSDT_NtOpenSection },
    { "NtOpenSymbolicLinkObject",    SSDT_NtOpenSymbolicLinkObject },
    { "NtOpenThreadToken",           SSDT_NtOpenThreadToken },
    { "NtOpenThreadTokenEx",         SSDT_NtOpenThreadTokenEx },
    { "NtOpenTimer",                 SSDT_NtOpenTimer },
    { "NtPledge",                    SSDT_NtPledge },
    { "NtPrivilegeCheck",            SSDT_NtPrivilegeCheck },
    { "NtQueryDirectoryObject",      SSDT_NtQueryDirectoryObject },
    { "NtQueryInformationJobObject", SSDT_NtQueryInformationJobObject },
    { "NtQueryInformationToken",     SSDT_NtQueryInformationToken },
    { "NtQueryKey",                  SSDT_NtQueryKey },
    { "NtQuerySection",              SSDT_NtQuerySection },
    { "NtQuerySymbolicLinkObject",   SSDT_NtQuerySymbolicLinkObject },
    { "NtQueryTimer",                SSDT_NtQueryTimer },
    { "NtQueryValueKey",             SSDT_NtQueryValueKey },
    { "NtReadFile",                  SSDT_NtReadFile },
    { "NtReadRequestData",           SSDT_NtReadRequestData },
    { "NtRenameKey",                 SSDT_NtRenameKey },
    { "NtReplyPort",                 SSDT_NtReplyPort },
    { "NtReplyWaitReceivePort",      SSDT_NtReplyWaitReceivePort },
    { "NtReplyWaitReceivePortEx",    SSDT_NtReplyWaitReceivePortEx },
    { "NtRequestPort",               SSDT_NtRequestPort },
    { "NtRequestWaitReplyPort",      SSDT_NtRequestWaitReplyPort },
    { "NtRestoreKey",                SSDT_NtRestoreKey },
    { "NtSaveKey",                   SSDT_NtSaveKey },
    { "NtSaveKeyEx",                 SSDT_NtSaveKeyEx },
    { "NtSecureConnectPort",         SSDT_NtSecureConnectPort },
    { "NtSetInformationJobObject",   SSDT_NtSetInformationJobObject },
    { "NtSetInformationToken",       SSDT_NtSetInformationToken },
    { "NtSetTimer",                  SSDT_NtSetTimer },
    { "NtSetTimerEx",                SSDT_NtSetTimerEx },
    { "NtSetValueKey",               SSDT_NtSetValueKey },
    { "NtTerminateJobObject",        SSDT_NtTerminateJobObject },
    { "NtTerminateProcess",          SSDT_NtTerminateProcess },
    { "NtUnloadKey",                 SSDT_NtUnloadKey },
    { "NtUnloadKeyEx",               SSDT_NtUnloadKeyEx },
    { "NtUnmapViewOfSection",        SSDT_NtUnmapViewOfSection },
    { "NtUnveil",                    SSDT_NtUnveil },
    { "NtWriteFile",                 SSDT_NtWriteFile },
    { "NtWriteRequestData",          SSDT_NtWriteRequestData },
};

/* DLL registry -- add new DLLs here */
#define PE_EXPORT_TABLE_COUNT(arr)  (sizeof(arr) / sizeof((arr)[0]))

static const pe_dll_exports_t s_dll_tables[] = {
    { "kernel32.dll", s_kernel32_exports, PE_EXPORT_TABLE_COUNT(s_kernel32_exports) },
    { "ntdll.dll",    s_ntdll_exports,    PE_EXPORT_TABLE_COUNT(s_ntdll_exports) },
};

#define PE_DLL_COUNT  (sizeof(s_dll_tables) / sizeof(s_dll_tables[0]))

/* Binary search for a function name in a sorted export table.
 * Returns SSDT index on success, or (uint32_t)-1 on not found. */
/* Walk every export table and count strict-ordering violations. The
 * binary search in pe_lookup_export() is correct only if each table
 * is sorted ascending by name; one misplaced entry silently breaks
 * import resolution. Exposed so tests (and boot-time gates) can assert
 * the invariant. Returns 0 if all tables are strictly sorted, else
 * the number of violations. */
int pe_exports_sorted_check(void)
{
    uint32_t dll_i;
    int violations = 0;

    for (dll_i = 0; dll_i < PE_DLL_COUNT; dll_i++) {
        const pe_dll_exports_t *dll = &s_dll_tables[dll_i];
        uint32_t i;

        for (i = 1; i < dll->count; i++) {
            if (pe_strcmp(dll->exports[i - 1].name,
                          dll->exports[i].name) >= 0) {
                violations++;
            }
        }
    }
    return violations;
}

static uint32_t pe_lookup_export(const pe_dll_exports_t *dll, const char *name)
{
    uint32_t lo = 0, hi = dll->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int cmp = pe_strcmp(dll->exports[mid].name, name);
        if (cmp < 0)
            lo = mid + 1;
        else if (cmp > 0)
            hi = mid;
        else
            return dll->exports[mid].ssdt_index;
    }
    return (uint32_t)-1;
}

/* Public introspection: resolve an ntdll export name to its SSDT index, or
 * (uint32_t)-1 if the name is not exported. Lets tests and boot-time gates
 * assert that a newly-wired native syscall is actually reachable through the
 * ntdll import surface (not just registered in the SSDT). */
uint32_t pe_ntdll_export_ssdt(const char *name)
{
    uint32_t dll_i;

    for (dll_i = 0; dll_i < PE_DLL_COUNT; dll_i++) {
        if (pe_strcmp(s_dll_tables[dll_i].dll_name, "ntdll.dll") == 0)
            return pe_lookup_export(&s_dll_tables[dll_i], name);
    }
    return (uint32_t)-1;
}

/* Find a DLL export table by name (case-insensitive). */
static const pe_dll_exports_t *pe_find_dll(const char *dll_name)
{
    uint32_t i;
    for (i = 0; i < PE_DLL_COUNT; i++) {
        if (pe_stricmp(s_dll_tables[i].dll_name, dll_name) == 0)
            return &s_dll_tables[i];
    }
    return (const pe_dll_exports_t *)0;
}

/* ---- Active PE image & demand-zero range registry -----------------------
 * Tracks every live PE32+ image's reserved VA interval and its heap-sized
 * list of demand-zero (zero-fill BSS / alignment tail) page runs. Kept compact
 * in .bss (~1 KiB for 32 slots); per-image run arrays live on the kernel heap
 * sized to `1 + num_sections` (at most 97 * 24 = 2328 bytes <= 4 KiB). */

#define PE_MAX_ACTIVE_IMAGES 32

typedef struct pe_dz_run {
    uint64_t start;  /* page-aligned start VA (inclusive) */
    uint64_t end;    /* page-aligned end VA (exclusive) */
    uint64_t flags;  /* VMM_FLAG_* to install on first touch */
} pe_dz_run_t;

#define PE_MAX_ALLOWED_CR3S 32

typedef struct pe_active_image {
    uint64_t     base;
    uint32_t     mapped_size;
    pe_dz_run_t *dz_runs;
    uint32_t     dz_count;
    uint32_t     dz_cap;
    uintptr_t    allowed_cr3s[PE_MAX_ALLOWED_CR3S];
    uint32_t     allowed_cr3_count;
    uint32_t     active_faults;
    uint8_t      backing_busy;
    uint8_t      in_use;
    uint8_t      unloading;
} pe_active_image_t;

static pe_active_image_t s_pe_images[PE_MAX_ACTIVE_IMAGES];
static spinlock_t        s_pe_lock = SPINLOCK_INIT;

static inline uintptr_t pe_active_cr3(void)
{
    uintptr_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & (uintptr_t)0x000FFFFFFFFFF000ULL;
}

static void pe_add_cr3_locked(pe_active_image_t *img, uintptr_t cr3)
{
    uint32_t k;
    cr3 &= (uintptr_t)0x000FFFFFFFFFF000ULL;
    if (!cr3 || cr3 == vmm_get_kernel_cr3())
        return;
    for (k = 0; k < img->allowed_cr3_count; k++) {
        if (img->allowed_cr3s[k] == cr3)
            return;
    }
    if (img->allowed_cr3_count < PE_MAX_ALLOWED_CR3S)
        img->allowed_cr3s[img->allowed_cr3_count++] = cr3;
}

static int pe_cr3_authorized_locked(const pe_active_image_t *img, uintptr_t cr3)
{
    uint32_t k;
    cr3 &= (uintptr_t)0x000FFFFFFFFFF000ULL;
    if (!cr3 || cr3 == vmm_get_kernel_cr3())
        return 1;
    for (k = 0; k < img->allowed_cr3_count; k++) {
        if (img->allowed_cr3s[k] == cr3)
            return 1;
    }
    return 0;
}

void pe_grant_cr3(uint64_t image_base, uintptr_t cr3)
{
    uint64_t rflags;
    uint32_t i;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (s_pe_images[i].in_use && !s_pe_images[i].unloading &&
            s_pe_images[i].base == image_base) {
            pe_add_cr3_locked(&s_pe_images[i], cr3);
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
}

void pe_inherit_cr3(uintptr_t parent_cr3, uintptr_t child_cr3)
{
    uint64_t rflags;
    uint32_t i;

    parent_cr3 &= (uintptr_t)0x000FFFFFFFFFF000ULL;
    child_cr3  &= (uintptr_t)0x000FFFFFFFFFF000ULL;
    if (!parent_cr3 || !child_cr3 || parent_cr3 == vmm_get_kernel_cr3())
        return;

    /* If any inherited parent image is currently unloading, wait for pe_unload
     * to finish unmapping and releasing its slot before publishing child grants
     * so a subsequent child exec can never run with retired translations live. */
    for (;;) {
        int wait_unloading = 0;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
            if (s_pe_images[i].in_use && s_pe_images[i].unloading &&
                pe_cr3_authorized_locked(&s_pe_images[i], parent_cr3)) {
                wait_unloading = 1;
                break;
            }
        }
        if (wait_unloading) {
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            __asm__ volatile("pause");
            continue;
        }
        for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
            if (s_pe_images[i].in_use && !s_pe_images[i].unloading &&
                pe_cr3_authorized_locked(&s_pe_images[i], parent_cr3)) {
                pe_add_cr3_locked(&s_pe_images[i], child_cr3);
            }
        }
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        break;
    }
}

void pe_revoke_cr3(uintptr_t cr3)
{
    uint64_t rflags;
    uint32_t i, k;

    cr3 &= (uintptr_t)0x000FFFFFFFFFF000ULL;
    if (!cr3)
        return;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (!s_pe_images[i].in_use)
            continue;
        for (k = 0; k < s_pe_images[i].allowed_cr3_count; k++) {
            if (s_pe_images[i].allowed_cr3s[k] == cr3) {
                s_pe_images[i].allowed_cr3s[k] =
                    s_pe_images[i].allowed_cr3s[--s_pe_images[i].allowed_cr3_count];
                break;
            }
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
}

int pe_revoke_cr3_keep(uintptr_t cr3, uint64_t keep_base)
{
    uint64_t detach_bases[PE_MAX_ACTIVE_IMAGES];
    uint64_t detach_sizes[PE_MAX_ACTIVE_IMAGES];
    uint32_t detach_slots[PE_MAX_ACTIVE_IMAGES];
    uint8_t  detach_ok[PE_MAX_ACTIVE_IMAGES];
    uint32_t detach_count = 0;
    uint64_t rflags;
    uint32_t i, k;
    int rc = 0;

    cr3 &= (uintptr_t)0x000FFFFFFFFFF000ULL;
    if (!cr3)
        return 0;

    /* Snapshot non-unloading images to detach and pin each via active_faults++
     * so pe_unload() drains in-flight hardware detaches before clearing
     * VMM_PTE_DETACHED markers and releasing the slot. If an inherited image
     * is currently unloading (its resident pages may still be mapped until
     * pe_unload completes Phase 3), wait for that unload to retire before
     * returning so exec never enters user mode with old translations live. */
    for (;;) {
        int wait_unloading = 0;
        detach_count = 0;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
            if (!s_pe_images[i].in_use || s_pe_images[i].base == keep_base)
                continue;
            for (k = 0; k < s_pe_images[i].allowed_cr3_count; k++) {
                if (s_pe_images[i].allowed_cr3s[k] == cr3) {
                    if (s_pe_images[i].unloading) {
                        wait_unloading = 1;
                    } else {
                        s_pe_images[i].active_faults++;
                        detach_slots[detach_count] = i;
                        detach_bases[detach_count] = s_pe_images[i].base;
                        detach_sizes[detach_count] = s_pe_images[i].mapped_size;
                        detach_ok[detach_count] = 0;
                        detach_count++;
                    }
                    break;
                }
            }
        }
        if (wait_unloading) {
            for (i = 0; i < detach_count; i++) {
                uint32_t s = detach_slots[i];
                if (s_pe_images[s].active_faults > 0)
                    s_pe_images[s].active_faults--;
            }
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            __asm__ volatile("pause");
            continue;
        }
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        break;
    }

    for (i = 0; i < detach_count; i++) {
        if (vmm_detach_user_range(cr3, (uintptr_t)detach_bases[i],
                                  (size_t)detach_sizes[i]) == 0) {
            detach_ok[i] = 1;
        } else {
            rc = -1;
        }
    }

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < detach_count; i++) {
        uint32_t s = detach_slots[i];
        if (detach_ok[i] && s_pe_images[s].in_use &&
            s_pe_images[s].base == detach_bases[i]) {
            for (k = 0; k < s_pe_images[s].allowed_cr3_count; k++) {
                if (s_pe_images[s].allowed_cr3s[k] == cr3) {
                    s_pe_images[s].allowed_cr3s[k] =
                        s_pe_images[s].allowed_cr3s[--s_pe_images[s].allowed_cr3_count];
                    break;
                }
            }
        }
        if (s_pe_images[s].active_faults > 0)
            s_pe_images[s].active_faults--;
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return rc;
}

/* Reserve [image_base, image_base + mapped_size) atomically BEFORE installing
 * any PTE or demand-zero run. Returns slot index >= 0 on success, -1 on
 * interval overlap or table full. */
static int pe_reserve_slot(uint64_t image_base, uint32_t mapped_size)
{
    uint64_t flags;
    uint64_t end = image_base + mapped_size;
    int free_slot = -1;
    uint32_t i;

    if (image_base == 0 || mapped_size == 0 || end < image_base)
        return -1;

    spin_lock_irqsave(&s_pe_lock, &flags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (!s_pe_images[i].in_use) {
            if (free_slot < 0)
                free_slot = (int)i;
            continue;
        }
        uint64_t ex_base = s_pe_images[i].base;
        uint64_t ex_end  = ex_base + s_pe_images[i].mapped_size;
        if (image_base < ex_end && end > ex_base) {
            spin_unlock_irqrestore(&s_pe_lock, flags);
            return -1;
        }
    }
    if (free_slot < 0) {
        spin_unlock_irqrestore(&s_pe_lock, flags);
        return -1;
    }

    s_pe_images[free_slot].base              = image_base;
    s_pe_images[free_slot].mapped_size       = mapped_size;
    s_pe_images[free_slot].dz_runs           = (pe_dz_run_t *)0;
    s_pe_images[free_slot].dz_count          = 0;
    s_pe_images[free_slot].dz_cap            = 0;
    s_pe_images[free_slot].allowed_cr3_count = 0;
    s_pe_images[free_slot].active_faults     = 0;
    s_pe_images[free_slot].backing_busy      = 0;
    s_pe_images[free_slot].in_use            = 1;
    s_pe_images[free_slot].unloading         = 0;
    pe_add_cr3_locked(&s_pe_images[free_slot], pe_active_cr3());

    spin_unlock_irqrestore(&s_pe_lock, flags);
    return free_slot;
}

static void pe_dz_append(pe_dz_run_t *runs, uint32_t *count, uint32_t cap,
                         uint64_t va, uint64_t flags)
{
    if (*count > 0) {
        pe_dz_run_t *prev = &runs[*count - 1];
        if (prev->end == va && prev->flags == flags) {
            prev->end = va + VMM_PAGE_SIZE;
            return;
        }
    }
    if (*count < cap) {
        runs[*count].start = va;
        runs[*count].end   = va + VMM_PAGE_SIZE;
        runs[*count].flags = flags;
        (*count)++;
    }
}

/* Lookup a demand-zero page VA under s_pe_lock. If pin_slot != NULL, pins the
 * slot via active_faults++ so pe_unload() drains in-flight backing before
 * tearing down mappings. Returns 1 on match, 0 otherwise. */
static int pe_dz_lookup(uint64_t page_va, uint64_t *flags_out,
                        uintptr_t active_cr3, int *auth_out, int *pin_slot)
{
    uint64_t rflags;
    uint32_t i, j;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (!s_pe_images[i].in_use || s_pe_images[i].unloading ||
            !s_pe_images[i].dz_runs)
            continue;
        if (page_va < s_pe_images[i].base ||
            page_va >= s_pe_images[i].base + s_pe_images[i].mapped_size)
            continue;
        for (j = 0; j < s_pe_images[i].dz_count; j++) {
            if (page_va >= s_pe_images[i].dz_runs[j].start &&
                page_va < s_pe_images[i].dz_runs[j].end) {
                *flags_out = s_pe_images[i].dz_runs[j].flags;
                if (auth_out)
                    *auth_out = pe_cr3_authorized_locked(&s_pe_images[i], active_cr3);
                if (pin_slot) {
                    s_pe_images[i].active_faults++;
                    *pin_slot = (int)i;
                }
                spin_unlock_irqrestore(&s_pe_lock, rflags);
                return 1;
            }
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return 0;
}

/* Check whether `page_va` falls inside any active (non-unloading) loaded PE
 * image span and report whether `active_cr3` is authorized for that image. */
static int pe_image_owns_va(uint64_t page_va, uintptr_t active_cr3, int *auth_out)
{
    uint64_t rflags;
    uint32_t i;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (!s_pe_images[i].in_use || s_pe_images[i].unloading)
            continue;
        if (page_va >= s_pe_images[i].base &&
            page_va < s_pe_images[i].base + s_pe_images[i].mapped_size) {
            if (auth_out)
                *auth_out = pe_cr3_authorized_locked(&s_pe_images[i], active_cr3);
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            return 1;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return 0;
}

/* Ensure the 4 KiB page containing `va` is backed by a zeroed physical frame.
 * Returns PE_DZ_FAULT_HANDLED (1) if already present or freshly backed,
 * PE_DZ_FAULT_DENIED (-2) if a non-present PAGE_NOACCESS leaf is found,
 * PE_DZ_FAULT_UNHANDLED (0) if swapped or outside DZ runs, or
 * PE_DZ_FAULT_OOM (-1) on allocation failure. */
/* Back a single demand-zero page for an ALREADY-AUTHORIZED, ALREADY-PINNED
 * image slot (`s_pe_images[slot].active_faults` incremented by caller) and
 * release the pin AFTER attaching the leaf into the active CR3. */
static int pe_ensure_page_backed_pinned(uint64_t page_va, int slot,
                                        uint64_t dz_flags)
{
    uintptr_t frame = 0;
    uint64_t saved_rflags, rflags;
    int res = PE_DZ_FAULT_OOM;

    if (!(dz_flags & VMM_FLAG_PRESENT)) {
        spin_lock_irqsave(&s_pe_lock, &rflags);
        if (s_pe_images[slot].active_faults > 0)
            s_pe_images[slot].active_faults--;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        return PE_DZ_FAULT_DENIED;
    }

    /* Disable local interrupts before claiming per-image backing ownership so
     * the holder can NEVER be preempted on this CPU while backing_busy == 1
     * (preventing any IRQ-off #PF on the same CPU from spinning on a suspended
     * installer), while keeping IRQL at PASSIVE_LEVEL during pmm_alloc_frame()
     * and vmm_map_page(). Serializing per-image backing also ensures at most
     * one installer allocates a data frame and page tables for a given absent
     * page at a time. */
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(saved_rflags) :: "memory");

    for (;;) {
        spin_lock_irqsave(&s_pe_lock, &rflags);
        if (s_pe_images[slot].unloading || !s_pe_images[slot].in_use) {
            if (s_pe_images[slot].active_faults > 0)
                s_pe_images[slot].active_faults--;
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            if (saved_rflags & 0x200ULL)
                __asm__ volatile("sti" ::: "memory");
            return PE_DZ_FAULT_UNHANDLED;
        }
        if (!s_pe_images[slot].backing_busy) {
            s_pe_images[slot].backing_busy = 1;
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            break;
        }
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        __asm__ volatile("pause");
    }

    /* Exclusive installer for `slot`: check if a prior installer already backed
     * this page (or if it is a non-present PAGE_NOACCESS / swapped page) before
     * allocating any frame. */
    {
        int need_resident_sync = 0;
        uint64_t raw_pte = vmm_query_pte_raw((uintptr_t)page_va);
        if ((raw_pte & VMM_FLAG_PRESENT) != 0) {
            res = PE_DZ_FAULT_HANDLED;
            need_resident_sync = 1;
        } else if (raw_pte != 0) {
            /* Backed page protected PAGE_NOACCESS (Present=0, phys!=0) or
             * swapped out: never overwrite its backing frame. */
            if (SWAP_IS_SWAPPED(raw_pte)) {
                int arc = vmm_attach_swapped_alias((uintptr_t)page_va);
                if (arc == 1) {
                    res = PE_DZ_FAULT_HANDLED;
                } else if (arc == 2) {
                    res = PE_DZ_FAULT_HANDLED;
                    need_resident_sync = 1;
                } else if (arc == -1 || arc == 0) {
                    res = PE_DZ_FAULT_OOM;
                } else {
                    res = PE_DZ_FAULT_DENIED;
                }
            } else {
                res = PE_DZ_FAULT_DENIED;
            }
        } else {
            frame = pmm_alloc_frame();
            if (frame) {
                memset(mm_phys_to_hhdm(frame), 0, VMM_PAGE_SIZE);
                if (vmm_map_page((uintptr_t)page_va, frame, dz_flags) == 0) {
                    res = PE_DZ_FAULT_HANDLED;
                    need_resident_sync = 1;
                } else {
                    pmm_free_frame(frame);
                }
            }
        }

        /* Attach the authorized resident leaf into the active CR3 WHILE the
         * reservation is still pinned by active_faults so pe_unload + same-base
         * reuse cannot replace the canonical leaf before attachment completes. */
        if (need_resident_sync && res == PE_DZ_FAULT_HANDLED) {
            int mrc = vmm_sync_kernel_slot_checked((uintptr_t)page_va);
            if (mrc == -1)
                res = PE_DZ_FAULT_OOM;
            else if (mrc == -2)
                res = PE_DZ_FAULT_DENIED;
        }
    }

    spin_lock_irqsave(&s_pe_lock, &rflags);
    s_pe_images[slot].backing_busy = 0;
    if (s_pe_images[slot].active_faults > 0)
        s_pe_images[slot].active_faults--;
    spin_unlock_irqrestore(&s_pe_lock, rflags);

    if (saved_rflags & 0x200ULL)
        __asm__ volatile("sti" ::: "memory");

    return res;
}

static int pe_ensure_page_backed(uint64_t va)
{
    uint64_t page_va = va & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    uint64_t dz_flags = 0;
    int slot = -1;

    if ((vmm_query_flags((uintptr_t)page_va) & VMM_FLAG_PRESENT) != 0)
        return PE_DZ_FAULT_HANDLED;

    if (!pe_dz_lookup(page_va, &dz_flags, pe_active_cr3(), (int *)0, &slot))
        return PE_DZ_FAULT_UNHANDLED;

    return pe_ensure_page_backed_pinned(page_va, slot, dz_flags);
}

int pe_handle_demand_zero_fault(uintptr_t fault_addr, uint64_t err_code)
{
    uint64_t page_va = (uint64_t)fault_addr & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    uint64_t dz_flags = 0;
    uint64_t raw_pte;
    uintptr_t cur_cr3 = pe_active_cr3();
    int authorized = 0;
    int pin_slot = -1;
    int is_dz;
    int rc = PE_DZ_FAULT_UNHANDLED;

    is_dz = pe_dz_lookup(page_va, &dz_flags, cur_cr3, &authorized, &pin_slot);
    if (!is_dz && !pe_image_owns_va(page_va, cur_cr3, &authorized))
        return PE_DZ_FAULT_UNHANDLED;

    /* Reserved-bit (bit 3) faults indicate corrupt page tables and remain
     * unhandled; protection-key (bit 5 / PKRU) and shadow-stack (bit 6)
     * violations on an owned PE page are access denials (never retried via
     * INVLPG and never fatal to the kernel on a ring-3 fault). */
    if ((err_code & 0x8ULL) != 0) {
        rc = PE_DZ_FAULT_UNHANDLED;
        goto out_unpin;
    }
    if ((err_code & (0x20ULL | 0x40ULL)) != 0) {
        rc = PE_DZ_FAULT_DENIED;
        goto out_unpin;
    }

    /* Enforce explicit CR3-to-image authorization (independent of header
     * residency) so an unrelated CR3 that inherited kernel PDPT slots can
     * never back or mirror another process's PE image, while the rightful
     * owner can still first-touch BSS even if the header is PAGE_NOACCESS. */
    if (!authorized) {
        rc = (err_code & 0x4ULL) ? PE_DZ_FAULT_DENIED : PE_DZ_FAULT_UNHANDLED;
        goto out_unpin;
    }

    /* Classify once against the current leaf PTE. For eager (non-DZ) PE pages,
     * read the ACTIVE CR3 leaf so an unrelated address space whose PDPT slot
     * was never mirrored can NEVER acquire another process's eager PE mapping
     * on fault via vmm_sync_kernel_slot(). */
    raw_pte = is_dz ? vmm_query_pte_raw((uintptr_t)page_va)
                    : vmm_read_active_pte((uintptr_t)page_va);
    if ((raw_pte & VMM_FLAG_PRESENT) != 0) {
        if ((err_code & 0x2ULL) != 0 && !(raw_pte & VMM_FLAG_WRITABLE)) {
            rc = PE_DZ_FAULT_DENIED;
            goto out_unpin;
        }
        if ((err_code & 0x10ULL) != 0 && (raw_pte & VMM_FLAG_NX) != 0) {
            rc = PE_DZ_FAULT_DENIED;
            goto out_unpin;
        }
        if ((err_code & 0x4ULL) != 0 && !(raw_pte & VMM_FLAG_USER)) {
            rc = PE_DZ_FAULT_DENIED;
            goto out_unpin;
        }
        /* All effective permissions now permit the access: attach into the
         * active CR3 (while pinned for DZ) and propagate OOM/refusal instead
         * of retrying indefinitely on an absent hardware leaf. */
        if (is_dz) {
            int mrc = vmm_sync_kernel_slot_checked((uintptr_t)page_va);
            if (mrc == -1)
                rc = PE_DZ_FAULT_OOM;
            else if (mrc == -2)
                rc = PE_DZ_FAULT_DENIED;
            else
                rc = PE_DZ_FAULT_HANDLED;
        } else {
            vmm_flush_tlb((uintptr_t)page_va);
            rc = PE_DZ_FAULT_HANDLED;
        }
        goto out_unpin;
    }

    /* Non-present AND non-zero PTE: either swapped out (attach authorized
     * swap alias while pinned for DZ ONLY if not already visible; handle
     * concurrent swap-in completion; contain permanent ring-3 pager failures
     * via PE_DZ_FAULT_OOM instead of panicking the kernel) or backed
     * PAGE_NOACCESS (deny and preserve backing frame). */
    if (raw_pte != 0) {
        if (SWAP_IS_SWAPPED(raw_pte)) {
            if (!is_dz) {
                rc = (err_code & 0x4ULL) ? PE_DZ_FAULT_OOM : PE_DZ_FAULT_UNHANDLED;
                goto out_unpin;
            }
            {
                int arc = vmm_attach_swapped_alias((uintptr_t)page_va);
                if (arc == 1) {
                    rc = PE_DZ_FAULT_HANDLED;
                } else if (arc == 2) {
                    /* Concurrent swap-in made the canonical leaf resident:
                     * verify current permissions and attach the leaf. */
                    uint64_t live_pte = vmm_query_pte_raw((uintptr_t)page_va);
                    if ((live_pte & VMM_FLAG_PRESENT) == 0) {
                        rc = (err_code & 0x4ULL) ? PE_DZ_FAULT_OOM
                                                 : PE_DZ_FAULT_UNHANDLED;
                    } else if (((err_code & 0x2ULL) != 0 && !(live_pte & VMM_FLAG_WRITABLE)) ||
                               ((err_code & 0x10ULL) != 0 && (live_pte & VMM_FLAG_NX) != 0) ||
                               ((err_code & 0x4ULL) != 0 && !(live_pte & VMM_FLAG_USER))) {
                        rc = PE_DZ_FAULT_DENIED;
                    } else {
                        int mrc = vmm_sync_kernel_slot_checked((uintptr_t)page_va);
                        rc = (mrc == -1) ? PE_DZ_FAULT_OOM
                           : (mrc == -2) ? PE_DZ_FAULT_DENIED
                                         : PE_DZ_FAULT_HANDLED;
                    }
                } else if (arc == -1) {
                    rc = PE_DZ_FAULT_OOM;
                } else if (arc == 0) {
                    /* Swap marker was already visible: swap_handle_fault()
                     * already ran and failed permanently (OOM / short read).
                     * Terminate ring-3 cleanly instead of reaching panic. */
                    rc = (err_code & 0x4ULL) ? PE_DZ_FAULT_OOM
                                             : PE_DZ_FAULT_UNHANDLED;
                } else {
                    rc = PE_DZ_FAULT_DENIED;
                }
            }
            goto out_unpin;
        }
        rc = PE_DZ_FAULT_DENIED;
        goto out_unpin;
    }

    /* Non-DZ address with zero active PTE: never mirror; contain ring-3 faults
     * as process-local access violation while preserving ring-0 uaccess fixup. */
    if (!is_dz) {
        rc = (err_code & 0x4ULL) ? PE_DZ_FAULT_DENIED : PE_DZ_FAULT_UNHANDLED;
        goto out_unpin;
    }

    /* Genuinely untouched deferred BSS (raw_pte == 0): enforce original
     * section permissions before backing. A no-access section (Present clear
     * in dz_flags) denies all accesses without allocating any frame. */
    if (!(dz_flags & VMM_FLAG_PRESENT) ||
        ((err_code & 0x2ULL) != 0 && !(dz_flags & VMM_FLAG_WRITABLE)) ||
        ((err_code & 0x10ULL) != 0 && (dz_flags & VMM_FLAG_NX) != 0) ||
        ((err_code & 0x4ULL) != 0 && !(dz_flags & VMM_FLAG_USER))) {
        rc = PE_DZ_FAULT_DENIED;
        goto out_unpin;
    }

    /* Transfer our active_faults pin directly into pe_ensure_page_backed_pinned
     * without ever releasing it between authorization and hardware attachment. */
    return pe_ensure_page_backed_pinned(page_va, pin_slot, dz_flags);

out_unpin:
    if (pin_slot >= 0) {
        uint64_t rflags;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        if (s_pe_images[pin_slot].active_faults > 0)
            s_pe_images[pin_slot].active_faults--;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
    }
    return rc;
}

/* ---- Import resolver ----------------------------------------------- */

typedef struct pe_import_ctx {
    uint64_t image_base;
    int      alloc_failed;
} pe_import_ctx_t;

/* Write an 8-byte LE value into an IAT entry at user VA `va`. The PE/COFF spec
 * does NOT require the ILT/IAT to be 8-aligned, so an entry may straddle a 4 KiB
 * page boundary; user pages are per-page frames whose virtual neighbours are NOT
 * physical neighbours, so a naive 8-byte write off the first byte's physical
 * address could corrupt an unrelated frame. Back any demand-zero page first so
 * IAT writes into zero-fill pages succeed cleanly or fail recoverably on OOM. */
static int pe_write_iat_entry(pe_import_ctx_t *ictx, uint64_t va, uint64_t value)
{
    int b;
    int brc = pe_ensure_page_backed(va);

    if (brc != PE_DZ_FAULT_HANDLED) {
        if (brc == PE_DZ_FAULT_OOM)
            ictx->alloc_failed = 1;
        return 0;
    }
    if ((va & (VMM_PAGE_SIZE - 1)) <= (VMM_PAGE_SIZE - PE_THUNK64_SIZE)) {
        uintptr_t phys = vmm_get_physical((uintptr_t)va);
        if (phys == 0)
            return 0;
        uint8_t *p = (uint8_t *)mm_phys_to_hhdm(phys);
        for (b = 0; b < PE_THUNK64_SIZE; b++)
            p[b] = (uint8_t)(value >> (b * 8));
        return 1;
    }

    brc = pe_ensure_page_backed(va + PE_THUNK64_SIZE - 1);
    if (brc != PE_DZ_FAULT_HANDLED) {
        if (brc == PE_DZ_FAULT_OOM)
            ictx->alloc_failed = 1;
        return 0;
    }
    {
        uintptr_t phys[PE_THUNK64_SIZE];
        for (b = 0; b < PE_THUNK64_SIZE; b++) {
            phys[b] = vmm_get_physical((uintptr_t)(va + b));
            if (phys[b] == 0)
                return 0;
        }
        for (b = 0; b < PE_THUNK64_SIZE; b++)
            *(uint8_t *)mm_phys_to_hhdm(phys[b]) = (uint8_t)(value >> (b * 8));
    }
    return 1;
}

/* The import walk itself (every bound on the file's descriptors, thunks and
 * names) is pe_walk_imports in pe_validate.c, which the host fuzzer runs; the
 * loader supplies the export tables, recoverable demand-zero backing, and the
 * page-aware IAT write. */

static const void *pe_import_find_dll(void *ctx, const char *dll_name)
{
    (void)ctx;
    return pe_find_dll(dll_name);
}

static uint32_t pe_import_lookup(void *ctx, const void *dll, const char *func)
{
    (void)ctx;
    return pe_lookup_export((const pe_dll_exports_t *)dll, func);
}

static int pe_import_ensure_readable(void *ctx, uint32_t rva, uint32_t len)
{
    pe_import_ctx_t *ictx = (pe_import_ctx_t *)ctx;
    uint64_t start_page, end_page, va;

    if (len == 0)
        return 1;
    start_page = (ictx->image_base + rva) & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    end_page   = (ictx->image_base + rva + len - 1) & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    for (va = start_page; va <= end_page; va += VMM_PAGE_SIZE) {
        int brc = pe_ensure_page_backed(va);
        if (brc != PE_DZ_FAULT_HANDLED) {
            if (brc == PE_DZ_FAULT_OOM)
                ictx->alloc_failed = 1;
            return 0;
        }
    }
    return 1;
}

static int pe_import_write(void *ctx, uint32_t iat_rva, uint64_t value)
{
    pe_import_ctx_t *ictx = (pe_import_ctx_t *)ctx;
    return pe_write_iat_entry(ictx, ictx->image_base + iat_rva, value);
}

/* Resolve every import of the image mapped at image_base. Returns the total
 * resolved count, or -1 on a structural or allocation error (*alloc_failed_out
 * distinguishes OOM from malformed table). */
static int pe_resolve_imports(uint64_t image_base, uint32_t size_of_image,
                              uint32_t num_rva_sizes,
                              const uint8_t *opt, int *alloc_failed_out)
{
    pe_import_ctx_t ictx;
    pe_import_ops_t ops;
    int ret;

    if (alloc_failed_out) *alloc_failed_out = 0;
    if (num_rva_sizes <= PE_DIR_IMPORT)
        return 0;
    ictx.image_base = image_base;
    ictx.alloc_failed = 0;
    ops.find_dll = pe_import_find_dll;
    ops.lookup = pe_import_lookup;
    ops.write_iat = pe_import_write;
    ops.ensure_readable = pe_import_ensure_readable;
    ops.ctx = &ictx;
    /* The mapped image is at image_base in the current address space. */
    ret = pe_walk_imports((const uint8_t *)image_base, size_of_image,
        le32_at(PE_DATA_DIR_FIELD(opt, PE_DIR_IMPORT, VirtualAddress)),
        le32_at(PE_DATA_DIR_FIELD(opt, PE_DIR_IMPORT, Size)),
        &ops, (uint32_t *)0);
    if (alloc_failed_out) *alloc_failed_out = ictx.alloc_failed;
    return ret;
}

/* ---- Rollback / teardown ------------------------------------------------ */

/* Release a freshly reserved slot that has NOT installed any PTEs yet
 * (e.g., preferred-base collision with an existing foreign mapping, or OOM
 * allocating the demand-zero table). Never touches any PTE. */
static void pe_release_empty_slot(int slot)
{
    uint64_t rflags;
    if (slot < 0 || slot >= PE_MAX_ACTIVE_IMAGES)
        return;
    spin_lock_irqsave(&s_pe_lock, &rflags);
    s_pe_images[slot].in_use        = 0;
    s_pe_images[slot].unloading     = 0;
    s_pe_images[slot].base          = 0;
    s_pe_images[slot].mapped_size   = 0;
    s_pe_images[slot].dz_runs       = (pe_dz_run_t *)0;
    s_pe_images[slot].dz_count      = 0;
    s_pe_images[slot].dz_cap        = 0;
    s_pe_images[slot].active_faults = 0;
    s_pe_images[slot].backing_busy  = 0;
    spin_unlock_irqrestore(&s_pe_lock, rflags);
}

/* Detach the active image slot, free its demand-zero run table, and unmap
 * every present page inside [image_base, image_base + mapped_size). Only
 * touches pages that are present (demand-zero pages that were never faulted
 * in have no frame to free). */
void pe_unload(uint64_t image_base)
{
    uint64_t rflags;
    uint32_t mapped_size = 0;
    pe_dz_run_t *runs = (pe_dz_run_t *)0;
    int slot = -1;
    uint32_t i;

    if (image_base == 0)
        return;

    /* Phase 1: exclusively claim the slot for unload and retire it from
     * demand-zero fault lookup immediately. */
    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (s_pe_images[i].in_use && !s_pe_images[i].unloading &&
            s_pe_images[i].base == image_base) {
            s_pe_images[i].unloading = 1;
            mapped_size = s_pe_images[i].mapped_size;
            slot = (int)i;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);

    if (slot < 0)
        return;

    /* Remove crash/unwind metadata before unmapping .pdata pages. */
    (void)exec_unregister_module(image_base);

    /* Phase 2: drain any in-flight demand-zero fault handler on another CPU. */
    for (;;) {
        uint32_t active;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        active = s_pe_images[slot].active_faults;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        if (active == 0)
            break;
        __asm__ volatile("pause");
    }

    /* Phase 3: unmap every present page and return its frame to PMM while the
     * VA interval is still reserved (so no new load can reuse image_base until
     * all PTEs are cleared), then reclaim any empty intermediate page tables
     * created for this image. */
    if (mapped_size > 0) {
        uint32_t num_pages = mapped_size / VMM_PAGE_SIZE;
        const uint64_t pt_span = 2ULL * 1024ULL * 1024ULL; /* 2 MiB per PT */
        uint64_t va;
        for (i = 0; i < num_pages; i++) {
            uintptr_t pva = (uintptr_t)(image_base + (uint64_t)i * VMM_PAGE_SIZE);
            if (vmm_query_pte_raw(pva) != 0)
                vmm_unmap_page(pva, 1);  /* free_frame = 1: return frame to PMM */
        }
        va = image_base;
        while (va < image_base + (uint64_t)mapped_size) {
            vmm_reclaim_empty_tables((uintptr_t)va);
            uint64_t next = (va & ~(pt_span - 1ULL)) + pt_span;
            if (next <= va)
                break;
            va = next;
        }
        /* Clear VMM_PTE_DETACHED markers for this retired reservation across
         * all tracked user roots while the slot is still held, so future loads
         * reusing [image_base, image_base + mapped_size) do not inherit stale
         * holes while revocations for other still-live images stay intact. */
        vmm_clear_user_detached_range((uintptr_t)image_base, (size_t)mapped_size);
    }

    /* Phase 4: release the reservation slot and free its demand-zero table. */
    spin_lock_irqsave(&s_pe_lock, &rflags);
    runs = s_pe_images[slot].dz_runs;
    s_pe_images[slot].in_use        = 0;
    s_pe_images[slot].unloading     = 0;
    s_pe_images[slot].base          = 0;
    s_pe_images[slot].mapped_size   = 0;
    s_pe_images[slot].dz_runs       = (pe_dz_run_t *)0;
    s_pe_images[slot].dz_count      = 0;
    s_pe_images[slot].dz_cap        = 0;
    s_pe_images[slot].active_faults = 0;
    s_pe_images[slot].backing_busy  = 0;
    spin_unlock_irqrestore(&s_pe_lock, rflags);

    if (runs)
        kfree(runs);
}

/* ---- Section loader ------------------------------------------------
 *
 * SMP note: PMM and VMM do not currently have spinlocks. This is a
 * pre-existing system-wide limitation (ELF loader has the same issue).
 * PE section loading is called from task_exec, which is serial per-process.
 * PMM/VMM SMP safety is tracked in TODO-22 (kernel bulletproofing). */

/* Map one file-backed page: allocate frame, zero via HHDM, copy data, map at VA.
 * Increments *total_pages on success. Returns 0 or -1. */
static int pe_map_one_page(uint64_t va, const uint8_t *data,
                           uint32_t data_offset, uint32_t copy_len,
                           uint64_t flags, uint32_t *total_pages)
{
    uintptr_t frame = pmm_alloc_frame();
    if (!frame) {
        klog(LOG_ERROR, "pe", "Failed to allocate frame for VA 0x%x", va);
        return -1;
    }

    void *dst = mm_phys_to_hhdm(frame);
    memset(dst, 0, VMM_PAGE_SIZE);
    if (copy_len > 0 && data)
        memcpy(dst, data + data_offset, copy_len);

    if (vmm_map_page((uintptr_t)va, frame, flags) != 0) {
        klog(LOG_ERROR, "pe", "Failed to map page at VA 0x%x", va);
        pmm_free_frame(frame);   /* never mapped, so rollback cannot reach it */
        return -1;
    }

    (*total_pages)++;
    return 0;
}

/* ---- Loader entry points ------------------------------------------------ */

int pe_load_ex(const uint8_t *data, uint64_t size, uint64_t *entry_va_out)
{
    pe_validate_result_t v;
    pe_image_layout_t lay;
    int slot;
    pe_dz_run_t *dz_runs;
    uint32_t dz_cap;
    uint32_t dz_count = 0;

    if (entry_va_out)
        *entry_va_out = 0;

    if (pe_preflight(data, size, &v, &lay) != 0) {
        int err = (v.pe_err != PE_OK) ? v.pe_err : PE_ERR_BAD_LAYOUT;
        klog(LOG_ERROR, "pe", "pe_load: %s", pe_strerror(err));
        return err;
    }

    uint64_t image_base = lay.image_base;
    uint32_t size_of_image = lay.size_of_image;
    uint32_t size_of_headers = lay.size_of_headers;
    uint32_t entry_rva = lay.entry_rva;
    uint32_t num_rva_sizes = lay.num_rva_sizes;
    uint32_t total_pages_mapped = 0;
    uint32_t total_pages_dz = 0;
    uint64_t entry_va = image_base + entry_rva;

    /* Reserve the full aligned span atomically BEFORE changing any PTE so a
     * preferred-base collision can never overwrite a live image or expose
     * stale bytes under a lazy BSS run. */
    slot = pe_reserve_slot(image_base, lay.mapped_size);
    if (slot < 0) {
        klog(LOG_ERROR, "pe", "pe_load: %s (range 0x%x+0x%x collides)",
             pe_strerror(PE_ERR_ALLOC), image_base, (uint64_t)lay.mapped_size);
        return PE_ERR_ALLOC;
    }
    /* Clear any stale VMM_PTE_DETACHED markers for this freshly reserved range
     * in the active root (closes any fork-behind-unload-sweep window). */
    vmm_clear_active_detached_range((uintptr_t)image_base, (size_t)lay.mapped_size);

    /* Confirm no page in [image_base, image_base + mapped_size) is already
     * occupied in kernel_pml4 (present, PAGE_NOACCESS, or swapped) before
     * modifying any mapping. On collision, release ONLY our empty reservation
     * slot -- never unmap or free foreign PTEs. */
    {
        uint32_t expected_pages = lay.mapped_size / VMM_PAGE_SIZE;
        uint32_t p;
        for (p = 0; p < expected_pages; p++) {
            uintptr_t va = (uintptr_t)(image_base + (uint64_t)p * VMM_PAGE_SIZE);
            if (vmm_query_pte_raw(va) != 0) {
                klog(LOG_ERROR, "pe", "pe_load: VA 0x%x already mapped", va);
                pe_release_empty_slot(slot);
                return PE_ERR_ALLOC;
            }
        }
    }

    /* Heap-allocate demand-zero run storage sized to `1 + num_sections`
     * (at most 1 zero-fill tail for headers + 1 per section <= 97 runs). */
    dz_cap = 1u + (uint32_t)v.num_sections;
    dz_runs = (pe_dz_run_t *)kmalloc((uint64_t)dz_cap * sizeof(pe_dz_run_t));
    if (!dz_runs) {
        klog(LOG_ERROR, "pe", "pe_load: %s (demand-zero table)",
             pe_strerror(PE_ERR_ALLOC));
        pe_release_empty_slot(slot);
        return PE_ERR_ALLOC;
    }

    /* ---- Map PE headers at ImageBase ---- */
    {
        /* The headers' whole aligned span: file-backed pages map eagerly,
         * pure zero-fill padding pages defer to demand-zero. */
        uint32_t hdr_pages = (uint32_t)(pe_align_up(size_of_headers,
                                                    lay.section_alignment) /
                                        VMM_PAGE_SIZE);
        uint64_t hdr_flags = VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_NX;
        uint32_t p;
        for (p = 0; p < hdr_pages; p++) {
            uint32_t offset = p * VMM_PAGE_SIZE;
            uint32_t copy_len = VMM_PAGE_SIZE;
            if (offset >= size_of_headers)
                copy_len = 0;
            else if (offset + copy_len > size_of_headers)
                copy_len = size_of_headers - offset;
            if (offset + copy_len > size)
                copy_len = (offset < size) ? (uint32_t)(size - offset) : 0;

            if (copy_len == 0) {
                pe_dz_append(dz_runs, &dz_count, dz_cap,
                             image_base + offset, hdr_flags);
                total_pages_dz++;
            } else if (pe_map_one_page(image_base + offset, data, offset,
                                       copy_len, hdr_flags,
                                       &total_pages_mapped) != 0) {
                kfree(dz_runs);
                pe_unload(image_base);
                return PE_ERR_ALLOC;
            }
        }
    }

    /* ---- Map sections ---- */
    {
        uint16_t s;
        for (s = 0; s < v.num_sections; s++) {
            uint32_t sec_rva = le32_at(
                PE_SECTION_FIELD(v.sections, s, VirtualAddress));
            uint32_t raw_sz = le32_at(
                PE_SECTION_FIELD(v.sections, s, SizeOfRawData));
            uint32_t raw_ptr = le32_at(
                PE_SECTION_FIELD(v.sections, s, PointerToRawData));
            uint32_t chars = le32_at(
                PE_SECTION_FIELD(v.sections, s, Characteristics));

            /* Map the section's whole aligned span (the next section starts
             * at its end); pure zero-fill pages (BSS, alignment tail) are
             * recorded for demand-zero backing on first touch. */
            uint32_t span = pe_section_span(v.sections, s);
            if (span == 0)
                continue;
            if (raw_sz > span)
                raw_sz = span;   /* file bytes past the section's size are not loaded */

            uint32_t num_pages = (uint32_t)((pe_align_up((uint64_t)sec_rva + span,
                                                         lay.section_alignment) -
                                             sec_rva) / VMM_PAGE_SIZE);

            /* Page flags from Characteristics: when none of READ/WRITE/EXECUTE
             * are set (PAGE_NOACCESS), map eager pages non-present (flags = 0,
             * preserving the backing frame) and record deferred runs with
             * flags = 0 so reads/writes/execs deny without allocating frames. */
            uint64_t flags = 0;
            if (chars & (PE_SCN_MEM_READ | PE_SCN_MEM_WRITE |
                         PE_SCN_MEM_EXECUTE)) {
                flags = VMM_FLAG_PRESENT | VMM_FLAG_USER;
                if (chars & PE_SCN_MEM_WRITE)
                    flags |= VMM_FLAG_WRITABLE;
                if (!(chars & PE_SCN_MEM_EXECUTE))
                    flags |= VMM_FLAG_NX;
            }

            uint32_t p;
            for (p = 0; p < num_pages; p++) {
                uint32_t page_off = p * VMM_PAGE_SIZE;
                uint32_t copy_len = 0;

                if (page_off < raw_sz && raw_ptr + page_off < size) {
                    copy_len = VMM_PAGE_SIZE;
                    if (page_off + copy_len > raw_sz)
                        copy_len = raw_sz - page_off;
                    if (raw_ptr + page_off + copy_len > size)
                        copy_len = (uint32_t)(size - raw_ptr - page_off);
                }

                if (copy_len == 0) {
                    pe_dz_append(dz_runs, &dz_count, dz_cap,
                                 image_base + sec_rva + page_off, flags);
                    if (flags & VMM_FLAG_PRESENT)
                        total_pages_dz++;
                } else if (pe_map_one_page(image_base + sec_rva + page_off,
                                           data, raw_ptr + page_off, copy_len,
                                           flags, &total_pages_mapped) != 0) {
                    kfree(dz_runs);
                    pe_unload(image_base);
                    return PE_ERR_ALLOC;
                }
            }

            /* Log section */
            char name[PE_SECTION_NAME_SIZE + 1];
            uint32_t ni;
            for (ni = 0; ni < PE_SECTION_NAME_SIZE; ni++)
                name[ni] = PE_SECTION_FIELD(v.sections, s, Name)[ni];
            name[PE_SECTION_NAME_SIZE] = 0;

            klog(LOG_DEBUG, "pe", "Mapped section '%s' at 0x%x (%s%s%s)",
                 name, image_base + sec_rva,
                 (chars & PE_SCN_MEM_READ) ? "R" : "",
                 (chars & PE_SCN_MEM_WRITE) ? "W" : "",
                 (chars & PE_SCN_MEM_EXECUTE) ? "X" : "");
        }
    }

    /* Admission check: refuse an image whose deferred demand-zero pages exceed
     * currently available physical frames so a valid BSS load does not admit an
     * impossible footprint. */
    if (total_pages_dz > 0 && pmm_get_free_frames() < (uint64_t)total_pages_dz) {
        klog(LOG_ERROR, "pe",
             "pe_load: %s (need %u demand-zero frames, only %u free)",
             pe_strerror(PE_ERR_ALLOC), (uint64_t)total_pages_dz,
             pmm_get_free_frames());
        kfree(dz_runs);
        pe_unload(image_base);
        return PE_ERR_ALLOC;
    }

    /* Publish demand-zero runs on the active image slot BEFORE import
     * resolution so recoverable backing (pe_import_ensure_readable /
     * pe_write_iat_entry) and pe_unload() both own dz_runs from here on. */
    {
        uint64_t rflags;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        s_pe_images[slot].dz_runs  = dz_runs;
        s_pe_images[slot].dz_count = dz_count;
        s_pe_images[slot].dz_cap   = dz_cap;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
    }

    /* If running on a per-process CR3 (e.g. forked task_exec), mirror any
     * newly-created kernel_pml4 PDPT/PML4 slots covering the image before
     * pe_resolve_imports() dereferences image_base in the active address space. */
    {
        const uint64_t slot_step = 1ULL << 30; /* 1 GiB PDPT slot */
        uint64_t sync_va = image_base;
        uint64_t sync_end = image_base + (uint64_t)lay.mapped_size;
        while (sync_va < sync_end) {
            vmm_sync_kernel_slot((uintptr_t)sync_va);
            uint64_t next = (sync_va & ~(slot_step - 1ULL)) + slot_step;
            if (next <= sync_va)
                break;
            sync_va = next;
        }
    }

    /* ---- Resolve imports ---- */
    {
        int alloc_failed = 0;
        int import_ret = pe_resolve_imports(image_base, size_of_image,
                                            num_rva_sizes, v.opt,
                                            &alloc_failed);
        if (import_ret < 0) {
            int err = alloc_failed ? PE_ERR_ALLOC : PE_ERR_IMPORTS;
            klog(LOG_ERROR, "pe",
                 "pe_load: %s -- rolling back %u mapped + %u demand-zero pages",
                 pe_strerror(err), (uint64_t)total_pages_mapped,
                 (uint64_t)total_pages_dz);
            pe_unload(image_base);
            return err;
        }
    }

    /* ---- Parse .pdata ---- */
    uint64_t pdata_base = 0;
    uint64_t pdata_size_val = 0;

    if (num_rva_sizes > PE_DIR_EXCEPTION) {
        uint32_t pdata_rva = le32_at(
            PE_DATA_DIR_FIELD(v.opt, PE_DIR_EXCEPTION, VirtualAddress));
        uint32_t pdata_sz = le32_at(
            PE_DATA_DIR_FIELD(v.opt, PE_DIR_EXCEPTION, Size));

        /* Validate .pdata range within image and eagerly back any deferred
         * pages it spans so kernel unwind reads (RtlLookupFunctionEntry /
         * pdata_search) never take an unrecoverable demand-zero OOM fault. */
        if (pdata_rva != 0 && pdata_sz != 0) {
            uint64_t pdata_end = (uint64_t)pdata_rva + pdata_sz;
            if (pdata_end > pdata_rva && pdata_end <= size_of_image) {
                uint64_t start_page = (image_base + pdata_rva) &
                                      ~(uint64_t)(VMM_PAGE_SIZE - 1);
                uint64_t end_page   = (image_base + pdata_end - 1) &
                                      ~(uint64_t)(VMM_PAGE_SIZE - 1);
                uint64_t pva;
                for (pva = start_page; pva <= end_page; pva += VMM_PAGE_SIZE) {
                    int brc = pe_ensure_page_backed(pva);
                    if (brc != PE_DZ_FAULT_HANDLED) {
                        int err = (brc == PE_DZ_FAULT_OOM) ? PE_ERR_ALLOC
                                                           : PE_ERR_BAD_LAYOUT;
                        klog(LOG_ERROR, "pe",
                             "pe_load: %s (backing .pdata page 0x%x)",
                             pe_strerror(err), pva);
                        pe_unload(image_base);
                        return err;
                    }
                }
                pdata_base = image_base + pdata_rva;
                pdata_size_val = pdata_sz;
                klog(LOG_INFO, "pe",
                     "pe: mapped %u sections, .pdata at 0x%x (%u entries)",
                     (uint64_t)v.num_sections, pdata_base,
                     pdata_sz / 12);
            } else {
                klog(LOG_WARN, "pe",
                     ".pdata RVA 0x%x + size 0x%x outside image -- ignored",
                     (uint64_t)pdata_rva, (uint64_t)pdata_sz);
            }
        }
    }

    if (pdata_base == 0) {
        klog(LOG_INFO, "pe", "pe: mapped %u sections, no .pdata",
             (uint64_t)v.num_sections);
    }

    /* ---- Register module ---- */
    {
        loaded_module_t mod;
        uint8_t *mp = (uint8_t *)&mod;
        uint32_t mi;
        for (mi = 0; mi < sizeof(mod); mi++) mp[mi] = 0;

        mod.base_address = image_base;
        mod.size_of_image = size_of_image;
        mod.entry_point = entry_va;
        mod.pdata_base = pdata_base;
        mod.pdata_size = pdata_size_val;
        mod.format = EXEC_FMT_PE;

        int reg_ret = exec_register_module((process_t *)0, &mod);
        if (reg_ret != 0) {
            klog(LOG_ERROR, "pe",
                 "Module registration failed -- rolling back %u pages",
                 (uint64_t)total_pages_mapped);
            pe_unload(image_base);
            return PE_ERR_ALLOC;
        }
    }

    klog(LOG_INFO, "pe",
         "PE32+ loaded at 0x%x, entry 0x%x, %u sections, %u mapped + %u demand-zero pages",
         image_base, entry_va, (uint64_t)v.num_sections,
         (uint64_t)total_pages_mapped, (uint64_t)total_pages_dz);

    if (entry_va_out)
        *entry_va_out = entry_va;
    return PE_OK;
}

uint64_t pe_load(const uint8_t *data, uint64_t size)
{
    uint64_t entry_va = 0;
    if (pe_load_ex(data, size, &entry_va) != PE_OK)
        return 0;
    return entry_va;
}
