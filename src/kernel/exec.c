/* ============================================================================
 * exec.c -- Multi-format executable loader dispatcher
 *
 * Auto-detects binary format by magic bytes and dispatches to the correct
 * loader. Currently supports ELF; PE32+ and EIF registration points ready.
 * ============================================================================ */

#include "kernel/exec.h"
#include "kernel/errno.h"
#include "kernel/elf.h"
#include "kernel/eif.h"
#include "kernel/pe.h"
#include "kernel/rtl/unwind.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/vmm.h"
#include "kernel/klog.h"
#include "kernel/sched/spinlock.h"
#include "kernel/ob/peb.h"
#include "kernel/boot_init.h"
#include "kernel/sched/task.h"

/* ---- Format registry ---------------------------------------------------- */

static exec_format_t s_formats[EXEC_MAX_FORMATS];
static uint32_t      s_format_count;
/* Registration is init-only (single-threaded Phase 3). Sealed at the end of
 * exec_init() so any post-boot caller is rejected in code, not just by comment
 * -- the release-store/acquire-load pair protects readers, NOT concurrent
 * writers, so a runtime registration would be an unlocked SMP race. */
static int           s_registry_sealed;

/* ---- Global module registry ----------------------------------------
 * Fixed-size array protected by a spinlock. Sorted by base_address for
 * binary search in exec_find_module_by_pc(). Accessed from:
 *   - exec_register_module() -- thread context (exec path)
 *   - exec_find_module_by_pc() -- thread or IRQ context (stack trace, crash)
 * Use irqsave variants for IRQ safety. NOT NMI-safe -- NMI crash dump
 * path needs a lockless fallback (see crash-dump roadmap). */

static loaded_module_t s_modules[EXEC_MAX_MODULES];
static uintptr_t       s_module_roots[EXEC_MAX_MODULES];   /* s_modules[i]'s address space (module_root) */
static uint32_t        s_module_count;
static spinlock_t      s_module_lock = SPINLOCK_INIT;

/* ---- ELF loader wrapper ------------------------------------------------- */

static uint64_t elf_exec_wrapper(const uint8_t *data, uint64_t size)
{
    struct elf_load_result r = elf_load(data, size);
    if (!r.success)
        return 0;
    return r.entry;
}

/* ---- Init --------------------------------------------------------------- */

boot_result_t exec_init(void)
{
    /* Register built-in ELF format */
    static const exec_format_t elf_fmt = {
        .magic     = { 0x7F, 'E', 'L', 'F' },
        .magic_len = 4,
        .name      = "ELF",
        .loader    = elf_exec_wrapper,
    };

    /* Register built-in EIF format */
    static const exec_format_t eif_fmt = {
        .magic     = { 'E', 'I', 'F', '!' },
        .magic_len = 4,
        .name      = "EIF",
        .loader    = eif_load,
    };

    /* Register built-in PE32+ format */
    static const exec_format_t pe_fmt = {
        .magic     = { 'M', 'Z' },
        .magic_len = 2,
        .name      = "PE32+",
        .loader    = pe_load,
        .admit     = pe_admit,
        .reserve   = pe_reserve,
        .load_reserved = pe_load_reserved,
        .release   = pe_release_reservation,
    };

    s_format_count = 0;

    /* ELF is the native loader: failure to register it leaves no way to run
     * any binary, so it is boot-fatal. EIF/PE are optional formats -- their
     * absence degrades but still boots (ELF binaries remain runnable). */
    boot_result_t rc = BOOT_OK;
    if (exec_register_format(&elf_fmt) != 0)
        rc = BOOT_FATAL;
    if (exec_register_format(&eif_fmt) != 0 && rc != BOOT_FATAL)
        rc = BOOT_DEGRADED;
    if (exec_register_format(&pe_fmt) != 0 && rc != BOOT_FATAL)
        rc = BOOT_DEGRADED;

    /* Seal the registry: all built-in formats are now registered and the
     * scheduler has not started, so no reader can be mid-flight. Any later
     * exec_register_format() call is rejected (see the SMP note above). */
    s_registry_sealed = 1;

    /* Bring up the x64 table-based unwind engine (RtlVirtualUnwind et al.);
     * consumes the .pdata the PE loader records into each loaded_module_t. */
    rtl_unwind_init();

    klog(LOG_INFO, "exec", "Exec subsystem initialized (%u format(s))",
         (uint64_t)s_format_count);
    return rc;
}

