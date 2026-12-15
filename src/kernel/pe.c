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
#include "kernel/mm/tlb.h"
#include "kernel/mm/vmm.h"
#include "kernel/cpuid.h"
#include "kernel/mm/swap.h"
#include "kernel/mm/user_range.h"
#include "kernel/nt/kusd.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"       /* fault_site_enter: the name-map site */
#include "kernel/rtl/unwind.h"

/* ---- Copy helpers ------------------------------------------------------ */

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
    { "NtLockFile",                  SSDT_NtLockFile },
    { "NtMapViewOfSection",          SSDT_NtMapViewOfSection },
    { "NtNotifyChangeKey",           SSDT_NtNotifyChangeKey },
    { "NtOpenDirectoryObject",       SSDT_NtOpenDirectoryObject },
    { "NtOpenFile",                  SSDT_NtOpenFile },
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
    { "NtQueryDirectoryFile",        SSDT_NtQueryDirectoryFile },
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
    { "NtUnlockFile",                SSDT_NtUnlockFile },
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
    uint64_t start;      /* page-aligned start VA (inclusive) */
    uint64_t end;        /* page-aligned end VA (exclusive) */
    uint64_t flags;      /* current VMM_FLAG_* to install on first touch */
    uint64_t orig_flags; /* immutable initial section VMM_FLAG_* for AllocationProtect */
} pe_dz_run_t;

/* 2-level sparse demand-zero protection table: each chunk covers 512 pages
 * (2 MiB). Uniform 2 MiB chunks store only `uniform_enc` (zero sub-allocation);
 * only a partially protected 2 MiB chunk allocates a 512-byte page array,
 * giving O(1) lookup and O(1) single-page protect in any order (ascending or
 * descending) with zero array shifting or tail copying. */
#define PE_DZ_CHUNK_SHIFT 9u
#define PE_DZ_CHUNK_PAGES (1u << PE_DZ_CHUNK_SHIFT)
#define PE_DZ_CHUNK_SIZE  ((uint64_t)PE_DZ_CHUNK_PAGES * VMM_PAGE_SIZE)
#define PE_DZ_MAX_CHUNKS  ((uint32_t)((PE_MAX_IMAGE_SIZE + PE_DZ_CHUNK_SIZE - 1ULL) / PE_DZ_CHUNK_SIZE))
#define PE_DZ_ENC_VALID   0x10u

typedef struct pe_dz_chunk {
    uint8_t *pages;       /* NULL => uniform_enc applies to all 512 pages; else 512-byte kmalloc */
    uint8_t  uniform_enc; /* 0 = not DZ; bit 4 = DZ valid; bits 0..3 = P|W|U|NX */
    uint8_t  pad[7];
} pe_dz_chunk_t;

static inline uint8_t pe_dz_encode(uint64_t flags)
{
    uint8_t e = PE_DZ_ENC_VALID;
    if (flags & VMM_FLAG_PRESENT)  e |= 0x01u;
    if (flags & VMM_FLAG_WRITABLE) e |= 0x02u;
    if (flags & VMM_FLAG_USER)     e |= 0x04u;
    if (flags & VMM_FLAG_NX)       e |= 0x08u;
    return e;
}

static inline uint64_t pe_dz_decode(uint8_t enc)
{
    uint64_t f = 0ULL;
    if (enc & 0x01u) f |= VMM_FLAG_PRESENT;
    if (enc & 0x02u) f |= VMM_FLAG_WRITABLE;
    if (enc & 0x04u) f |= VMM_FLAG_USER;
    if (enc & 0x08u) f |= VMM_FLAG_NX;
    return f;
}

/* Demand-zero pages of one image that may be backed at the same time. A
 * fault beyond this waits for a claim to free; page VA 0 is never in an
 * image, so 0 marks a free claim. */
#define PE_BACKING_SLOTS 8u

typedef struct pe_active_image {
    uint64_t       base;
    uint32_t       mapped_size;
    pe_dz_chunk_t *dz_chunks;
    uint32_t       dz_chunk_count;
    pe_dz_run_t   *orig_runs;  /* immutable initial header + section span protections */
    uint32_t       orig_count;
    uintptr_t      root;       /* the address space it is loaded in; 0 = a span only claimed */
    uint32_t       active_faults;
    /* Pages being backed right now, one claim per installer (0 = free). A
     * fault on a claimed page waits for it; other pages proceed. */
    uint64_t       backing_pages[PE_BACKING_SLOTS];
    uint64_t       prot_gen;   /* per-image protection generation, bumped on start & end */
    uint64_t       cloned_gen; /* parent image's prot_gen captured by pe_root_clone() */
    uint8_t        in_use;
    uint8_t        unloading;
    uint8_t        prot_busy;
} pe_active_image_t;

static void pe_dz_free_chunks(pe_dz_chunk_t *chunks, uint32_t count)
{
    uint32_t i;
    if (!chunks)
        return;
    for (i = 0; i < count; i++) {
        if (chunks[i].pages)
            kfree(chunks[i].pages);
    }
    kfree(chunks);
}

/* The number of chunks in `chunks[0..count)` holding a per-page split buffer. */
static uint32_t pe_dz_split_count(const pe_dz_chunk_t *chunks, uint32_t count)
{
    uint32_t k, n = 0;

    for (k = 0; chunks && k < count; k++) {
        if (chunks[k].pages)
            n++;
    }
    return n;
}

static pe_dz_chunk_t *pe_dz_build_chunks(uint64_t img_base, uint32_t mapped_size,
                                         const pe_dz_run_t *runs, uint32_t count,
                                         uint32_t *out_chunks)
{
    uint32_t n, i;
    pe_dz_chunk_t *chunks;

    *out_chunks = 0;
    if (!runs || count == 0 || mapped_size == 0)
        return (pe_dz_chunk_t *)0;
    n = (uint32_t)(((uint64_t)mapped_size + PE_DZ_CHUNK_SIZE - 1ULL) / PE_DZ_CHUNK_SIZE);
    if (n == 0 || n > PE_DZ_MAX_CHUNKS)
        return (pe_dz_chunk_t *)0;
    chunks = (pe_dz_chunk_t *)kmalloc((uint64_t)n * sizeof(*chunks)); /* kmalloc OK: <= 128*16 = 2 KiB */
    if (!chunks)
        return (pe_dz_chunk_t *)0;
    memset(chunks, 0, (uint64_t)n * sizeof(*chunks));

    for (i = 0; i < count; i++) {
        uint8_t enc = pe_dz_encode(runs[i].flags);
        uint64_t p_lo = (runs[i].start - img_base) >> 12;
        uint64_t p_hi = (runs[i].end - img_base) >> 12;
        while (p_lo < p_hi) {
            uint32_t ci = (uint32_t)(p_lo >> PE_DZ_CHUNK_SHIFT);
            uint32_t off = (uint32_t)(p_lo & (PE_DZ_CHUNK_PAGES - 1u));
            uint32_t rem = PE_DZ_CHUNK_PAGES - off;
            uint32_t take = ((p_hi - p_lo) < (uint64_t)rem) ? (uint32_t)(p_hi - p_lo) : rem;
            if (ci >= n)
                break;
            if (off == 0 && take == PE_DZ_CHUNK_PAGES && !chunks[ci].pages) {
                chunks[ci].uniform_enc = enc;
            } else {
                if (!chunks[ci].pages) {
                    chunks[ci].pages = (uint8_t *)kmalloc(PE_DZ_CHUNK_PAGES); /* kmalloc OK: 512 B */
                    if (!chunks[ci].pages) {
                        pe_dz_free_chunks(chunks, n);
                        return (pe_dz_chunk_t *)0;
                    }
                    memset(chunks[ci].pages, chunks[ci].uniform_enc, PE_DZ_CHUNK_PAGES);
                }
                memset(chunks[ci].pages + off, enc, take);
            }
            p_lo += take;
        }
    }
    *out_chunks = n;
    return chunks;
}

static pe_active_image_t s_pe_images[PE_MAX_ACTIVE_IMAGES];
static spinlock_t        s_pe_lock = SPINLOCK_INIT;
/* PASSIVE_LEVEL mutex serializing pe_protect_range() and pe_query_va() without
 * ever being touched by #PF or non-yielding pe_root_clone(). The short
 * PTE-mutation + shootdown + dz_runs commit phase inside pe_protect_range()
 * sets prot_busy under local_irq_save() so a timer tick can never preempt the
 * owner on this CPU and deadlock a same-CPU #PF. */
static mutex_t           s_pe_prot_mutex = MUTEX_INIT("pe_prot");

/* Whether `va` lies in image i of `root`. Caller holds s_pe_lock. */
static int pe_image_holds(uint32_t i, uintptr_t root, uint64_t va)
{
    return s_pe_images[i].in_use && s_pe_images[i].root == root &&
           va >= s_pe_images[i].base && va < s_pe_images[i].base + s_pe_images[i].mapped_size;
}

/* Whether another image of `root` overlaps [base, end). Caller holds s_pe_lock. */
static int pe_span_taken(uintptr_t root, uint64_t base, uint64_t end)
{
    uint32_t i;

    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (s_pe_images[i].in_use && s_pe_images[i].root == root &&
            base < s_pe_images[i].base + s_pe_images[i].mapped_size && end > s_pe_images[i].base)
            return 1;
    }
    return 0;
}

/* Forget what slot i was. Caller holds s_pe_lock. */
static void pe_slot_clear(uint32_t i)
{
    memset(&s_pe_images[i], 0, sizeof(s_pe_images[i]));
}

void pe_root_gone(uintptr_t root)
{
    pe_dz_chunk_t *chunks[PE_MAX_ACTIVE_IMAGES];
    uint32_t       chunk_cnt[PE_MAX_ACTIVE_IMAGES];
    pe_dz_run_t   *orig[PE_MAX_ACTIVE_IMAGES];
    uint64_t rflags;
    uint32_t i, n = 0;

    root &= PTE_ADDR_MASK;
    if (!root)
        return;
    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (s_pe_images[i].in_use && s_pe_images[i].root == root) {
            if (s_pe_images[i].dz_chunks || s_pe_images[i].orig_runs) {
                chunks[n]    = s_pe_images[i].dz_chunks;
                chunk_cnt[n] = s_pe_images[i].dz_chunk_count;
                orig[n]      = s_pe_images[i].orig_runs;
                n++;
            }
            pe_slot_clear(i);
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    for (i = 0; i < n; i++) {
        pe_dz_free_chunks(chunks[i], chunk_cnt[i]);
        if (orig[i])
            kfree(orig[i]);
    }
}

int pe_root_clone(uintptr_t src, uintptr_t dst)
{
    uint32_t i, to;

    src &= PTE_ADDR_MASK;
    dst &= PTE_ADDR_MASK;
    /* Non-blocking: fork_address_space() calls pe_root_clone() with IF=0 before
     * recording the child root in create_txn.cr3, so this path must NEVER take
     * a sleeping mutex or yield. If any source image has prot_busy set, fail
     * immediately so fork_address_space() unwinds the child root cleanly. */
    for (i = 0; ; i++) {
        pe_dz_chunk_t *chunks = (pe_dz_chunk_t *)0;
        pe_dz_run_t   *orig = (pe_dz_run_t *)0;
        const pe_active_image_t *img;
        uint64_t rflags, snap_gen;
        uint32_t chunk_count, split_count, orig_count, k;
        int rc = -1;

        spin_lock_irqsave(&s_pe_lock, &rflags);
        while (i < PE_MAX_ACTIVE_IMAGES && (!s_pe_images[i].in_use || s_pe_images[i].root != src))
            i++;
        if (i == PE_MAX_ACTIVE_IMAGES) {
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            return 0;
        }
        img = &s_pe_images[i];
        if (img->unloading || img->prot_busy) {
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            return -1;
        }
        snap_gen = img->prot_gen;
        chunk_count = img->dz_chunks ? img->dz_chunk_count : 0;
        split_count = pe_dz_split_count(img->dz_chunks, chunk_count);
        orig_count = img->orig_count;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        if (chunk_count) {
            chunks = (pe_dz_chunk_t *)kmalloc((uint64_t)chunk_count * sizeof(*chunks)); /* kmalloc OK: <= 2 KiB */
            if (!chunks)
                return -1;
            memset(chunks, 0, (uint64_t)chunk_count * sizeof(*chunks));
            /* Pre-allocate the exact number of 512-byte split pages in slots [0..split_count-1]. */
            for (k = 0; k < split_count; k++) {
                chunks[k].pages = (uint8_t *)kmalloc(PE_DZ_CHUNK_PAGES); /* kmalloc OK: 512 B */
                if (!chunks[k].pages) {
                    pe_dz_free_chunks(chunks, chunk_count);
                    return -1;
                }
            }
        }
        if (orig_count) {
            uint64_t orig_bytes = (uint64_t)orig_count * sizeof(*orig);
            if (orig_bytes <= 4096ULL)
                orig = (pe_dz_run_t *)kmalloc(orig_bytes); /* kmalloc OK: <= 97 PE sections <= 4 KiB */
            if (!orig) {
                pe_dz_free_chunks(chunks, chunk_count);
                return -1;
            }
        }
        spin_lock_irqsave(&s_pe_lock, &rflags);
        for (to = 0; to < PE_MAX_ACTIVE_IMAGES && s_pe_images[to].in_use; to++)
            ;
        /* An image on its way out, mid-protection, or mutated since snap_gen is not copied.
         * The split pages are recounted rather than inferred from prot_gen: the copy below
         * takes one pre-allocated page per split chunk, so the counts must match exactly. */
        if (to < PE_MAX_ACTIVE_IMAGES && img->in_use && img->root == src &&
            !img->unloading && !img->prot_busy && img->prot_gen == snap_gen &&
            (img->dz_chunks ? img->dz_chunk_count : 0) == chunk_count &&
            img->orig_count == orig_count &&
            pe_dz_split_count(img->dz_chunks, chunk_count) == split_count) {
            uint8_t *pool[PE_DZ_MAX_CHUNKS];
            uint32_t pi = 0;
            /* split_count <= chunk_count, and chunks is NULL only when chunk_count is 0. */
            for (k = 0; chunks && k < split_count; k++) {
                pool[k] = chunks[k].pages;
                chunks[k].pages = (uint8_t *)0;
            }
            pe_slot_clear(to);
            s_pe_images[to].base = img->base;
            s_pe_images[to].mapped_size = img->mapped_size;
            s_pe_images[to].root = dst;
            for (k = 0; k < chunk_count; k++) {
                chunks[k].uniform_enc = img->dz_chunks[k].uniform_enc;
                if (img->dz_chunks[k].pages && pi < split_count) {
                    chunks[k].pages = pool[pi++];
                    memcpy(chunks[k].pages, img->dz_chunks[k].pages, PE_DZ_CHUNK_PAGES);
                }
            }
            if (orig_count)
                memcpy(orig, img->orig_runs, (uint64_t)orig_count * sizeof(*orig));
            s_pe_images[to].dz_chunks = chunks;
            s_pe_images[to].dz_chunk_count = chunk_count;
            s_pe_images[to].orig_runs = orig;
            s_pe_images[to].orig_count = orig_count;
            s_pe_images[to].prot_gen = 1ULL;
            s_pe_images[to].cloned_gen = snap_gen;
            s_pe_images[to].in_use = 1;
            rc = 0;
        }
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        if (rc != 0) {
            pe_dz_free_chunks(chunks, chunk_count);
            if (orig)
                kfree(orig);
            return -1;
        }
    }
}

int pe_root_clone_consistent(uintptr_t src, uintptr_t dst)
{
    uint64_t rflags;
    uint32_t i, j;
    int ok = 1;

    src &= PTE_ADDR_MASK;
    dst &= PTE_ADDR_MASK;
    if (!src || !dst)
        return 1;
    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        const pe_active_image_t *child = &s_pe_images[i];
        int matched = 0;
        if (!child->in_use || child->root != dst || child->cloned_gen == 0ULL)
            continue;
        for (j = 0; j < PE_MAX_ACTIVE_IMAGES; j++) {
            const pe_active_image_t *par = &s_pe_images[j];
            if (!par->in_use || par->root != src || par->base != child->base)
                continue;
            if (!par->unloading && !par->prot_busy && par->prot_gen == child->cloned_gen)
                matched = 1;
            break;
        }
        if (!matched) {
            ok = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return ok;
}

/* O(1) demand-zero lookup in `img->dz_chunks`. Caller holds s_pe_lock. */
static int pe_dz_find_flags_locked(const pe_active_image_t *img, uint64_t page_va,
                                   uint64_t *flags_out)
{
    uint64_t off;
    uint32_t ci;
    uint8_t enc;

    if (!img->dz_chunks || page_va < img->base ||
        page_va >= img->base + (uint64_t)img->mapped_size)
        return 0;
    off = (page_va - img->base) >> 12;
    ci = (uint32_t)(off >> PE_DZ_CHUNK_SHIFT);
    if (ci >= img->dz_chunk_count)
        return 0;
    enc = img->dz_chunks[ci].pages
          ? img->dz_chunks[ci].pages[off & (PE_DZ_CHUNK_PAGES - 1u)]
          : img->dz_chunks[ci].uniform_enc;
    if (!(enc & PE_DZ_ENC_VALID))
        return 0;
    if (flags_out)
        *flags_out = pe_dz_decode(enc);
    return 1;
}

int pe_overlaps_range(uintptr_t root, uintptr_t base, uint64_t size)
{
    uint64_t end, rflags;
    uint32_t i;
    int hit = 0;

    if (size == 0)
        return 0;
    end = base + size;
    if (end < base)
        return 1; /* wrapped range cannot be safely placed */

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        const pe_active_image_t *img = &s_pe_images[i];
        uint64_t img_end;
        if (!img->in_use || img->unloading)
            continue;
        if (img->root != 0 && root != 0 && img->root != root)
            continue;
        img_end = img->base + (uint64_t)img->mapped_size;
        if (base < img_end && end > img->base) {
            hit = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return hit;
}

uintptr_t pe_next_image_base(uintptr_t root, uintptr_t va, uintptr_t limit)
{
    uint64_t rflags;
    uint32_t i;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        const pe_active_image_t *img = &s_pe_images[i];

        if (!img->in_use || img->unloading)
            continue;
        if (img->root != 0 && root != 0 && img->root != root)
            continue;
        if (img->base > va && img->base < limit)
            limit = img->base;
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return limit;
}

/* Count how many 512-byte split-chunk buffers [base, end) -> new_flags needs
 * (at most 2: only the first and last boundary chunks can be partial splits of
 * a currently uniform DZ chunk). O(1). Caller holds s_pe_lock. */
static uint32_t pe_dz_needed_spares_locked(const pe_active_image_t *img,
                                           uint64_t base, uint64_t end,
                                           uint64_t new_flags)
{
    uint64_t p_lo, p_hi;
    uint32_t c_lo, c_hi, need = 0;
    uint8_t new_enc;

    if (!img->dz_chunks || img->dz_chunk_count == 0 || base >= end)
        return 0;
    new_enc = pe_dz_encode(new_flags);
    p_lo = (base - img->base) >> 12;
    p_hi = (end - img->base) >> 12;
    c_lo = (uint32_t)(p_lo >> PE_DZ_CHUNK_SHIFT);
    c_hi = (uint32_t)((p_hi - 1ULL) >> PE_DZ_CHUNK_SHIFT);

    if (c_lo < img->dz_chunk_count) {
        uint32_t off = (uint32_t)(p_lo & (PE_DZ_CHUNK_PAGES - 1u));
        uint32_t rem = PE_DZ_CHUNK_PAGES - off;
        uint32_t take = ((p_hi - p_lo) < (uint64_t)rem) ? (uint32_t)(p_hi - p_lo) : rem;
        const pe_dz_chunk_t *ch = &img->dz_chunks[c_lo];
        if (take < PE_DZ_CHUNK_PAGES && !ch->pages &&
            (ch->uniform_enc & PE_DZ_ENC_VALID) && ch->uniform_enc != new_enc)
            need++;
    }
    if (c_hi != c_lo && c_hi < img->dz_chunk_count) {
        uint32_t end_off = (uint32_t)(p_hi & (PE_DZ_CHUNK_PAGES - 1u));
        const pe_dz_chunk_t *ch = &img->dz_chunks[c_hi];
        if (end_off != 0 && !ch->pages &&
            (ch->uniform_enc & PE_DZ_ENC_VALID) && ch->uniform_enc != new_enc)
            need++;
    }
    return need;
}

/* Update `img->dz_chunks` for [base, end) -> new_flags with ZERO allocations
 * and ZERO array shifts. Consumes at most 2 pre-allocated 512-byte buffers
 * from `spares[0..1]` and records any collapsed full chunks in `to_free` for
 * deferred kfree() after dropping s_pe_lock. Caller holds s_pe_lock. */
static void pe_dz_apply_protect_locked(pe_active_image_t *img, uint64_t base,
                                       uint64_t end, uint64_t new_flags,
                                       uint8_t *spares[2],
                                       uint8_t **to_free, uint32_t *free_count)
{
    uint64_t p_lo, p_hi;
    uint8_t new_enc;
    uint32_t sp_idx = 0;

    if (!img->dz_chunks || img->dz_chunk_count == 0 || base >= end)
        return;
    new_enc = pe_dz_encode(new_flags);
    p_lo = (base - img->base) >> 12;
    p_hi = (end - img->base) >> 12;

    while (p_lo < p_hi) {
        uint32_t ci = (uint32_t)(p_lo >> PE_DZ_CHUNK_SHIFT);
        uint32_t off = (uint32_t)(p_lo & (PE_DZ_CHUNK_PAGES - 1u));
        uint32_t rem = PE_DZ_CHUNK_PAGES - off;
        uint32_t take = ((p_hi - p_lo) < (uint64_t)rem) ? (uint32_t)(p_hi - p_lo) : rem;
        pe_dz_chunk_t *ch;

        if (ci >= img->dz_chunk_count)
            break;
        ch = &img->dz_chunks[ci];
        if (!ch->pages) {
            if ((ch->uniform_enc & PE_DZ_ENC_VALID) && ch->uniform_enc != new_enc) {
                if (off == 0 && take == PE_DZ_CHUNK_PAGES) {
                    ch->uniform_enc = new_enc;
                } else {
                    uint8_t *buf = spares[sp_idx];
                    spares[sp_idx++] = (uint8_t *)0;
                    memset(buf, ch->uniform_enc, PE_DZ_CHUNK_PAGES);
                    memset(buf + off, new_enc, take);
                    ch->pages = buf;
                }
            }
        } else {
            uint32_t k;
            int all_same = 1;
            uint8_t first_enc;
            for (k = off; k < off + take; k++) {
                if (ch->pages[k] & PE_DZ_ENC_VALID)
                    ch->pages[k] = new_enc;
            }
            if (off == 0 && take == PE_DZ_CHUNK_PAGES) {
                first_enc = ch->pages[0];
                for (k = 1u; k < PE_DZ_CHUNK_PAGES; k++) {
                    if (ch->pages[k] != first_enc) {
                        all_same = 0;
                        break;
                    }
                }
                if (all_same) {
                    to_free[(*free_count)++] = ch->pages;
                    ch->pages = (uint8_t *)0;
                    ch->uniform_enc = first_enc;
                }
            }
        }
        p_lo += take;
    }
}

int pe_protect_range(uintptr_t root, uintptr_t base, uint64_t pages,
                     uint64_t new_vmm_flags,
                     int (*tell)(void *ctx, uint64_t old_prot), void *ctx)
{
    uint64_t end, rflags, tx_irq, old_prot = 0;
    uint64_t eff_flags = new_vmm_flags & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                                          VMM_FLAG_USER | VMM_FLAG_NX);
    int slot = -1;
    uint32_t i;
    int rc = PE_PROT_OK;

    if (pages == 0 || (base & (VMM_PAGE_SIZE - 1u)) != 0 || root != vmm_active_root())
        return PE_PROT_NOT_OWNED;
    if (pages > (~0ULL - (uint64_t)base) / VMM_PAGE_SIZE)
        return PE_PROT_NOT_OWNED;
    end = base + pages * VMM_PAGE_SIZE;
    if (eff_flags & VMM_FLAG_PRESENT)
        eff_flags |= VMM_FLAG_USER;
    if (!cpu_has(CPU_FEATURE_NX))
        eff_flags &= ~VMM_FLAG_NX;

    /* Serialize against concurrent pe_protect_range(), pe_root_clone(), and
     * pe_query_va() at PASSIVE_LEVEL before entering the non-preemptible
     * prot_busy critical section. */
    mutex_lock(&s_pe_prot_mutex);

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        pe_active_image_t *img = &s_pe_images[i];
        if (!img->in_use || img->unloading || img->root != root)
            continue;
        if (base >= img->base && end <= img->base + (uint64_t)img->mapped_size) {
            slot = (int)i;
            img->active_faults++;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    if (slot < 0) {
        mutex_unlock(&s_pe_prot_mutex);
        return PE_PROT_NOT_OWNED;
    }

    /* Compute OldProtect for `base` from its live PTE if backed, else from its
     * deferred demand-zero run. Safe at PASSIVE_LEVEL because s_pe_prot_mutex
     * blocks concurrent protection updates and pe_ensure_page_backed_pinned()
     * only installs the existing dz_flags. */
    {
        uint64_t raw_pte = vmm_query_pte_raw(base);
        if (raw_pte != 0 && !SWAP_IS_SWAPPED(raw_pte)) {
            old_prot = raw_pte & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                                  VMM_FLAG_USER | VMM_FLAG_NX);
        } else {
            uint64_t dz_f = 0;
            spin_lock_irqsave(&s_pe_lock, &rflags);
            if (pe_dz_find_flags_locked(&s_pe_images[slot], base, &dz_f))
                old_prot = dz_f & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                                   VMM_FLAG_USER | VMM_FLAG_NX);
            spin_unlock_irqrestore(&s_pe_lock, rflags);
        }
    }

    if (tell && tell(ctx, old_prot) != 0) {
        rc = PE_PROT_UNTOLD;
        goto out_unpin;
    }

    /* Pre-allocate at most 2 x 512-byte split-chunk buffers at PASSIVE_LEVEL
     * before disabling interrupts, so pe_dz_apply_protect_locked() performs
     * zero allocations and zero array shifts under s_pe_lock. */
    {
        uint8_t *spares[2] = { (uint8_t *)0, (uint8_t *)0 };
        uint8_t *to_free[PE_DZ_MAX_CHUNKS];
        uint32_t need_spares = 0, free_count = 0, si;

        spin_lock_irqsave(&s_pe_lock, &rflags);
        need_spares = pe_dz_needed_spares_locked(&s_pe_images[slot],
                                                 base, end, eff_flags);
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        for (si = 0; si < need_spares; si++) {
            spares[si] = (uint8_t *)kmalloc(PE_DZ_CHUNK_PAGES); /* kmalloc OK: 512 B */
            if (!spares[si]) {
                while (si > 0)
                    kfree(spares[--si]);
                rc = PE_PROT_NOMEM;
                goto out_unpin;
            }
        }

        /* Non-preemptible transaction: disable local interrupts before setting
         * prot_busy so a timer tick can never preempt this CPU while prot_busy=1
         * and deadlock a same-CPU #PF. Every wait loop below services pending TLB
         * shootdown requests. */
        tx_irq = local_irq_save();

        spin_lock_irqsave(&s_pe_lock, &rflags);
        s_pe_images[slot].prot_busy = 1;
        s_pe_images[slot].prot_gen++;
        spin_unlock_irqrestore(&s_pe_lock, rflags);

        /* Wait for any in-flight demand-zero installer on [base, end) to finish
         * before mutating PTEs or dz_chunks. */
        for (;;) {
            int overlap = 0;
            uint32_t k;
            spin_lock_irqsave(&s_pe_lock, &rflags);
            for (k = 0; k < PE_BACKING_SLOTS; k++) {
                uint64_t bp = s_pe_images[slot].backing_pages[k];
                if (bp >= base && bp < end) {
                    overlap = 1;
                    break;
                }
            }
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            if (!overlap)
                break;
            tlb_shootdown_service();
            __asm__ volatile("pause");
        }

        /* Atomically update all already-backed PTEs in [base, end) with one
         * batched SMP TLB shootdown and bounded rollback on failure so a failed
         * shootdown never leaves preceding pages mutated. */
        if (vmm_protect_present_range((uintptr_t)base, end - base, eff_flags) != 0) {
            rc = PE_PROT_STALE;
        } else {
            /* Commit the new protection to deferred demand-zero chunks while
             * prot_busy still blocks any concurrent first-touch installer. */
            spin_lock_irqsave(&s_pe_lock, &rflags);
            pe_dz_apply_protect_locked(&s_pe_images[slot], base, end, eff_flags,
                                       spares, to_free, &free_count);
            spin_unlock_irqrestore(&s_pe_lock, rflags);
        }

        spin_lock_irqsave(&s_pe_lock, &rflags);
        s_pe_images[slot].prot_busy = 0;
        s_pe_images[slot].prot_gen++;
        if (s_pe_images[slot].active_faults > 0)
            s_pe_images[slot].active_faults--;
        spin_unlock_irqrestore(&s_pe_lock, rflags);

        local_irq_restore(tx_irq);
        for (si = 0; si < 2u; si++) {
            if (spares[si])
                kfree(spares[si]);
        }
        for (si = 0; si < free_count; si++)
            kfree(to_free[si]);
    }
    mutex_unlock(&s_pe_prot_mutex);
    return rc;

out_unpin:
    spin_lock_irqsave(&s_pe_lock, &rflags);
    if (s_pe_images[slot].active_faults > 0)
        s_pe_images[slot].active_faults--;
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    mutex_unlock(&s_pe_prot_mutex);
    return rc;
}

static void pe_page_prot_locked(const pe_active_image_t *img, uintptr_t root,
                                uint64_t page_va, uint64_t *prot_out,
                                uint64_t *orig_out)
{
    uint64_t dz_f = 0, orig_f = 0;
    int has_dz = pe_dz_find_flags_locked(img, page_va, &dz_f);
    uint32_t lo = 0, hi = img->orig_runs ? img->orig_count : 0;
    uint64_t raw_pte;

    while (lo < hi) {
        uint32_t j = lo + (hi - lo) / 2u;
        if (page_va < img->orig_runs[j].start)
            hi = j;
        else if (page_va >= img->orig_runs[j].end)
            lo = j + 1u;
        else {
            orig_f = img->orig_runs[j].flags;
            break;
        }
    }
    raw_pte = vmm_query_pte_raw_in(root, (uintptr_t)page_va);
    if (raw_pte != 0 && !SWAP_IS_SWAPPED(raw_pte)) {
        *prot_out = raw_pte & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                               VMM_FLAG_USER | VMM_FLAG_NX);
    } else if (has_dz) {
        *prot_out = dz_f & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                            VMM_FLAG_USER | VMM_FLAG_NX);
    } else {
        *prot_out = 0;
    }
    *orig_out = orig_f & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                          VMM_FLAG_USER | VMM_FLAG_NX);
}