/* ---- Registration -------------------------------------------------------
 * Format registration is init-only: called from exec_init() during
 * single-threaded Phase 3 boot. match_format() uses acquire-load on
 * s_format_count; registration uses release-store after fully writing
 * the slot. This is safe because no concurrent exec_load() can run
 * until after exec_init() completes and the scheduler starts.
 * Do NOT call exec_register_format() after boot. */

int exec_register_format(const exec_format_t *fmt)
{
    if (s_registry_sealed) {
        klog(LOG_ERROR, "exec", "Format registration after boot seal rejected");
        return -1;
    }
    if (!fmt || s_format_count >= EXEC_MAX_FORMATS)
        return -1;
    if (fmt->magic_len == 0 || fmt->magic_len > EXEC_MAGIC_MAX)
        return -1;
    if (!fmt->loader)
        return -1;
    /* A claim must be loadable and returnable, or exec would leak it. */
    if ((fmt->reserve != 0) != (fmt->load_reserved != 0) ||
        (fmt->reserve != 0) != (fmt->release != 0))
        return -1;

    s_formats[s_format_count] = *fmt;
    /* Release-store: ensures the fully-written slot is visible to any
     * concurrent acquire-load reader in match_format(). */
    __atomic_store_n(&s_format_count, s_format_count + 1, __ATOMIC_RELEASE);

    klog(LOG_INFO, "exec", "Registered format: %s (magic %u bytes)",
         fmt->name, (uint64_t)fmt->magic_len);
    return 0;
}

/* ---- Magic matching ----------------------------------------------------- */

static const exec_format_t *match_format(const uint8_t *data, uint64_t size)
{
    uint32_t count = __atomic_load_n(&s_format_count, __ATOMIC_ACQUIRE);
    uint32_t i, j;

    for (i = 0; i < count; i++) {
        const exec_format_t *f = &s_formats[i];
        if (size < f->magic_len)
            continue;

        int match = 1;
        for (j = 0; j < f->magic_len; j++) {
            if (data[j] != f->magic[j]) {
                match = 0;
                break;
            }
        }
        if (match)
            return f;
    }
    return (const exec_format_t *)0;
}

/* ---- Load from buffer --------------------------------------------------- */

uint64_t exec_load(const uint8_t *data, uint64_t size, int *err)
{
    return exec_load_fmt(data, size, err, (const char **)0);
}

uint64_t exec_load_fmt(const uint8_t *data, uint64_t size, int *err,
                       const char **out_fmt_name)
{
    return exec_load_fmt_ticket(data, size, (exec_ticket_t *)0, err, out_fmt_name);
}

uint64_t exec_load_fmt_ticket(const uint8_t *data, uint64_t size, exec_ticket_t *t, int *err,
                              const char **out_fmt_name)
{
    const exec_format_t *fmt;
    uint64_t entry;

    if (out_fmt_name) *out_fmt_name = (const char *)0;

    /* Reject only empty input. match_format() applies each format's own
     * magic_len (1-4), so a hard 4-byte floor here would make shorter-magic
     * formats (PE registers magic_len=2) unreachable through the dispatcher. */
    if (!data || size == 0) {
        exec_release(t);
        if (err) *err = ENOEXEC;
        return 0;
    }

    fmt = match_format(data, size);
    if (t && t->fmt && t->fmt != fmt) {
        exec_release(t);                /* a claim for other bytes */
        if (err) *err = ENOEXEC;
        return 0;
    }
    if (!fmt) {
        /* Build magic for log from AVAILABLE bytes only (no type-pun, no
         * over-read of a sub-4-byte buffer). */
        uint32_t m = 0, k;
        for (k = 0; k < 4 && k < size; k++)
            m |= (uint32_t)data[k] << (k * 8);
        klog(LOG_DEBUG, "exec", "Unknown binary format (magic: 0x%x)",
             (uint64_t)m);
        if (err) *err = ENOEXEC;
        return 0;
    }

    klog(LOG_DEBUG, "exec", "Loading %s binary (%u bytes)",
         fmt->name, size);

    if (t && t->fmt) {
        int token = t->token;
        t->fmt = (const exec_format_t *)0;      /* consumed, success or not */
        t->token = -1;
        entry = fmt->load_reserved(data, size, token);
    } else {
        entry = fmt->loader(data, size);
    }
    if (entry == 0) {
        klog(LOG_ERROR, "exec", "%s loader failed", fmt->name);
        if (err) *err = ENOEXEC;
        return 0;
    }

    /* Publish the matched format name BEFORE returning success so
     * the caller (task_exec) can stash it in the task struct for
     * launcher-side format-coverage reporting. Pointer aliases the
     * static format-registry entry so it stays valid forever. */
    if (out_fmt_name) *out_fmt_name = fmt->name;

    if (err) *err = 0;
    return entry;
}