static uint64_t pe_orig_span_locked(const pe_active_image_t *img, uint64_t va,
                                    uint64_t limit, uint64_t *orig_out)
{
    uint32_t lo = 0, hi = img->orig_runs ? img->orig_count : 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (img->orig_runs[mid].end <= va)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (img->orig_runs && lo < img->orig_count && va >= img->orig_runs[lo].start) {
        *orig_out = img->orig_runs[lo].flags &
                    (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                     VMM_FLAG_USER | VMM_FLAG_NX);
        return (img->orig_runs[lo].end < limit) ? img->orig_runs[lo].end : limit;
    }
    *orig_out = 0;
    if (img->orig_runs && lo < img->orig_count && img->orig_runs[lo].start < limit)
        return img->orig_runs[lo].start;
    return limit;
}

static uint64_t pe_dz_span_locked(const pe_active_image_t *img, uint64_t va,
                                  uint64_t limit, uint64_t *dz_prot_out)
{
    uint64_t p_cur, p_lim;
    uint32_t ci;
    uint8_t enc0;

    if (!img->dz_chunks || img->dz_chunk_count == 0 || va < img->base || va >= limit) {
        *dz_prot_out = 0;
        return limit;
    }
    p_cur = (va - img->base) >> 12;
    p_lim = (limit - img->base) >> 12;
    ci = (uint32_t)(p_cur >> PE_DZ_CHUNK_SHIFT);
    if (ci >= img->dz_chunk_count) {
        *dz_prot_out = 0;
        return limit;
    }
    enc0 = img->dz_chunks[ci].pages
           ? img->dz_chunks[ci].pages[p_cur & (PE_DZ_CHUNK_PAGES - 1u)]
           : img->dz_chunks[ci].uniform_enc;
    *dz_prot_out = (enc0 & PE_DZ_ENC_VALID) ? pe_dz_decode(enc0) : 0ULL;

    while (p_cur < p_lim) {
        uint32_t off = (uint32_t)(p_cur & (PE_DZ_CHUNK_PAGES - 1u));
        uint32_t rem = PE_DZ_CHUNK_PAGES - off;
        uint32_t take = ((p_lim - p_cur) < (uint64_t)rem) ? (uint32_t)(p_lim - p_cur) : rem;
        const pe_dz_chunk_t *ch;

        ci = (uint32_t)(p_cur >> PE_DZ_CHUNK_SHIFT);
        if (ci >= img->dz_chunk_count)
            break;
        ch = &img->dz_chunks[ci];
        if (!ch->pages) {
            if (ch->uniform_enc != enc0)
                return img->base + (p_cur << 12);
            p_cur += take;
        } else {
            uint32_t k;
            for (k = 0; k < take; k++) {
                if (ch->pages[off + k] != enc0)
                    return img->base + ((p_cur + k) << 12);
            }
            p_cur += take;
        }
    }
    return limit;
}

int pe_query_va(uintptr_t root, uintptr_t va,
                uintptr_t *alloc_base_out, uint64_t *region_size_out,
                uint64_t *vmm_prot_out, uint64_t *alloc_prot_out)
{
    uint64_t page_va = va & ~(uint64_t)(VMM_PAGE_SIZE - 1u);
    uint64_t rflags, base_prot = 0, base_orig = 0, cur_va, img_end = 0;
    uintptr_t img_base = 0;
    uint32_t i;
    int slot = -1;

    root &= PTE_ADDR_MASK;
    if (!root)
        return 0;

    mutex_lock(&s_pe_prot_mutex);
    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        pe_active_image_t *img = &s_pe_images[i];
        if (!img->in_use || img->unloading || img->root != root)
            continue;
        if (page_va >= img->base && page_va < img->base + (uint64_t)img->mapped_size) {
            img_base = (uintptr_t)img->base;
            img_end = img->base + (uint64_t)img->mapped_size;
            img->active_faults++;
            slot = (int)i;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);

    if (slot >= 0) {
        const pe_active_image_t *img = &s_pe_images[slot];
        /* s_pe_prot_mutex excludes concurrent pe_protect_range() and active_faults
         * excludes pe_unload(), so dz_runs / orig_runs are stable across the walk. */
        pe_page_prot_locked(img, root, page_va, &base_prot, &base_orig);
        cur_va = page_va + VMM_PAGE_SIZE;
        while (cur_va < img_end) {
            uint64_t orig_f = 0, dz_f = 0;
            uint64_t orig_end = pe_orig_span_locked(img, cur_va, img_end, &orig_f);
            uint64_t dz_end, span_end;
            uintptr_t next_va;
            if (orig_f != base_orig)
                break;
            dz_end = pe_dz_span_locked(img, cur_va, orig_end, &dz_f);
            span_end = (orig_end < dz_end) ? orig_end : dz_end;
            if (span_end <= cur_va)
                break;
            next_va = vmm_scan_prot_match_in(root, (uintptr_t)cur_va,
                                             (uintptr_t)span_end,
                                             base_prot, dz_f);
            cur_va = (uint64_t)next_va;
            if (cur_va < span_end)
                break;
        }
        spin_lock_irqsave(&s_pe_lock, &rflags);
        if (s_pe_images[slot].active_faults > 0)
            s_pe_images[slot].active_faults--;
        spin_unlock_irqrestore(&s_pe_lock, rflags);

        if (alloc_base_out)
            *alloc_base_out = img_base;
        if (region_size_out)
            *region_size_out = cur_va - page_va;
        if (vmm_prot_out)
            *vmm_prot_out = base_prot;
        if (alloc_prot_out)
            *alloc_prot_out = base_orig;
    }
    mutex_unlock(&s_pe_prot_mutex);
    return (slot >= 0) ? 1 : 0;
}

int pe_is_image_va(uintptr_t va)
{
    uintptr_t root = vmm_active_root();
    uint64_t rflags;
    uint32_t i;
    int hit = 0;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (pe_image_holds(i, root, va)) {
            hit = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return hit;
}

int pe_swap_publish_if_unpinned(uintptr_t virt, uint64_t expected_sw,
                                uint64_t new_pte, uint64_t *actual_out)
{
    uintptr_t root = vmm_active_root();
    uint64_t rflags;
    uint32_t i;
    int rc;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (pe_image_holds(i, root, virt)) {
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            return -2;
        }
    }
    /* Lock order: s_pe_lock -> s_vmm_pt_lock (matches pe_load/pe_unload). */
    rc = vmm_cas_active_pte_sw(virt, expected_sw, new_pte, actual_out);
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    return rc;
}

/* Reserve [image_base, image_base + mapped_size) in `root` BEFORE installing
 * any PTE or demand-zero run; root 0 claims a slot for an address space that
 * is not made yet. Returns slot index >= 0 on success, -1 on interval overlap
 * or table full. */
static int pe_reserve_slot(uintptr_t root, uint64_t image_base, uint32_t mapped_size)
{
    uint64_t flags;
    uint64_t end = image_base + mapped_size;
    int slot = -1;
    uint32_t i;

    if (image_base == 0 || mapped_size == 0 || end < image_base)
        return -1;

    spin_lock_irqsave(&s_pe_lock, &flags);
    if (root == 0 || !pe_span_taken(root, image_base, end)) {
        for (i = 0; i < PE_MAX_ACTIVE_IMAGES && s_pe_images[i].in_use; i++)
            ;
        if (i < PE_MAX_ACTIVE_IMAGES) {
            pe_slot_clear(i);
            s_pe_images[i].base = image_base;
            s_pe_images[i].mapped_size = mapped_size;
            s_pe_images[i].root = root;
            s_pe_images[i].prot_gen = 1ULL;
            s_pe_images[i].in_use = 1;
            slot = (int)i;
        }
    }
    spin_unlock_irqrestore(&s_pe_lock, flags);
    return slot;
}

static void pe_dz_append_range(pe_dz_run_t *runs, uint32_t *count, uint32_t cap,
                               uint64_t start_va, uint64_t end_va, uint64_t flags)
{
    if (end_va <= start_va)
        return;
    if (*count > 0) {
        pe_dz_run_t *prev = &runs[*count - 1];
        if (prev->end == start_va && prev->flags == flags) {
            prev->end = end_va;
            return;
        }
    }
    if (*count < cap) {
        runs[*count].start      = start_va;
        runs[*count].end        = end_va;
        runs[*count].flags      = flags;
        runs[*count].orig_flags = flags;
        (*count)++;
    }
}

/* What an address is to the running address space. */
enum pe_va_owner {
    PE_VA_NONE,         /* no image's */
    PE_VA_FOREIGN,      /* another address space's image, or one being unloaded */
    PE_VA_OURS,
};

/* Find page_va among the images, and its demand-zero run in one of `root`'s:
 * returns 1 and the run's flags when it has one. If pin_slot != NULL, pins the
 * slot via active_faults++ so pe_unload() drains in-flight backing before
 * tearing down mappings. */