int exec_admit(const uint8_t *data, uint64_t size, int *err)
{
    const exec_format_t *fmt;

    if (err) *err = ENOEXEC;
    if (!data || size == 0)
        return -1;
    fmt = match_format(data, size);
    if (!fmt) {
        if (err) *err = 0;
        return 0;                       /* exec_load_fmt refuses it */
    }
    if (fmt->admit && fmt->admit(data, size) != 0) {
        klog(LOG_DEBUG, "exec", "%s image refused before exec", fmt->name);
        return -1;
    }
    if (err) *err = 0;
    return 0;
}

int exec_reserve(const uint8_t *data, uint64_t size, exec_ticket_t *t, int *err)
{
    const exec_format_t *fmt;
    int token;

    t->fmt = (const exec_format_t *)0;
    t->token = -1;
    t->admitted = 0;
    if (err) *err = ENOEXEC;
    if (!data || size == 0)
        return -1;
    if (err) *err = 0;
    /* One format match and one validation: a format's reserve admits the
     * bytes as its admit would, so a token proves both. */
    fmt = match_format(data, size);
    if (fmt && fmt->reserve) {
        token = fmt->reserve(data, size);
        if (token < 0) {
            int busy = token == EXEC_RESERVE_BUSY;
            klog(LOG_DEBUG, "exec", "%s image %s before exec", fmt->name,
                 busy ? "cannot be placed" : "refused");
            if (err) *err = busy ? EBUSY : ENOEXEC;
            return -1;
        }
        t->fmt = fmt;
        t->token = token;
    } else if (fmt && fmt->admit && fmt->admit(data, size) != 0) {
        klog(LOG_DEBUG, "exec", "%s image refused before exec", fmt->name);
        if (err) *err = ENOEXEC;
        return -1;
    }
    t->admitted = 1;                    /* no format matched: exec_load_fmt refuses it */
    return 0;
}

void exec_release(exec_ticket_t *t)
{
    if (!t || !t->fmt)
        return;
    t->fmt->release(t->token);
    t->fmt = (const exec_format_t *)0;
    t->token = -1;
    t->admitted = 0;
}

/* ---- Load from VFS path ------------------------------------------------- */

/* Free a staging buffer allocated by exec_load_path(). Buffers > 4 KiB come
 * from PMM contiguous frames (heap-tier discipline: kmalloc is for small
 * objects only); everything else from the kernel heap. */