static int pe_dz_lookup(uint64_t page_va, uintptr_t root, uint64_t *flags_out,
                        int *pin_slot, enum pe_va_owner *owner_out)
{
    enum pe_va_owner owner = PE_VA_NONE;
    uint64_t rflags;
    uint32_t i;
    int found = 0;

    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        const pe_active_image_t *img = &s_pe_images[i];

        if (!img->in_use || img->root == 0 || page_va < img->base ||
            page_va >= img->base + img->mapped_size)
            continue;
        if (img->root != root || img->unloading) {
            owner = PE_VA_FOREIGN;
            continue;
        }
        owner = PE_VA_OURS;
        found = pe_dz_find_flags_locked(img, page_va, flags_out);
        if (pin_slot) {
            s_pe_images[i].active_faults++;
            *pin_slot = (int)i;
        }
        break;  /* an address space's images never overlap */
    }
    spin_unlock_irqrestore(&s_pe_lock, rflags);
    if (owner_out)
        *owner_out = owner;
    return found;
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
                                        uint64_t dz_flags, int is_user)
{
    uintptr_t frame = 0;
    uint64_t saved_rflags, rflags;
    int res = PE_DZ_FAULT_OOM;
    int claim = 0;

    if (!(dz_flags & VMM_FLAG_PRESENT)) {
        spin_lock_irqsave(&s_pe_lock, &rflags);
        if (s_pe_images[slot].active_faults > 0)
            s_pe_images[slot].active_faults--;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        return PE_DZ_FAULT_DENIED;
    }

    /* Keep interrupts restored while waiting for prot_busy or a page-claim
     * slot, and service pending TLB shootdowns so a waiting CPU never stalls a
     * protector's SMP shootdown even if the caller entered with IRQs off. Once
     * backing_pages[claim] is claimed, hold interrupts disabled until the claim
     * is released so this CPU cannot be preempted while holding the claim. */
    for (;;) {
        int same = 0;
        int free_i = -1;
        uint32_t k;

        spin_lock_irqsave(&s_pe_lock, &rflags);
        if (s_pe_images[slot].unloading || !s_pe_images[slot].in_use) {
            if (s_pe_images[slot].active_faults > 0)
                s_pe_images[slot].active_faults--;
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            /* A retiring image must contain ring-3 faults locally instead of
             * returning UNHANDLED and reaching kernel panic. */
            return is_user ? PE_DZ_FAULT_DENIED : PE_DZ_FAULT_UNHANDLED;
        }
        for (k = 0; k < PE_BACKING_SLOTS; k++) {
            if (s_pe_images[slot].backing_pages[k] == page_va)
                same = 1;
            else if (s_pe_images[slot].backing_pages[k] == 0 && free_i < 0)
                free_i = (int)k;
        }
        if (!s_pe_images[slot].prot_busy && !same && free_i >= 0) {
            uint64_t cur_flags = dz_flags;
            if (!pe_dz_find_flags_locked(&s_pe_images[slot], page_va, &cur_flags) ||
                !(cur_flags & VMM_FLAG_PRESENT)) {
                if (s_pe_images[slot].active_faults > 0)
                    s_pe_images[slot].active_faults--;
                spin_unlock_irqrestore(&s_pe_lock, rflags);
                return PE_DZ_FAULT_DENIED;
            }
            dz_flags = cur_flags;
            s_pe_images[slot].backing_pages[free_i] = page_va;
            claim = free_i;
            saved_rflags = rflags;
            /* Restore saved IRQL (e.g. PASSIVE_LEVEL) while keeping IF=0 so
             * this CPU cannot be preempted while holding backing_pages[claim]. */
            spin_unlock_irqrestore(&s_pe_lock, rflags & ~0x200ULL);
            break;
        }
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        tlb_shootdown_service();
        __asm__ volatile("pause");
    }

    /* Sole installer for `page_va`: check if a prior installer already backed
     * this page (or if it is a non-present PAGE_NOACCESS / swapped page) before
     * allocating any frame. */
    {
        uint64_t raw_pte = vmm_query_pte_raw((uintptr_t)page_va);
        if ((raw_pte & VMM_FLAG_PRESENT) != 0) {
            res = PE_DZ_FAULT_HANDLED;
        } else if (raw_pte != 0) {
            /* Backed page protected PAGE_NOACCESS (Present=0, phys!=0) or
             * swapped out (defensive; PE pages are pinned): never overwrite. */
            res = SWAP_IS_SWAPPED(raw_pte) ? PE_DZ_FAULT_UNHANDLED
                                           : PE_DZ_FAULT_DENIED;
        } else {
            frame = pmm_alloc_frame();
            if (frame) {
                memset(mm_phys_to_hhdm(frame), 0, VMM_PAGE_SIZE);
                if (vmm_map_user_leaf(vmm_active_root(), (uintptr_t)page_va, frame,
                                      dz_flags | VMM_FLAG_PAGE_OWNED) == 0)
                    res = PE_DZ_FAULT_HANDLED;
                else
                    pmm_free_frame(frame);
            }
        }
    }

    spin_lock_irqsave(&s_pe_lock, &rflags);
    s_pe_images[slot].backing_pages[claim] = 0;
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

    if (!pe_dz_lookup(page_va, vmm_active_root(), &dz_flags, &slot, (enum pe_va_owner *)0)) {
        if (slot >= 0) {
            uint64_t rflags;
            spin_lock_irqsave(&s_pe_lock, &rflags);
            if (s_pe_images[slot].active_faults > 0)
                s_pe_images[slot].active_faults--;
            spin_unlock_irqrestore(&s_pe_lock, rflags);
        }
        return PE_DZ_FAULT_UNHANDLED;
    }

    return pe_ensure_page_backed_pinned(page_va, slot, dz_flags, 0);
}

int pe_handle_demand_zero_fault(uintptr_t fault_addr, uint64_t err_code)
{
    uint64_t page_va = (uint64_t)fault_addr & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    uint64_t dz_flags = 0;
    uint64_t raw_pte;
    enum pe_va_owner owner;
    int pin_slot = -1;
    int is_dz;
    int rc = PE_DZ_FAULT_UNHANDLED;

    is_dz = pe_dz_lookup(page_va, vmm_active_root(), &dz_flags, &pin_slot, &owner);
    if (owner == PE_VA_NONE)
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

    /* Another process's image is not mapped here: a ring-3 access there is
     * this process's own violation. */
    if (owner != PE_VA_OURS) {
        rc = (err_code & 0x4ULL) ? PE_DZ_FAULT_DENIED : PE_DZ_FAULT_UNHANDLED;
        goto out_unpin;
    }

    /* Seqlock-style snapshot against any in-flight PE protection transaction:
     * capture !prot_busy and prot_gen before reading the leaf PTE, then
     * revalidate both afterward so a sibling CPU can never classify an
     * uncommitted restrictive PTE from a protection change that rolls back. */
    if (pin_slot >= 0) {
        for (;;) {
            uint64_t rflags, gen1 = 0, gen2 = 0;
            int busy1 = 0, busy2 = 0;

            spin_lock_irqsave(&s_pe_lock, &rflags);
            busy1 = s_pe_images[pin_slot].prot_busy;
            gen1  = s_pe_images[pin_slot].prot_gen;
            if (!busy1 && is_dz)
                is_dz = pe_dz_find_flags_locked(&s_pe_images[pin_slot], page_va, &dz_flags);
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            if (busy1) {
                tlb_shootdown_service();
                __asm__ volatile("pause");
                continue;
            }

            raw_pte = vmm_query_pte_raw((uintptr_t)page_va);

            spin_lock_irqsave(&s_pe_lock, &rflags);
            busy2 = s_pe_images[pin_slot].prot_busy;
            gen2  = s_pe_images[pin_slot].prot_gen;
            spin_unlock_irqrestore(&s_pe_lock, rflags);
            if (!busy2 && gen1 == gen2)
                break;
            tlb_shootdown_service();
            __asm__ volatile("pause");
        }
    } else {
        raw_pte = vmm_query_pte_raw((uintptr_t)page_va);
    }

    /* Classify once against the committed leaf PTE. */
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
        /* The leaf permits the access now: the translation was stale. */
        vmm_flush_tlb((uintptr_t)page_va);
        rc = PE_DZ_FAULT_HANDLED;
        goto out_unpin;
    }

    /* Non-present AND non-zero PTE: either swapped out (defensive; PE pages
     * are pinned/non-swappable) or backed PAGE_NOACCESS (deny and preserve
     * backing frame). */
    if (raw_pte != 0) {
        rc = SWAP_IS_SWAPPED(raw_pte) ? PE_DZ_FAULT_UNHANDLED
                                      : PE_DZ_FAULT_DENIED;
        goto out_unpin;
    }

    /* Non-DZ address with no page: contain ring-3 faults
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
    return pe_ensure_page_backed_pinned(page_va, pin_slot, dz_flags,
                                        (err_code & 0x4ULL) != 0);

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

/* The pages of bits the import walk keeps for the name bytes it has read
 * (pe_import_seen_page): a directory page per PE_SEEN_DIR_CHUNKS chunks, each
 * entry a page of bits, every page a single frame taken only when the walk
 * first reaches its chunk, so the walk needs no contiguous memory. */
#define PE_SEEN_DIR_CHUNKS (PE_PAGE_SIZE / sizeof(uint8_t *))
#define PE_SEEN_DIRS ((2 * PE_NAME_SEEN_CHUNKS + PE_SEEN_DIR_CHUNKS - 1) / PE_SEEN_DIR_CHUNKS)

typedef struct pe_import_ctx {
    uint64_t image_base;
    int      alloc_failed;
    uint8_t **seen_dir[PE_SEEN_DIRS];
    uint64_t iat_page_va;           /* the last IAT page translated, and its frame (0: none) */
    uintptr_t iat_page_frame;
} pe_import_ctx_t;

/* The frame behind the IAT page holding `va`: one translation when the page
 * is present; a demand-zero page is backed first and translated once more. A
 * backing that fails for memory sets alloc_failed. 0 when the page cannot be
 * written. The last page translated is remembered, so consecutive slots on one
 * page take the page-table lock once: the image is not yet running, so its
 * mappings cannot change while the walk writes them. */
static uintptr_t pe_iat_page_phys(pe_import_ctx_t *ictx, uint64_t va)
{
    uint64_t page = va & ~(uint64_t)(VMM_PAGE_SIZE - 1);
    uintptr_t phys;
    int brc;

    if (ictx->iat_page_frame != 0 && ictx->iat_page_va == page)
        return ictx->iat_page_frame + (uintptr_t)(va - page);
    phys = vmm_get_physical((uintptr_t)va);
    if (phys == 0) {
        brc = pe_ensure_page_backed(va);
        if (brc != PE_DZ_FAULT_HANDLED) {
            if (brc == PE_DZ_FAULT_OOM)
                ictx->alloc_failed = 1;
            return 0;
        }
        phys = vmm_get_physical((uintptr_t)va);
        if (phys == 0)
            return 0;
    }
    ictx->iat_page_va = page;
    ictx->iat_page_frame = phys - (uintptr_t)(va - page);
    return phys;
}

/* Write an 8-byte LE value into an IAT entry at user VA `va`. The PE/COFF spec
 * does NOT require the ILT/IAT to be 8-aligned, so an entry may straddle a 4 KiB
 * page boundary; user pages are per-page frames whose virtual neighbours are NOT
 * physical neighbours, so each half is written through its own page's frame.
 * Both pages are resolved before either half is written, so a failure leaves
 * the entry untouched. */
static int pe_write_iat_entry(pe_import_ctx_t *ictx, uint64_t va, uint64_t value)
{
    uint32_t first = (uint32_t)(VMM_PAGE_SIZE - (va & (VMM_PAGE_SIZE - 1)));
    uintptr_t lo = pe_iat_page_phys(ictx, va), hi = 0;
    int b;

    if (lo == 0)
        return 0;
    if (first >= PE_THUNK64_SIZE) {
        uint8_t *p = (uint8_t *)mm_phys_to_hhdm(lo);
        for (b = 0; b < PE_THUNK64_SIZE; b++)
            p[b] = (uint8_t)(value >> (b * 8));
        return 1;
    }
    hi = pe_iat_page_phys(ictx, va + first);
    if (hi == 0)
        return 0;
    for (b = 0; b < PE_THUNK64_SIZE; b++) {
        uintptr_t at = (uint32_t)b < first ? lo + (uintptr_t)b : hi + (uintptr_t)b - first;
        *(uint8_t *)mm_phys_to_hhdm(at) = (uint8_t)(value >> (b * 8));
    }
    return 1;
}

#ifdef KERNEL_TESTS
int pe_test_write_iat(uint64_t va, uint64_t value, int *alloc_failed)
{
    pe_import_ctx_t ictx;
    int ok;

    memset(&ictx, 0, sizeof ictx);
    ok = pe_write_iat_entry(&ictx, va, value);

    *alloc_failed = ictx.alloc_failed;
    return ok;
}
#endif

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

/* One frame through the direct map, or NULL. */
static void *pe_seen_frame(void)
{
    uintptr_t phys = 0;
    uint64_t pages = 0;
    return pmm_alloc_pages_hhdm(PE_PAGE_SIZE, &phys, &pages);
}

static uint8_t *pe_import_seen_page(void *ctx, uint32_t chunk)
{
    pe_import_ctx_t *ictx = (pe_import_ctx_t *)ctx;
    uint32_t d = chunk / (uint32_t)PE_SEEN_DIR_CHUNKS, e = chunk % (uint32_t)PE_SEEN_DIR_CHUNKS;

    if (d >= PE_SEEN_DIRS)
        return (uint8_t *)0;
    if (!ictx->seen_dir[d]) {
        ictx->seen_dir[d] = (uint8_t **)pe_seen_frame();
        if (!ictx->seen_dir[d]) {
            ictx->alloc_failed = 1;
            return (uint8_t *)0;
        }
        memset(ictx->seen_dir[d], 0, PE_PAGE_SIZE);
    }
    if (!ictx->seen_dir[d][e]) {
        /* A named site, so a test can fail a page with its directory live. */
        uint32_t fs_saved = fault_site_enter(FAULT_SITE_PE_NAME_MAP);
        ictx->seen_dir[d][e] = (uint8_t *)pe_seen_frame();
        fault_site_restore(fs_saved);
        if (!ictx->seen_dir[d][e])
            ictx->alloc_failed = 1;
    }
    return ictx->seen_dir[d][e];
}

static void pe_seen_free(pe_import_ctx_t *ictx)
{
    for (uint32_t d = 0; d < PE_SEEN_DIRS; d++) {
        if (!ictx->seen_dir[d])
            continue;
        for (uint32_t e = 0; e < PE_SEEN_DIR_CHUNKS; e++) {
            if (ictx->seen_dir[d][e])
                pmm_free_contiguous((uintptr_t)mm_hhdm_to_phys(ictx->seen_dir[d][e]), 1);
        }
        pmm_free_contiguous((uintptr_t)mm_hhdm_to_phys(ictx->seen_dir[d]), 1);
        ictx->seen_dir[d] = (uint8_t **)0;
    }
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
    ictx.iat_page_va = 0;
    ictx.iat_page_frame = 0;
    ops.find_dll = pe_import_find_dll;
    ops.lookup = pe_import_lookup;
    ops.write_iat = pe_import_write;
    ops.ensure_readable = pe_import_ensure_readable;
    ops.ctx = &ictx;
    ops.name_seen_page = pe_import_seen_page;
    for (uint32_t d = 0; d < PE_SEEN_DIRS; d++)
        ictx.seen_dir[d] = (uint8_t **)0;
    /* The mapped image is at image_base in the current address space. */
    ret = pe_walk_imports((const uint8_t *)image_base, size_of_image,
        le32_at(PE_DATA_DIR_FIELD(opt, PE_DIR_IMPORT, VirtualAddress)),
        le32_at(PE_DATA_DIR_FIELD(opt, PE_DIR_IMPORT, Size)),
        &ops, (uint32_t *)0);
    pe_seen_free(&ictx);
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
    pe_slot_clear((uint32_t)slot);
    spin_unlock_irqrestore(&s_pe_lock, rflags);
}

/* Detach the running address space's image at image_base, free its demand-zero
 * run table, and unmap every present page inside [image_base, image_base + mapped_size). Only
 * touches pages that are present (demand-zero pages that were never faulted
 * in have no frame to free). */