static void exec_free_stage(uint8_t *buf, uint64_t sz, int from_pmm)
{
    if (from_pmm) {
        uint64_t frames = (sz + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
        uint64_t fi;
        for (fi = 0; fi < frames; fi++)
            pmm_free_frame(mm_hhdm_to_phys(buf) + fi * PMM_FRAME_SIZE);
    } else {
        kfree(buf);
    }
}

uint64_t exec_load_path(const char *path, int *err)
{
    struct vfs_node *file;
    uint8_t *buf;
    uint64_t entry;
    uint64_t sz;
    int from_pmm = 0;
    int rd;

    if (!path) {
        if (err) *err = ENOENT;
        return 0;
    }

    file = vfs_open(path, VFS_O_READ);
    if (!file) {
        klog(LOG_WARN, "exec", "File not found: %s", path);
        if (err) *err = ENOENT;
        return 0;
    }

    /* Snapshot size once to prevent TOCTOU between alloc and read */
    sz = file->size;

    if (sz == 0 || sz > EXEC_MAX_IMAGE_SIZE) {
        klog(LOG_ERROR, "exec", "Invalid file size: %u", sz);
        vfs_close(file);
        if (err) *err = ENOEXEC;
        return 0;
    }

    /* Heap-tier discipline: stage multi-KiB/MiB executables from PMM-backed
     * contiguous frames so a large exec cannot fragment or exhaust the small
     * kernel heap (mirrors image_save.c). kmalloc only for <= 4 KiB. */
    if (sz > PMM_FRAME_SIZE) {
        uint64_t frames = (sz + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
        uintptr_t phys = pmm_alloc_contiguous(frames);
        buf = (uint8_t *)mm_phys_to_hhdm(phys);
        from_pmm = 1;
    } else {
        buf = (uint8_t *)kmalloc((uint32_t)sz);
    }
    if (!buf) {
        vfs_close(file);
        if (err) *err = ENOMEM;
        return 0;
    }

    /* Fail closed on a short read: sz (<= 16 MiB) fits in int. If the file
     * shrank, the read errored, or the FS returned short, the loaders would
     * otherwise parse an unpopulated tail as executable data (or disclose
     * stale frame contents). Require the full image before dispatch. */
    rd = vfs_read(file, 0, (uint32_t)sz, buf);
    vfs_close(file);
    if (rd != (int)sz) {
        klog(LOG_ERROR, "exec", "Short read on %s (wanted %u bytes)", path, sz);
        exec_free_stage(buf, sz, from_pmm);
        if (err) *err = ENOEXEC;
        return 0;
    }

    entry = exec_load(buf, sz, err);

    /* Loaders copy segments into the user range; the staging buffer is no
     * longer needed regardless of outcome. */
    exec_free_stage(buf, sz, from_pmm);

    return entry;
}

/* ---- Module registration ------------------------------------------- */

/* The address space a module at `va` is in: the active root for a user
 * address, 0 (every root's upper half) for a kernel one. */
static uintptr_t module_root(uint64_t va)
{
    return va < MM_USER_END ? vmm_active_root() : 0;
}

/* Whether module i comes before `base` in `root`. */
static int module_before(uint32_t i, uintptr_t root, uint64_t base)
{
    return s_module_roots[i] < root || (s_module_roots[i] == root && s_modules[i].base_address < base);
}

/* Make room for a module at index 'pos'. Caller must hold s_module_lock. */
static void module_open_at(uint32_t pos)
{
    uint32_t i;

    for (i = s_module_count; i > pos; i--) {
        s_modules[i] = s_modules[i - 1];
        s_module_roots[i] = s_module_roots[i - 1];
    }
    s_module_count++;
}

/* Where the module at `base` in `root` is, or belongs. Caller must hold
 * s_module_lock. */
static uint32_t module_find_insert_pos(uintptr_t root, uint64_t base)
{
    uint32_t lo = 0, hi = s_module_count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (module_before(mid, root, base))
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static int module_is(uint32_t i, uintptr_t root, uint64_t base)
{
    return i < s_module_count && s_module_roots[i] == root && s_modules[i].base_address == base;
}

/* Remove module i. Caller must hold s_module_lock. */
static void module_remove_at(uint32_t pos)
{
    uint32_t i;

    for (i = pos; i + 1 < s_module_count; i++) {
        s_modules[i] = s_modules[i + 1];
        s_module_roots[i] = s_module_roots[i + 1];
    }
    __atomic_store_n(&s_module_count, s_module_count - 1u, __ATOMIC_RELEASE);
}

void exec_root_gone(uintptr_t root)
{
    uint64_t flags;
    uint32_t i;

    root &= PTE_ADDR_MASK;
    if (!root)
        return;
    spin_lock_irqsave(&s_module_lock, &flags);
    i = module_find_insert_pos(root, 0);
    while (i < s_module_count && s_module_roots[i] == root)
        module_remove_at(i);
    spin_unlock_irqrestore(&s_module_lock, flags);
}

int exec_root_clone(uintptr_t src, uintptr_t dst)
{
    uint64_t flags;
    uint32_t i, n = 0;
    int rc = 0;

    src &= PTE_ADDR_MASK;
    dst &= PTE_ADDR_MASK;
    spin_lock_irqsave(&s_module_lock, &flags);
    for (i = 0; i < s_module_count; i++)
        n += s_module_roots[i] == src;
    if (n > EXEC_MAX_MODULES - s_module_count)
        rc = -1;
    for (; rc == 0 && n; n--) {
        /* An insert moves the source's run when the copy sorts before it. */
        uint32_t from = module_find_insert_pos(src, 0) + n - 1u;
        uint32_t at = module_find_insert_pos(dst, s_modules[from].base_address);

        module_open_at(at);
        s_modules[at] = s_modules[from + (at <= from)];
        s_module_roots[at] = dst;
    }
    spin_unlock_irqrestore(&s_module_lock, flags);
    return rc;
}

/* Insert an LDR_DATA_TABLE_ENTRY into a PEB->Ldr list.
 * 'head' is the list head (in PEB_LDR_DATA).
 * 'entry' is the LIST_ENTRY field within the new LDR_DATA_TABLE_ENTRY
 * (e.g., &ldr_entry->InLoadOrderLinks). */
static void ldr_list_insert_tail(LIST_ENTRY *head, LIST_ENTRY *entry)
{
    entry->Blink = head->Blink;
    entry->Flink = head;
    head->Blink->Flink = entry;
    head->Blink = entry;
}

/* Bounded ASCII-to-UTF16 copy. Copies up to 'max_chars' characters from
 * 'src' into 'dst' (UTF-16). Always NUL-terminates. Returns number of
 * uint16_t written INCLUDING the NUL terminator. */
static uint32_t ascii_to_utf16_bounded(uint16_t *dst, const char *src,
                                        uint32_t max_chars)
{
    uint32_t i = 0;
    while (i < max_chars && src[i]) {
        dst[i] = (uint16_t)(uint8_t)src[i];
        i++;
    }
    dst[i] = 0;
    return i + 1;
}

/* LDR_DATA_TABLE_ENTRY allocation size: struct + two UTF-16 strings.
 * Each string: max chars * 2 bytes per char + 2 bytes NUL. */
#define LDR_ENTRY_ALLOC_SIZE \
    (sizeof(LDR_DATA_TABLE_ENTRY) + \
     (EXEC_MODULE_PATH_MAX * 2 + 2) + \
     (EXEC_MODULE_NAME_MAX * 2 + 2))

int exec_register_module(process_t *proc, const loaded_module_t *mod)
{
    uint64_t flags;
    uint32_t pos;
    uint64_t mod_end;
    uintptr_t root;

    POST16(0xD809);

    if (!mod) {
        klog(LOG_DEBUG, "exec", "exec_register_module: NULL module");
        return -1;
    }

    if (mod->base_address == 0 || mod->size_of_image == 0) {
        klog(LOG_DEBUG, "exec", "exec_register_module: invalid base/size");
        return -1;
    }

    /* Overflow check: base + size must not wrap */
    mod_end = mod->base_address + mod->size_of_image;
    if (mod_end < mod->base_address) {
        klog(LOG_ERROR, "exec",
             "exec_register_module: base+size overflow (0x%x + 0x%x)",
             mod->base_address, mod->size_of_image);
        return -1;
    }

    /* ---- Insert into global crash registry (sorted by root, then base) ---- */
    spin_lock_irqsave(&s_module_lock, &flags);

    if (s_module_count >= EXEC_MAX_MODULES) {
        spin_unlock_irqrestore(&s_module_lock, flags);
        klog(LOG_ERROR, "exec", "Module registry full (%u/%u)",
             (uint64_t)s_module_count, (uint64_t)EXEC_MAX_MODULES);
        return -1;
    }

    root = module_root(mod->base_address);
    pos = module_find_insert_pos(root, mod->base_address);

    /* Reject duplicate base address */
    if (module_is(pos, root, mod->base_address)) {
        spin_unlock_irqrestore(&s_module_lock, flags);
        klog(LOG_WARN, "exec", "Module at 0x%x already registered",
             mod->base_address);
        return 0;
    }

    /* Reject overlapping ranges: check predecessor and successor */
    if (pos > 0 && s_module_roots[pos - 1] == root) {
        uint64_t prev_end = s_modules[pos - 1].base_address +
                            s_modules[pos - 1].size_of_image;
        if (mod->base_address < prev_end) {
            spin_unlock_irqrestore(&s_module_lock, flags);
            klog(LOG_ERROR, "exec",
                 "Module at 0x%x overlaps with module at 0x%x",
                 mod->base_address, s_modules[pos - 1].base_address);
            return -1;
        }
    }
    if (pos < s_module_count && s_module_roots[pos] == root) {
        if (mod_end > s_modules[pos].base_address) {
            spin_unlock_irqrestore(&s_module_lock, flags);
            klog(LOG_ERROR, "exec",
                 "Module at 0x%x (end 0x%x) overlaps with module at 0x%x",
                 mod->base_address, mod_end, s_modules[pos].base_address);
            return -1;
        }
    }

    module_open_at(pos);
    s_modules[pos] = *mod;
    s_module_roots[pos] = root;

    spin_unlock_irqrestore(&s_module_lock, flags);

    klog(LOG_INFO, "exec", "exec: registered module '%s' at 0x%x (size=%u)",
         mod->name, mod->base_address, mod->size_of_image);

    /* ---- Insert into PEB->Ldr lists ----
     * Per-process Ldr insertion is safe without a per-process lock because
     * exec_register_module() is called from the exec path (task_exec),
     * which is serial per-process. When multi-threaded DLL loading
     * is implemented, a per-process loader lock will be needed here. */
    if (proc && proc->task && proc->task->peb) {
        PEB *peb = (PEB *)proc->task->peb;
        PEB_LDR_DATA *ldr = peb->Ldr;

        if (ldr && ldr->Initialized) {
            _Static_assert(LDR_ENTRY_ALLOC_SIZE <= 4096,
                "LDR entry alloc must fit in kmalloc limit");

            LDR_DATA_TABLE_ENTRY *ldr_entry =
                (LDR_DATA_TABLE_ENTRY *)kmalloc(
                    (uint32_t)LDR_ENTRY_ALLOC_SIZE);

            if (ldr_entry) {
                /* Zero the allocation */
                uint8_t *p = (uint8_t *)ldr_entry;
                uint32_t i;
                for (i = 0; i < (uint32_t)LDR_ENTRY_ALLOC_SIZE; i++)
                    p[i] = 0;

                ldr_entry->DllBase = (void *)mod->base_address;
                ldr_entry->EntryPoint = (void *)mod->entry_point;
                ldr_entry->SizeOfImage = mod->size_of_image;
                ldr_entry->Flags = 0x00004000;  /* LDRP_ENTRY_PROCESSED */
                ldr_entry->LoadCount = 1;

                /* Build UNICODE_STRING fields in bounded buffer after struct */
                uint16_t *str_buf = (uint16_t *)(
                    (uint8_t *)ldr_entry + sizeof(LDR_DATA_TABLE_ENTRY));

                /* FullDllName from full_path (bounded copy) */
                {
                    uint16_t *start = str_buf;
                    uint32_t n = ascii_to_utf16_bounded(
                        str_buf, mod->full_path, EXEC_MODULE_PATH_MAX - 1);
                    str_buf += n;
                    uint32_t byte_len = (n - 1) * 2;
                    ldr_entry->FullDllName.Length = (uint16_t)byte_len;
                    ldr_entry->FullDllName.MaximumLength =
                        (uint16_t)(byte_len + 2);
                    ldr_entry->FullDllName._pad = 0;
                    ldr_entry->FullDllName.Buffer = start;
                }

                /* BaseDllName from name (bounded copy) */
                {
                    uint16_t *start = str_buf;
                    uint32_t n = ascii_to_utf16_bounded(
                        str_buf, mod->name, EXEC_MODULE_NAME_MAX - 1);
                    uint32_t byte_len = (n - 1) * 2;
                    ldr_entry->BaseDllName.Length = (uint16_t)byte_len;
                    ldr_entry->BaseDllName.MaximumLength =
                        (uint16_t)(byte_len + 2);
                    ldr_entry->BaseDllName._pad = 0;
                    ldr_entry->BaseDllName.Buffer = start;
                }

                /* Insert into all three Ldr lists (tail insertion) */
                ldr_list_insert_tail(&ldr->InLoadOrderModuleList,
                                     &ldr_entry->InLoadOrderLinks);
                ldr_list_insert_tail(&ldr->InMemoryOrderModuleList,
                                     &ldr_entry->InMemoryOrderLinks);
                ldr_list_insert_tail(&ldr->InInitializationOrderModuleList,
                                     &ldr_entry->InInitializationOrderLinks);

                klog(LOG_DEBUG, "exec",
                     "Inserted LDR_DATA_TABLE_ENTRY for '%s' into PEB->Ldr",
                     mod->name);
            } else {
                klog(LOG_WARN, "exec",
                     "Failed to allocate LDR entry for '%s' -- module is in "
                     "crash registry but not visible via PEB->Ldr walks",
                     mod->name);
            }
        }
    }

    /* ---- ELF link_map chain (Linux compat) ----
     * For ELF modules, insert into per-process link_map for dl_iterate_phdr().
     * Currently tracked in global crash registry only; per-process link_map
     * chain deferred to dynamic linker (S14) when process-private address
     * spaces exist. */
    if (mod->format == EXEC_FMT_ELF) {
        klog(LOG_DEBUG, "exec",
             "ELF module '%s' registered (link_map deferred to dynamic linker S14)",
             mod->name);
    }

    POST16(0xD80A);
    return 0;
}

int exec_unregister_module(uint64_t base_address)
{
    uint64_t flags;
    uint32_t pos;
    uintptr_t root;
    int removed = -1;

    if (base_address == 0)
        return -1;

    spin_lock_irqsave(&s_module_lock, &flags);

    root = module_root(base_address);
    pos = module_find_insert_pos(root, base_address);
    if (module_is(pos, root, base_address)) {
        module_remove_at(pos);
        removed = 0;
    }

    spin_unlock_irqrestore(&s_module_lock, flags);
    return removed;
}

int exec_find_module_by_pc(uint64_t rip, loaded_module_t *out)
{
    uint64_t flags;
    uint32_t pos;
    uintptr_t root;
    int found = -1;

    if (!out)
        return -1;

    spin_lock_irqsave(&s_module_lock, &flags);

    /* The last module of the address space whose base_address <= rip. */
    root = module_root(rip);
    pos = module_find_insert_pos(root, rip);
    if (!module_is(pos, root, rip))
        pos--;
    if (pos < s_module_count && s_module_roots[pos] == root &&
        rip < s_modules[pos].base_address + s_modules[pos].size_of_image) {
        *out = s_modules[pos];  /* copy under lock -- stable snapshot */
        found = 0;
    }

    spin_unlock_irqrestore(&s_module_lock, flags);
    return found;
}

uint32_t exec_iterate_modules(loaded_module_t *out, uint32_t max_count)
{
    uint64_t flags;
    uint32_t count, i;

    if (!out || max_count == 0)
        return 0;

    spin_lock_irqsave(&s_module_lock, &flags);

    count = s_module_count;
    if (count > max_count)
        count = max_count;

    for (i = 0; i < count; i++)
        out[i] = s_modules[i];

    spin_unlock_irqrestore(&s_module_lock, flags);
    return count;
}

uint32_t exec_iterate_modules_lockless(loaded_module_t *out,
                                        uint32_t max_count)
{
    uint32_t count, i;

    if (!out || max_count == 0)
        return 0;

    count = __atomic_load_n(&s_module_count, __ATOMIC_ACQUIRE);
    if (count > max_count)
        count = max_count;

    for (i = 0; i < count; i++)
        out[i] = s_modules[i];

    return count;
}

uint32_t exec_module_count(void)
{
    return __atomic_load_n(&s_module_count, __ATOMIC_ACQUIRE);
}