void pe_unload(uint64_t image_base)
{
    uintptr_t root = vmm_active_root();
    uint64_t rflags;
    uint32_t mapped_size = 0;
    int slot = -1;
    uint32_t i;

    if (image_base == 0)
        return;

    /* Phase 1: exclusively claim the slot for unload and retire it from
     * demand-zero fault lookup immediately. */
    spin_lock_irqsave(&s_pe_lock, &rflags);
    for (i = 0; i < PE_MAX_ACTIVE_IMAGES; i++) {
        if (s_pe_images[i].in_use && !s_pe_images[i].unloading &&
            s_pe_images[i].root == root && s_pe_images[i].base == image_base) {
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
        const uint64_t pt_span = 2ULL * 1024ULL * 1024ULL; /* 2 MiB per PT */
        uint64_t va;
        vmm_unmap_range_sparse((uintptr_t)image_base, (uint64_t)mapped_size, 1);
        va = image_base;
        while (va < image_base + (uint64_t)mapped_size) {
            vmm_reclaim_empty_tables((uintptr_t)va);
            uint64_t next = (va & ~(pt_span - 1ULL)) + pt_span;
            if (next <= va)
                break;
            va = next;
        }
    }

    /* Phase 4: release the reservation slot and free its demand-zero and
     * original-protection tables. */
    {
        pe_dz_chunk_t *chunks;
        uint32_t chunk_cnt;
        pe_dz_run_t *orig_runs;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        chunks     = s_pe_images[slot].dz_chunks;
        chunk_cnt  = s_pe_images[slot].dz_chunk_count;
        orig_runs  = s_pe_images[slot].orig_runs;
        pe_slot_clear((uint32_t)slot);
        spin_unlock_irqrestore(&s_pe_lock, rflags);

        pe_dz_free_chunks(chunks, chunk_cnt);
        if (orig_runs)
            kfree(orig_runs);
    }
}

/* ---- Section loader ------------------------------------------------
 *
 * SMP note: the PMM takes its own lock on every call, and the page-table
 * writes go through the VMM. PE section loading runs from task_exec, serial
 * per process. */

/* File bytes for the section page at page_off: the file offset (computed in
 * 64 bits, since raw_ptr + page_off can pass 4 GiB) in *file_off, and the
 * byte count to copy, at most one page, bounded by the section's raw size
 * and by the file. 0 means the page is zero-fill. */
uint32_t pe_section_page_copy(uint32_t raw_ptr, uint32_t raw_sz, uint32_t page_off,
                              uint64_t size, uint64_t *file_off)
{
    uint64_t off = (uint64_t)raw_ptr + page_off;
    uint64_t len = VMM_PAGE_SIZE;

    *file_off = off;
    if (page_off >= raw_sz || off >= size)
        return 0;
    if ((uint64_t)page_off + len > raw_sz)
        len = (uint64_t)raw_sz - page_off;
    if (off + len > size)
        len = size - off;
    return (uint32_t)len;
}

/* How many of `pages` pages hold file bytes; they come first. */
static uint64_t pe_file_pages(uint32_t raw_ptr, uint32_t raw_sz, uint64_t size, uint64_t pages)
{
    uint64_t n = ((uint64_t)raw_sz + VMM_PAGE_SIZE - 1) / VMM_PAGE_SIZE;

    if ((uint64_t)raw_ptr >= size)
        return 0;
    if (n > (size - raw_ptr + VMM_PAGE_SIZE - 1) / VMM_PAGE_SIZE)
        n = (size - raw_ptr + VMM_PAGE_SIZE - 1) / VMM_PAGE_SIZE;
    return n < pages ? n : pages;
}

/* A run of a file's bytes that pages are filled from. */
struct pe_file_run { const uint8_t *data; uint64_t size; uint32_t raw_ptr, raw_sz; };

/* Page `index` of the run: its file bytes, then zeros. Written once. */
static void pe_fill_page(void *page, uint64_t index, void *arg)
{
    const struct pe_file_run *run = (const struct pe_file_run *)arg;
    uint64_t off;
    uint32_t len = pe_section_page_copy(run->raw_ptr, run->raw_sz, (uint32_t)index * VMM_PAGE_SIZE,
                                        run->size, &off);

    memcpy(page, run->data + off, len);
    if (len < VMM_PAGE_SIZE)
        memset((uint8_t *)page + len, 0, VMM_PAGE_SIZE - len);
}

/* Map those of the `pages` pages at `va` that hold file bytes, which come
 * first, and add them to *total_pages. Returns how many, or -1. */
static int64_t pe_map_file_pages(uint64_t va, uint32_t pages, struct pe_file_run *run,
                                 uint64_t flags, uint32_t *total_pages)
{
    uint32_t n = (uint32_t)pe_file_pages(run->raw_ptr, run->raw_sz, run->size, pages);

    if (vmm_fill_user_pages(vmm_active_root(), (uintptr_t)va, (uintptr_t)va + (uintptr_t)n * VMM_PAGE_SIZE,
                            flags, pe_fill_page, run) != 0) {
        klog(LOG_ERROR, "pe", "pe_load: %s (cannot map %u pages at 0x%x)", pe_strerror(PE_ERR_ALLOC),
             (uint64_t)n, va);
        return -1;
    }
    *total_pages += n;
    return n;
}

#define PE_NO_TABLE (~0ULL)   /* "no table counted yet" in pe_span_tables */

/* Page-table frames a span of `pages` pages at `va` still needs: a PT per
 * 2 MiB, a PD per 1 GiB and a PDPT per 512 GiB that the address space does not
 * already hold (vmm_missing_table_levels), each counted once across spans
 * visited in ascending VA order: last[] holds the highest index each level
 * has already counted, or PE_NO_TABLE for none. */
static uint64_t pe_span_tables(uint64_t va, uint64_t pages, uint64_t last[3])
{
    uint64_t u, top, n = 0;

    if (pages == 0)
        return 0;
    u = va >> 21;
    top = (va + pages * VMM_PAGE_SIZE - 1u) >> 21;
    if (last[0] != PE_NO_TABLE && u <= last[0])
        u = last[0] + 1u;
    for (; u <= top; u++) {
        unsigned int missing = vmm_missing_table_levels((uintptr_t)(u << 21));

        last[0] = u;
        n += missing >= 1u;
        if (last[1] == PE_NO_TABLE || (u >> 9) > last[1]) {
            last[1] = u >> 9;
            n += missing >= 2u;
        }
        if (last[2] == PE_NO_TABLE || (u >> 18) > last[2]) {
            last[2] = u >> 18;
            n += missing >= 3u;
        }
    }
    return n;
}

/* Frames a load will need, from the validated layout alone: every page of
 * the header span (eager or demand-zero, all accessible), and per section its
 * file-backed pages plus, when the section is accessible, its demand-zero
 * pages. The same page arithmetic as the mapping loops in pe_load_ex, so an
 * image the PMM cannot hold is refused before any frame is copied. The page
 * tables the span can need are added as an upper bound (a PT per 2 MiB, a PD
 * per 1 GiB and a PDPT per 512 GiB the span touches); tables that already
 * exist make it at most that many frames too high. */
static uint64_t pe_footprint_frames(const pe_validate_result_t *v,
                                    uint64_t image_base, uint64_t mapped_size,
                                    uint32_t section_alignment,
                                    uint32_t size_of_headers, uint64_t size)
{
    uint64_t hdr_pages = pe_align_up(size_of_headers, section_alignment) / VMM_PAGE_SIZE;
    uint64_t total = hdr_pages;
    uint64_t last[3] = { PE_NO_TABLE, PE_NO_TABLE, PE_NO_TABLE };
    uint16_t s;

    (void)mapped_size;
    /* Tables only for spans that can take pages: the headers, every page of
     * an accessible section, and the file-backed pages of a PAGE_NOACCESS
     * one (its demand-zero tail is denied and never mapped). Sections are
     * in ascending VA order (validated), so a shared table counts once. */
    total += pe_span_tables(image_base, hdr_pages, last);

    for (s = 0; s < v->num_sections; s++) {
        uint32_t sec_rva = le32_at(PE_SECTION_FIELD(v->sections, s, VirtualAddress));
        uint32_t raw_sz = le32_at(PE_SECTION_FIELD(v->sections, s, SizeOfRawData));
        uint32_t raw_ptr = le32_at(PE_SECTION_FIELD(v->sections, s, PointerToRawData));
        uint32_t chars = le32_at(PE_SECTION_FIELD(v->sections, s, Characteristics));
        uint32_t span = pe_section_span(v->sections, s);
        uint64_t num_pages, eager;

        if (span == 0)
            continue;
        if (raw_sz > span)
            raw_sz = span;
        num_pages = (pe_align_up((uint64_t)sec_rva + span, section_alignment) - sec_rva) /
                    VMM_PAGE_SIZE;
        if (chars & (PE_SCN_MEM_READ | PE_SCN_MEM_WRITE | PE_SCN_MEM_EXECUTE)) {
            total += num_pages;   /* eager pages, then demand-zero ones */
            total += pe_span_tables(image_base + sec_rva, num_pages, last);
            continue;
        }
        /* PAGE_NOACCESS: only the file-backed pages take frames. */
        eager = pe_file_pages(raw_ptr, raw_sz, size, num_pages);
        total += eager;
        total += pe_span_tables(image_base + sec_rva, eager, last);
    }
    return total;
}

/* Frames the deferred demand-zero runs can still take: every page of an
 * accessible run plus the page tables those pages need that kernel_pml4
 * does not hold yet, each table counted once (the runs are in ascending VA
 * order: header tail first, then sections in validated order). */
static uint64_t pe_dz_need_frames(const pe_dz_run_t *runs, uint32_t count)
{
    uint64_t last[3] = { PE_NO_TABLE, PE_NO_TABLE, PE_NO_TABLE };
    uint64_t need = 0;
    uint32_t i;

    for (i = 0; i < count; i++) {
        uint64_t pages;

        if (!(runs[i].flags & VMM_FLAG_PRESENT) || runs[i].end <= runs[i].start)
            continue;
        pages = (runs[i].end - runs[i].start) / VMM_PAGE_SIZE;
        need += pages + pe_span_tables(runs[i].start, pages, last);
    }
    return need;
}

#ifdef KERNEL_TESTS
uint64_t pe_test_dz_need(const uint64_t *start, const uint64_t *end, const uint64_t *flags,
                         uint32_t n)
{
    pe_dz_run_t runs[4];
    uint32_t i;

    if (n > 4u)
        return 0;
    for (i = 0; i < n; i++) {
        runs[i].start = start[i];
        runs[i].end = end[i];
        runs[i].flags = flags[i];
    }
    return pe_dz_need_frames(runs, n);
}

uint64_t pe_test_admission_frames(const uint8_t *data, uint64_t size)
{
    pe_validate_result_t v;
    pe_image_layout_t lay;

    if (pe_preflight(data, size, &v, &lay) != 0)
        return 0;
    return pe_footprint_frames(&v, lay.image_base, lay.mapped_size, lay.section_alignment,
                               lay.size_of_headers, size);
}
#endif

/* ---- Loader entry points ------------------------------------------------ */

/* pe_load_ex with the free-frame count its final demand-zero admission uses
 * given by the caller (~0 = sample the PMM). Only a test passes a count, for
 * its own call, so no other load can see it. */
static int pe_load_core(const uint8_t *data, uint64_t size, uint64_t *entry_va_out,
                        uint64_t final_free, int reserved_slot);

int pe_load_ex(const uint8_t *data, uint64_t size, uint64_t *entry_va_out)
{
    return pe_load_core(data, size, entry_va_out, ~0ULL, -1);
}

/* Reserve [image_base, image_base + mapped_size) in the running address space,
 * then confirm no page there is already occupied (present, PAGE_NOACCESS, or
 * swapped), skipping absent subtrees in O(1). On collision only our empty
 * reservation is released, never a foreign PTE. Slot or -1. */
static int pe_claim_span(uint64_t image_base, uint32_t mapped_size)
{
    uintptr_t colliding_va = 0;
    int slot = pe_reserve_slot(vmm_active_root(), image_base, mapped_size);

    if (slot < 0) {
        klog(LOG_ERROR, "pe", "pe_load: %s (range 0x%x+0x%x collides)",
             pe_strerror(PE_ERR_ALLOC), image_base, (uint64_t)mapped_size);
        return -1;
    }
    if (vmm_range_has_any_pte((uintptr_t)image_base, (uint64_t)mapped_size, &colliding_va)) {
        klog(LOG_ERROR, "pe", "pe_load: %s (VA 0x%x already mapped)",
             pe_strerror(PE_ERR_ALLOC), (uint64_t)colliding_va);
        pe_release_empty_slot(slot);
        return -1;
    }
    return slot;
}

/* Whether [base, end) is clear of what every process has at a fixed address:
 * its image window, and its stacks, TEBs, PEB and shared-data page. */
static int pe_span_allowed(uint64_t base, uint64_t end)
{
    return (end <= USER_ELF_BASE || base >= USER_ELF_END) &&
           (end <= USER_THREAD_STACK_LOWEST || base >= KUSD_USER_VA + VMM_PAGE_SIZE);
}

int pe_reserve(const uint8_t *data, uint64_t size)
{
    pe_validate_result_t v;
    pe_image_layout_t lay;

    int slot;

    if (pe_preflight(data, size, &v, &lay) != 0)
        return EXEC_RESERVE_REFUSED;
    /* The program gets an address space of its own, which has none of the
     * pages this one has. */
    if (!pe_span_allowed(lay.image_base, lay.image_base + lay.mapped_size))
        return EXEC_RESERVE_BUSY;
    slot = pe_reserve_slot(0, lay.image_base, lay.mapped_size);
    return slot >= 0 ? slot : EXEC_RESERVE_BUSY;
}

void pe_release_reservation(int token)
{
    pe_release_empty_slot(token);
}

uint64_t pe_load_reserved(const uint8_t *data, uint64_t size, int token)
{
    uint64_t entry_va = 0;

    if (token < 0 || token >= PE_MAX_ACTIVE_IMAGES)
        return 0;
    if (pe_load_core(data, size, &entry_va, ~0ULL, token) != PE_OK)
        return 0;
    return entry_va;
}

#ifdef KERNEL_TESTS
int pe_test_load_final_free(const uint8_t *data, uint64_t size, uint64_t *entry_va_out,
                            uint64_t final_free)
{
    return pe_load_core(data, size, entry_va_out, final_free, -1);
}
#endif

static int pe_load_core(const uint8_t *data, uint64_t size, uint64_t *entry_va_out,
                        uint64_t final_free, int reserved_slot)
{
    pe_validate_result_t v;
    pe_image_layout_t lay;
    int slot;
    pe_dz_run_t *dz_runs;
    pe_dz_run_t *orig_runs;
    uint32_t dz_cap;
    uint32_t dz_count = 0;
    uint32_t orig_count = 0;

    if (entry_va_out)
        *entry_va_out = 0;

    if (pe_preflight(data, size, &v, &lay) != 0) {
        int err = (v.pe_err != PE_OK) ? v.pe_err : PE_ERR_BAD_LAYOUT;
        klog(LOG_ERROR, "pe", "pe_load: %s (image refused before mapping)", pe_strerror(err));
        pe_release_empty_slot(reserved_slot);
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
     * stale bytes under a lazy BSS run. exec claims it before its commit point
     * (pe_reserve) and hands the slot in; it must be the span these bytes
     * name, since a slot is only a range in the table. */
    if (reserved_slot >= 0) {
        uint64_t rflags;
        int match;
        spin_lock_irqsave(&s_pe_lock, &rflags);
        match = s_pe_images[reserved_slot].in_use &&
                s_pe_images[reserved_slot].base == image_base &&
                s_pe_images[reserved_slot].mapped_size == lay.mapped_size &&
                !pe_span_taken(vmm_active_root(), image_base, image_base + lay.mapped_size);
        if (match)
            s_pe_images[reserved_slot].root = vmm_active_root();
        spin_unlock_irqrestore(&s_pe_lock, rflags);
        if (!match) {
            klog(LOG_ERROR, "pe", "pe_load: %s (reservation does not name 0x%x+0x%x)",
                 pe_strerror(PE_ERR_ALLOC), image_base, (uint64_t)lay.mapped_size);
            pe_release_empty_slot(reserved_slot);   /* consumed: give it back */
            return PE_ERR_ALLOC;
        }
        slot = reserved_slot;
    } else {
        slot = pe_claim_span(image_base, lay.mapped_size);
        if (slot < 0)
            return PE_ERR_ALLOC;
    }

    /* Refuse an image the free frames cannot hold before copying any of it.
     * The check after mapping stays for pressure that changes meanwhile. */
    {
        uint64_t need = pe_footprint_frames(&v, image_base, lay.mapped_size,
                                            lay.section_alignment,
                                            size_of_headers, size);
        if (pmm_get_free_frames() < need) {
            klog(LOG_ERROR, "pe", "pe_load: %s (need %u frames, only %u free)",
                 pe_strerror(PE_ERR_ALLOC), need, pmm_get_free_frames());
            pe_release_empty_slot(slot);
            return PE_ERR_ALLOC;
        }
    }

    /* Heap-allocate demand-zero and immutable initial-protection tables sized
     * to `1 + num_sections` (at most 97 runs <= 4 KiB). */
    dz_cap = 1u + (uint32_t)v.num_sections;
    dz_runs = (pe_dz_run_t *)kmalloc((uint64_t)dz_cap * sizeof(pe_dz_run_t)); /* kmalloc OK: <= 97 runs <= 4 KiB */
    orig_runs = (pe_dz_run_t *)kmalloc((uint64_t)dz_cap * sizeof(pe_dz_run_t)); /* kmalloc OK: <= 97 runs <= 4 KiB */
    if (!dz_runs || !orig_runs) {
        if (dz_runs)
            kfree(dz_runs);
        if (orig_runs)
            kfree(orig_runs);
        klog(LOG_ERROR, "pe", "pe_load: %s (demand-zero/orig table)",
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
        struct pe_file_run run = { data, size, 0, size_of_headers };
        int64_t p = pe_map_file_pages(image_base, hdr_pages, &run, hdr_flags, &total_pages_mapped);

        if (p < 0) {
            kfree(dz_runs);
            kfree(orig_runs);
            pe_unload(image_base);
            return PE_ERR_ALLOC;
        }
        pe_dz_append_range(orig_runs, &orig_count, dz_cap,
                           image_base,
                           image_base + (uint64_t)hdr_pages * VMM_PAGE_SIZE, hdr_flags);
        if (p < hdr_pages) {
            pe_dz_append_range(dz_runs, &dz_count, dz_cap,
                               image_base + (uint64_t)p * VMM_PAGE_SIZE,
                               image_base + (uint64_t)hdr_pages * VMM_PAGE_SIZE, hdr_flags);
            total_pages_dz += hdr_pages - (uint32_t)p;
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

            struct pe_file_run run = { data, size, raw_ptr, raw_sz };
            int64_t p = pe_map_file_pages(image_base + sec_rva, num_pages, &run, flags,
                                          &total_pages_mapped);

            if (p < 0) {
                kfree(dz_runs);
                kfree(orig_runs);
                pe_unload(image_base);
                return PE_ERR_ALLOC;
            }
            pe_dz_append_range(orig_runs, &orig_count, dz_cap,
                               image_base + sec_rva,
                               image_base + sec_rva + (uint64_t)num_pages * VMM_PAGE_SIZE, flags);
            if (p < num_pages) {
                /* The zero-fill tail, whole: never page by page across BSS. */
                pe_dz_append_range(dz_runs, &dz_count, dz_cap,
                                   image_base + sec_rva + (uint64_t)p * VMM_PAGE_SIZE,
                                   image_base + sec_rva + (uint64_t)num_pages * VMM_PAGE_SIZE, flags);
                if (flags & VMM_FLAG_PRESENT)
                    total_pages_dz += num_pages - (uint32_t)p;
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

    /* Admission check: refuse an image whose deferred demand-zero pages, with
     * the page tables they still need, exceed currently available physical
     * frames, so a valid BSS load does not admit an impossible footprint. */
    if (total_pages_dz > 0) {
        /* One sample each, used for the decision and the message. The check
         * is admission, not a reservation: another CPU may take frames after
         * it either way, and a later demand-zero fault that finds none fails
         * that access only. */
        uint64_t dz_need = pe_dz_need_frames(dz_runs, dz_count);
        uint64_t dz_free = final_free != ~0ULL ? final_free : pmm_get_free_frames();
        if (dz_free < dz_need) {
            klog(LOG_ERROR, "pe",
                 "pe_load: %s (need %u frames for demand-zero pages and their tables, only %u free)",
                 pe_strerror(PE_ERR_ALLOC), dz_need, dz_free);
            kfree(dz_runs);
            kfree(orig_runs);
            pe_unload(image_base);
            return PE_ERR_ALLOC;
        }
    }

    /* Build the 2-level sparse demand-zero chunk table and publish it alongside
     * original section protections on the active image slot BEFORE import
     * resolution so recoverable backing and pe_unload() both own them from here on. */
    {
        pe_dz_chunk_t *dz_chunks = (pe_dz_chunk_t *)0;
        uint32_t dz_chunk_count = 0;
        uint64_t rflags;

        if (dz_count > 0) {
            dz_chunks = pe_dz_build_chunks(image_base, lay.mapped_size,
                                           dz_runs, dz_count, &dz_chunk_count);
            if (!dz_chunks) {
                kfree(dz_runs);
                kfree(orig_runs);
                pe_unload(image_base);
                return PE_ERR_ALLOC;
            }
        }
        kfree(dz_runs);
        spin_lock_irqsave(&s_pe_lock, &rflags);
        s_pe_images[slot].dz_chunks      = dz_chunks;
        s_pe_images[slot].dz_chunk_count = dz_chunk_count;
        s_pe_images[slot].orig_runs      = orig_runs;
        s_pe_images[slot].orig_count     = orig_count;
        spin_unlock_irqrestore(&s_pe_lock, rflags);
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
                 "pe_load: %s (while resolving imports) -- rolling back %u mapped + %u demand-zero pages",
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

        /* Validate .pdata range within image without eagerly backing sparse
         * zero-fill pages: pdata_search_nofault() reads via unwind_read_image()
         * which treats unbacked/non-present pages as unreadable without faulting,
         * so a large zero-fill exception directory cannot exhaust frames at load. */
        if (pdata_rva != 0 && pdata_sz != 0) {
            uint64_t pdata_end = (uint64_t)pdata_rva + pdata_sz;
            /* The x64 ABI aligns RUNTIME_FUNCTION to 4 bytes; the registry
             * hands out pointers into this table, so a misaligned one is
             * refused like one outside the image. */
            if ((pdata_rva & (uint32_t)(_Alignof(RUNTIME_FUNCTION) - 1u)) != 0u) {
                klog(LOG_WARN, "pe", ".pdata RVA 0x%x is not %u-byte aligned -- ignored",
                     (uint64_t)pdata_rva, (uint64_t)_Alignof(RUNTIME_FUNCTION));
            } else if (pdata_end > pdata_rva && pdata_end <= size_of_image) {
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
        /* The extent mapped and owned by this image's slot: a SizeOfImage short
         * of its SectionAlignment is mapped whole, so the module spans the same
         * pages the fault handler attributes to it. */
        mod.size_of_image = lay.mapped_size;
        mod.entry_point = entry_va;
        mod.pdata_base = pdata_base;
        mod.pdata_size = pdata_size_val;
        mod.format = EXEC_FMT_PE;

        int reg_ret = exec_register_module((process_t *)0, &mod);
        if (reg_ret != 0) {
            klog(LOG_ERROR, "pe",
                 "pe_load: %s (module registration failed) -- rolling back %u pages",
                 pe_strerror(PE_ERR_ALLOC), (uint64_t)total_pages_mapped);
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

int pe_admit(const uint8_t *data, uint64_t size)
{
    pe_validate_result_t v;
    pe_image_layout_t lay;
    return pe_preflight(data, size, &v, &lay) == 0 ? 0 : -1;
}

uint64_t pe_load(const uint8_t *data, uint64_t size)
{
    uint64_t entry_va = 0;
    if (pe_load_ex(data, size, &entry_va) != PE_OK)
        return 0;
    return entry_va;
}
